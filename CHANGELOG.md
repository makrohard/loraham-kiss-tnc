# Unreleased

Breaking release!

What breaks

- Started without `data_socket` and `conf_socket`, the TNC no longer finds a daemon whose sockets are in `/tmp`: it
  looks in `/run/loraham` only.
- With both `--kiss-host` and `--bind` (or their config keys) the TNC listens on the `--kiss-host` address; until
  now the one given last won.

How to fix

- Upgrading from 0.6.6: for a daemon started by hand in another folder (its `LORAHAM_SOCKET_DIR`), name both
  sockets: `--data-socket PATH --conf-socket PATH`.
- For clients on the LAN leave `--kiss-host` out or set it to `0.0.0.0`; `--bind` still says who may connect.
- With LHPC before 0.16.14 set "Bind host" to 0.0.0.0 for LAN use (where LHPC's firewall is on: tick KISS there and
  apply it).

# 0.6.6
- A received LoRa packet that is not valid APRS no longer resets the daemon link; KISS clients no longer
  hold off daemon reconnects; `--verbose` lines escape control bytes; `start-serial-kiss.sh` is removed.

# 0.6.5
- The CONF line buffer holds 1024 bytes (was 512), the LoRaHAM daemon's STATUS bound
  (`CONFIG_STATUS_LINE_MAX`). A STATUS line with long counters (daemon 1.5.0 adds fields) went over 511
  bytes, was dropped whole, and the bridge stopped seeing RADIO and TX. A longer line is still dropped whole.
- A KISS client is dropped when the radio is gone: while the radio is not READY (the daemon's `RADIO=<state>`
  line, daemon 1.6.0, or STATUS; UNPLUGGED counts) or the CONF socket is down, the client stays 10 s, then it is
  closed and new clients are refused (accepted and closed) until READY, which admits them again at once.

# 0.6.4
- `power` takes 0..22 (was 0..20). The TNC sends it in every SET and the daemon checks it against the radio,
  so the TNC's own bound only stopped a valid 21 or 22 (an SX1262 Meshstick) at load ("Config load failed").

# 0.6.3
- The CONF line buffer holds 512 bytes (was 256), at least the daemon's 512-byte reply bound. LoRaHAM
  daemon 1.2.0's `STATUS` line is 283 characters; it was dropped as over-long, no `STATUS` was
  ever parsed, and the bridge queued every packet without transmitting it. 512 is the daemon's own reply
  bound, so the bridge can never again be shorter than what the daemon may send.

# 0.6.2
- No TX frequency shift when `rx_freq` and `tx_freq` are equal, which is the current LHPC default
  on both bands (this TNC's own defaults remain the 433.775/433.900 split). The shift exists for split-frequency APRS; with the two equal it was a round trip
  back to the frequency the radio was already on, and not a free one — each config line carries
  `MODE=LORA`, so the daemon performs a full chip re-init rather than a `setFrequency()`. That was
  two re-inits plus `tx_settle_ms` per packet, with the receiver down across all of it. The guard
  is stateless and sits inside the RX restore, so all five of its callers agree; split operation
  with differing frequencies is unchanged.

# 0.6.1
- RF log: a confirmed transmission is logged before the RX-frequency restore, so a
  failed restore no longer loses the `ok` line (both the TX_RESULT and the legacy path).

# 0.6.0
- RF log: `--rflog on|off --rflog-path <absolute>` (config keys `rf_log`,
  `rf_log_path`) appends one line per frame the radio received (RSSI/SNR from
  the framed header, before the KISS-client gate) or sent — `ok` after the
  daemon's `TX_RESULT`/confirmation, `unconfirmed` after a complete write whose
  confirmation was lost; nothing for a suppressed, dropped or refused send. The
  TNC2 text is recovered from the packet itself. Copy-truncate at 5 MB to
  `<path>.1`, same inode. `on` without a path refuses to start.

# 0.5.0
- Add `--bind` source-IP allow-list (IPv4/CIDR, default 127.0.0.1). Only matching
  peers may connect; the listen address is derived from it; rejected peers are
  logged. Config key `bind`.
- Hardening: reject an empty CIDR prefix (`--bind x/` no longer means allow-all);
  validate AX.25 callsign charset on decode (no TNC2 delimiter injection);
  accept() backs off on fd exhaustion; LoRaHAM data socket set non-blocking;
  64-bit millisecond timestamps (no 32-bit wrap); SIGINT/SIGTERM via sigaction;
  bounded main-loop select timeout; production build flags (-O2, _FORTIFY_SOURCE,
  stack protector, PIE/RELRO/BIND_NOW).
- Fix: AX.25 bit 7 is position-dependent — the command/response bit on dst/src, the
  has-been-repeated bit only on path addresses. Frames from conforming senders
  (Dire Wolf, aprx, graywolf) set the command bit on the destination, which was
  rendered as a bogus "DST*" in the TNC2 line and transmitted; the destination star
  is gone from RF and APRS-IS output. Encoding now always emits the UI command pair
  (dst C=1, src C=0) instead of mapping the dst/src repeated flags onto the wire.
- Fix: a rejected KISS/TCP peer no longer blocks the bridge; the listen socket is non-blocking and rejected peers return to the main loop
- Fix: framed DATA decoder state is owned by the data socket; KISS client connect/disconnect no longer desyncs the daemon stream, and daemon RX is decoded (and counted as drops) while no client is connected
- Fix: framed decode errors reconnect the data socket to resync the stream
- Fix: restore RX frequency when TX_RESULT confirmation times out
- Fix: honor the attached `-cFILE` config argument form
- Logging: line-buffered stdout (timely under systemd); per-packet log lines now require --verbose
- Cleanup: remove dead pre-framed RX state; monotonic stats scheduling; stricter KISS/AX.25/CONF edge-case parsing

# 0.4.0
- Add v111 TX_RESULT lifecycle with KISS client recovery.
- Rely on loraham_daemon 110+ (managed TX_RESULT confirmation needs 111+; 110 uses CONF fallback)

# 0.3.0
- Add CAD status counters to stats output and set default stats interval to 900s
- Remove deprecated bridge-side CAD configuration options
- Drop malformed KISS frames until the next frame delimiter
- Rely on daemon 110 CAD gate; bridge-side CAD wait options are no-ops
- Require loraham_daemon 110 framed RX metadata layout
- Strip daemon RX RSSI/SNR metadata before KISS output
- Add functional tests for daemon 110 framed RX packets

# 0.2.0
- Updated, after refactoring loraham_daemon to 109a. *This breaks comatibility to loraham_daemon < 109*
- Use framed DATA sockets
- TX Queue and delayed sending on TX=1 or CAD=1
- Use persistent CONF socket

# 0.1.0
- Initial Version, developed for loraham_daemon 108
- KISS/TCP server for APRS clients
- AX.25 / TNC2 / KISS frame handling
- LoRaHAM daemon socket integration
- CLI and config file support
- example configuration
- build and test helper scripts
- serial KISS forwarding  `start-serial-kiss.sh`
- README with usage notes
