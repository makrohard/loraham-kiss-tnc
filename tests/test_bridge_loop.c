/*
 * Real-loop tests of the radio-loss grace: lhkt_bridge_run in a child process against a fake
 * LoRaHAM daemon (two Unix sockets in a fresh dir under $TMPDIR) and a real KISS/TCP client.
 * The parent syncs on the bridge's log lines (its stdout), never on sleeps. The grace is
 * shortened per test (lhkt_test_bridge_set_radio_grace_ms); the 10 s constant itself is covered
 * by the injected-clock decision test in test_bridge.c.
 */
#define _POSIX_C_SOURCE 200809L
#include "ax25.h"
#include "bridge.h"
#include "kiss.h"
#include "loraham_kiss_tnc.h"

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define STATUS_READY "STATUS RADIO=READY TX=0 CAD=0 TXRESULT=1\n"

typedef struct {
    char dir[160];
    char conf_path[200];
    char data_path[200];
    int conf_listen;
    int data_listen;
    int conf_fd;
    int data_fd;
    int port;
    pid_t pid;
    int log_fd;
    char log[65536];
    size_t log_len;
    size_t log_pos;   /* searches start here: each awaited line is consumed */
} rig_t;

static int64_t now_ms(void)
{
    struct timespec ts;

    assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void dump_log(const rig_t *r)
{
    fprintf(stderr, "---- bridge log ----\n%.*s---- end ----\n", (int)r->log_len, r->log);
}

/* Read the bridge's log until `text` appears after log_pos; consume it. 0 = seen, -1 = not in time. */
static int wait_log(rig_t *r, const char *text, int timeout_ms)
{
    int64_t end = now_ms() + timeout_ms;

    for (;;) {
        char *hit;
        struct pollfd p;
        ssize_t n;
        int64_t left;

        r->log[r->log_len] = '\0';
        hit = strstr(r->log + r->log_pos, text);
        if (hit) {
            r->log_pos = (size_t)(hit - r->log) + strlen(text);
            return 0;
        }

        left = end - now_ms();
        if (left <= 0) {
            return -1;
        }

        p.fd = r->log_fd;
        p.events = POLLIN;
        if (poll(&p, 1, (int)left) <= 0) {
            continue;
        }

        n = read(r->log_fd, r->log + r->log_len, sizeof(r->log) - 1 - r->log_len);
        if (n <= 0) {
            return -1;
        }
        r->log_len += (size_t)n;
    }
}

static void must_log(rig_t *r, const char *text, int timeout_ms)
{
    if (wait_log(r, text, timeout_ms) != 0) {
        fprintf(stderr, "missing log line: %s\n", text);
        dump_log(r);
        assert(!"log line not seen");
    }
}

static int unix_listen(const char *path)
{
    struct sockaddr_un a;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);

    assert(fd >= 0);
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    assert(strlen(path) < sizeof(a.sun_path));
    strcpy(a.sun_path, path);
    unlink(path);
    assert(bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0);
    assert(listen(fd, 4) == 0);
    return fd;
}

static int accept_within(int listen_fd, int timeout_ms)
{
    struct pollfd p;

    p.fd = listen_fd;
    p.events = POLLIN;
    if (poll(&p, 1, timeout_ms) != 1) {
        return -1;
    }
    return accept(listen_fd, NULL, NULL);
}

static void close_fd(int *fd)
{
    if (*fd >= 0) {
        close(*fd);
        *fd = -1;
    }
}

/* Daemon side of the CONF link: read the bridge's commands until GET STATUS, then answer. */
static void answer_status(rig_t *r, const char *status)
{
    char buf[4096];
    size_t len = 0;
    int64_t end = now_ms() + 5000;

    for (;;) {
        struct pollfd p;
        ssize_t n;

        buf[len] = '\0';
        if (strstr(buf, "GET STATUS\n")) {
            break;
        }
        p.fd = r->conf_fd;
        p.events = POLLIN;
        assert(now_ms() < end);
        if (poll(&p, 1, (int)(end - now_ms())) != 1) {
            continue;
        }
        n = read(r->conf_fd, buf + len, sizeof(buf) - 1 - len);
        assert(n > 0);
        len += (size_t)n;
        if (len > 2048) {   /* keep the tail, GET STATUS is the last command */
            memmove(buf, buf + len - 64, 64);
            len = 64;
        }
    }
    assert(write(r->conf_fd, status, strlen(status)) == (ssize_t)strlen(status));
}

static void conf_send(rig_t *r, const char *line)
{
    assert(write(r->conf_fd, line, strlen(line)) == (ssize_t)strlen(line));
}

static int free_port(void)
{
    struct sockaddr_in a;
    socklen_t len = sizeof(a);
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    assert(fd >= 0);
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0);
    assert(getsockname(fd, (struct sockaddr *)&a, &len) == 0);
    close(fd);
    return ntohs(a.sin_port);
}

/* daemon_up: listen on both sockets before the bridge starts (else it starts without a daemon). */
static void rig_start(rig_t *r, int64_t grace_ms, int daemon_up)
{
    const char *tmp = getenv("TMPDIR");
    int pipefd[2];

    memset(r, 0, sizeof(*r));
    r->conf_listen = r->data_listen = r->conf_fd = r->data_fd = -1;
    snprintf(r->dir, sizeof(r->dir), "%s/lhkt-loop-XXXXXX", tmp && tmp[0] ? tmp : "/tmp");
    assert(mkdtemp(r->dir) != NULL);
    snprintf(r->conf_path, sizeof(r->conf_path), "%s/conf.sock", r->dir);
    snprintf(r->data_path, sizeof(r->data_path), "%s/data.sock", r->dir);
    if (daemon_up) {
        r->conf_listen = unix_listen(r->conf_path);
        r->data_listen = unix_listen(r->data_path);
    }
    r->port = free_port();

    assert(pipe(pipefd) == 0);
    fflush(stdout);
    fflush(stderr);
    r->pid = fork();
    assert(r->pid >= 0);
    if (r->pid == 0) {
        lhkt_config_t cfg;
        lhkt_stats_t stats;

        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        setvbuf(stdout, NULL, _IOLBF, 0);
        signal(SIGPIPE, SIG_IGN);
        lhkt_test_bridge_set_radio_grace_ms(grace_ms);
        lhkt_config_defaults(&cfg);
        snprintf(cfg.conf_socket, sizeof(cfg.conf_socket), "%s", r->conf_path);
        snprintf(cfg.data_socket, sizeof(cfg.data_socket), "%s", r->data_path);
        cfg.kiss_port = r->port;
        cfg.stats_interval = 0;
        lhkt_stats_init(&stats);
        _exit(lhkt_bridge_run(&cfg, &stats));
    }
    close(pipefd[1]);
    r->log_fd = pipefd[0];

    must_log(r, "[KISS] Listening", 5000);
}

/* Accept the bridge's CONF and data connections and answer its GET STATUS. */
static void daemon_accept(rig_t *r, const char *status)
{
    r->conf_fd = accept_within(r->conf_listen, 5000);
    assert(r->conf_fd >= 0);
    r->data_fd = accept_within(r->data_listen, 5000);
    assert(r->data_fd >= 0);
    answer_status(r, status);
}

/* The daemon goes away for good: CONF closed, reconnects refused. */
static void daemon_conf_gone(rig_t *r)
{
    close_fd(&r->conf_listen);
    unlink(r->conf_path);
    close_fd(&r->conf_fd);
}

static int kiss_connect(rig_t *r)
{
    struct sockaddr_in a;
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    assert(fd >= 0);
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t)r->port);
    assert(connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0);
    return fd;
}

/* Connect a client and see the bridge take it. */
static int kiss_client(rig_t *r)
{
    int fd = kiss_connect(r);

    must_log(r, "[KISS] Client connected", 5000);
    return fd;
}

/* ms until the bridge closed the client (EOF), -1 if still open after timeout_ms. */
static int64_t wait_eof(int fd, int timeout_ms)
{
    int64_t start = now_ms();
    int64_t end = start + timeout_ms;

    for (;;) {
        struct pollfd p;
        char c;
        int64_t left = end - now_ms();

        if (left <= 0) {
            return -1;
        }
        p.fd = fd;
        p.events = POLLIN;
        if (poll(&p, 1, (int)left) == 1) {
            ssize_t n = read(fd, &c, 1);

            if (n == 0 || (n < 0 && errno == ECONNRESET)) {
                return now_ms() - start;
            }
        }
    }
}

static void rig_stop(rig_t *r)
{
    int status;

    kill(r->pid, SIGTERM);
    assert(waitpid(r->pid, &status, 0) == r->pid);
    close_fd(&r->conf_fd);
    close_fd(&r->data_fd);
    close_fd(&r->conf_listen);
    close_fd(&r->data_listen);
    close(r->log_fd);
    unlink(r->conf_path);
    unlink(r->data_path);
    rmdir(r->dir);
}

static void expect_dropped(rig_t *r, int fd, int timeout_ms)
{
    if (wait_eof(fd, timeout_ms) < 0) {
        dump_log(r);
        assert(!"client not dropped");
    }
    must_log(r, "dropping client", 1000);
}

static void expect_refused(rig_t *r)
{
    int fd = kiss_connect(r);

    if (wait_eof(fd, 2000) < 0) {
        dump_log(r);
        assert(!"new client not refused");
    }
    must_log(r, "[KISS] Radio not ready, refusing client", 1000);
    close(fd);
}

/* CONF loss (read EOF, bridge.c CONF read site) longer than the grace: the client is dropped
 * while the loop only reconnects, newcomers are refused, and READY after the daemon is back
 * admits a client again at once. */
static void test_conf_outage_drops_refuses_readmits(void)
{
    rig_t r;
    int c;

    rig_start(&r, 2000, 1);
    daemon_accept(&r, STATUS_READY);
    must_log(&r, "[CONF] STATUS", 5000);
    c = kiss_client(&r);

    daemon_conf_gone(&r);
    must_log(&r, "CONF socket disconnected", 3000);
    expect_dropped(&r, c, 4000);
    close(c);
    expect_refused(&r);

    r.conf_listen = unix_listen(r.conf_path);
    r.conf_fd = accept_within(r.conf_listen, 5000);
    assert(r.conf_fd >= 0);
    answer_status(&r, STATUS_READY);
    must_log(&r, "[CONF] STATUS", 5000);
    c = kiss_client(&r);
    assert(wait_eof(c, 500) < 0);
    close(c);
    rig_stop(&r);
}

/* A RADIO= line with the daemon up and the loop otherwise idle (5 s fallback): the select
 * timeout follows the deadline, so the drop comes at the grace, not at the next idle wake. */
static void test_radio_line_drop_is_on_time(void)
{
    rig_t r;
    int c;
    int64_t t0;
    int64_t dt;

    rig_start(&r, 2000, 1);
    daemon_accept(&r, STATUS_READY);
    must_log(&r, "[CONF] STATUS", 5000);
    c = kiss_client(&r);

    t0 = now_ms();
    conf_send(&r, "RADIO=UNPLUGGED\n");
    must_log(&r, "[CONF] RADIO=UNPLUGGED", 3000);
    expect_dropped(&r, c, 8000);
    dt = now_ms() - t0;
    if (dt >= 3500) {
        dump_log(&r);
    }
    assert(dt >= 1900 && dt < 3500);
    close(c);
    rig_stop(&r);
}

/* RADIO=READY inside the grace keeps the client. */
static void test_radio_ready_in_time_keeps_client(void)
{
    rig_t r;
    int c;

    rig_start(&r, 2000, 1);
    daemon_accept(&r, STATUS_READY);
    must_log(&r, "[CONF] STATUS", 5000);
    c = kiss_client(&r);

    conf_send(&r, "RADIO=UNPLUGGED\n");
    must_log(&r, "[CONF] RADIO=UNPLUGGED", 3000);
    conf_send(&r, "RADIO=READY\n");
    must_log(&r, "[CONF] RADIO=READY", 3000);
    assert(wait_eof(c, 3000) < 0);
    close(c);
    rig_stop(&r);
}

/* CONF loss recovered before the deadline (reconnect + STATUS READY) keeps the client. */
static void test_conf_recovery_in_time_keeps_client(void)
{
    rig_t r;
    int c;

    rig_start(&r, 6000, 1);
    daemon_accept(&r, STATUS_READY);
    must_log(&r, "[CONF] STATUS", 5000);
    c = kiss_client(&r);

    close_fd(&r.conf_fd);
    must_log(&r, "CONF socket disconnected", 3000);
    r.conf_fd = accept_within(r.conf_listen, 3000);
    assert(r.conf_fd >= 0);
    answer_status(&r, STATUS_READY);
    must_log(&r, "[CONF] STATUS", 3000);
    assert(wait_eof(c, 7000) < 0);
    close(c);
    rig_stop(&r);
}

/* Repeated CONF reconnects inside the window keep ONE deadline: the daemon takes each
 * reconnect and drops it at once; the client is still dropped at the first loss + grace. */
static void test_repeated_reconnects_keep_one_deadline(void)
{
    rig_t r;
    int c;
    int reconnects = 0;
    int64_t t0;
    int64_t end;
    int64_t dropped = -1;

    rig_start(&r, 2000, 1);
    daemon_accept(&r, STATUS_READY);
    must_log(&r, "[CONF] STATUS", 5000);
    c = kiss_client(&r);

    t0 = now_ms();
    close_fd(&r.conf_fd);
    end = t0 + 6000;
    while (now_ms() < end) {
        int fd = accept_within(r.conf_listen, 100);

        if (fd >= 0) {
            reconnects++;
            close(fd);
        }
        if (wait_eof(c, 1) >= 0) {
            dropped = now_ms() - t0;
            break;
        }
    }
    if (dropped < 0 || reconnects < 1) {
        fprintf(stderr, "dropped=%lld reconnects=%d\n", (long long)dropped, reconnects);
        dump_log(&r);
    }
    assert(reconnects >= 1);
    assert(dropped >= 1900 && dropped < 3500);
    close(c);
    rig_stop(&r);
}

/* No daemon at TNC start: the grace starts at once; a client is taken, dropped after it, a
 * newcomer refused; the daemon appears and READY admits a client again. */
static void test_daemon_unavailable_at_start(void)
{
    rig_t r;
    int c;

    rig_start(&r, 2000, 0);
    c = kiss_client(&r);
    expect_dropped(&r, c, 4000);
    close(c);
    expect_refused(&r);

    r.conf_listen = unix_listen(r.conf_path);
    r.data_listen = unix_listen(r.data_path);
    daemon_accept(&r, STATUS_READY);
    must_log(&r, "[CONF] STATUS", 5000);
    c = kiss_client(&r);
    assert(wait_eof(c, 500) < 0);
    close(c);
    rig_stop(&r);
}

/* KISS clients that connect and close every 300 ms keep select from timing out; the
 * bridge still reconnects the daemon (both sockets) and asks its status. Each knock
 * closes itself: an idle accepted client would let select time out. */
static void test_reconnect_runs_while_clients_keep_knocking(void)
{
    rig_t r;
    int64_t deadline;
    int c;

    rig_start(&r, 10000, 0);
    r.conf_listen = unix_listen(r.conf_path);
    r.data_listen = unix_listen(r.data_path);
    deadline = now_ms() + 5000;
    while ((r.conf_fd < 0 || r.data_fd < 0) && now_ms() < deadline) {
        c = kiss_connect(&r);
        close(c);
        if (r.conf_fd < 0) {
            r.conf_fd = accept_within(r.conf_listen, 300);
        } else {
            r.data_fd = accept_within(r.data_listen, 300);
        }
    }
    assert(r.conf_fd >= 0 && r.data_fd >= 0);
    answer_status(&r, STATUS_READY);
    must_log(&r, "[CONF] STATUS", 5000);
    rig_stop(&r);
}

static void send_kiss_frame(int fd)
{
    ax25_frame_t ax25;
    uint8_t raw[LHKT_AX25_MAX_FRAME];
    uint8_t out[2 * LHKT_AX25_MAX_FRAME + 8];
    size_t raw_len = 0;
    size_t out_len = 0;

    ax25_frame_init(&ax25);
    assert(ax25_addr_parse("APRS", &ax25.dst) == LHKT_OK);
    assert(ax25_addr_parse("DJ0CHE-10", &ax25.src) == LHKT_OK);
    memcpy(ax25.payload, "hello", 5);
    ax25.payload_len = 5;
    assert(ax25_encode_ui(&ax25, raw, sizeof(raw), &raw_len) == LHKT_OK);
    assert(kiss_encode_data_frame(raw, raw_len, out, sizeof(out), &out_len) == LHKT_OK);
    assert(write(fd, out, out_len) == (ssize_t)out_len);
}

/* CONF dropped from the TX path (the queue drain: TXRESULT=0 -> "write failed"), the daemon
 * gone for good: the client that sent the frame is dropped after the grace. */
static void test_tx_path_conf_loss_drops_client(void)
{
    rig_t r;
    int c;

    rig_start(&r, 2000, 1);
    daemon_accept(&r, "STATUS RADIO=READY TX=0 CAD=0 TXRESULT=0\n");
    must_log(&r, "[CONF] STATUS", 5000);
    c = kiss_client(&r);

    close_fd(&r.conf_listen);
    unlink(r.conf_path);
    send_kiss_frame(c);
    must_log(&r, "CONF socket write failed", 3000);
    must_log(&r, "[KISS] Radio not ready", 1000);
    expect_dropped(&r, c, 4000);
    close(c);
    rig_stop(&r);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);

    test_conf_outage_drops_refuses_readmits();
    test_radio_line_drop_is_on_time();
    test_radio_ready_in_time_keeps_client();
    test_conf_recovery_in_time_keeps_client();
    test_repeated_reconnects_keep_one_deadline();
    test_daemon_unavailable_at_start();
    test_reconnect_runs_while_clients_keep_knocking();
    test_tx_path_conf_loss_drops_client();

    puts("test_bridge_loop: OK");
    return 0;
}
