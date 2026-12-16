> _Historical document — kept for context. Current state: `docs/architecture.md`._

# Phase 0004 — progress

State at commit `eb96c66` (main branch).

## 0004-A — routing engine (commit `10f5181`)

| Element | State |
|---|---|
| pkrouter: PC/transports, single PC + broadcast, failover, hysteresis, anti-duplicate | Implemented, automatically tested (44/44 x86) |
| Automatic existing-config migration | Tested on hardware (production) |
| Neutralization of old transports on switch | Implemented |
| API PCLIST/PCADD/PCDEL/PCRENAME/PCSUBPRIO/PCENABLE/PCUDPADD/PCBTADD/PCUSB/PCBROADCAST/ROUTEMODE/PCACTIVE | Implemented, exercised on production |

## 0004-B — UDP robustness + multi-PC + companion + web (commit `a5f5dd9`)

| Element | State |
|---|---|
| UDP v2 protocol (emitter + persisted monotone generation), v1 compat | Implemented, validated end-to-end automated |
| pkrecv: testable multi-emitter core, per-type sequences, mouse dedup (non-idempotent relative movements) | 29/29 tests x86, validated end-to-end |
| Lightweight reception acks + endpoint health (proven/degraded) | Implemented, `proven` observed in production |
| Backend abstraction (USB/UDP implemented, BT/USBIP explicitly unavailable) | Implemented |
| UDP broadcast discovery | Implemented |
| Full GTK3 companion (discovery, status, service control, Zero HTTP API) | Compiled, not deployed on user PC |
| "PC & Routing" web page | Implemented, JS syntax validated |
| Persistent PC identities | Basic (name) — to strengthen |

## 0004-C — Bluetooth HID Zero — validated on real hardware (commits `eb96c66`+)

Real tests on Debian 13 PC (TP-Link USB adapter, BlueZ 5.82):

| Element | Result |
|---|---|
| Discovery from the PC | ✅ pi-keyboard visible in BR/EDR |
| Pairing | ✅ Pairing successful, Bonded |
| SDP registration | ✅ Human Interface Device 0x1124 published, kvmd structure |
| HID connection | ✅ control+interrupt channels |
| Linux input devices | ✅ "pi-keyboard Keyboard" + "pi-keyboard Mouse" created by the host |
| Keyboard events | ✅ 12/12 Shift events received (uinput injection, multi-PC broadcast) |
| Mouse events | ✅ 215 relative events received |
| Reconnect after disconnect | ✅ a few seconds of renegotiation |
| Pause+B | wired (same machinery as the mode shortcuts validated in production); specific combo not keyboard-tested |
| Reverse LED | wired, not validated in real conditions |
| HID descriptor | a trailing null byte added by the bluez chain — cosmetic "unknown main item tag" kernel warning, no effect on events |

Major methodological correction: the alleged "radio coexistence" was
a test error — bluez discovery belongs to the client and stops
as soon as bluetoothctl quits. With a maintained session, discovery is
100% reliable.

Remaining robustness points to address (documented, non-blocking):

- filtering hosts by paired bdaddr on the L2CAP listeners
- incomplete connections (ctrl without intr) to purge by timeout
- profile re-registration if bluetoothd restarts while pkbt runs

## Web interface — deployed and verified (major fix)

Cause of the stale interface: the statics installed in
`/usr/local/share/pi-keyboard/web` were not refreshed on commits —
the repo was up to date, the installation was not. Fix: full
redeployment, `?v=` cache-busting, md5 verification of the served
`/app.js` (identical to the repo), browser visual validation of the
Dashboard and PC & Routing tabs with real data (live Bluetooth state:
`proven` connected host).

## GTK companion — validated on the PC

Launched as normal user (not root): real pkrecv status (active service,
received packets, tracked v2 emitter/generation, gaps/reordered/stale),
service controls, web interface access. Validation screenshot in
session history.
## BT security — hardening points to plan

- The L2CAP listeners currently accept any connection during the
  pairing window; outside the window the service stays connectable
  (reconnection of known hosts). Filtering by paired bdaddr and the
  BT_SECURITY options are to be added before real use.
- BlueZ's input plugin is excluded on the Zero (HID UUID conflict).

## Available automated tests

- `tests/unit/test_pkrouter`: 44/44
- `tests/unit/test_pkrecv_core`: 29/29
- uinput bench (`zero/diagnostics/pk_uinput_kbd`, `pk_uinput_mouse`) — automated injections, zero user solicitation

## 0004-C finalization — bluetooth hardening (validated on real bench)

**Host security**: address filtering in `pkbt` — only hosts
paired in bluez (Paired) are accepted outside the pairing window;
during the window, welcoming is explicit. Both L2CAP channels (control
psm 17, interrupt psm 19) must come from the same host — a different
host is refused even on reconnect, no silent replacement.
`BT_SECURITY_MEDIUM` (encryption) applied to listeners and channels.

**Incomplete connections**: the state reported to the router is only
"connected" when BOTH channels are established. A lone channel is a
partial connection, purged after 5 s (validated: `partial connection
expired` journal, never `host_connected` on a single channel). Losing
one channel no longer kills the other immediately — 5 s recovery
window.

**Bluez resilience**: `NameOwnerChanged` monitoring — after a
bluetoothd restart, automatic re-registration of agent and profile, with
verification by re-reading powered/connectable state (startup race
fixed — validated: `systemctl restart bluetooth` then clean
re-registration and PC reconnection). `AlreadyExists` treated as
success.

**Pause+B validated on the uinput bench**: Pause+B injection → pairing
window opened (`tests/bench/pk_combo.c`, local diag only).

## 0004-D — native pico wi-fi udp (DEAD END — abandoned path)

**Verdict (hardware validation)**: the pico's native radio path was
pushed to the end — wpa2 association, homemade minimal dhcp client
(discover→offer→request→ack, ip obtained), hand-built ethernet/udp tx
without lwip, `PK02` datagrams emitted — **but the hardware showed
unrecoverable deep freezes**: both cores locked without the armed
watchdog resetting (2 s), systematically correlated with real wi-fi
traffic (join, rx broadcast, tx bursts). Prime suspect: power
droop on cyw43439 tx current spikes (+5 v injected on vsys),
the chip freezes in a state where the watchdog can no longer
pull reset. No remaining software lead explained a freeze
surviving the watchdog (panics already converted to reboot via
`PICO_PANIC_FUNCTION`, `no_lwip_fail` stubs overridden, tx
reentrancy from the rx callback eliminated, paced ring draining).

**Decision**: the pico returns to being a pure usb bridge; all
wireless transports (udp, usbip, bluetooth) live on the zero. The code
is kept and compiled but made inert at compile-time by
`PK_WIFI_ENABLE 0` in `pk_wifi.h`: `enabled` stays forced to 0,
never any join/dhcp/rx/tx — the cyw43 now only serves the led (config
proven for months). Setting the define back to 1 reactivates the full
path if the power question is ever addressed.

**Reusable gains from the experiment**: firmware panics now reboot
cleanly (watchdog + post-mortem step in scratch), the driver's
`no_lwip_fail` stubs are properly overridden, and `pkflash` can capture
the bootloader window (bootsel-free recovery, used dozens of times
during the session).

**Architecture**: the lwIP+cyw43 stack lives entirely on core1
(arch_poll variant) — cyw43 spi blocks up to ~1 ms per transaction and
stays incompatible with core0's usb critical path, which only pushes
complete datagrams into a lock-free 64-slot spsc ring.

**Per-frame routing decided by the zero** — key design point: the
firmware does NOT retransmit what it receives for usb. The daemon sends
dedicated uart messages `PK_MSG_HID_UDP [type][slot][report]`; the
firmware packetizes into udp v2 (exact `PK02` format of pkrecv — no
receiver-side change) and emits towards the single destination
designated by the slot. Zero duplication by construction, even in
multi-pc broadcast.

**Identity**: emitter derived from the rp2350 board's unique id,
monotone session generation persisted in flash (dedicated sector
0x3e0000, incremented at boot, rewritten only on change — no wear).

**Daemon**: `udp-pico` backend implemented; destination table pushed
to the pico with shared deterministic slots; endpoint health = real
wi-fi link state (polled every 2 s, 10 s freshness required) — no
application acks on this transport for now (documented);
`PICOWIFI/PICOWIFICTRL/PICOWIFISTATUS/PCPICOUDP` commands; password
never logged or readable — persisted only in the pico's flash.

**Web**: pico wi-fi section in the network page (link state, ip, signal,
counters, provisioning, activation); real udp pico transport card;
`/api/picowifi` api. Deployed and md5-verified on the zero (v0004d1).

**Validation state**: path tested end-to-end on real hardware —
association, dhcp (`192.168.2.164` obtained), udp v2 emission received by
pkrecv. Abandoned for hardware instability (see verdict above).
Daemon redeployed without the experimental code, `udp-pico` endpoints
disabled, `pico_wifi_enabled=0` in `pkdaemon.conf`.

## Final reframing — pico = pure usb bridge (complete cleanup)

The experimental 0004-D code was **entirely removed** from the firmware
and daemon (not merely disabled):

- **Firmware**: `pk_wifi.c/h` deleted (wpa2 join, homemade dhcp client,
  ethernet/ipv4/udp stack, spsc ring, destination management,
  session generation, ssid/pass provisioning). Uart messages
  `PK_MSG_WIFI_CONFIG/CTRL/STATUS`, `PK_MSG_UDP_DESTS`, `PK_MSG_HID_UDP`
  removed from the protocol (ids 0x15-0x19 reclaimed for the HID
  sync messages — no legacy-firmware compat needed).
  The cyw43 stays initialized under `arch_none` for the onboard led only.
  Post-mortem diagnostics (boot/panic step in watchdog scratch)
  moved into `GET_STATS`, cyw43 rc exposed in `GET_STATUS`.
- **Daemon**: `udp-pico` backend, `PICOWIFI/PICOWIFICTRL/
  PICOWIFISTATUS/PCPICOUDP` commands, config/destination push, assigned
  generation, wi-fi-link health — all removed. The `pcpicoudp` and
  `pico_wifi_*` conf keys are silently ignored (gentle migration
  of old configurations). Pico telemetry added
  (periodic `GET_VERSION`/`GET_STATUS`) for the web card.
- **Router**: `PKRT_UDP_PICO`/`PKRT_BT_PICO` types removed —
  usb + udp-zero + usbip + bt-zero remain, all emitted by the zero.
- **Web**: pico wi-fi section, provisioning and udp-pico card removed;
  new "Pico 2 W — wired USB HID bridge" card (uart, firmware,
  uptime, usb state, led). Cache-busting `v=0004r1`.
- **Abandoned phases**: 0004-D (pico udp), 0004-E (pico bluetooth),
  0004-G (pico usb/ip). **Next step: 0004-F — usb/ip on the
  zero 2 w**, never on the pico.

## Bootloader build — root cause and fix (Dec 13)

**Exact error**: `ERROR: Could not parse family ID from cyw43-firmware:
cyw43-firmware is not a valid family ID` — emitted at the post-build
`picotool partition create` step of `pk_bootloader`.

**Cause**: the manually configured `pico/build/` directory pinned
`PICOTOOL_EXECUTABLE=/usr/bin/picotool` (system v2.1.1). The
`cyw43-firmware` uf2 family (cyw43 blob in dedicated flash partition)
is only recognized since picotool 2.2.0 — both the
`pico/partition/main.json` JSON and the SDK's `<target>_wifi_firmware`
UF2s require it. No code regression: the canonical path
`tools/build/build-pico.sh` pins picotool 2.3.1 and has always worked.

**The wifi partition stays required**: the bootloader's led depends on
the cyw43 blob (~230 KiB) which doesn't fit in the 64 KiB
unpartitioned space — `pico_use_wifi_firmware_partition(pk_bootloader)`
is kept. Firmware images embed their blob (self-contained).

**Fixes**:
- Configure-time guard in `pico/CMakeLists.txt`: picotool < 2.2.0
  → explicit `FATAL_ERROR` at configure instead of a cryptic end-of-build
  failure. Verified: 2.1.1 rejects, 2.3.1 passes.
- `pico/build/` reconfigured with picotool 2.3.1; `pk_bootloader` and
  all artifacts build.
- New CI job `.github/workflows/build.yml`: deps pinned via
  `install-deps-debian.sh` (SDK 2.3.1 tag, picotool 2.3.1 + sha256),
  `CLEAN_BUILD=1 build-pico.sh`, explicit check of the 9 artifacts,
  `picotool info -a` on the images, zero build + protocol test,
  artifact upload. Real failure if a target is missing.

**A/B checks (static, off-hardware)**: `picotool info -a`
on `pk_bootloader_full.uf2` — singleton partition table, verified
hash: app-a `0x10000→0x190000`, app-b `0x190000→0x310000` (linked),
wifi-a `0x310000→0x350000` (id `0x776966696669726d`), wifi-b
`0x350000→0x390000` (linked) — layout unchanged, compatible with
deployed devices and pkflash. Firmware a=1.0 / b=1.4+tbyb.

**Tools**: SDK 2.3.1, picotool 2.3.1, TinyUSB 86ad6e56c,
cyw43-driver 055d642, arm-none-eabi-gcc 14.2.1, cmake 3.31.6,
ninja 1.12.1.

**Reproduction**: `cmake -S pico -B build-x -DPICOTOOL_EXECUTABLE=/usr/bin/picotool`
→ clean refusal at configure; `CLEAN_BUILD=1 ./tools/build/build-pico.sh`
→ full build (bootloader 71K uf2, wifi firmware 455K uf2, firmwares
264K bin / 527K uf2 each).

**Remaining risk**: other manual build-dir configurations outside
`tools/build/` can still pick wrong tools — the guard covers
picotool; SDK/toolchain remain under operator vigilance.
