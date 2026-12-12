#define _POSIX_C_SOURCE 200809L
#include "bridge.h"

#include "bridge_conf.h"
#include "bridge_kiss.h"
#include "bridge_loraham.h"
#include "bridge_rx.h"
#include "bridge_runtime.h"
#include "bridge_tx_queue.h"
#include "ax25.h"
#include "kiss.h"
#include "loraham_sock.h"
#include "tcp_server.h"
#include "tnc2.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/*
 * Bridge logic.
 * One KISS/TCP client is bridged to one LoRaHAM daemon data socket.
 */

#define LHKT_RECONNECT_DELAY_SEC 1
#define LHKT_CLIENT_WRITE_TIMEOUT_SEC 2
#define LHKT_TX_RESTORE_RETRY_DELAY_MS 100
#define LHKT_TX_START_WAIT_MS 500
#define LHKT_QUEUE_POLL_USEC 100000
#define LHKT_IDLE_POLL_SEC 5
#define LHKT_TEST_HOOK_MAX_CALLS 16
/* Radio-loss grace (fixed, no setting): a KISS client stays connected this long
 * while the radio is not READY, then it is dropped and new clients are refused until READY. */
#define LHKT_RADIO_GRACE_MS 10000

/* ---- Disconnect policy ---- */

static int should_disconnect_kiss_client(int ret)
{
    return ret == LHKT_ERR_CLIENT_SOCKET;
}

#ifdef LHKT_TEST
int lhkt_test_bridge_should_disconnect_kiss_client(int ret)
{
    return should_disconnect_kiss_client(ret);
}
#endif

/* ---- Radio-loss grace ---- */

#ifdef LHKT_TEST
static int64_t radio_grace_ms = LHKT_RADIO_GRACE_MS;

void lhkt_test_bridge_set_radio_grace_ms(int64_t ms)
{
    radio_grace_ms = ms;
}
#else
#define radio_grace_ms LHKT_RADIO_GRACE_MS
#endif

/*
 * One deadline, 0 while the radio is available (CONF connected and RADIO READY). Not available
 * starts it, unless one runs: a second not-READY name, a CONF loss or a reconnect keep it. It
 * lives beside client_fd, outside the CONF state that every CONF connect/disconnect resets.
 */
static int64_t radio_grace_next(int available, int64_t deadline_ms, int64_t now_ms)
{
    if (available) {
        return 0;
    }

    if (deadline_ms == 0) {
        return now_ms + radio_grace_ms;
    }

    return deadline_ms;
}

static int radio_grace_expired(int64_t deadline_ms, int64_t now_ms)
{
    return deadline_ms != 0 && now_ms >= deadline_ms;
}

#ifdef LHKT_TEST
int64_t lhkt_test_bridge_radio_grace_next(int available, int64_t deadline_ms, int64_t now_ms)
{
    return radio_grace_next(available, deadline_ms, now_ms);
}

int lhkt_test_bridge_radio_grace_expired(int64_t deadline_ms, int64_t now_ms)
{
    return radio_grace_expired(deadline_ms, now_ms);
}
#endif

/* ---- Unit-test entry points ---- */

#ifdef LHKT_TEST
int lhkt_test_send_tnc2_to_kiss_client(int client_fd,
                                       const char *tnc2,
                                       lhkt_stats_t *stats)
{
    bridge_rx_set_should_stop(bridge_runtime_should_stop);
    return bridge_rx_send_tnc2_to_kiss_client(client_fd, tnc2, stats);
}

#endif

/* ---- Main loop ---- */

int lhkt_bridge_run(const lhkt_config_t *cfg, lhkt_stats_t *stats)
{
    int listen_fd;
    int client_fd;
    int data_fd;
    int conf_fd;
    char peer[64];
    uint8_t buf[512];
    ssize_t n;
    size_t i;
    int ret;
    int config_ok;
    int max_fd;
    fd_set rfds;
    struct timeval tv;
    struct timeval *timeout;
    int64_t next_stats_ms;
    int64_t next_reconnect_ms;
    unsigned long cad_stats_busy_seq;
    unsigned long cad_stats_idle_seq;
    int64_t radio_deadline_ms;
    int64_t now_ms;

    kiss_decoder_t kiss_dec;
    kiss_frame_t kiss_frame;
    kiss_params_t kiss_params;
    loraham_framed_rx_state_t lora_framed_rx;
    bridge_conf_state_t conf_state;
    bridge_tx_queue_t tx_queue;

    if (!cfg) {
        return 1;
    }

    data_fd = -1;
    conf_fd = -1;
    listen_fd = -1;
    client_fd = -1;
    config_ok = 0;
    next_stats_ms = 0;
    next_reconnect_ms = 0;
    cad_stats_busy_seq = 0;
    cad_stats_idle_seq = 0;
    radio_deadline_ms = 0;

    kiss_decoder_init(&kiss_dec);
    kiss_params_init(&kiss_params);
    loraham_framed_rx_state_init(&lora_framed_rx);
    bridge_conf_state_init(&conf_state);
    bridge_tx_queue_init(&tx_queue);

    bridge_runtime_reset_stop_requested();
    bridge_runtime_install_signal_handlers();
    bridge_rx_set_should_stop(bridge_runtime_should_stop);

    conf_fd = bridge_loraham_connect_conf_socket(cfg, &conf_state);
    if (conf_fd < 0) {
        fprintf(stderr,
                "[WARN] LoRaHAM CONF socket not connected yet: %s\n",
                cfg->conf_socket);
    }

    if (bridge_loraham_send_initial_config_with_state(cfg, conf_fd, &conf_state) == LHKT_OK) {
        config_ok = 1;
    }

    data_fd = bridge_loraham_connect_data_socket(cfg);
    if (data_fd < 0) {
        fprintf(stderr,
                "[WARN] LoRaHAM data socket not connected yet: %s\n",
                cfg->data_socket);
    }

    if (cfg->rx_only) {
        printf("[LoRaHAM] RX-only mode: TX disabled\n");
    }

    listen_fd = lhkt_tcp_server_listen(cfg->kiss_host, cfg->kiss_port);
    if (listen_fd < 0) {
        fprintf(stderr, "[ERR] KISS/TCP listen failed on %s:%d\n",
                cfg->kiss_host,
                cfg->kiss_port);
        lhkt_tcp_server_close(data_fd);
        lhkt_tcp_server_close(conf_fd);
        return 1;
    }

    printf("[KISS] Listening on %s:%d (allow %s)\n",
           cfg->kiss_host, cfg->kiss_port, cfg->bind_spec);
    printf("[KISS] Waiting for client...\n");

    while (!bridge_runtime_should_stop()) {
        ret = bridge_loraham_tx_queue_drain_with_client(
            cfg,
            stats,
            &tx_queue,
            client_fd,
            data_fd,
            conf_fd,
            &conf_state,
            &lora_framed_rx);
        if (bridge_loraham_should_reconnect_data_socket(ret)) {
            bridge_loraham_disconnect_data_socket(&data_fd,
                                           stats,
                                           "TX write failed");
            loraham_framed_rx_state_init(&lora_framed_rx);
            config_ok = 0;
        } else if (bridge_loraham_should_reconnect_conf_socket(ret)) {
            bridge_loraham_disconnect_conf_socket(&conf_fd,
                                           &conf_state,
                                           stats,
                                           "write failed");
            config_ok = 0;
        } else if (should_disconnect_kiss_client(ret)) {
            printf("[KISS] Client write failed, disconnecting\n");
            lhkt_tcp_server_close(client_fd);
            client_fd = -1;
            kiss_decoder_init(&kiss_dec);
            kiss_params_init(&kiss_params);
            printf("[KISS] Waiting for client...\n");
        }

        bridge_conf_collect_cad_stats(&conf_state,
                                      stats,
                                      &cad_stats_busy_seq,
                                      &cad_stats_idle_seq);

        /* Every pass, after the drain (it may drop CONF) and before the select and the
         * reconnect branches below that `continue`. */
        {
            int64_t prev_deadline_ms = radio_deadline_ms;

            now_ms = bridge_runtime_now_ms();
            radio_deadline_ms = radio_grace_next(conf_fd >= 0 && conf_state.radio_ready,
                                                 radio_deadline_ms,
                                                 now_ms);
            if (prev_deadline_ms == 0 && radio_deadline_ms != 0) {
                printf("[KISS] Radio not ready: client dropped in %lld ms unless READY\n",
                       (long long)radio_grace_ms);
            } else if (prev_deadline_ms != 0 && radio_deadline_ms == 0) {
                printf("[KISS] Radio ready\n");
            }

            if (client_fd >= 0 && radio_grace_expired(radio_deadline_ms, now_ms)) {
                printf("[KISS] Radio not ready for %lld ms, dropping client\n",
                       (long long)radio_grace_ms);
                lhkt_tcp_server_close(client_fd);
                client_fd = -1;
                kiss_decoder_init(&kiss_dec);
                kiss_params_init(&kiss_params);
                printf("[KISS] Waiting for client...\n");
            }
        }

        FD_ZERO(&rfds);
        max_fd = -1;

        if (data_fd >= 0) {
            ret = bridge_runtime_add_fd_to_set(data_fd, &rfds, &max_fd);
            if (ret != LHKT_OK) {
                fprintf(stderr, "[ERR] LoRaHAM data fd too large for select\n");
                break;
            }
        }

        if (conf_fd >= 0) {
            ret = bridge_runtime_add_fd_to_set(conf_fd, &rfds, &max_fd);
            if (ret != LHKT_OK) {
                fprintf(stderr, "[ERR] LoRaHAM CONF fd too large for select\n");
                break;
            }
        }

        if (client_fd >= 0) {
            ret = bridge_runtime_add_fd_to_set(client_fd, &rfds, &max_fd);
            if (ret != LHKT_OK) {
                fprintf(stderr, "[ERR] KISS/TCP client fd too large for select\n");
                break;
            }
        } else {
            ret = bridge_runtime_add_fd_to_set(listen_fd, &rfds, &max_fd);
            if (ret != LHKT_OK) {
                fprintf(stderr, "[ERR] KISS/TCP listen fd too large for select\n");
                break;
            }
        }

        timeout = NULL;
        if (data_fd < 0 || conf_fd < 0) {
            tv.tv_sec = LHKT_RECONNECT_DELAY_SEC;
            tv.tv_usec = 0;
            timeout = &tv;
        } else if (!bridge_tx_queue_empty(&tx_queue)) {
            tv.tv_sec = 0;
            tv.tv_usec = LHKT_QUEUE_POLL_USEC;
            timeout = &tv;
        } else if (!config_ok) {
            tv.tv_sec = LHKT_RECONNECT_DELAY_SEC;
            tv.tv_usec = 0;
            timeout = &tv;
        }

        /* Periodic stats on a MONOTONIC clock (immune to wall-clock/NTP steps):
         * print when due, then clamp the select timeout to the next due time so
         * the loop wakes on schedule. */
        if (stats && cfg->stats_interval > 0) {
            int64_t now_ms = bridge_runtime_now_ms();
            int64_t interval_ms = (int64_t)cfg->stats_interval * 1000;
            int64_t remaining_ms;
            long wait_sec;
            long wait_usec;

            if (next_stats_ms == 0) {
                next_stats_ms = now_ms + interval_ms;
            }

            if (now_ms >= next_stats_ms) {
                lhkt_stats_print(stats);
                next_stats_ms = now_ms + interval_ms;
            }

            remaining_ms = next_stats_ms - now_ms;
            if (remaining_ms < 0) {
                remaining_ms = 0;
            }
            wait_sec = (long)(remaining_ms / 1000);
            wait_usec = (long)((remaining_ms % 1000) * 1000);

            if (!timeout ||
                tv.tv_sec > wait_sec ||
                (tv.tv_sec == wait_sec && tv.tv_usec > wait_usec)) {
                tv.tv_sec = wait_sec;
                tv.tv_usec = wait_usec;
                timeout = &tv;
            }
        }

        /* Wake for the grace deadline while a client is connected (it is dropped then). */
        if (client_fd >= 0 && radio_deadline_ms != 0) {
            int64_t remaining_ms = radio_deadline_ms - bridge_runtime_now_ms();

            if (remaining_ms < 0) {
                remaining_ms = 0;
            }

            if (!timeout ||
                (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000 > remaining_ms) {
                tv.tv_sec = (long)(remaining_ms / 1000);
                tv.tv_usec = (long)((remaining_ms % 1000) * 1000);
                timeout = &tv;
            }
        }

        /* Bounded fallback: when otherwise idle (daemon up, queue empty,
         * stats disabled) never block forever, so the loop keeps polling the
         * stop flag and daemon-socket liveness periodically. */
        if (timeout == NULL) {
            tv.tv_sec = LHKT_IDLE_POLL_SEC;
            tv.tv_usec = 0;
            timeout = &tv;
        }

        ret = select(max_fd + 1, &rfds, NULL, NULL, timeout);
        if (ret < 0) {
            if (errno == EINTR) {
                continue;
            }

            fprintf(stderr, "[ERR] select failed\n");
            break;
        }

        /* Reconnect and config resend run when select times out or once the
         * reconnect deadline has passed, so KISS-port activity no longer holds
         * off daemon reconnects. */
        if (ret == 0 ||
            ((conf_fd < 0 || data_fd < 0 || !config_ok) &&
             bridge_runtime_now_ms() >= next_reconnect_ms)) {
            if (conf_fd < 0) {
                conf_fd = bridge_loraham_connect_conf_socket(cfg, &conf_state);
            } else if (data_fd < 0) {
                data_fd = bridge_loraham_connect_data_socket(cfg);
                if (data_fd >= 0) {
                    if (stats) {
                        stats->socket_reconnects++;
                    }

                    /* Fresh data socket => fresh framed stream. */
                    loraham_framed_rx_state_init(&lora_framed_rx);

                    if (bridge_loraham_send_initial_config_with_state(cfg, conf_fd, &conf_state) == LHKT_OK) {
                        config_ok = 1;
                    } else {
                        config_ok = 0;
                    }
                }
            } else if (!config_ok) {
                if (bridge_loraham_send_initial_config_with_state(cfg, conf_fd, &conf_state) == LHKT_OK) {
                    config_ok = 1;
                }
            }

            /* Counted from the END of the attempt: a CONF write can block 2 s, and a
             * deadline already past would retry at once and never reach accept. */
            next_reconnect_ms = bridge_runtime_now_ms() +
                                (int64_t)LHKT_RECONNECT_DELAY_SEC * 1000;
            continue;
        }

        if (client_fd < 0 && FD_ISSET(listen_fd, &rfds)) {
            client_fd = lhkt_tcp_server_accept(listen_fd,
                                               cfg->bind_net, cfg->bind_prefix,
                                               peer, sizeof(peer));
            if (client_fd == LHKT_ERR_AGAIN) {
                /* Nothing accepted, or the peer was rejected by the allow-list
                 * (already logged in the accept). Fall through: the daemon
                 * sockets below are still served in this pass. */
                client_fd = -1;
            } else if (client_fd < 0) {
                /* On fd exhaustion (EMFILE/ENFILE/ENOBUFS/ENOMEM) the pending
                 * connection stays in the backlog and select() would report
                 * the listen fd readable again immediately — back off briefly
                 * to avoid a 100% CPU spin until an fd frees up. */
                fprintf(stderr, "[ERR] KISS/TCP accept failed\n");
                bridge_runtime_sleep_ms(100);
                client_fd = -1;
                continue;
            } else if (radio_grace_expired(radio_deadline_ms, bridge_runtime_now_ms())) {
                /* Accept and close at once (never stop listening: a backlogged
                 * client would hang in connect); READY admits again. Fall
                 * through to the daemon sockets, as above. */
                printf("[KISS] Radio not ready, refusing client: %s\n", peer);
                lhkt_tcp_server_close(client_fd);
                client_fd = -1;
            } else if (bridge_runtime_set_fd_nonblocking(client_fd) != LHKT_OK) {
                fprintf(stderr, "[ERR] KISS/TCP non-blocking setup failed\n");
                lhkt_tcp_server_close(client_fd);
                client_fd = -1;
                continue;
            } else {
                kiss_decoder_init(&kiss_dec);
                kiss_params_init(&kiss_params);

                printf("[KISS] Client connected: %s\n", peer);
            }
        }

        if (client_fd >= 0 && FD_ISSET(client_fd, &rfds)) {
            n = read(client_fd, buf, sizeof(buf));
            if (n < 0) {
                if (errno == EINTR ||
                    errno == EAGAIN ||
                    errno == EWOULDBLOCK) {
                    continue;
                }

                fprintf(stderr, "[ERR] KISS/TCP read failed\n");
                lhkt_tcp_server_close(client_fd);
                client_fd = -1;
                kiss_decoder_init(&kiss_dec);
                kiss_params_init(&kiss_params);
                printf("[KISS] Waiting for client...\n");
                continue;
            }

            if (n == 0) {
                printf("[KISS] Client disconnected\n");
                if (stats) {
                    stats->client_disconnects++;
                }

                lhkt_tcp_server_close(client_fd);
                client_fd = -1;
                kiss_decoder_init(&kiss_dec);
                kiss_params_init(&kiss_params);
                printf("[KISS] Waiting for client...\n");
                continue;
            }

            if (cfg->verbose) {
                printf("[KISS] %zd bytes received\n", n);
            }

            for (i = 0; i < (size_t)n; i++) {
                ret = kiss_decode_byte(&kiss_dec, buf[i], &kiss_frame);

                if (ret == 1) {
                    if (stats) {
                        stats->kiss_rx++;
                    }

                    ret = bridge_kiss_handle_frame(&kiss_frame,
                                                   &kiss_params,
                                                   cfg,
                                                   stats,
                                                   &tx_queue);
                    if (bridge_loraham_should_reconnect_data_socket(ret)) {
                        bridge_loraham_disconnect_data_socket(&data_fd,
                                                       stats,
                                                       "TX write failed");
                        loraham_framed_rx_state_init(&lora_framed_rx);
                        config_ok = 0;
                    } else if (bridge_loraham_should_reconnect_conf_socket(ret)) {
                        bridge_loraham_disconnect_conf_socket(&conf_fd,
                                                       &conf_state,
                                                       stats,
                                                       "write failed");
                        config_ok = 0;
                    }
                } else if (ret < 0) {
                    if (stats) {
                        stats->kiss_drop++;
                    }

                    if (cfg->verbose) {
                        printf("[KISS] Dropped malformed frame: err=%d\n", ret);
                    }
                }
            }
        }

        if (conf_fd >= 0 && FD_ISSET(conf_fd, &rfds)) {
            if (bridge_conf_read_available(conf_fd, &conf_state) != LHKT_OK) {
                bridge_loraham_disconnect_conf_socket(&conf_fd,
                                               &conf_state,
                                               stats,
                                               "disconnected");
                config_ok = 0;
            } else {
                bridge_conf_collect_cad_stats(&conf_state,
                                              stats,
                                              &cad_stats_busy_seq,
                                              &cad_stats_idle_seq);
            }
        }

        if (data_fd >= 0 && FD_ISSET(data_fd, &rfds)) {
            n = loraham_sock_read(data_fd, buf, sizeof(buf));
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }

                bridge_loraham_disconnect_data_socket(&data_fd,
                                               stats,
                                               "read failed");
                loraham_framed_rx_state_init(&lora_framed_rx);
                config_ok = 0;
                continue;
            }

            if (n == 0) {
                bridge_loraham_disconnect_data_socket(&data_fd,
                                               stats,
                                               "closed");
                loraham_framed_rx_state_init(&lora_framed_rx);
                config_ok = 0;
                continue;
            }

            if (cfg->verbose) {
                printf("[LoRaHAM] %zd bytes received\n", n);
            }

            /* Always decode the daemon stream so the framed decoder stays in
             * sync with the data socket, even with no KISS client attached
             * (bridge_rx_handle_framed_frame drops RX packets when client_fd<0).
             * The decoder state is owned by the data socket, never reset on a
             * KISS client lifecycle event. */
            ret = bridge_rx_handle_framed_chunk(client_fd,
                                               &lora_framed_rx,
                                               buf,
                                               (size_t)n,
                                               stats);
            if (should_disconnect_kiss_client(ret)) {
                printf("[KISS] Client write failed, disconnecting\n");
                lhkt_tcp_server_close(client_fd);
                client_fd = -1;
                kiss_decoder_init(&kiss_dec);
                kiss_params_init(&kiss_params);
                printf("[KISS] Waiting for client...\n");
            } else if (ret < 0) {
                /* Framed decode error (stream desync): reconnect the data
                 * socket to resync, as the wait_tx_result path already does. */
                bridge_loraham_disconnect_data_socket(&data_fd, stats,
                                                      "framed decode error");
                loraham_framed_rx_state_init(&lora_framed_rx);
                config_ok = 0;
                continue;
            }
        }
    }

    bridge_conf_collect_cad_stats(&conf_state,
                                  stats,
                                  &cad_stats_busy_seq,
                                  &cad_stats_idle_seq);

    if (bridge_runtime_should_stop()) {
        printf("[Bridge] Shutdown requested\n");
    }

    if (client_fd >= 0) {
        lhkt_tcp_server_close(client_fd);
    }
    lhkt_tcp_server_close(listen_fd);
    lhkt_tcp_server_close(data_fd);
    lhkt_tcp_server_close(conf_fd);

    return 0;
}
