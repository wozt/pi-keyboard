> _Historical document — kept for context. Current state: `docs/architecture.md`._

# Phase 0004 — multi-PC / multi-transport architecture

## Definitive architectural decision (reframing)

**Pico 2 W = physical USB HID bridge only.** Receives HID
reports over UART, emits USB HID to the PC (NKRO, mouse, consumer
control), LED state return, A/B bootloader, diagnostics. No
network operations: the pico's native transports (wi-fi UDP 0004-D,
bluetooth 0004-E, USB/IP 0004-G) are abandoned — the CYW43's native
wi-fi produced hardware freezes unrecoverable by the watchdog,
incompatible with a production keyboard (cf. phase-0004-progress).

**Zero 2 W = all the intelligence.** evdev capture, routing, multi-PC,
priorities/failover/hysteresis, wi-fi UDP transports, Bluetooth HID and
USB/IP (to develop), web interface, UART communication with the pico.

## Feature matrix (audit at the start of 0004-A)

| Feature | Real state |
|---|---|
| USB chain: devices → Zero → UART → Pico → PC HID | Validated in production |
| UDP Zero → pkrecv | Validated in production |
| USB-priority routing + UDP fallback (both mode) | Validated (e09d2fc) |
| LED sync: startup query + event-driven | Validated (e09d2fc) |
| Pause+0/1/2/3 shortcuts | Implemented, validated |
| Keyboard/mouse hotplug | Implemented |
| C web interface (auth, config, flash, logs) | Validated in production |
| C UART A/B updater | Validated by real flashes |
| pkrecv duplicate-tolerant | Validated (a7e4cce) |
| UDP from the Pico (RP2350 Wi-Fi) | Missing |
| Bluetooth HID Zero | pkbt service implemented, data path validated on bench (raw L2CAP, correct NKRO reports); real host pairing not validated (bench tooling); Pico Bluetooth absent |
| USB/IP | Missing |
| Multi-PC / persistent identities | Missing — in progress in 0004-A |
| UART renegotiation after Pico reset | Missing — documented weakness (incident-0001) |
| tests/unit, tests/integration, tests/hardware | Empty directories — only test_pk_protocol exists |

## Model

### Receiver (PC)

```
pc {
  id          unique persistent identifier (config)
  name        displayable name
  usb_owner   true if the physical USB path (Pico) leads to this PC
  endpoints[] reachable transports: udp_zero (host:port), bt_zero,
              usbip…  — all emitted by the zero (pico transports: dead end)
  broadcast   participates in multi-PC broadcast mode
}
```

A transport is not a PC. A PC can be reached by several
transports; identity is explicitly configured, never guessed.

### Transport states

disabled, available, pending, connecting, connected, active, fallback,
degraded, error. The engine never marks "connected" on the sole
basis of a local write: state reflects proofs (received frames,
acknowledgements) when they exist, otherwise "available/best-effort".

### Routing engine (pkrouter)

Inputs: configuration (pcs, endpoints, priorities), observed transport
health, routing mode. Output: for each emission, the list of
effective targets (pc, transport) — at most one per PC, never a
logical duplicate.

- Single mode: one active PC, selected by config/shortcut/API.
- Broadcast mode: every PC flagged broadcast receives a copy, via its
  best healthy transport.
- Per-PC priority: automatic failover picks usb > udp only; bt and
  usbip stay usable via explicit manual selection (PCTR/shortcuts)
  but are never chosen nor promoted by the failover logic.
- Hysteresis on preferred-transport return: configurable stability
  delay (default 3 s) before promotion, atomic transitions.

### Compatibility

The pre-0004 configuration (wired/wireless/both mode + udp_target) is
translated at load into a single "default" PC owning the USB
path and the UDP endpoints, in single mode: behavior strictly
identical, including the USB→UDP fallback of e09d2fc.

### HID synchronization on switches

Transport or active PC change:
1. release/neutralization on the old path (full NKRO state = re-emission
   of the empty state)
2. re-emission of the current state on the new path
3. relative mouse: never replayed — only buttons are resynced
4. locks (caps/num): no event re-generation, LED state resynced
   by the next host frame

## Separation of decisions

The Zero's daemon is the sole arbiter. The Pico remains a driven
transport engine: it never decides the receiver.
