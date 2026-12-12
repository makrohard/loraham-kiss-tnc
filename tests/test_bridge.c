#define _DEFAULT_SOURCE
#include <stdlib.h>
#include "../rflog.h"
#include "ax25.h"
#include "bridge.h"
#include "bridge_conf.h"
#include "bridge_kiss.h"
#include "bridge_loraham.h"
#include "bridge_rx.h"
#include "bridge_runtime.h"
#include "bridge_tx_queue.h"
#include "kiss.h"
#include "loraham_kiss_tnc.h"
#include "loraham_sock.h"
#include "tnc2.h"

#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <unistd.h>

int lhkt_test_send_tnc2_to_kiss_client(int client_fd,
                                       const char *tnc2,
                                       lhkt_stats_t *stats);

int lhkt_test_add_fd_to_set(int fd);

int lhkt_test_handle_kiss_frame(const kiss_frame_t *kiss_frame,
                                kiss_params_t *kiss_params,
                                const lhkt_config_t *cfg,
                                lhkt_stats_t *stats,
                                int data_fd);


void lhkt_test_bridge_reset_tx_hooks(void);
void lhkt_test_bridge_set_config_results(const int *results, size_t count);
size_t lhkt_test_bridge_config_call_count(void);
double lhkt_test_bridge_config_freq_at(size_t index);
int lhkt_test_bridge_restore_rx_freq(const lhkt_config_t *cfg);
void lhkt_test_bridge_set_write_result(ssize_t result);
size_t lhkt_test_bridge_write_call_count(void);
size_t lhkt_test_bridge_sleep_call_count(void);
void bridge_runtime_test_reset_hooks(void);
int lhkt_test_bridge_should_reconnect_data_socket(int ret);
int lhkt_test_bridge_should_disconnect_kiss_client(int ret);
int lhkt_test_bridge_should_reconnect_conf_socket(int ret);
void lhkt_test_bridge_disconnect_data_socket(int *data_fd,
                                             lhkt_stats_t *stats);
void lhkt_test_bridge_reset_stop(void);
void lhkt_test_bridge_request_stop(void);
int lhkt_test_bridge_should_stop(void);
int lhkt_test_bridge_wait_fd_writable(int fd);
int lhkt_test_bridge_sleep_ms(int ms);
int lhkt_test_bridge_send_initial_config(const lhkt_config_t *cfg);
int lhkt_test_bridge_conf_feed(const char *text,
                               int *tx_busy,
                               int *cad_busy,
                               int *radio_ready,
                               int *have_status);
int lhkt_test_bridge_conf_feed_events(const char *text,
                                      int *tx_busy,
                                      int *cad_busy,
                                      int *radio_ready,
                                      int *have_status,
                                      unsigned long *tx_seq,
                                      unsigned long *tx_busy_seq,
                                      unsigned long *tx_idle_seq,
                                      unsigned long *cad_seq,
                                      unsigned long *cad_busy_seq,
                                      unsigned long *cad_idle_seq);
int lhkt_test_bridge_wait_tx_complete_events(const char *events);
int lhkt_test_bridge_tx_decision(int tx_busy,
                                  long queued_age_ms,
                                  long tx_wait_age_ms);
int lhkt_test_bridge_drain_waits_for_data_socket(size_t *queue_depth,
                                                 uint64_t *drops);
int lhkt_test_bridge_drain_waits_for_conf_socket(size_t *queue_depth,
                                                 size_t *write_calls,
                                                 uint64_t *drops);
int lhkt_test_bridge_drain_waits_for_status(size_t *queue_depth,
                                             size_t *write_calls,
                                             int *have_status);
int lhkt_test_bridge_drain_reads_pending_conf(size_t *queue_depth,
                                             int *tx_busy,
                                             size_t *write_calls);
int lhkt_test_bridge_drain_pops_written_restore_failure(size_t *queue_depth,
                                                        uint64_t *restore_failures,
                                                        size_t *write_calls);
int lhkt_test_bridge_send_packet_without_tx_confirm(uint64_t *tx,
                                                     uint64_t *unconfirmed,
                                                     size_t *write_calls);
int lhkt_test_bridge_send_packet_without_conf(uint64_t *tx,
                                              uint64_t *drops,
                                              size_t *write_calls);

#define TEST_TX_DECISION_WAIT 0
#define TEST_TX_DECISION_SEND 1
#define TEST_TX_DECISION_DROP 2

static void test_conf_status_parser(void)
{
    int tx_busy = -1;
    int cad_busy = -1;
    int radio_ready = -1;
    int have_status = -1;

    assert(lhkt_test_bridge_conf_feed("TX=1\nCAD=1\nSTATUS RADIO=READY TX=0 CAD=0 GETRSSI=0\n",
                                      &tx_busy,
                                      &cad_busy,
                                      &radio_ready,
                                      &have_status) == LHKT_OK);
    assert(tx_busy == 0);
    assert(cad_busy == 0);
    assert(radio_ready == 1);
    assert(have_status == 1);

    assert(lhkt_test_bridge_conf_feed("STATUS RADIO=FAILED TX=1 CAD=1 GETRSSI=0\n",
                                      &tx_busy,
                                      &cad_busy,
                                      &radio_ready,
                                      &have_status) == LHKT_OK);
    assert(tx_busy == 1);
    assert(cad_busy == 1);
    assert(radio_ready == 0);
    assert(have_status == 1);
}

/* The daemon's RADIO=<state> broadcast (1.6.0) sets the radio state on its own line; STATUS
 * and the broadcast share one rule: READY is ready, every other name is not (UNPLUGGED included,
 * which STATUS left unmatched before). */
static int conf_radio_after(const char *text)
{
    int radio_ready = -1;

    assert(lhkt_test_bridge_conf_feed(text, NULL, NULL, &radio_ready, NULL) == LHKT_OK);
    return radio_ready;
}

static void test_conf_radio_broadcast_line(void)
{
    const char *ready = "STATUS RADIO=READY TX=0 CAD=0\n";
    char text[256];

    snprintf(text, sizeof(text), "%sRADIO=UNPLUGGED\n", ready);
    assert(conf_radio_after(text) == 0);
    snprintf(text, sizeof(text), "%sRADIO=FAILED\n", ready);
    assert(conf_radio_after(text) == 0);
    snprintf(text, sizeof(text), "%sRADIO=UNKNOWN\n", ready);
    assert(conf_radio_after(text) == 0);
    assert(conf_radio_after("STATUS RADIO=FAILED TX=0\nRADIO=READY\n") == 1);
    assert(conf_radio_after("RADIO=UNPLUGGED\nRADIO=READY\n") == 1);
    /* Not the broadcast: a GET RADIO reply and an unrelated token leave the state alone. */
    snprintf(text, sizeof(text), "%sRADIO RADIO=UNPLUGGED MODE=LORA\n", ready);
    assert(conf_radio_after(text) == 1);
    snprintf(text, sizeof(text), "%sXRADIO=UNPLUGGED\n", ready);
    assert(conf_radio_after(text) == 1);
    /* "READY" must be the whole name. */
    assert(conf_radio_after("RADIO=READYX\n") == 0);
}

static void test_conf_status_unplugged_is_not_ready(void)
{
    assert(conf_radio_after("STATUS RADIO=READY TX=0\nSTATUS RADIO=UNPLUGGED TX=0 CAD=0\n") == 0);
    assert(conf_radio_after("STATUS RADIO=READY TX=0 RADIOERR=NONE\n") == 1);
}

/* The grace decision with an injected clock and the real 10 s constant. */
static void test_radio_grace_decision(void)
{
    int64_t d;

    /* Not READY at (re)connect or a READY -> not-READY edge starts it: 9.9 s kept, 10 s dropped. */
    d = lhkt_test_bridge_radio_grace_next(0, 0, 1000);
    assert(d == 11000);
    assert(!lhkt_test_bridge_radio_grace_expired(d, 10900));
    assert(lhkt_test_bridge_radio_grace_expired(d, 11000));
    /* A second not-READY value (UNPLUGGED -> FAILED), a CONF loss or a reconnect keep it. */
    assert(lhkt_test_bridge_radio_grace_next(0, d, 6000) == d);
    assert(lhkt_test_bridge_radio_grace_next(0, d, 30000) == d);
    /* READY cancels, before and after the deadline (admits again at once). */
    assert(lhkt_test_bridge_radio_grace_next(1, d, 5000) == 0);
    assert(lhkt_test_bridge_radio_grace_next(1, d, 30000) == 0);
    assert(!lhkt_test_bridge_radio_grace_expired(0, 30000));
    /* Available with none running stays none. */
    assert(lhkt_test_bridge_radio_grace_next(1, 0, 5000) == 0);
}

static void test_conf_event_transition_counters(void)
{
    int tx_busy = -1;
    int cad_busy = -1;
    int radio_ready = -1;
    int have_status = -1;
    unsigned long tx_seq = 0;
    unsigned long tx_busy_seq = 0;
    unsigned long tx_idle_seq = 0;
    unsigned long cad_seq = 0;
    unsigned long cad_busy_seq = 0;
    unsigned long cad_idle_seq = 0;

    assert(lhkt_test_bridge_conf_feed_events("TX=1\nTX=0\nCAD=1\nCAD=0\nSTATUS RADIO=READY TX=1 CAD=1 GETRSSI=0\n",
                                            &tx_busy,
                                            &cad_busy,
                                            &radio_ready,
                                            &have_status,
                                            &tx_seq,
                                            &tx_busy_seq,
                                            &tx_idle_seq,
                                            &cad_seq,
                                            &cad_busy_seq,
                                            &cad_idle_seq) == LHKT_OK);

    assert(tx_busy == 1);
    assert(cad_busy == 1);
    assert(radio_ready == 1);
    assert(have_status == 1);
    assert(tx_seq == 2);
    assert(tx_busy_seq == 1);
    assert(tx_idle_seq == 1);
    assert(cad_seq == 2);
    assert(cad_busy_seq == 1);
    assert(cad_idle_seq == 1);
}


static void test_conf_txresult_status_parser(void)
{
    bridge_conf_state_t state;

    bridge_conf_state_init(&state);
    bridge_conf_feed(&state,
                     (const uint8_t *)"STATUS RADIO=READY TX=0 CAD=0 TXRESULT=1\n",
                     strlen("STATUS RADIO=READY TX=0 CAD=0 TXRESULT=1\n"));
    assert(state.txresult_known == 1);
    assert(state.txresult_enabled == 1);
    assert(bridge_conf_txresult_enabled(&state) == 1);

    bridge_conf_feed(&state,
                     (const uint8_t *)"STATUS RADIO=READY TX=0 CAD=0 TXRESULT=0\n",
                     strlen("STATUS RADIO=READY TX=0 CAD=0 TXRESULT=0\n"));
    assert(state.txresult_known == 1);
    assert(state.txresult_enabled == 0);
    assert(bridge_conf_txresult_enabled(&state) == 0);
}

static size_t test_append_framed(uint8_t *buf,
                                 size_t pos,
                                 uint8_t type,
                                 const uint8_t *payload,
                                 size_t payload_len)
{
    assert(buf != NULL);
    assert(payload_len <= 0xffff);

    buf[pos++] = type;
    buf[pos++] = (uint8_t)(payload_len & 0xff);
    buf[pos++] = (uint8_t)((payload_len >> 8) & 0xff);
    if (payload_len > 0) {
        memcpy(buf + pos, payload, payload_len);
        pos += payload_len;
    }

    return pos;
}

static void test_txresult_ok_forwards_trailing_rx(void)
{
    int data_sv[2];
    int conf_sv[2];
    int client_sv[2];
    uint8_t stream[128];
    uint8_t result[] = {
        LORAHAM_TX_STATUS_OK,
        LORAHAM_TX_RESULT_FLAG_MANAGED | LORAHAM_TX_RESULT_FLAG_DEFERRED,
        0x34, 0x12
    };
    uint8_t rx_payload[] = {
        0x00, 0x00, 0x00, 0x00,
        LORAHAM_APRS_HDR0, LORAHAM_APRS_HDR1, LORAHAM_APRS_HDR2,
        'D', 'J', '0', 'C', 'H', 'E', '-', '1', '0',
        '>', 'A', 'P', 'R', 'S', ':', 'h', 'i', '\n'
    };
    static const uint8_t packet[] = {
        0x3c, 0xff, 0x01, 'T', 'E', 'S', 'T'
    };
    int config_results[] = { LHKT_OK, LHKT_OK };
    size_t stream_len = 0;
    bridge_tx_queue_t queue;
    bridge_conf_state_t conf_state;
    loraham_framed_rx_state_t frame_state;
    lhkt_config_t cfg;
    lhkt_stats_t stats;

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, data_sv) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, conf_sv) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, client_sv) == 0);
    assert(bridge_runtime_set_fd_nonblocking(data_sv[0]) == LHKT_OK);
    assert(bridge_runtime_set_fd_nonblocking(conf_sv[0]) == LHKT_OK);

    stream_len = test_append_framed(stream,
                                    stream_len,
                                    LORAHAM_FRAME_TX_RESULT,
                                    result,
                                    sizeof(result));
    stream_len = test_append_framed(stream,
                                    stream_len,
                                    LORAHAM_FRAME_RX_PACKET,
                                    rx_payload,
                                    sizeof(rx_payload));
    assert(write(data_sv[1], stream, stream_len) == (ssize_t)stream_len);

    lhkt_config_defaults(&cfg);
    cfg.tx_busy_timeout_ms = 100;
    lhkt_stats_init(&stats);
    bridge_tx_queue_init(&queue);
    bridge_conf_state_init(&conf_state);
    loraham_framed_rx_state_init(&frame_state);
    conf_state.have_status = 1;
    conf_state.txresult_known = 1;
    conf_state.txresult_enabled = 1;
    assert(bridge_tx_queue_push(&queue, &cfg, packet, sizeof(packet)) == LHKT_OK);

    lhkt_test_bridge_reset_tx_hooks();
    lhkt_test_bridge_set_config_results(config_results,
                                        sizeof(config_results) /
                                        sizeof(config_results[0]));
    lhkt_test_bridge_set_write_result(1);

    assert(bridge_loraham_tx_queue_drain_with_client(&cfg,
                                                      &stats,
                                                      &queue,
                                                      client_sv[0],
                                                      data_sv[0],
                                                      conf_sv[0],
                                                      &conf_state,
                                                      &frame_state) == LHKT_OK);
    assert(queue.count == 0);
    assert(lhkt_test_bridge_config_call_count() == 2);
    assert(stats.loraham_tx == 1);
    assert(stats.loraham_drop == 0);
    assert(stats.tx_unconfirmed == 0);
    assert(stats.loraham_rx == 1);
    assert(stats.kiss_tx == 1);

    close(client_sv[0]);
    close(client_sv[1]);
    close(conf_sv[0]);
    close(conf_sv[1]);
    close(data_sv[0]);
    close(data_sv[1]);
}

static void test_txresult_client_write_failure_propagates(void)
{
    int data_sv[2];
    int conf_sv[2];
    int client_pipe[2];
    uint8_t stream[128];
    uint8_t result[] = {
        LORAHAM_TX_STATUS_OK,
        LORAHAM_TX_RESULT_FLAG_MANAGED,
        0x02, 0x00
    };
    uint8_t rx_payload[] = {
        0x00, 0x00, 0x00, 0x00,
        LORAHAM_APRS_HDR0, LORAHAM_APRS_HDR1, LORAHAM_APRS_HDR2,
        'D', 'J', '0', 'C', 'H', 'E', '-', '1', '0',
        '>', 'A', 'P', 'R', 'S', ':', 'h', 'i', '\n'
    };
    static const uint8_t packet[] = {
        0x3c, 0xff, 0x01, 'T', 'E', 'S', 'T'
    };
    int config_results[] = { LHKT_OK, LHKT_OK };
    size_t stream_len = 0;
    bridge_tx_queue_t queue;
    bridge_conf_state_t conf_state;
    loraham_framed_rx_state_t frame_state;
    lhkt_config_t cfg;
    lhkt_stats_t stats;

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, data_sv) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, conf_sv) == 0);
    assert(pipe(client_pipe) == 0);
    assert(bridge_runtime_set_fd_nonblocking(data_sv[0]) == LHKT_OK);
    assert(bridge_runtime_set_fd_nonblocking(conf_sv[0]) == LHKT_OK);

    stream_len = test_append_framed(stream,
                                    stream_len,
                                    LORAHAM_FRAME_RX_PACKET,
                                    rx_payload,
                                    sizeof(rx_payload));
    stream_len = test_append_framed(stream,
                                    stream_len,
                                    LORAHAM_FRAME_TX_RESULT,
                                    result,
                                    sizeof(result));
    assert(write(data_sv[1], stream, stream_len) == (ssize_t)stream_len);

    lhkt_config_defaults(&cfg);
    cfg.tx_busy_timeout_ms = 100;
    lhkt_stats_init(&stats);
    bridge_tx_queue_init(&queue);
    bridge_conf_state_init(&conf_state);
    loraham_framed_rx_state_init(&frame_state);
    conf_state.have_status = 1;
    conf_state.txresult_known = 1;
    conf_state.txresult_enabled = 1;
    assert(bridge_tx_queue_push(&queue, &cfg, packet, sizeof(packet)) == LHKT_OK);

    lhkt_test_bridge_reset_tx_hooks();
    lhkt_test_bridge_set_config_results(config_results,
                                        sizeof(config_results) /
                                        sizeof(config_results[0]));
    lhkt_test_bridge_set_write_result(1);

    assert(bridge_loraham_tx_queue_drain_with_client(&cfg,
                                                      &stats,
                                                      &queue,
                                                      client_pipe[0],
                                                      data_sv[0],
                                                      conf_sv[0],
                                                      &conf_state,
                                                      &frame_state) ==
           LHKT_ERR_CLIENT_SOCKET);
    assert(queue.count == 0);
    assert(lhkt_test_bridge_config_call_count() == 2);
    assert(stats.loraham_tx == 1);
    assert(stats.kiss_drop == 1);

    close(client_pipe[0]);
    close(client_pipe[1]);
    close(conf_sv[0]);
    close(conf_sv[1]);
    close(data_sv[0]);
    close(data_sv[1]);
}

static void test_txresult_terminal_failure_drops_packet(void)
{
    int data_sv[2];
    int conf_sv[2];
    uint8_t result[] = {
        LORAHAM_TX_STATUS_CHANNEL_BUSY,
        LORAHAM_TX_RESULT_FLAG_MANAGED,
        0x01, 0x00
    };
    uint8_t stream[16];
    static const uint8_t packet[] = {
        0x3c, 0xff, 0x01, 'T', 'E', 'S', 'T'
    };
    int config_results[] = { LHKT_OK, LHKT_OK };
    size_t stream_len = 0;
    bridge_tx_queue_t queue;
    bridge_conf_state_t conf_state;
    loraham_framed_rx_state_t frame_state;
    lhkt_config_t cfg;
    lhkt_stats_t stats;

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, data_sv) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, conf_sv) == 0);
    assert(bridge_runtime_set_fd_nonblocking(data_sv[0]) == LHKT_OK);
    assert(bridge_runtime_set_fd_nonblocking(conf_sv[0]) == LHKT_OK);

    stream_len = test_append_framed(stream,
                                    stream_len,
                                    LORAHAM_FRAME_TX_RESULT,
                                    result,
                                    sizeof(result));
    assert(write(data_sv[1], stream, stream_len) == (ssize_t)stream_len);

    lhkt_config_defaults(&cfg);
    cfg.tx_busy_timeout_ms = 100;
    lhkt_stats_init(&stats);
    bridge_tx_queue_init(&queue);
    bridge_conf_state_init(&conf_state);
    loraham_framed_rx_state_init(&frame_state);
    conf_state.have_status = 1;
    conf_state.txresult_known = 1;
    conf_state.txresult_enabled = 1;
    assert(bridge_tx_queue_push(&queue, &cfg, packet, sizeof(packet)) == LHKT_OK);

    lhkt_test_bridge_reset_tx_hooks();
    lhkt_test_bridge_set_config_results(config_results,
                                        sizeof(config_results) /
                                        sizeof(config_results[0]));
    lhkt_test_bridge_set_write_result(1);

    assert(bridge_loraham_tx_queue_drain_with_client(&cfg,
                                                      &stats,
                                                      &queue,
                                                      -1,
                                                      data_sv[0],
                                                      conf_sv[0],
                                                      &conf_state,
                                                      &frame_state) == LHKT_OK);
    assert(queue.count == 0);
    assert(lhkt_test_bridge_config_call_count() == 2);
    assert(stats.loraham_tx == 0);
    assert(stats.loraham_drop == 1);
    assert(stats.tx_unconfirmed == 0);

    close(conf_sv[0]);
    close(conf_sv[1]);
    close(data_sv[0]);
    close(data_sv[1]);
}

static void test_txresult_missing_restores_rx(void)
{
    int data_sv[2];
    int conf_sv[2];
    static const uint8_t packet[] = {
        0x3c, 0xff, 0x01, 'T', 'E', 'S', 'T'
    };
    int config_results[] = { LHKT_OK, LHKT_OK };
    bridge_tx_queue_t queue;
    bridge_conf_state_t conf_state;
    loraham_framed_rx_state_t frame_state;
    lhkt_config_t cfg;
    lhkt_stats_t stats;
    int ret;

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, data_sv) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, conf_sv) == 0);
    assert(bridge_runtime_set_fd_nonblocking(data_sv[0]) == LHKT_OK);
    assert(bridge_runtime_set_fd_nonblocking(conf_sv[0]) == LHKT_OK);

    lhkt_config_defaults(&cfg);
    cfg.tx_busy_timeout_ms = 20;
    lhkt_stats_init(&stats);
    bridge_tx_queue_init(&queue);
    bridge_conf_state_init(&conf_state);
    loraham_framed_rx_state_init(&frame_state);
    conf_state.have_status = 1;
    conf_state.txresult_known = 1;
    conf_state.txresult_enabled = 1;
    assert(bridge_tx_queue_push(&queue, &cfg, packet, sizeof(packet)) == LHKT_OK);

    lhkt_test_bridge_reset_tx_hooks();
    lhkt_test_bridge_set_config_results(config_results,
                                        sizeof(config_results) /
                                        sizeof(config_results[0]));
    lhkt_test_bridge_set_write_result(1);

    ret = bridge_loraham_tx_queue_drain_with_client(&cfg,
                                                    &stats,
                                                    &queue,
                                                    -1,
                                                    data_sv[0],
                                                    conf_sv[0],
                                                    &conf_state,
                                                    &frame_state);
    assert(ret == LHKT_ERR_TX_RESULT);
    assert(bridge_loraham_should_reconnect_data_socket(ret) == 1);
    assert(queue.count == 0);
    /* A confirmation timeout still restores RX: the initial TX-freq apply is
     * followed by an RX-freq apply (Change 4). */
    assert(lhkt_test_bridge_config_call_count() == 2);
    assert(lhkt_test_bridge_config_freq_at(0) > 433.899);
    assert(lhkt_test_bridge_config_freq_at(0) < 433.901);
    assert(lhkt_test_bridge_config_freq_at(1) > 433.774);
    assert(lhkt_test_bridge_config_freq_at(1) < 433.776);
    assert(stats.loraham_tx == 0);
    assert(stats.tx_unconfirmed == 1);

    close(conf_sv[0]);
    close(conf_sv[1]);
    close(data_sv[0]);
    close(data_sv[1]);
}

static void test_txresult_disabled_reconnects_conf(void)
{
    int conf_sv[2];
    static const uint8_t packet[] = {
        0x3c, 0xff, 0x01, 'T', 'E', 'S', 'T'
    };
    bridge_tx_queue_t queue;
    bridge_conf_state_t conf_state;
    loraham_framed_rx_state_t frame_state;
    lhkt_config_t cfg;
    lhkt_stats_t stats;

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, conf_sv) == 0);
    assert(bridge_runtime_set_fd_nonblocking(conf_sv[0]) == LHKT_OK);

    lhkt_config_defaults(&cfg);
    lhkt_stats_init(&stats);
    bridge_tx_queue_init(&queue);
    bridge_conf_state_init(&conf_state);
    loraham_framed_rx_state_init(&frame_state);
    conf_state.have_status = 1;
    conf_state.txresult_known = 1;
    conf_state.txresult_enabled = 0;
    assert(bridge_tx_queue_push(&queue, &cfg, packet, sizeof(packet)) == LHKT_OK);

    lhkt_test_bridge_reset_tx_hooks();

    assert(bridge_loraham_tx_queue_drain_with_client(&cfg,
                                                      &stats,
                                                      &queue,
                                                      -1,
                                                      -1,
                                                      conf_sv[0],
                                                      &conf_state,
                                                      &frame_state) ==
           LHKT_ERR_CONF_SOCKET);
    assert(queue.count == 1);
    assert(lhkt_test_bridge_write_call_count() == 0);

    close(conf_sv[0]);
    close(conf_sv[1]);
}

static void test_conf_cad_stats_collection(void)
{
    const char events[] = "CAD=1\nCAD=0\nSTATUS RADIO=READY TX=0 CAD=1 GETRSSI=0\n";
    bridge_conf_state_t state;
    lhkt_stats_t stats;
    unsigned long last_busy_seq = 0;
    unsigned long last_idle_seq = 0;

    bridge_conf_state_init(&state);
    lhkt_stats_init(&stats);

    bridge_conf_feed(&state, (const uint8_t *)events, strlen(events));
    bridge_conf_collect_cad_stats(&state,
                                  &stats,
                                  &last_busy_seq,
                                  &last_idle_seq);

    assert(stats.cad_busy_events == 1);
    assert(stats.cad_idle_events == 1);
    assert(stats.cad_current_busy == 1);

    bridge_conf_collect_cad_stats(&state,
                                  &stats,
                                  &last_busy_seq,
                                  &last_idle_seq);
    assert(stats.cad_busy_events == 1);
    assert(stats.cad_idle_events == 1);

    bridge_conf_feed(&state, (const uint8_t *)"CAD=1\n", 6);
    bridge_conf_collect_cad_stats(&state,
                                  &stats,
                                  &last_busy_seq,
                                  &last_idle_seq);
    assert(stats.cad_busy_events == 2);
    assert(stats.cad_idle_events == 1);
    assert(stats.cad_current_busy == 1);
}

static void test_tx_complete_handles_combined_events(void)
{
    assert(lhkt_test_bridge_wait_tx_complete_events("TX=1\nTX=0\n") == LHKT_OK);
}

static void test_tx_queue_policy_decisions(void)
{
    assert(lhkt_test_bridge_tx_decision(1, 0, 1000) ==
           TEST_TX_DECISION_WAIT);
    assert(lhkt_test_bridge_tx_decision(1, 0, 120000) ==
           TEST_TX_DECISION_DROP);

    /* Daemon 110 owns the final CAD gate; bridge only waits for local TX=0. */
    assert(lhkt_test_bridge_tx_decision(0, 0, -1) ==
           TEST_TX_DECISION_SEND);

    assert(lhkt_test_bridge_tx_decision(0, 180000, -1) ==
           TEST_TX_DECISION_DROP);
}

static void test_tx_queue_lifecycle_waits_for_sockets(void)
{
    size_t queue_depth = 0;
    size_t write_calls = 99;
    uint64_t drops = 99;

    assert(lhkt_test_bridge_drain_waits_for_data_socket(&queue_depth,
                                                       &drops) == LHKT_OK);
    assert(queue_depth == 1);
    assert(drops == 0);

    assert(lhkt_test_bridge_drain_waits_for_conf_socket(&queue_depth,
                                                       &write_calls,
                                                       &drops) == LHKT_OK);
    assert(queue_depth == 1);
    assert(write_calls == 0);
    assert(drops == 0);
}

static void test_tx_queue_waits_for_status(void)
{
    size_t queue_depth = 0;
    size_t write_calls = 99;
    int have_status = 1;

    assert(lhkt_test_bridge_drain_waits_for_status(&queue_depth,
                                                   &write_calls,
                                                   &have_status) == LHKT_OK);
    assert(queue_depth == 1);
    assert(have_status == 0);
    assert(write_calls == 0);
}

static void test_tx_queue_drain_reads_pending_conf(void)
{
    size_t queue_depth = 0;
    size_t write_calls = 99;
    int tx_busy = 0;

    assert(lhkt_test_bridge_drain_reads_pending_conf(&queue_depth,
                                                    &tx_busy,
                                                    &write_calls) == LHKT_OK);
    assert(queue_depth == 1);
    assert(tx_busy == 1);
    assert(write_calls == 0);
}

static void test_tx_queue_pops_written_packet_on_restore_failure(void)
{
    size_t queue_depth = 99;
    size_t write_calls = 99;
    uint64_t restore_failures = 0;

    assert(lhkt_test_bridge_drain_pops_written_restore_failure(&queue_depth,
                                                              &restore_failures,
                                                              &write_calls) == LHKT_ERR);
    assert(queue_depth == 0);
    assert(write_calls == 1);
    assert(restore_failures == 2);
}

static void test_restore_failure_keeps_the_tx_record(void)
{
    /* The transmission happened (the frame was written and the confirmation phase ran);
     * a failed RX-frequency restore afterwards must not lose its RF-log line. */
    char dir[] = "/tmp/lhkt-bridge-rflog-XXXXXX";
    char path[128];
    size_t queue_depth = 99;
    size_t write_calls = 99;
    uint64_t restore_failures = 0;
    FILE *f;
    long lines = 0;
    int c;

    assert(mkdtemp(dir) != NULL);
    snprintf(path, sizeof(path), "%s/rf-kiss.log", dir);
    assert(lhkt_rflog_open(path) == LHKT_OK);
    assert(lhkt_test_bridge_drain_pops_written_restore_failure(&queue_depth,
                                                              &restore_failures,
                                                              &write_calls) == LHKT_ERR);
    assert(restore_failures == 2);
    lhkt_rflog_close();
    f = fopen(path, "r");
    assert(f != NULL);
    while ((c = fgetc(f)) != EOF) {
        if (c == '\n') {
            lines++;
        }
    }
    fclose(f);
    assert(lines == 1);                      /* one TX record, despite the failed restore */
    unlink(path);
    rmdir(dir);
}

static void test_tx_requires_persistent_conf_socket(void)
{
    uint64_t tx = 99;
    uint64_t drops = 99;
    size_t write_calls = 99;

    assert(lhkt_test_bridge_send_packet_without_conf(&tx,
                                                    &drops,
                                                    &write_calls) == LHKT_ERR_CONF_SOCKET);
    assert(write_calls == 0);
    assert(tx == 0);
    assert(drops == 1);
}

static void test_tx_confirmation_missing_is_counted(void)
{
    uint64_t tx = 99;
    uint64_t unconfirmed = 99;
    size_t write_calls = 99;

    assert(lhkt_test_bridge_send_packet_without_tx_confirm(&tx,
                                                          &unconfirmed,
                                                          &write_calls) == LHKT_OK);
    assert(write_calls == 1);
    assert(tx == 1);
    assert(unconfirmed == 1);
}

static void test_fd_set_rejects_too_large_fd(void)
{
    assert(lhkt_test_add_fd_to_set(FD_SETSIZE) == LHKT_ERR_LONG);
}


static void test_shutdown_stop_flag(void)
{
    lhkt_test_bridge_reset_stop();
    assert(lhkt_test_bridge_should_stop() == 0);

    lhkt_test_bridge_request_stop();
    assert(lhkt_test_bridge_should_stop() == 1);

    lhkt_test_bridge_reset_stop();
    assert(lhkt_test_bridge_should_stop() == 0);
}


static void test_stop_aware_wait_helpers(void)
{
    int sv[2];

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    lhkt_test_bridge_reset_stop();
    assert(lhkt_test_bridge_sleep_ms(1) == LHKT_OK);

    lhkt_test_bridge_request_stop();
    assert(lhkt_test_bridge_sleep_ms(1) == LHKT_ERR);
    assert(lhkt_test_bridge_wait_fd_writable(sv[0]) == LHKT_ERR);

    lhkt_test_bridge_reset_stop();

    close(sv[0]);
    close(sv[1]);
}


static void make_valid_kiss_frame(kiss_frame_t *frame)
{
    ax25_frame_t ax25;
    uint8_t raw[LHKT_AX25_MAX_FRAME];
    size_t raw_len = 0;
    const char *payload = "hello";

    assert(frame != NULL);

    ax25_frame_init(&ax25);
    assert(ax25_addr_parse("APRS", &ax25.dst) == LHKT_OK);
    assert(ax25_addr_parse("DJ0CHE-10", &ax25.src) == LHKT_OK);

    memcpy(ax25.payload, payload, strlen(payload));
    ax25.payload_len = strlen(payload);

    assert(ax25_encode_ui(&ax25, raw, sizeof(raw), &raw_len) == LHKT_OK);

    memset(frame, 0, sizeof(*frame));
    frame->port = 0;
    frame->command = KISS_CMD_DATA;
    memcpy(frame->data, raw, raw_len);
    frame->data_len = raw_len;
}

static void test_tnc2_to_kiss_output(void)
{
    int sv[2];
    ssize_t n;
    uint8_t buf[LHKT_KISS_MAX_FRAME];
    kiss_decoder_t dec;
    kiss_frame_t kiss_frame;
    ax25_frame_t ax25;
    char out[LHKT_TNC2_MAX_LINE];
    size_t out_len = 0;
    int ret;
    int got_frame = 0;
    size_t i;
    lhkt_stats_t stats;
    const char *tnc2 = "DJ0CHE-10>APRS:hi";

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    lhkt_stats_init(&stats);

    assert(lhkt_test_send_tnc2_to_kiss_client(sv[0], tnc2, &stats) == LHKT_OK);

    n = read(sv[1], buf, sizeof(buf));
    assert(n > 0);

    kiss_decoder_init(&dec);

    for (i = 0; i < (size_t)n; i++) {
        ret = kiss_decode_byte(&dec, buf[i], &kiss_frame);
        if (ret == 1) {
            got_frame++;
        } else {
            assert(ret == 0);
        }
    }

    assert(got_frame == 1);
    assert(kiss_frame.command == KISS_CMD_DATA);
    assert(kiss_frame.port == 0);

    assert(ax25_decode_ui(kiss_frame.data, kiss_frame.data_len, &ax25) == LHKT_OK);
    assert(tnc2_format_line(&ax25, out, sizeof(out), &out_len) == LHKT_OK);
    assert(strcmp(out, tnc2) == 0);
    assert(out_len == strlen(out));

    assert(stats.tnc2_rx == 1);
    assert(stats.ax25_tx == 1);
    assert(stats.kiss_tx == 1);
    assert(stats.tnc2_drop == 0);
    assert(stats.ax25_drop == 0);
    assert(stats.kiss_drop == 0);

    close(sv[0]);
    close(sv[1]);
}


static size_t put_rx_frame(uint8_t *buf, size_t pos, int aprs_hdr,
                           const uint8_t *body, size_t body_len)
{
    size_t payload_len = 4 + (aprs_hdr ? LHKT_LORAHAM_HDR_LEN : 0) + body_len;

    buf[pos++] = LORAHAM_FRAME_RX_PACKET;
    buf[pos++] = (uint8_t)(payload_len & 0xff);
    buf[pos++] = (uint8_t)((payload_len >> 8) & 0xff);
    memset(buf + pos, 0, 4);                  /* RSSI/SNR metadata */
    pos += 4;
    if (aprs_hdr) {
        buf[pos++] = LORAHAM_APRS_HDR0;
        buf[pos++] = LORAHAM_APRS_HDR1;
        buf[pos++] = LORAHAM_APRS_HDR2;
    }
    memcpy(buf + pos, body, body_len);
    return pos + body_len;
}

static void test_framed_rx_bad_packet_is_dropped_not_fatal(void)
{
    /* A received packet that is not valid APRS is a counted drop: the chunk
     * result stays OK (no link reset) and the next packet still arrives. */
    const char *bad = "not a tnc2 line";
    const uint8_t raw[] = { 0xde, 0xad, 0xbe, 0xef };
    const char *good = "N0CALL-10>APRS:hi";
    uint8_t chunk[256];
    uint8_t out_buf[LHKT_KISS_MAX_FRAME];
    kiss_decoder_t dec;
    kiss_frame_t kiss_frame;
    ax25_frame_t ax25;
    char out[LHKT_TNC2_MAX_LINE];
    size_t out_len = 0;
    loraham_framed_rx_state_t state;
    lhkt_stats_t stats;
    size_t pos = 0;
    size_t i;
    ssize_t n;
    int got_frame = 0;
    int ret;
    int sv[2];

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    pos = put_rx_frame(chunk, pos, 1, (const uint8_t *)bad, strlen(bad));
    pos = put_rx_frame(chunk, pos, 0, raw, sizeof(raw));
    pos = put_rx_frame(chunk, pos, 1, (const uint8_t *)good, strlen(good));

    loraham_framed_rx_state_init(&state);
    lhkt_stats_init(&stats);
    assert(bridge_rx_handle_framed_chunk(sv[0], &state, chunk, pos, &stats) == LHKT_OK);
    assert(stats.tnc2_drop == 1);
    assert(stats.kiss_tx == 1);
    /* EOF after the written frame: a lost frame fails the asserts below, never hangs the read. */
    assert(shutdown(sv[0], SHUT_WR) == 0);

    n = read(sv[1], out_buf, sizeof(out_buf));
    assert(n > 0);
    kiss_decoder_init(&dec);
    for (i = 0; i < (size_t)n; i++) {
        ret = kiss_decode_byte(&dec, out_buf[i], &kiss_frame);
        if (ret == 1) {
            got_frame++;
        } else {
            assert(ret == 0);
        }
    }
    assert(got_frame == 1);
    assert(ax25_decode_ui(kiss_frame.data, kiss_frame.data_len, &ax25) == LHKT_OK);
    assert(tnc2_format_line(&ax25, out, sizeof(out), &out_len) == LHKT_OK);
    assert(strcmp(out, good) == 0);

    close(sv[0]);
    close(sv[1]);
}

static void test_framed_rx_v110_metadata_is_stripped(void)
{
    int sv[2];
    ssize_t n;
    uint8_t out_buf[LHKT_KISS_MAX_FRAME];
    kiss_decoder_t dec;
    kiss_frame_t kiss_frame;
    ax25_frame_t ax25;
    char out[LHKT_TNC2_MAX_LINE];
    size_t out_len = 0;
    loraham_framed_rx_state_t state;
    lhkt_stats_t stats;
    const char *tnc2 = "DJ0CHE-10>APRS:hi\n";
    const char *expected = "DJ0CHE-10>APRS:hi";
    uint8_t frame[3 + 4 + LHKT_LORAHAM_HDR_LEN + 64];
    size_t payload_len;
    size_t pos;
    int ret;
    int got_frame = 0;
    size_t i;

    assert(strlen(tnc2) < 64);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    payload_len = 4 + LHKT_LORAHAM_HDR_LEN + strlen(tnc2);
    pos = 0;
    frame[pos++] = LORAHAM_FRAME_RX_PACKET;
    frame[pos++] = (uint8_t)(payload_len & 0xff);
    frame[pos++] = (uint8_t)((payload_len >> 8) & 0xff);

    /* RSSI/SNR metadata from daemon 110. It must not reach KISS. */
    frame[pos++] = 0x22;
    frame[pos++] = 0xd0;
    frame[pos++] = 0xef;
    frame[pos++] = 0x03;

    frame[pos++] = LORAHAM_APRS_HDR0;
    frame[pos++] = LORAHAM_APRS_HDR1;
    frame[pos++] = LORAHAM_APRS_HDR2;
    memcpy(frame + pos, tnc2, strlen(tnc2));
    pos += strlen(tnc2);
    assert(pos == 3 + payload_len);

    loraham_framed_rx_state_init(&state);
    lhkt_stats_init(&stats);

    assert(bridge_rx_handle_framed_chunk(sv[0],
                                         &state,
                                         frame,
                                         pos,
                                         &stats) == LHKT_OK);

    n = read(sv[1], out_buf, sizeof(out_buf));
    assert(n > 0);

    kiss_decoder_init(&dec);
    for (i = 0; i < (size_t)n; i++) {
        ret = kiss_decode_byte(&dec, out_buf[i], &kiss_frame);
        if (ret == 1) {
            got_frame++;
        } else {
            assert(ret == 0);
        }
    }

    assert(got_frame == 1);
    assert(kiss_frame.command == KISS_CMD_DATA);
    assert(kiss_frame.port == 0);
    assert(ax25_decode_ui(kiss_frame.data, kiss_frame.data_len, &ax25) == LHKT_OK);
    assert(tnc2_format_line(&ax25, out, sizeof(out), &out_len) == LHKT_OK);
    assert(strcmp(out, expected) == 0);

    assert(stats.loraham_rx == 1);
    assert(stats.loraham_drop == 0);
    assert(stats.kiss_tx == 1);
    assert(stats.kiss_drop == 0);

    close(sv[0]);
    close(sv[1]);
}

static void test_framed_rx_short_metadata_is_dropped(void)
{
    size_t meta_len;

    for (meta_len = 0; meta_len < 4; meta_len++) {
        loraham_framed_rx_state_t state;
        lhkt_stats_t stats;
        uint8_t frame[3 + 3];
        size_t pos;
        size_t i;

        pos = 0;
        frame[pos++] = LORAHAM_FRAME_RX_PACKET;
        frame[pos++] = (uint8_t)(meta_len & 0xff);
        frame[pos++] = 0;

        for (i = 0; i < meta_len; i++) {
            frame[pos++] = (uint8_t)(0xa0 + i);
        }

        loraham_framed_rx_state_init(&state);
        lhkt_stats_init(&stats);

        assert(bridge_rx_handle_framed_chunk(-1,
                                             &state,
                                             frame,
                                             pos,
                                             &stats) == LHKT_OK);
        assert(stats.loraham_drop == 1);
        assert(stats.kiss_tx == 0);
    }
}


static void test_framed_error_is_counted(void)
{
    loraham_framed_rx_state_t state;
    lhkt_stats_t stats;
    const uint8_t frame[] = {
        LORAHAM_FRAME_ERROR,
        4, 0,
        'B', 'U', 'S', 'Y'
    };

    loraham_framed_rx_state_init(&state);
    lhkt_stats_init(&stats);

    assert(bridge_rx_handle_framed_chunk(-1,
                                        &state,
                                        frame,
                                        sizeof(frame),
                                        &stats) == LHKT_OK);
    assert(stats.loraham_framed_errors == 1);
    assert(stats.loraham_drop == 0);
    assert(stats.kiss_tx == 0);
}

/*
 * CA2RXU WIRE CONTRACT, end to end: a KISS frame in, the exact on-air bytes out.
 *
 * richonguzman/LoRa_APRS_iGate (src/lora_utils.cpp) transmits
 *     radio.transmit("\x3c\xff\x01" + packet)
 * and on receive REFUSES anything else:
 *     if (packet.substring(0,3) == "\x3c\xff\x01" && ...)
 *     sender = packet.substring(3, packet.indexOf(">"));
 *
 * This asserts the bytes the bridge actually hands the daemon for RF — produced by the real
 * KISS -> AX.25 -> TNC2 -> LoRa-APRS path, not by restating a literal. The input is the frame
 * a conforming APRS client sends (dst command bit set, 0xe0), which is what used to render a
 * bogus "APGRWO*" onto the air.
 */
static void test_ca2rxu_on_air_frame_end_to_end(void)
{
    static const uint8_t ax25[] = {
        0x82, 0xa0, 0x8e, 0xa4, 0xae, 0x9e, 0xe0,       /* APGRWO,    C=1 */
        0x88, 0x98, 0x62, 0xa8, 0xa6, 0xa8, 0x74,       /* DL1TST-10, C=0 */
        0xae, 0x92, 0x88, 0x8a, 0x62, 0x40, 0x63,       /* WIDE1-1, H=0, last */
        0x03, 0xf0,
        '!', '4', '8', '2', '7', '.', '7', '0', 'N'
    };
    static const char expected[] = "DL1TST-10>APGRWO,WIDE1-1:!4827.70N";
    lhkt_config_t cfg;
    lhkt_stats_t stats;
    kiss_params_t params;
    kiss_frame_t frame;
    const uint8_t *air;
    size_t air_len = 0;
    int config_results[] = { LHKT_OK, LHKT_OK };   /* freq -> TX, then back to RX */

    lhkt_config_defaults(&cfg);
    lhkt_stats_init(&stats);
    kiss_params_init(&params);
    lhkt_test_bridge_reset_tx_hooks();
    lhkt_test_bridge_set_config_results(config_results,
                                        sizeof(config_results) / sizeof(config_results[0]));
    lhkt_test_bridge_set_write_result(1);          /* stub the socket; capture still records */
    memset(&frame, 0, sizeof(frame));

    frame.port = 0;
    frame.command = KISS_CMD_DATA;
    memcpy(frame.data, ax25, sizeof(ax25));
    frame.data_len = sizeof(ax25);

    assert(lhkt_test_handle_kiss_frame(&frame, &params, &cfg, &stats, 42) == LHKT_OK);
    assert(stats.loraham_tx == 1);

    air = lhkt_test_bridge_last_tx(&air_len);

    /* the three bytes CA2RXU compares against, then plain TNC2, no terminator at all */
    assert(air_len == 3 + strlen(expected));
    assert(air[0] == 0x3c && air[1] == 0xff && air[2] == 0x01);
    assert(memcmp(air + 3, expected, strlen(expected)) == 0);
    assert(memchr(air, '\n', air_len) == NULL);
    assert(memchr(air, '\r', air_len) == NULL);

    /* CA2RXU takes the sender as substring(3, indexOf(">")): no '*' may appear before '>' */
    {
        const uint8_t *body = air + 3;
        const uint8_t *gt = memchr(body, '>', air_len - 3);
        assert(gt != NULL);
        assert(memchr(body, '*', (size_t)(gt - body)) == NULL);
    }
}

static void test_nonzero_kiss_port_is_dropped(void)
{
    lhkt_config_t cfg;
    lhkt_stats_t stats;
    kiss_params_t params;
    kiss_frame_t frame;

    lhkt_config_defaults(&cfg);
    lhkt_stats_init(&stats);
    kiss_params_init(&params);
    memset(&frame, 0, sizeof(frame));

    frame.port = 1;
    frame.command = KISS_CMD_DATA;
    frame.data_len = 0;

    assert(lhkt_test_handle_kiss_frame(&frame,
                                       &params,
                                       &cfg,
                                       &stats,
                                       -1) == LHKT_ERR_UNSUPPORTED);

    assert(stats.kiss_drop == 1);
    assert(stats.ax25_rx == 0);
    assert(stats.loraham_tx == 0);
}

static void test_invalid_tnc2_is_dropped(void)
{
    int sv[2];
    lhkt_stats_t stats;

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    lhkt_stats_init(&stats);

    assert(lhkt_test_send_tnc2_to_kiss_client(sv[0], "not a tnc2 line", &stats) == LHKT_ERR_FORMAT);
    assert(stats.tnc2_drop == 1);
    assert(stats.kiss_tx == 0);

    close(sv[0]);
    close(sv[1]);
}


/* Verbose on, stdout into a pipe: what the bridge prints between begin and end lands in `out`. */
typedef struct {
    int pipefd[2];
    int saved;
} stdout_capture_t;

static void stdout_capture_begin(stdout_capture_t *cap)
{
    assert(pipe(cap->pipefd) == 0);
    lhkt_log_set_verbose(1);
    fflush(stdout);
    cap->saved = dup(STDOUT_FILENO);
    assert(cap->saved >= 0);
    assert(dup2(cap->pipefd[1], STDOUT_FILENO) == STDOUT_FILENO);
}

static void stdout_capture_end(stdout_capture_t *cap, char *out, size_t out_size)
{
    ssize_t n;

    fflush(stdout);
    assert(dup2(cap->saved, STDOUT_FILENO) == STDOUT_FILENO);
    close(cap->saved);
    close(cap->pipefd[1]);
    lhkt_log_set_verbose(0);
    n = read(cap->pipefd[0], out, out_size - 1);
    assert(n > 0);
    out[n] = '\0';
    close(cap->pipefd[0]);
}

/* RF text is untrusted: the --verbose RX line maps control bytes (here an ANSI clear-screen) to '.', the RF log's
 * rule, so a received frame cannot drive the operator's terminal. */
static void test_verbose_rx_line_escapes_control_bytes(void)
{
    int sv[2];
    char out[512];
    lhkt_stats_t stats;
    stdout_capture_t cap;

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    lhkt_stats_init(&stats);

    stdout_capture_begin(&cap);
    (void)lhkt_test_send_tnc2_to_kiss_client(sv[0], "N0CALL-10>APRS:\x1b[2Jhi", &stats);
    stdout_capture_end(&cap, out, sizeof(out));

    assert(strchr(out, 0x1b) == NULL);
    assert(strstr(out, "[TNC2 RX] N0CALL-10>APRS:.[2Jhi\n") != NULL);

    close(sv[0]);
    close(sv[1]);
}

/* The --verbose TX line (text from the KISS client's frame) follows the same rule. */
static void test_verbose_tx_line_escapes_control_bytes(void)
{
    static const uint8_t ax25[] = {
        0x82, 0xa0, 0x8e, 0xa4, 0xae, 0x9e, 0xe0,       /* APGRWO,    C=1 */
        0x88, 0x98, 0x62, 0xa8, 0xa6, 0xa8, 0x75,       /* DL1TST-10, C=0, last */
        0x03, 0xf0,
        '!', 0x1b, '[', '2', 'J', 'h', 'i'
    };
    lhkt_config_t cfg;
    lhkt_stats_t stats;
    kiss_params_t params;
    kiss_frame_t frame;
    char out[1024];
    stdout_capture_t cap;
    int config_results[] = { LHKT_OK, LHKT_OK };   /* freq -> TX, then back to RX */

    lhkt_config_defaults(&cfg);
    lhkt_stats_init(&stats);
    kiss_params_init(&params);
    lhkt_test_bridge_reset_tx_hooks();
    lhkt_test_bridge_set_config_results(config_results,
                                        sizeof(config_results) / sizeof(config_results[0]));
    lhkt_test_bridge_set_write_result(1);
    memset(&frame, 0, sizeof(frame));
    frame.port = 0;
    frame.command = KISS_CMD_DATA;
    memcpy(frame.data, ax25, sizeof(ax25));
    frame.data_len = sizeof(ax25);

    stdout_capture_begin(&cap);
    (void)lhkt_test_handle_kiss_frame(&frame, &params, &cfg, &stats, 42);
    stdout_capture_end(&cap, out, sizeof(out));

    assert(stats.tnc2_tx == 1);
    assert(strchr(out, 0x1b) == NULL);
    assert(strstr(out, "[TNC2 TX] DL1TST-10>APGRWO:!.[2Jhi\n") != NULL);
}


static void test_client_write_failure_returns_socket_error(void)
{
    int sv[2];
    lhkt_stats_t stats;

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    lhkt_stats_init(&stats);

    close(sv[1]);

    assert(lhkt_test_send_tnc2_to_kiss_client(sv[0],
                                              "DJ0CHE-10>APRS:hi",
                                              &stats) == LHKT_ERR_CLIENT_SOCKET);

    assert(lhkt_test_bridge_should_disconnect_kiss_client(LHKT_ERR_CLIENT_SOCKET) == 1);
    assert(lhkt_test_bridge_should_disconnect_kiss_client(LHKT_ERR_FORMAT) == 0);
    assert(lhkt_test_bridge_should_disconnect_kiss_client(LHKT_ERR_UNSUPPORTED) == 0);
    assert(lhkt_test_bridge_should_reconnect_data_socket(LHKT_ERR_CLIENT_SOCKET) == 0);

    assert(stats.tnc2_rx == 1);
    assert(stats.ax25_tx == 1);
    assert(stats.kiss_tx == 0);
    assert(stats.kiss_drop == 1);

    close(sv[0]);
}


static void test_initial_config_uses_rx_frequency(void)
{
    lhkt_config_t cfg;
    int config_results[] = { LHKT_OK };

    lhkt_config_defaults(&cfg);

    lhkt_test_bridge_reset_tx_hooks();
    lhkt_test_bridge_set_config_results(config_results,
                                        sizeof(config_results) / sizeof(config_results[0]));

    assert(lhkt_test_bridge_send_initial_config(&cfg) == LHKT_OK);
    assert(lhkt_test_bridge_config_call_count() == 1);
    assert(lhkt_test_bridge_config_freq_at(0) > 433.774);
    assert(lhkt_test_bridge_config_freq_at(0) < 433.776);
}

static void test_tx_write_failure_restores_rx(void)
{
    lhkt_config_t cfg;
    lhkt_stats_t stats;
    kiss_params_t params;
    kiss_frame_t frame;
    int config_results[] = { LHKT_OK, LHKT_OK };

    lhkt_config_defaults(&cfg);
    lhkt_stats_init(&stats);
    kiss_params_init(&params);
    make_valid_kiss_frame(&frame);

    lhkt_test_bridge_reset_tx_hooks();
    lhkt_test_bridge_set_config_results(config_results,
                                        sizeof(config_results) / sizeof(config_results[0]));
    lhkt_test_bridge_set_write_result(-1);

    assert(lhkt_test_handle_kiss_frame(&frame, &params, &cfg, &stats, 42) == LHKT_ERR_TX_SOCKET);
    assert(lhkt_test_bridge_should_reconnect_data_socket(LHKT_ERR_TX_SOCKET) == 1);
    assert(lhkt_test_bridge_should_reconnect_data_socket(LHKT_ERR_FORMAT) == 0);
    assert(lhkt_test_bridge_should_reconnect_data_socket(LHKT_ERR_UNSUPPORTED) == 0);
    assert(lhkt_test_bridge_should_reconnect_conf_socket(LHKT_ERR_CONF_SOCKET) == 1);
    assert(lhkt_test_bridge_should_reconnect_conf_socket(LHKT_ERR_TX_SOCKET) == 0);

    assert(lhkt_test_bridge_write_call_count() == 1);
    assert(lhkt_test_bridge_config_call_count() == 2);
    assert(lhkt_test_bridge_config_freq_at(0) > 433.899);
    assert(lhkt_test_bridge_config_freq_at(0) < 433.901);
    assert(lhkt_test_bridge_config_freq_at(1) > 433.774);
    assert(lhkt_test_bridge_config_freq_at(1) < 433.776);
    assert(stats.loraham_drop == 1);
    assert(stats.tx_restore_failures == 0);
    assert(stats.loraham_tx == 0);
}


static void test_restore_fails_toward_shifting_when_tx_freq_is_unknown(void)
{
    /* The predicate answers NO only when both frequencies are known AND equal. An unknown tx_freq
     * is ABSENCE of information, not evidence that no shift happened — skipping the restore on it
     * would leave the radio parked on the TX frequency, which is the dangerous direction. */
    lhkt_config_t cfg;
    int config_results[] = { LHKT_OK, LHKT_OK };

    lhkt_config_defaults(&cfg);
    cfg.tx_freq = cfg.rx_freq;                 /* known and equal -> nothing to restore */
    lhkt_test_bridge_reset_tx_hooks();
    lhkt_test_bridge_set_config_results(config_results,
                                        sizeof(config_results) / sizeof(config_results[0]));
    assert(lhkt_test_bridge_restore_rx_freq(&cfg) == LHKT_OK);
    assert(lhkt_test_bridge_config_call_count() == 0);

    lhkt_config_defaults(&cfg);
    cfg.tx_freq = cfg.rx_freq;
    cfg.have_tx_freq = 0;                      /* UNKNOWN -> restore anyway */
    lhkt_test_bridge_reset_tx_hooks();
    lhkt_test_bridge_set_config_results(config_results,
                                        sizeof(config_results) / sizeof(config_results[0]));
    assert(lhkt_test_bridge_restore_rx_freq(&cfg) == LHKT_OK);
    assert(lhkt_test_bridge_config_call_count() == 1);
}


static void test_equal_rx_tx_frequencies_send_no_config_at_all(void)
{
    /* The current LHPC default on both bands, and what the live box runs: --rx-freq 433.775
     * --tx-freq 433.775. This TNC's OWN defaults are still the 433.775/433.900 split, which is why
     * the test sets them equal explicitly. The split-frequency shift would then be a round trip back to the
     * frequency the radio is already on — and it is not free, because each config line carries
     * MODE=LORA, so the daemon performs a full chip re-init rather than a setFrequency(). Two
     * re-inits and tx_settle_ms per packet, with the receiver down across all of it. */
    lhkt_config_t cfg;
    lhkt_stats_t stats;
    kiss_params_t params;
    kiss_frame_t frame;
    int config_results[] = { LHKT_OK, LHKT_OK };

    lhkt_config_defaults(&cfg);
    cfg.tx_freq = cfg.rx_freq;                 /* equal: nothing to shift */
    lhkt_stats_init(&stats);
    kiss_params_init(&params);
    make_valid_kiss_frame(&frame);

    lhkt_test_bridge_reset_tx_hooks();
    lhkt_test_bridge_set_config_results(config_results,
                                        sizeof(config_results) / sizeof(config_results[0]));
    lhkt_test_bridge_set_write_result(1);          /* stub the socket; capture still records */

    bridge_runtime_test_reset_hooks();
    assert(lhkt_test_handle_kiss_frame(&frame, &params, &cfg, &stats, 42) == LHKT_OK);
    assert(lhkt_test_bridge_write_call_count() == 1);      /* the frame still goes out */
    assert(lhkt_test_bridge_config_call_count() == 0);     /* and nothing was retuned */
    /* ...and tx_settle_ms is skipped too: the config file defines it as the wait "after switching
     * to TX frequency before sending", so with no switch there is nothing to settle for. The ONE
     * remaining sleep is the tx_return_ms wait on the non-TXRESULT path, which this change does
     * not touch; the shift case below takes the same wait PLUS the settle, so the difference of
     * exactly one is the settle itself. */
    assert(lhkt_test_bridge_sleep_call_count() == 1);
}


static void test_differing_rx_tx_frequencies_still_shift_and_restore(void)
{
    /* The other half: the guard must not disable split operation, which is the whole reason the
     * shift exists. The defaults differ (433.900 TX / 433.775 RX), so both lines must still go. */
    lhkt_config_t cfg;
    lhkt_stats_t stats;
    kiss_params_t params;
    kiss_frame_t frame;
    int config_results[] = { LHKT_OK, LHKT_OK };

    lhkt_config_defaults(&cfg);
    lhkt_stats_init(&stats);
    kiss_params_init(&params);
    make_valid_kiss_frame(&frame);

    lhkt_test_bridge_reset_tx_hooks();
    lhkt_test_bridge_set_config_results(config_results,
                                        sizeof(config_results) / sizeof(config_results[0]));
    lhkt_test_bridge_set_write_result(1);          /* stub the socket; capture still records */

    bridge_runtime_test_reset_hooks();
    assert(lhkt_test_handle_kiss_frame(&frame, &params, &cfg, &stats, 42) == LHKT_OK);
    assert(lhkt_test_bridge_config_call_count() == 2);
    assert(lhkt_test_bridge_sleep_call_count() == 2);      /* the same wait PLUS tx_settle_ms */
    assert(lhkt_test_bridge_config_freq_at(0) > 433.899);  /* out to TX */
    assert(lhkt_test_bridge_config_freq_at(0) < 433.901);
    assert(lhkt_test_bridge_config_freq_at(1) > 433.774);  /* back to RX */
    assert(lhkt_test_bridge_config_freq_at(1) < 433.776);
}


static void test_equal_frequencies_send_nothing_on_a_failure_path_either(void)
{
    /* Why the guard lives inside restore_rx_freq rather than at the transmit site: restore has
     * FIVE callers — the settle-shutdown path, the TX-write failure, a missing TX_RESULT, the
     * confirmed-success path and the non-TXRESULT path. A guard at the transmit site would leave
     * the other four still retuning. This drives the TX-write failure and asserts both that no
     * config line is sent and that the error code is unchanged. */
    lhkt_config_t cfg;
    lhkt_stats_t stats;
    kiss_params_t params;
    kiss_frame_t frame;
    int config_results[] = { LHKT_OK, LHKT_OK };

    lhkt_config_defaults(&cfg);
    cfg.tx_freq = cfg.rx_freq;
    lhkt_stats_init(&stats);
    kiss_params_init(&params);
    make_valid_kiss_frame(&frame);

    lhkt_test_bridge_reset_tx_hooks();
    lhkt_test_bridge_set_config_results(config_results,
                                        sizeof(config_results) / sizeof(config_results[0]));
    lhkt_test_bridge_set_write_result(-1);

    assert(lhkt_test_handle_kiss_frame(&frame, &params, &cfg, &stats, 42) == LHKT_ERR_TX_SOCKET);
    assert(lhkt_test_bridge_config_call_count() == 0);
    assert(stats.tx_restore_failures == 0);
}


static void test_shutdown_during_tx_settle_restores_rx(void)
{
    lhkt_config_t cfg;
    lhkt_stats_t stats;
    kiss_params_t params;
    kiss_frame_t frame;
    int config_results[] = { LHKT_OK, LHKT_OK };

    lhkt_config_defaults(&cfg);
    lhkt_stats_init(&stats);
    kiss_params_init(&params);
    make_valid_kiss_frame(&frame);

    lhkt_test_bridge_reset_tx_hooks();
    lhkt_test_bridge_set_config_results(config_results,
                                        sizeof(config_results) / sizeof(config_results[0]));

    lhkt_test_bridge_request_stop();

    assert(lhkt_test_handle_kiss_frame(&frame, &params, &cfg, &stats, 42) == LHKT_ERR);

    assert(lhkt_test_bridge_write_call_count() == 0);
    assert(lhkt_test_bridge_config_call_count() == 2);
    assert(lhkt_test_bridge_config_freq_at(0) > 433.899);
    assert(lhkt_test_bridge_config_freq_at(0) < 433.901);
    assert(lhkt_test_bridge_config_freq_at(1) > 433.774);
    assert(lhkt_test_bridge_config_freq_at(1) < 433.776);
    assert(stats.loraham_tx == 0);

    lhkt_test_bridge_reset_stop();
}


static void test_tx_socket_error_invalidates_data_socket(void)
{
    int sv[2];
    int data_fd;
    lhkt_stats_t stats;

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    data_fd = sv[0];

    lhkt_stats_init(&stats);

    lhkt_test_bridge_disconnect_data_socket(&data_fd, &stats);

    assert(data_fd == -1);
    assert(stats.socket_reconnects == 1);

    close(sv[1]);
}

static void test_rx_restore_retry_success_counts_failure(void)
{
    lhkt_config_t cfg;
    lhkt_stats_t stats;
    kiss_params_t params;
    kiss_frame_t frame;
    int config_results[] = { LHKT_OK, LHKT_ERR, LHKT_OK };

    lhkt_config_defaults(&cfg);
    lhkt_stats_init(&stats);
    kiss_params_init(&params);
    make_valid_kiss_frame(&frame);

    lhkt_test_bridge_reset_tx_hooks();
    lhkt_test_bridge_set_config_results(config_results,
                                        sizeof(config_results) / sizeof(config_results[0]));
    lhkt_test_bridge_set_write_result(1);

    assert(lhkt_test_handle_kiss_frame(&frame, &params, &cfg, &stats, 42) == LHKT_OK);

    assert(lhkt_test_bridge_write_call_count() == 1);
    assert(lhkt_test_bridge_config_call_count() == 3);
    assert(lhkt_test_bridge_sleep_call_count() >= 3);
    assert(stats.tx_restore_failures == 1);
    assert(stats.tx_unconfirmed == 1);
    assert(stats.loraham_drop == 0);
    assert(stats.loraham_tx == 1);
}

static void test_rx_restore_retry_failure_is_counted(void)
{
    lhkt_config_t cfg;
    lhkt_stats_t stats;
    kiss_params_t params;
    kiss_frame_t frame;
    int config_results[] = { LHKT_OK, LHKT_ERR, LHKT_ERR };

    lhkt_config_defaults(&cfg);
    lhkt_stats_init(&stats);
    kiss_params_init(&params);
    make_valid_kiss_frame(&frame);

    lhkt_test_bridge_reset_tx_hooks();
    lhkt_test_bridge_set_config_results(config_results,
                                        sizeof(config_results) / sizeof(config_results[0]));
    lhkt_test_bridge_set_write_result(1);

    assert(lhkt_test_handle_kiss_frame(&frame, &params, &cfg, &stats, 42) == LHKT_ERR);

    assert(lhkt_test_bridge_write_call_count() == 1);
    assert(lhkt_test_bridge_config_call_count() == 3);
    assert(stats.tx_restore_failures == 2);
    assert(stats.tx_unconfirmed == 1);
    assert(stats.loraham_drop == 0);
    assert(stats.loraham_tx == 0);
}

/* The framed decoder is owned by the data socket: it must survive a frame split
 * across reads with no KISS client (dropping, not corrupting), and a later frame
 * on the same decoder must still deliver — proving no stream desync. */
static void test_framed_rx_survives_no_client(void)
{
    int sv[2];
    ssize_t n;
    uint8_t out_buf[LHKT_KISS_MAX_FRAME];
    loraham_framed_rx_state_t state;
    loraham_frame_t frame_obj;
    lhkt_stats_t stats;
    const char *tnc2 = "DJ0CHE-10>APRS:hi\n";
    uint8_t frame[3 + 4 + LHKT_LORAHAM_HDR_LEN + 64];
    size_t payload_len;
    size_t pos;
    size_t split;

    assert(strlen(tnc2) < 64);

    payload_len = 4 + LHKT_LORAHAM_HDR_LEN + strlen(tnc2);
    pos = 0;
    frame[pos++] = LORAHAM_FRAME_RX_PACKET;
    frame[pos++] = (uint8_t)(payload_len & 0xff);
    frame[pos++] = (uint8_t)((payload_len >> 8) & 0xff);
    frame[pos++] = 0x00;
    frame[pos++] = 0x00;
    frame[pos++] = 0x00;
    frame[pos++] = 0x00;
    frame[pos++] = LORAHAM_APRS_HDR0;
    frame[pos++] = LORAHAM_APRS_HDR1;
    frame[pos++] = LORAHAM_APRS_HDR2;
    memcpy(frame + pos, tnc2, strlen(tnc2));
    pos += strlen(tnc2);
    assert(pos == 3 + payload_len);

    loraham_framed_rx_state_init(&state);
    lhkt_stats_init(&stats);

    /* Split across two reads, no client: one packet, dropped once, not corrupt. */
    split = pos / 2;
    assert(bridge_rx_handle_framed_chunk(-1, &state, frame, split, &stats) == LHKT_OK);
    assert(bridge_rx_handle_framed_chunk(-1, &state, frame + split, pos - split,
                                         &stats) == LHKT_OK);
    assert(stats.loraham_rx == 0);
    assert(stats.loraham_drop == 1);

    /* Same decoder, now with a client: the next complete frame is delivered,
     * proving the split above left the decoder aligned. */
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    assert(bridge_rx_handle_framed_chunk(sv[0], &state, frame, pos, &stats) == LHKT_OK);
    n = read(sv[1], out_buf, sizeof(out_buf));
    assert(n > 0);
    assert(stats.loraham_rx == 1);
    assert(stats.loraham_drop == 1);
    close(sv[0]);
    close(sv[1]);

    /* Direct: RX_PACKET with client_fd < 0 => LHKT_OK, one drop. */
    memset(&frame_obj, 0, sizeof(frame_obj));
    frame_obj.type = LORAHAM_FRAME_RX_PACKET;
    frame_obj.payload_len = payload_len;
    memcpy(frame_obj.payload, frame + 3, payload_len);
    lhkt_stats_init(&stats);
    assert(bridge_rx_handle_framed_frame(-1, &frame_obj, &stats) == LHKT_OK);
    assert(stats.loraham_drop == 1);
    assert(stats.loraham_rx == 0);
}

/* The STATUS line LoRaHAM daemon 1.2.0 sends (283 characters: 1.2.0 added
 * HIGHPOWER= and CHIPFAMILY=). With a 256-byte line buffer it was dropped as
 * over-long, have_status never became 1, and the bridge never transmitted. */
static void test_conf_daemon_120_status_line_is_parsed(void)
{
    const char *line =
        "STATUS RADIO=READY TX=0 CAD=0 GETRSSI=0 TXRESULT=1 TXMODE=MANAGED "
        "TXQUEUE=1 TXQ=0 TXQDROP=0 TXQREJECT=0 TXQSTALE=0 TXQRESULTDROP=0 "
        "TXQDONE=0 TXQLAST=NONE TXQSEQ=0 CADWAIT=1500 CADIDLE=250 CADPOLL=50 "
        "CADTXAFTERTIMEOUT=0 CADMONITOR=0 CADRSSI=-90 RXREADY=1 HIGHPOWER=0 "
        "CHIPFAMILY=SX127x\n";
    int radio_ready = -1;
    int have_status = -1;

    assert(strlen(line) == 284);
    assert(lhkt_test_bridge_conf_feed(line, NULL, NULL, &radio_ready,
                                      &have_status) == LHKT_OK);
    assert(have_status == 1);
    assert(radio_ready == 1);
}

/* A STATUS line of `total` bytes ('\n' included): RADIO=READY up front, X padding,
 * and a trailing " TX=1" that only a parse of the whole line can see. */
static void conf_status_line(char *text, size_t total)
{
    const char *head = "STATUS RADIO=READY CAD=0 ";
    const char *tail = " TX=1\n";
    size_t n = strlen(head), t = strlen(tail);

    memcpy(text, head, n);
    memset(text + n, 'X', total - n - t);
    memcpy(text + total - t, tail, t + 1);
    assert(strlen(text) == total);
}

/* KISS's maximum accepted line: 1023 content bytes plus '\n'. That is at least the
 * daemon's STATUS bound (CONFIG_STATUS_LINE_MAX 1024: 1022 characters, the '\n'
 * and the NUL). */
static void test_conf_longest_accepted_line_is_parsed(void)
{
    char text[1100];
    int radio_ready = -1;
    int have_status = -1;
    int tx_busy = -1;

    conf_status_line(text, 1024);
    assert(lhkt_test_bridge_conf_feed(text, &tx_busy, NULL, &radio_ready,
                                      &have_status) == LHKT_OK);
    assert(have_status == 1);
    assert(radio_ready == 1);
    assert(tx_busy == 1);
}

/* Daemon 1.5.0's STATUS with its counters at their longest is well above 512
 * bytes: a 1000-byte line is parsed whole (it was dropped at the 512 cap). */
static void test_conf_1000_byte_status_line_is_parsed(void)
{
    char text[1100];
    int radio_ready = -1;
    int have_status = -1;
    int tx_busy = -1;

    conf_status_line(text, 1000);
    assert(lhkt_test_bridge_conf_feed(text, &tx_busy, NULL, &radio_ready,
                                      &have_status) == LHKT_OK);
    assert(have_status == 1);
    assert(radio_ready == 1);
    assert(tx_busy == 1);
}

/* One byte over the cap (1024 content bytes) and a 1100-byte line are dropped
 * whole: no STATUS, and the tail's TX=1 is not parsed. */
static void test_conf_line_over_1024_is_dropped_whole(void)
{
    char text[1200];
    size_t sizes[] = { 1025, 1100 };

    for (size_t k = 0; k < sizeof(sizes) / sizeof(sizes[0]); k++) {
        int radio_ready = -1;
        int have_status = -1;
        int tx_busy = -1;

        conf_status_line(text, sizes[k]);
        assert(lhkt_test_bridge_conf_feed(text, &tx_busy, NULL, &radio_ready,
                                          &have_status) == LHKT_OK);
        assert(have_status == 0);
        assert(radio_ready == 0);
        assert(tx_busy == 0);
    }
}

/* An over-long CONF line must be dropped whole: its tail ("TX=1") must not
 * parse as its own event once the line exceeds LHKT_CONF_LINE_MAX. */
static void test_conf_overlong_line_is_discarded(void)
{
    char text[LHKT_CONF_LINE_MAX + 64];
    int tx_busy = -1;
    size_t pad = LHKT_CONF_LINE_MAX + 20;

    memset(text, 'X', pad);
    snprintf(text + pad, sizeof(text) - pad, "TX=1\n");

    assert(lhkt_test_bridge_conf_feed(text, &tx_busy, NULL, NULL, NULL) == LHKT_OK);
    assert(tx_busy == 0);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);

    test_conf_status_parser();
    test_conf_radio_broadcast_line();
    test_conf_status_unplugged_is_not_ready();
    test_radio_grace_decision();
    test_conf_event_transition_counters();
    test_conf_txresult_status_parser();
    test_conf_daemon_120_status_line_is_parsed();
    test_conf_longest_accepted_line_is_parsed();
    test_conf_1000_byte_status_line_is_parsed();
    test_conf_line_over_1024_is_dropped_whole();
    test_conf_overlong_line_is_discarded();
    test_txresult_ok_forwards_trailing_rx();
    test_txresult_client_write_failure_propagates();
    test_txresult_terminal_failure_drops_packet();
    test_txresult_missing_restores_rx();
    test_txresult_disabled_reconnects_conf();
    test_conf_cad_stats_collection();
    test_tx_complete_handles_combined_events();
    test_tx_queue_policy_decisions();
    test_tx_queue_lifecycle_waits_for_sockets();
    test_tx_queue_waits_for_status();
    test_tx_queue_drain_reads_pending_conf();
    test_tx_queue_pops_written_packet_on_restore_failure();
    test_restore_failure_keeps_the_tx_record();
    test_tx_requires_persistent_conf_socket();
    test_tx_confirmation_missing_is_counted();
    test_fd_set_rejects_too_large_fd();
    test_shutdown_stop_flag();
    test_stop_aware_wait_helpers();
    test_tnc2_to_kiss_output();
    test_framed_rx_v110_metadata_is_stripped();
    test_framed_rx_bad_packet_is_dropped_not_fatal();
    test_framed_rx_short_metadata_is_dropped();
    test_framed_rx_survives_no_client();
    test_framed_error_is_counted();
    test_ca2rxu_on_air_frame_end_to_end();
    test_nonzero_kiss_port_is_dropped();
    test_invalid_tnc2_is_dropped();
    test_verbose_rx_line_escapes_control_bytes();
    test_verbose_tx_line_escapes_control_bytes();
    test_client_write_failure_returns_socket_error();
    test_initial_config_uses_rx_frequency();
    test_tx_write_failure_restores_rx();
    test_restore_fails_toward_shifting_when_tx_freq_is_unknown();
    test_equal_rx_tx_frequencies_send_no_config_at_all();
    test_differing_rx_tx_frequencies_still_shift_and_restore();
    test_equal_frequencies_send_nothing_on_a_failure_path_either();
    test_shutdown_during_tx_settle_restores_rx();
    test_tx_socket_error_invalidates_data_socket();
    test_rx_restore_retry_success_counts_failure();
    test_rx_restore_retry_failure_is_counted();

    puts("test_bridge: OK");
    return 0;
}
