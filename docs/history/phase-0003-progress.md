> _Historical document — kept for context. Current state: `docs/architecture.md`._

# Phase 0003 — progress

## Architecture: all the project's native code is C

Final decision (architectural reframing): no Python in the
project. The web backend and the firmware updater were ported to C,
validated on hardware, then the Python components removed.

| Component | Language | Role |
|---|---|---|
| `zero/daemon/pkdaemon.c` | C | evdev capture, routing, Pause shortcuts, UDP, UART |
| `zero/receiver/pkrecv.c` | C | UDP receiver on the target PC (uinput) |
| `zero/updater/pkflash.c` | C | Pico firmware update over UART (A/B) |
| `zero/web/pkweb.c` | C | HTTP server + JSON API + static files |
| `zero/web/static/` | HTML/CSS/JS | frontend (allowed) |
| `common/protocol/` | C | shared COBS+CRC32 frames |
| `common/sha256/` | C | hash for updater and web auth |
| `*.sh` scripts | shell | build/install only |

## Installation (system paths, no more /home/<user> hardcoding)

- `/usr/local/bin/pkweb`, `/usr/local/bin/pkflash`,
  `/usr/local/bin/pi-keyboard-flash` (shell wrapper),
  `/usr/local/bin/pkweb-firmware-update` (stop/flash/start daemon)
- `/usr/local/share/pi-keyboard/web/`: static files
- `/etc/pi-keyboard/pkdaemon.conf`: persisted configuration
- `/etc/pi-keyboard/web-password`: sha256 of the admin password
  (`changeme` default when absent, forced change at first login)
- on-device build: `bash tools/build/build-zero.sh`
- install: `sudo bash zero/web/install-web.sh` and
  `sudo bash zero/updater/install-updater.sh`

## Web interface — validated on the Zero (C backend)

- Login page, bearer auth on **all** `/api` routes (401 without auth)
- Forced password change if `changeme` detected
  (current/new/confirmation, logout after change)
- Real-time dashboard (2.5 s), modes, configurable shortcuts,
  devices, network/UDP, maintenance (logs, daemon restart,
  Pico firmware flash with live progress)
- Curl tests validated against the real daemon: login, auth-check, status
  (real counters), config GET/POST, mode, logs, update-status,
  firmware upload binary integrity (sha256 over 200 KiB of random data)

## C updater — validated by 2 real flashes

- Manual flash 0001-B → 0001-A, then flash **via the web interface**
  back to 0001-B, "UART firmware update verified" both times
- The wrapper stops pkdaemon during the flash and restarts it after
  (mode=both, inputs=4 automatically recovered)
- A/B safety preserved: only the inactive partition is erased
  (by the bootloader), sha256 verified end to end
- UART reliability fix: framing errors on the link (stray
  bytes) — IGNBRK/IGNPAR, retry x3 per request (idempotent),
  30 ms settle delay between transactions

## pkrecv — hardened

- Rejection of out-of-order/duplicated packets (NKRO reports carry
  the full state: an old packet would resurrect keys)
- Release watchdog fixed: full NKRO bitmap + mouse buttons
  (before: only byte 0 was watched)
- Periodic diagnostics (counters only): packets, errors,
  sequence gaps, reordered, watchdog releases
- Tested: survives malformed packets (basic fuzz)

## Pause/Attn key — complete

- pause+1/2/3 modes, pause+0 cycle (configurable, persisted)
- Auto-release after 2 s without event (keyboards with no release)
- unconditional release_all on switches (keyboard/consumer/mouse)
- Validated live: no key leakage, mode_switches counted

## Remaining work (honest status)

- Systematic hardware tests from section 8 of the spec
  (switch while typing, UART/network disconnection, etc.)
- Pico 2 W native Wi-Fi and Bluetooth HID: not started
- pkrecv stats only print during idle periods
  (intended behavior, to document for the user)
- UART-dead-after-pkill mystery: worked around by updater-side retries,
  firmware root cause unresolved
