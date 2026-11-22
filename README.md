# LoRaHAM KISS TNC Bridge

KISS/TCP TNC bridge for `LoRaHAM_Daemon`.

It exposes a KISS/TCP port for APRS clients and talks to the LoRaHAM daemon through its framed DATA Unix socket. The daemon socket defaults to `/run/loraham/lora433f.sock` when that socket exists (systemd deployment) and falls back to `/tmp/lora433f.sock` otherwise; override with `--data-socket`/`--conf-socket` or the config file.

```text
APRS client <-> KISS/TCP <-> loraham_kiss_tnc <-> framed DATA socket <-> loraham_daemon
```

## Compatibility

- requires `loraham_daemon` 110+; managed `TX_RESULT` confirmation requires 111+ (110 uses CONF fallback)
- uses framed DATA sockets for daemon packet I/O
- daemon 110 `RX_PACKET` RSSI/SNR metadata is stripped before KISS output
- `TX_PACKET` payloads are still sent as RF bytes without metadata
- KISS remains fire-and-forget; TX result frames are never forwarded

## LoRa-APRS / CA2RXU compatibility

The on-air frame is the LoRa-APRS one: the three bytes `0x3C 0xFF 0x01` followed by plain
TNC2 text, with no terminator. That is byte-for-byte what
[CA2RXU's LoRa_APRS_iGate](https://github.com/richonguzman/LoRa_APRS_iGate) transmits
(`radio.transmit("\x3c\xff\x01" + packet)`) and exactly what it requires on receive
(`packet.substring(0,3) == "\x3c\xff\x01"`, then `sender = packet.substring(3, indexOf(">"))`).
`tests/test_loraham_sock.c` pins those bytes so a regression cannot ship green.

AX.25 addresses are narrower than LoRa's free-form TNC2 text, so a line that cannot be
represented as AX.25 is **dropped with a typed error, never altered onto the air**:

| Line | Result |
|---|---|
| `DJ0CHE-10>APLG01,DB0ABC-10*,WIDE1-1:…` | passes through unchanged, `*` preserved |
| callsign longer than 6 characters | dropped (`LHKT_ERR_FORMAT`) |
| SSID outside 0–15 | dropped (`LHKT_ERR_FORMAT`) |
| non-alphanumeric callsign (`DJ0CHE/P`) | dropped (`LHKT_ERR_FORMAT`) |
| more than 8 digipeaters | dropped (`LHKT_ERR_LONG`) |
| lowercase callsign | uppercased, as any AX.25 TNC does |

Bit 7 of an address SSID byte is position-dependent and handled as such: the command/response
bit on the destination and source, the has-been-repeated bit (`*`) only on path entries. A
conforming sender (CA2RXU, Dire Wolf, aprx, graywolf) sets the command bit on the destination,
and rendering that as `DST*` would have put a malformed destination on the air and into
APRS-IS.

## Limitations
- single KISS/TCP client
- KISS port 0 only
- APRS/TNC2 text payload only
- TX packets are queued and sent one at a time
- mode=LORA only - because FSK is not used in LoRa APRS
- framed DATA socket only for daemon packet I/O
- requires `loraham_daemon` 110+ framed RX metadata layout
- RX RSSI/SNR metadata is ignored and not forwarded to KISS clients
- TX is synchronous: while a transmission is confirmed the bridge does not service KISS client input (bounded by tx_busy_timeout_ms)
- Per-packet log lines require --verbose
- Radio gone (not READY, e.g. stick unplugged, or the daemon's CONF socket down) for 10 s: the KISS/TCP client is closed and new ones are refused until READY (fixed, no setting). Daemon 1.6.0+ reports each change as a `RADIO=<state>` line; an older daemon only by STATUS at CONF (re)connect, so there clients stay refused until the next CONF reconnect finds READY
- With equal RX/TX frequencies the bridge sends no radio configuration before a transmission, so it assumes it is the only radio-profile writer on that daemon band. Another daemon client issuing a radio `SET` would leave the band on its own profile. LoRaHAM Pi Control enforces one application per band automatically; standalone deployments must arrange it themselves.

## TX policy

- queued TX waits for fresh `STATUS` after CONF reconnect
- `TX=1` delays TX until `TX=0`; timeout drops the packet
- daemon 110 performs the final CAD gate before RF transmit
- CAD daemon status is retained for stats output
- bridge-side CAD wait/ignore options were removed; daemon 110 owns channel gating

The bridge intentionally does not requeue daemon `CAD_TIMEOUT` framed errors. The framed DATA protocol has no TX/error correlation, so requeueing could duplicate or misassign APRS packets. There are no bridge-side `--cad-*` policy options.

## Build

```bash
./loraham_kiss_tnc/build.sh
```

## Test

```bash
./loraham_kiss_tnc/run_tests.sh
```

## Run

```bash
./loraham_kiss_tnc/loraham_kiss_tnc --help
```

## Usage

```text
Usage: ./loraham-kiss-tnc [OPTIONS]

LoRaHAM KISS/TCP TNC bridge

Options:
  -c, --config FILE        Load config file. Accepts -c FILE, -cFILE, or
                           --config=FILE; -c must not be grouped with other
                           short options.
      --bind CIDR          Source allow-list: IPv4 or CIDR that may
                           connect. 127.0.0.1 (default, loopback),
                           192.168.0.0/24 (a LAN), 0.0.0.0/0 (any).
                           KISS has no auth. Derives the listen address.
      --kiss-host HOST     Explicit listen address (advanced; overrides
                           the address derived from --bind)
      --kiss-port PORT     KISS/TCP listen port
      --data-socket PATH   LoRaHAM framed data socket
      --conf-socket PATH   LoRaHAM config socket
      --rx-freq MHz        RX frequency
      --tx-freq MHz        TX frequency
      --rx-only            Disable TX
      --rflog on|off       RF log: one line per frame received or sent
      --rflog-path PATH    Absolute path of the RF log (required with on)
      --tx-settle-ms MS    Wait after TX freq switch
      --tx-return-ms MS    Fallback wait after TX
      --tx-busy-timeout-ms MS
                            Max wait for local TX busy
      --tx-queue-len N     Queued TX packet limit
      --tx-packet-ttl-ms MS
                            Max queued packet lifetime
  -v, --verbose            Verbose output
      --version            Print version and exit
  -h, --help               Show help
```

## Network exposure (`--bind`)

`--bind` is a source-IP allow-list: only peers whose address falls inside the
given IPv4/CIDR may connect. It also derives the listen address — loopback when
the allowed network is within `127.0.0.0/8` (so the port stays unexposed),
otherwise all interfaces (`0.0.0.0`) with the source filter applied on
`accept()`.

| `--bind` | Who may connect | Listens on |
|----------|-----------------|-----------|
| `127.0.0.1` (default) | this host only | `127.0.0.1` |
| `192.168.178.0/24`    | that LAN subnet | `0.0.0.0` |
| `10.0.0.5`            | one host (/32)  | `0.0.0.0` |
| `0.0.0.0/0`           | anyone          | `0.0.0.0` |

A plain address is treated as `/32`. Config-file key: `bind = <ipv4|cidr>`.
`--kiss-host` sets the listen address explicitly (advanced) while the allow-list
still comes from `--bind`.

**The KISS protocol has no authentication and this bridge adds none.** Anyone
allowed to connect can transmit on your station and read received traffic.
Keep the allow-list as narrow as possible; for access beyond a trusted LAN,
prefer a VPN/SSH tunnel and leave `--bind 127.0.0.1`. Rejected peers are logged
(`[KISS] rejected connection from <ip> (not in allow-list)`) and do not affect
bridging.

## Serial KISS

Xastir only supports Serial KISS TNC. You can use socat to forward the byte-stream to a PTY.
This works over network, too.

Start socat on the machine with the APRS-Client and point to the machine running the TNC.

```bash
socat -d -d \
  PTY,link=/tmp/loraham_kiss,raw,echo=0,waitslave \
  TCP:127.0.0.1:8001
```


To reach the TNC from another machine, widen the allow-list with `--bind`
(e.g. `--bind 192.168.0.0/24` for a LAN); the default `--bind 127.0.0.1`
listens on loopback only. See "Network exposure" above.
```bash
./loraham_kiss_tnc/loraham_kiss_tnc \
  --bind 192.168.0.0/24 \
  --kiss-port 8001
```
The included shell script ```start-serial-kiss.sh``` starts socat configured for local use.
It restarts socat when the TNC closes the TCP link (see "Limitations": radio gone for 10 s). Each restart
creates a new PTY at the same path, so the serial application loses its open port and may need to reopen
the configured device path (`/tmp/loraham_kiss` by default).

## License

MIT — see [LICENSE](LICENSE). Copyright (c) 2026 Johannes Loose <410733@gmail.com>.
