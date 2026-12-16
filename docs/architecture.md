# pi-keyboard — architecture

## The system

```text
physical kbd/mouse ──evdev──> pkdaemon (Zero 2 W, C epoll)
                                │  Pause modifier + shortcut engine
                                │  patchbay graph (declarative) → router (runtime)
                                ├─usb-pico──> UART 2 Mbaud ──> Pico 2 W ──USB HID──> PC
                                ├─udp-zero──────── UDP v2 ──> pkrecv (uinput) ──> PC
                                ├─bt-zero──── pkbt (BlueZ GATT) ──HOGP notify──> PC
                                ├─bt-pico──> UART → Pico core1 (btstack) ──HOGP──> PC
                                └─usbip──── gadget VUDC / usbip-host bind ──TCP──> PC

control: pkweb (HTTPS:Caddy→pkweb:8080) + control.sock;
PC side: pk-agent (pairing/attach healer) + pkrecv
```

- **Pico 2 W = wired USB HID bridge only.** UART in, USB HID out
  (NKRO kbd + consumer + mouse composite), LED back-channel, A/B
  bootloader. Its *native* radio transports are abandoned — cyw43 RF
  freezes are not recoverable by watchdog (history/phase-0004-progress).
  Core1 additionally runs btstack for the `bt-pico` BLE path.
- **Zero 2 W = all intelligence.** evdev capture/grab, routing,
  multi-PC, failover, all wireless transports, web UI, updater.

## Transports

| Transport | Path | Status | Notes |
|---|---|---|---|
| `usb-pico` | UART→Pico→USB | production | ~1.5–2 ms end-to-end median |
| `udp-zero` | Wi-Fi UDP :7210 | production | PK02 full-state frames, idempotent |
| `bt-zero` | pkbt ↔ BlueZ peripheral | production | HOGP, needs `ExchangeMTU=513` + patched PC bluetoothd (`pc/bluez/`) |
| `bt-pico` | UART→core1 btstack | production | HOGP, bonds are RAM-only |
| `usbip-virt` | configfs gadget→VUDC→usbipd | validated bench | real USB device on the PC (`docs/usbip.md`) |
| `usbip-real` | `usbip bind` whole device | validated bench | exclusivity rules in patchbay |

Failover policy: automatic promotion only between `usb`/`udp`; `bt` and
`usbip` are reachable by explicit selection (PCTR / Pause+N) and never
auto-promoted.

## Routing model

Two layers, deliberately separate:

- **Patchbay graph** (`common/patchbay/`) — declarative truth: devices,
  HID functions, aggregators, PCs, `pklink`s validated by
  `pkm_link_validate` (transport matrix, USB/IP exclusivity,
  anti-duplicate, storage/hub guards). See `docs/patchbay.md`.
- **pkrouter** — runtime engine: per-emission target list from
  config + observed link health. `legacy-hid` is its projection of the
  old modes; what is drawn in the UI is never presented as active
  unless the runtime really flows.

Solicitation gating: nothing connects without the daemon soliciting the
link. A de-solicited peer is `Blocked` in BlueZ (pk-agent) — bond files
stay, re-solicit reuses them. `bt` links must pin a host MAC.

PC identity: `pc { id, name, usb_owner, endpoints[], broadcast }` —
explicit config, never guessed. Switch = neutralize old path →
re-emit full state on new path (relative mouse: buttons only).

## Protocols

- **UART Zero↔Pico**: COBS+CRC32 frames (`common/protocol/`), 2 Mbaud,
  A/B update + telemetry + HID reports + LED back-channel + `BT_HID`
  reports for core1.
- **UDP v2** (`PK02`, port 7210): seq + full-state payloads; receiver
  tolerates reordering, releases all after 1 s silence.
- **BLE HOGP**: composite report map `common/hid/pk_composite_desc.h`
  (940 B, ids 1 kbd / 2 consumer / 3 mouse / 4–11 gamepads + LED out).
  See `docs/ble-hogp.md`.
- **Control socket** `/run/pi-keyboard/control.sock`: `STATUS`,
  `PCTR <transport>` (= Pause+N), `PCSELECT`, `PCLIST`, `RELEASEALL`,
  `RESYNC`…

## Security

See `docs/security.md`: WireGuard overlay `pk0` (10.77.0.x), HTTPS via
Caddy+local CA, BLE = Just Works SC + solicitation gates + pair window
(unauthenticated vs MITM at first pairing — documented limit).

## Update & recovery

- Pico: A/B partitions + UART bootloader, `pkflash`/`pi-keyboard-flash`,
  hash-verified images (bootrom refuses unhashed), anti-loop counter.
- Zero: systemd units; `pk-usb-recovery` rebinds flaky probes at boot.
- PC: `pk-agent` self-heals dead hog attaches (~2 s) and stale bonds.

## Where things live

| Tree | Role |
|---|---|
| `common/` | protocol, patchbay model, HID descriptors, sha256 |
| `pico/` | firmware + bootloader + partitions |
| `zero/` | pkdaemon, pkrouter, pkbt, pkrecv, pkflash, pkweb, security |
| `pc/` | pk-agent (pairing/healer), patched bluez (`pc/bluez/`) |
| `tools/` | build/flash/install scripts |
| `tests/` | unit tests (protocol, router, patchbay, pkrecv core) |
