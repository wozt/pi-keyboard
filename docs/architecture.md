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
  (NKRO kbd + consumer + mouse composite), LED back-channel,
  single-slot bootloader. Its *native* radio transports are abandoned — cyw43 RF
  freezes are not recoverable by watchdog (history/phase-0004-progress).
  Core1 additionally runs btstack for the `bt-pico` BLE path.
- **Zero 2 W = all intelligence.** evdev capture/grab, routing,
  multi-PC, failover, all wireless transports, web UI, updater.

## Transports

| Transport | Path | Status | Notes |
|---|---|---|---|
| `usb-pico` | UART→Pico→USB | functional | 1 ms poll floor; IRQ uart rx, deltas accumulated (never lost) |
| `udp-zero` | Wi-Fi UDP :7210 | functional | PK02 full-state frames, idempotent |
| `bt-zero` | pkbt ↔ BlueZ peripheral | functional | HOGP @7.5 ms conn interval, unbatched notifies; needs `ExchangeMTU=513` + patched PC bluetoothd (`pc/bluez/`) |
| `bt-pico` | UART→core1 btstack | functional | HOGP, bonds are RAM-only |
| `usbip-virt` | configfs gadget→VUDC→usbipd | functional (bench) | real USB device on the PC (`docs/usbip.md`) |
| `usbip-real` | `usbip bind` whole device | functional (bench) | exclusivity rules in patchbay |

Failover policy: automatic promotion only between `usb`/`udp`; `bt` and
`usbip` are reachable by explicit selection (PCTR / Pause+N) and never
auto-promoted.

## Latency engineering

The input path is kept at its physical floors; each layer was measured
and hardened:

- **Zero daemon** — `SCHED_FIFO` prio 50 (systemd unit), so housekeeping
  (web polls, graph rebuilds, health evals) can never preempt the
  evdev→UART loop. The USB sysfs inventory is cached and only rebuilt
  on hotplug/mutations/30 s staleness — it used to cost ~2.3 ms per
  recompile and per dashboard poll. `TIMED` instrumentation logs any
  loop section >2 ms to the journal (`pkdaemon: stall …`).
- **Zero SoC** — `arm_freq=1300` + `over_voltage=4` in
  `/boot/firmware/config.txt` (Zero 2 W, quad A53).
- **Zero USB host (dwc_otg)** — `dwc_otg.nak_holdoff=1` on the kernel
  cmdline (installed by `tools/deploy/install-tuning-zero.sh`, also
  applied live via sysfs). The default holdoff of 8 frames made the
  controller wait ~8 ms before re-polling a NAK'd interrupt endpoint,
  halving the effective rate of FS receivers behind the HS hub
  (measured: receiver motion reports 32 Hz → 59 Hz, doubled intervals
  eliminated).
- **UART link** — 2 Mbaud; pico RX is IRQ-driven into a 2 KiB ring
  (`pk_uart.c`) so the 32-byte hardware FIFO can never overflow during
  loop stalls (was the source of `rx_errors`/lost deltas).
- **Pico firmware** — 240 MHz (`vreg 1.20 V`); relative mouse deltas are
  accumulated and chunked at ±127 per report — nothing is ever dropped.
  Mouse emits first when several HID kinds are dirty on the same poll.
- **USB gadget** — `bInterval=1` (1 ms floor) on keyboard/mouse/consumer;
  gamepads poll at 4 ms so the hub TT can't dilute the mouse.
- **BLE** — PC pushes `lecup` for 7.5 ms interval (BLE floor) and no
  longer advertises `NFY_MULTI`, so server notifications are sent
  immediately instead of being batched for 10 ms (`pc/bluez/` patches:
  hog-lib multi-notify demux + input queue + retry on transient GATT
  errors).

Floors: USB FS frame = 1 ms; BLE conn interval min = 7.5 ms. The
end-to-end path adds <3 ms worst case on top of the source device's
own report rate.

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
  update + telemetry + HID reports + LED back-channel + `BT_HID`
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

- Pico: single `pi-keyboard-app` partition + UART bootloader (vector-table
  jump to `0x10000`), `pkflash`/`pi-keyboard-flash`,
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
