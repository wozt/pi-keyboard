> _Historical document — kept for context. Current state: `docs/architecture.md`._

# Phase 0002 architecture

## Overview

```
physical keyboard ──evdev──> pkdaemon (Zero, C, epoll)
                              │  1. shortcuts (consumed, never forwarded)
                              │  2. routing by mode: wired / wireless / both
                              ├──wired──> UART 2Mbaud ──> Pico ──USB HID──> PC
                              ├──udp-zero──────────────UDP/IP──> pkrecv ──uinput──> remote host
                              └──(via Pico)──> UART ──> Pico ──WiFi UDP or BT HID──> receiver

control: web interface (Zero) <──unix socket──> pkdaemon; config persisted to file
```

## Modes

- `wired`: UART→USB only.
- `wireless`: wireless transport(s) only (the Pico does not emit USB).
- `both`: wired + wireless simultaneously.

Immediate switch via control socket or shortcut. On every switch:
release all keys on all outputs before enabling the new routing
(avoids stuck keys).

## Wireless transports (independently enabled)

| transport | path | receiver | status |
|---|---|---|---|
| `udp-zero` | daemon → direct UDP | `pkrecv` (uinput) on Linux host | implemented first |
| `udp-pico` | daemon → UART → Pico core1/CYW43/lwIP → UDP | `pkrecv` | ~~next~~ abandoned (dead end, cf. phase-0004) |
| `bt-hid`   | daemon → UART → Pico BTstack HID device | native Bluetooth host | ~~next~~ replaced by bt-hid zero |
| `usbip`    | USB/IP export on the Pico's host PC | remote usbip-vhci host | scripts + doc |

Absolute constraint: no wireless transport may slow down the wired
path. The daemon's UDP sends are non-blocking (SOCK_DGRAM + O_NONBLOCK,
drops counted). On the Pico, WiFi/BT runs on core1; core0 keeps UART+USB.

## Radio protocol (UDP, port 7210)

binary packet: magic 'PK01' (2) | type (1) | seq (2 LE) | payload
- type 1 = keyboard report (8 bytes identical to the HID boot report)
- type 2 = consumer report (2 bytes LE)
- type 3 = release all
Packet loss => possible inconsistent state: the daemon sends the full
state on every event (idempotent), and pkrecv applies the last received
state. Receiver-side watchdog: if silence > 1000 ms with active keys,
release everything.

## Extended UART protocol (daemon → Pico)

New frames: PK_MSG_SET_OUTPUTS (usb/wifi/bt bitmap + target IP/port),
PK_MSG_GET_OUTPUTS. HID reports stay the same; the Pico routes them
according to its active outputs.

## Shortcuts

Config format: list of `MOD+MOD+KEY` combinations -> action
(`mode-wired`, `mode-wireless`, `mode-both`, `mode-cycle`, `none`).
Default: CTRL+ALT+1/2/3/0. Detection in the daemon before routing; the
combination and its releases are never forwarded. Persisted in
`/etc/pi-keyboard/config.ini`. Disableable (`none`).

## Web interface

Lightweight Python service (`zero/web/`) on the Zero, port 8080, no
heavy framework (http.server): no dependencies, off the critical path.
Talks to pkdaemon over unix socket `/run/pi-keyboard/control.sock`.
Functions: active mode, mode change, shortcut config, connection
states, versions (daemon, protocol, Pico firmware via GET_VERSION frame),
Pico UART update trigger with progress, latency
and error statistics. Never keystroke contents: counters/timing only.

## End-to-end latency measurement

Zero/PC clocks not synchronized to the µs: the honest measure segments:
1. evdev (kernel timestamp) → UART emission (daemon, already instrumented)
2. UART → USB transaction end (firmware counter, already measured)
3. HID_COMPLETE round trip (daemon)
PC segment (IN end → input event) bounded by the interrupt-IN nature
(transfer already complete at reception); documented, not measurable
without external hardware. Complementary validation: end-to-end uinput
test with PC capture and exact sequence comparison.
