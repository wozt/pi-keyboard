> _Historical document — kept for context. Current state: `docs/architecture.md`._

# Phase 0003 audit — state of the art (12/12/2025)

## Done and validated on hardware
- Full wired NKRO keyboard path (128-usage bitmap) + consumer + caps/num
  LEDs (PC->Pico->UART->daemon->keyboard chain, O_RDWR).
- Wired forwarded mouse (USB composite 3 HID interfaces on the Pico).
- Keyboard/mouse hotplug (inotify), vc4-hdmi/pico-keyboard/pkrecv filtering.
- Full boot persistence: pkdaemon.service + pk-usb-recovery.service
  (Logitech rebind, validated on 2 real reboots), hotplug picks up late devices.
- Measured latency: end-to-end median ~1.5-2ms (instrumented segments).
- Pause key intercepted, never forwarded, pause+1/2/3 combos (modes),
  top-row+keypad digits, no combo-key leakage.
- UDP transport via Zero VALIDATED in pure wireless mode: keyboard+mouse,
  pkrecv uinput on PC (persistent systemd service).
- A/B firmware update over UART, flash lockout fixed, watchdog active.

## Partially implemented
- pause+0 cycle: spec requested, not yet implemented (sc_cycle exists
  in config but combo empty by default).
- Shortcuts: no per-shortcut enable/disable,
  no custom actions beyond modes.
- Pause edge cases: no handling of keyboards without a release event,
  special sequences unhandled (none observed on the Evision).
- Modes: switching exists, release_all on mode change,
  but wireless doesn't explicitly release the wired output and vice versa
  (release_all covers both, to verify).
- pkrecv: works, no automated tests, summary network diagnostics.
- Doc/code inconsistency: README probably behind on mouse/UDP/Pause.

## Missing
- Web interface (zero/web doesn't exist) — top priority of the spec.
- UDP via Pico WiFi, Bluetooth HID, USB/IP.
- Auth protection on admin actions.
- Pico update from the web interface.
- Section 8 automated tests.

## Constraints recalled
No keystroke logging, no telemetry, low CPU/RAM,
don't degrade the UART/USB path, declare nothing validated without a real test.
