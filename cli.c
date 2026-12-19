#include "cli.h"
#include "config.h"
#include "version.h"

#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Command line handling.
 * Order: defaults -> optional config file -> CLI overrides.
 */

void lhkt_cli_print_usage(const char *prog)
{
    printf("Usage: %s [OPTIONS]\n", prog);
    printf("\n");
    printf("LoRaHAM KISS/TCP TNC bridge\n");
    printf("\n");
    printf("Options:\n");
    printf("  -c, --config FILE        Load config file\n");
    printf("      --bind CIDR          Source allow-list: IPv4 or CIDR that may\n");
    printf("                           connect. 127.0.0.1 (default, loopback),\n");
    printf("                           192.168.0.0/24 (a LAN), 0.0.0.0/0 (any).\n");
    printf("                           KISS has no auth. Derives the listen address.\n");
    printf("      --kiss-host HOST     Explicit listen address (advanced; overrides\n");
    printf("                           the address derived from --bind)\n");
    printf("      --kiss-port PORT     KISS/TCP listen port\n");
    printf("      --data-socket PATH   LoRaHAM framed data socket\n");
    printf("      --conf-socket PATH   LoRaHAM config socket\n");
    printf("      --rx-freq MHz        RX frequency\n");
    printf("      --tx-freq MHz        TX frequency\n");
    printf("      --rx-only            Disable TX\n");
    printf("      --rflog on|off       RF log: one line per frame received or sent\n");
    printf("      --rflog-path PATH    Absolute path of the RF log (required with on)\n");
    printf("      --tx-settle-ms MS    Wait after TX freq switch\n");
    printf("      --tx-return-ms MS    Fallback wait after TX\n");
    printf("      --tx-busy-timeout-ms MS\n");
    printf("                            Max wait for local TX busy\n");
    printf("      --tx-queue-len N     Queued TX packet limit\n");
    printf("      --tx-packet-ttl-ms MS\n");
    printf("                            Max queued packet lifetime\n");
    printf("  -v, --verbose            Verbose output\n");
    printf("      --version            Print version and exit\n");
    printf("  -h, --help               Show help\n");
}

void lhkt_cli_print_version(void)
{
    printf("%s\n", LHKT_VERSION_TEXT);
}

static int copy_arg(char *dst, size_t dst_size, const char *src)
{
    int ret;

    if (!dst || dst_size == 0 || !src) {
        return LHKT_ERR;
    }

    ret = snprintf(dst, dst_size, "%s", src);
    if (ret < 0 || (size_t)ret >= dst_size) {
        return LHKT_ERR_NOSPACE;
    }

    return LHKT_OK;
}

static int parse_int_arg(const char *text, int min, int max, int *out)
{
    char *end;
    long value;

    if (!text || !out || text[0] == '\0') {
        return LHKT_ERR_FORMAT;
    }

    errno = 0;
    value = strtol(text, &end, 0);

    if (errno != 0 || *end != '\0') {
        return LHKT_ERR_FORMAT;
    }


    if (value < min || value > max) {
        return LHKT_ERR_FORMAT;
    }

    *out = (int)value;
    return LHKT_OK;
}

static int parse_double_arg(const char *text, double min, double max, double *out)
{
    char *end;
    double value;

    if (!text || !out || text[0] == '\0') {
        return LHKT_ERR_FORMAT;
    }

    errno = 0;
    value = strtod(text, &end);

    if (errno != 0 || *end != '\0') {
        return LHKT_ERR_FORMAT;
    }

    if (!isfinite(value)) {
        return LHKT_ERR_FORMAT;
    }

    if (value < min || value > max) {
        return LHKT_ERR_FORMAT;
    }

    *out = value;
    return LHKT_OK;
}

static const char *find_config_arg(int argc, char **argv)
{
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--config") == 0) {
            if (i + 1 < argc) {
                return argv[i + 1];
            }

            return NULL;
        }

        if (strncmp(argv[i], "--config=", 9) == 0) {
            return argv[i] + 9;
        }

        /* Attached short form -cFILE (getopt accepts it, but the "-c" strcmp
         * above only matched the separated "-c FILE"). Excludes "--config…"
         * (starts with "--", so argv[i][1] != 'c') and grouped short options
         * like "-vc FILE" (unsupported for config detection, by design). */
        if (argv[i][0] == '-' && argv[i][1] == 'c' && argv[i][2] != '\0') {
            return argv[i] + 2;
        }
    }

    return NULL;
}

static int parse_cli_args(int argc, char **argv, lhkt_config_t *cfg)
{
    enum {
        OPT_KISS_HOST = 1000,
        OPT_KISS_PORT,
        OPT_BIND,
        OPT_DATA_SOCKET,
        OPT_CONF_SOCKET,
        OPT_RX_FREQ,
        OPT_TX_FREQ,
        OPT_RX_ONLY,
        OPT_RF_LOG,
        OPT_RF_LOG_PATH,
        OPT_TX_SETTLE_MS,
        OPT_TX_RETURN_MS,
        OPT_TX_BUSY_TIMEOUT_MS,
        OPT_TX_QUEUE_LEN,
        OPT_TX_PACKET_TTL_MS,
        OPT_VERSION
    };

    static const struct option long_opts[] = {
        { "config",      required_argument, 0, 'c' },
        { "kiss-host",   required_argument, 0, OPT_KISS_HOST },
        { "kiss-port",   required_argument, 0, OPT_KISS_PORT },
        { "bind",        required_argument, 0, OPT_BIND },
        { "data-socket", required_argument, 0, OPT_DATA_SOCKET },
        { "conf-socket", required_argument, 0, OPT_CONF_SOCKET },
        { "rx-freq",     required_argument, 0, OPT_RX_FREQ },
        { "tx-freq",     required_argument, 0, OPT_TX_FREQ },
        { "rx-only",      no_argument,       0, OPT_RX_ONLY },
        { "rflog",        required_argument, 0, OPT_RF_LOG },
        { "rflog-path",   required_argument, 0, OPT_RF_LOG_PATH },
        { "tx-settle-ms", required_argument, 0, OPT_TX_SETTLE_MS },
        { "tx-return-ms", required_argument, 0, OPT_TX_RETURN_MS },
        { "tx-busy-timeout-ms", required_argument, 0, OPT_TX_BUSY_TIMEOUT_MS },
        { "tx-queue-len", required_argument, 0, OPT_TX_QUEUE_LEN },
        { "tx-packet-ttl-ms", required_argument, 0, OPT_TX_PACKET_TTL_MS },
        { "version",      no_argument,       0, OPT_VERSION },
        { "verbose",      no_argument,       0, 'v' },
        { "help",        no_argument,       0, 'h' },
        { 0, 0, 0, 0 }
    };

    int opt;
    int ret;

    if (!cfg) {
        return LHKT_ERR;
    }

    optind = 1;

    while ((opt = getopt_long(argc, argv, "c:vh", long_opts, NULL)) != -1) {
        switch (opt) {
        case 'c':
            /* Already handled in the first pass. */
            break;

        case 'v':
            cfg->verbose = 1;
            break;

        case 'h':
            lhkt_cli_print_usage(argv[0]);
            exit(0);

        case OPT_VERSION:
            lhkt_cli_print_version();
            exit(0);

        case OPT_KISS_HOST:
            ret = copy_arg(cfg->kiss_host, sizeof(cfg->kiss_host), optarg);
            if (ret != LHKT_OK) {
                return ret;
            }
            cfg->kiss_host_set = cfg->kiss_host[0] != '\0';
            break;

        case OPT_BIND:
            ret = lhkt_bind_apply(cfg, optarg);
            if (ret != LHKT_OK) {
                fprintf(stderr,
                        "[CFG] invalid --bind '%s' "
                        "(use an IPv4 address or CIDR, e.g. 192.168.0.0/24)\n",
                        optarg ? optarg : "");
                return ret;
            }
            break;

        case OPT_KISS_PORT:
            ret = parse_int_arg(optarg, 1, 65535, &cfg->kiss_port);
            if (ret != LHKT_OK) {
                return ret;
            }
            break;

        case OPT_DATA_SOCKET:
            ret = copy_arg(cfg->data_socket, sizeof(cfg->data_socket), optarg);
            if (ret != LHKT_OK) {
                return ret;
            }
            break;

        case OPT_CONF_SOCKET:
            ret = copy_arg(cfg->conf_socket, sizeof(cfg->conf_socket), optarg);
            if (ret != LHKT_OK) {
                return ret;
            }
            break;

        case OPT_RX_FREQ:
            ret = parse_double_arg(optarg, 0.001, 10000.0, &cfg->rx_freq);
            if (ret != LHKT_OK) {
                return ret;
            }
            cfg->have_rx_freq = 1;
            break;

        case OPT_TX_FREQ:
            ret = parse_double_arg(optarg, 0.001, 10000.0, &cfg->tx_freq);
            if (ret != LHKT_OK) {
                return ret;
            }
            cfg->have_tx_freq = 1;
            break;

        case OPT_RX_ONLY:
            cfg->rx_only = 1;
            break;

        case OPT_RF_LOG:
            if (strcmp(optarg, "on") == 0) {
                cfg->rf_log = 1;
            } else if (strcmp(optarg, "off") == 0) {
                cfg->rf_log = 0;
            } else {
                fprintf(stderr, "[CFG] invalid --rflog '%s' (on|off)\n", optarg);
                return LHKT_ERR_FORMAT;
            }
            break;

        case OPT_RF_LOG_PATH:
            if (optarg[0] != '/' || strlen(optarg) >= sizeof(cfg->rf_log_path)) {
                fprintf(stderr, "[CFG] invalid --rflog-path '%s' (absolute, < %zu chars)\n",
                        optarg, sizeof(cfg->rf_log_path));
                return LHKT_ERR_FORMAT;
            }
            strcpy(cfg->rf_log_path, optarg);
            break;

        case OPT_TX_SETTLE_MS:
            ret = parse_int_arg(optarg, 0, 60000, &cfg->tx_settle_ms);
            if (ret != LHKT_OK) {
                return ret;
            }
            break;

        case OPT_TX_RETURN_MS:
            ret = parse_int_arg(optarg, 0, 60000, &cfg->tx_return_ms);
            if (ret != LHKT_OK) {
                return ret;
            }
            break;

        case OPT_TX_BUSY_TIMEOUT_MS:
            ret = parse_int_arg(optarg, 0, 600000, &cfg->tx_busy_timeout_ms);
            if (ret != LHKT_OK) {
                return ret;
            }
            break;

        case OPT_TX_QUEUE_LEN:
            ret = parse_int_arg(optarg, 1, 16, &cfg->tx_queue_len);
            if (ret != LHKT_OK) {
                return ret;
            }
            break;

        case OPT_TX_PACKET_TTL_MS:
            ret = parse_int_arg(optarg, 1000, 3600000, &cfg->tx_packet_ttl_ms);
            if (ret != LHKT_OK) {
                return ret;
            }
            break;

        default:
            return LHKT_ERR_FORMAT;
        }
    }

    if (optind < argc) {
        return LHKT_ERR_FORMAT;
    }

    return LHKT_OK;
}

int lhkt_cli_apply(int argc, char **argv, lhkt_config_t *cfg)
{
    const char *config_path;
    int ret;

    if (!cfg) {
        return LHKT_ERR;
    }

    config_path = find_config_arg(argc, argv);
    if (config_path) {
        ret = lhkt_config_load_file(cfg, config_path);
        if (ret != LHKT_OK) {
            fprintf(stderr, "[ERR] Config load failed: %s\n", config_path);
            return ret;
        }

        printf("[Init] Config loaded: %s\n", config_path);
    }

    ret = parse_cli_args(argc, argv, cfg);
    if (ret != LHKT_OK) {
        fprintf(stderr, "[ERR] Invalid option or argument\n");
        lhkt_cli_print_usage(argv[0]);
        return ret;
    }

    return LHKT_OK;
}

void lhkt_cli_print_config(const lhkt_config_t *cfg)
{
    if (!cfg) {
        return;
    }

    printf("[CFG] listen=%s:%d  allow=%s\n",
           cfg->kiss_host, cfg->kiss_port, cfg->bind_spec);
    printf("[CFG] data_socket=%s\n", cfg->data_socket);
    printf("[CFG] conf_socket=%s\n", cfg->conf_socket);
    printf("[CFG] rx_only=%d\n", cfg->rx_only);
    printf("[CFG] rf_log=%d path=%s\n", cfg->rf_log, cfg->rf_log_path[0] ? cfg->rf_log_path : "-");
    printf("[CFG] verbose=%d\n", cfg->verbose);
    printf("[CFG] stats_interval=%d\n", cfg->stats_interval);
    printf("[CFG] tx_settle_ms=%d\n", cfg->tx_settle_ms);
    printf("[CFG] tx_return_ms=%d\n", cfg->tx_return_ms);
    printf("[CFG] tx_busy_timeout_ms=%d\n", cfg->tx_busy_timeout_ms);
    printf("[CFG] tx_queue_len=%d\n", cfg->tx_queue_len);
    printf("[CFG] tx_packet_ttl_ms=%d\n", cfg->tx_packet_ttl_ms);

    if (cfg->have_rx_freq) {
        printf("[CFG] rx_freq=%.6f\n", cfg->rx_freq);
    }

    if (cfg->have_tx_freq) {
        printf("[CFG] tx_freq=%.6f\n", cfg->tx_freq);
    }

    if (cfg->ldro_auto) {
        printf("[CFG] sf=%d bw=%.3f cr=%d crc=%d preamble=%d syncword=0x%02X ldro=AUTO power=%d\n",
               cfg->sf,
               cfg->bw,
               cfg->cr,
               cfg->crc,
               cfg->preamble,
               cfg->syncword,
               cfg->power);
    } else {
        printf("[CFG] sf=%d bw=%.3f cr=%d crc=%d preamble=%d syncword=0x%02X ldro=%d power=%d\n",
               cfg->sf,
               cfg->bw,
               cfg->cr,
               cfg->crc,
               cfg->preamble,
               cfg->syncword,
               cfg->ldro,
               cfg->power);
    }
}
