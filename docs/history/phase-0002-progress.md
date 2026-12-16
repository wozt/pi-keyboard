> _Historical document — kept for context. Current state: `docs/architecture.md`._

# Phase 0002 progress status (session tracking file)

## Done and compiled, NOT YET TESTED on hardware

1. `zero/daemon/pkdaemon.c` v2: wired/wireless/both modes, immediate
   switch with release_all, configurable shortcuts (ctrl+alt+1/2/3 default,
   parse_combo supports ctrl/shift/alt/meta + letters/digits/f1-f12,
   disableable), unix control socket `/run/pi-keyboard/control.sock`
   (/tmp fallback) with STATUS/SETMODE/GETMODE/SET k=v/GETCONF/PING commands,
   persisted config `/etc/pi-keyboard/pkdaemon.conf` (./ fallback),
   non-blocking multi-target UDP output (PK01 radio format, port 7210),
   percentile statistics (256-sample roundtrip ring).
   COMPILED on the Zero (native gcc, minor warnings only).
   Binary on the Zero: pi-keyboard/zero/daemon/pkdaemon (built with
   `gcc -O2 -Wall -Wextra -o pkdaemon pkdaemon.c ../../common/protocol/src/pk_protocol.c -I../../common/protocol/include`)
2. `zero/receiver/pkrecv.c` + `pk_hid_to_linux.h`: UDP → uinput receiver
   for remote Linux host. COMPILED on x86 PC. Generated reverse table
   (deduplicated, consumer filtered). NEVER TESTED.
3. Full architecture in `docs/phase-0002-architecture.md`.

## Immediate next steps (in order)

1. rsync repo to Zero (done once already), rebuild pkdaemon.
2. Wired non-regression test: pk_uinput_kbd → pkdaemon → UART → Pico →
   PC capture (with protective EVIOCGRAB grab, proven phase-0001 method:
   python harness on /dev/input/eventX of the 2 interfaces).
   Check: modifiers, simultaneous presses, repeats, consumer,
   zero loss/duplicates/stuck keys.
3. udp-zero test: run pkrecv on the local PC (uinput), configure
   pkdaemon mode=both udp_target=192.168.2.x, verify injection.
4. Segmented end-to-end latency measurement (already instrumented in daemon).
5. Then: web UI (zero/web/), then udp-pico (WiFi core1/lwIP firmware),
   bt-hid (BTstack), usbip (scripts). Firmware: add PK_MSG_SET_OUTPUTS.
   [0004 note: the pico's native transports were abandoned —
   hardware dead end, see phase-0004-progress.md]
6. Physical keyboard validation with the user at the end.

## Known traps

- The physical keyboard on the Zero is named " USB Keyboard" (event2-4);
  the daemon's default match is "Evision" which is on the PC. Configure
  match in pkdaemon.conf or --match.
- Always EVIOCGRAB on the PC side during injection tests.
- The v2 daemon's release_all unconditionally emits on UART even in
  wireless mode at startup: check the logic (mode==MODE_WIRED forced in
  release_all for the exit case) — to reread.
- pkrecv target compile: any remote Linux host (test on the local PC
  first).

## Real keyboard validation (11/12/2025 evening) — VALIDATED

- Full daily typing through the chain (message typed by the user).
- All letters fixed (Linux scan order vs alphabetical HID bug).
- Long press: continuous repeat validated (100 ms heartbeat in the daemon).
- Multi-press: 128-key NKRO bitmap implemented end to end
  (custom descriptor, boot protocol conversion in firmware for BIOS).
- caps/num LEDs: full chain validated. PC sends output report to the
  pico-keyboard -> Pico forwards via UART (PK_MSG_HID_LED) -> daemon writes
  EV_LED into the physical keyboard. Key bug: the daemon opened devices
  O_RDONLY, LED writes failed silently (fixed to O_RDWR).
- Scroll lock: deliberately ignored. Proven by evtest that the Evision
  keyboard emits NO event for that key (hardware), and Linux/Wayland
  ignores scroll lock even with a direct keyboard.
- Hotplug validated in architecture (inotify), to test more deeply.
- Remaining limitation: the observed rollover limit depends on the
  physical keyboard's matrix, not on our chain (128-usage NKRO).

## DESIGN DECISION FOR THE REST (to implement)

**The Pause/Attn (Pause/Break) key is the "special key" replacing Fn.**
It must be TOTALLY bypassed: never forwarded to receivers,
it serves as a modifier key for system shortcuts
(Pause+1/2/3 for modes, etc.). The daemon must intercept it as a
special modifier in the shortcut engine. Linux KEY_PAUSE = 119,
HID usage 0x48. Careful: some keyboards emit Pause with a special
sequence (ctrl+numlock historically) — verify on evtest.

## Forwarded mouse — VALIDATED (11/12/2025 night)

- Architecture: USB composite device (NOT a hub — a hub can't be emulated
  device-side). 3 HID interfaces: NKRO keyboard, consumer, boot mouse.
- PK_MSG_HID_MOUSE (0x13): 4 bytes buttons/dx/dy/wheel, accumulated in
  chunks of 127 max per report.
- Bugs found during diagnosis:
  1. default match_cfg "Evision" rejected the Logitech -> default empty.
  2. vc4-hdmi (CEC) grabbed -> exclusion by "vc4" name.
  3. MAIN BUG: is_mouse classification tested ioctl(EVIOCGBIT)==0
     but the ioctl returns the copied byte count (>0) -> never true,
     mice were never recognized. Fixed to >0.
- Diagnosis by instrumentation: per-device counters in STATUS
  (inputN=name mouse= ev= rel=), wired_active, mouse_dirty.
- Half-firmware automated test: direct UART injection of mouse
  frames -> received on the PC (evtest event30). Then real mouse validated.
- Note: mouse AND keyboard simultaneously on the same UART channel,
  independent frames per type.

## Boot persistence (11/12/2025 night)

- systemd pkdaemon.service (zero/daemon/pkdaemon.service,
  install-service.sh): starts at boot, restarts on crash.
- UART enable_uart=1 already persistent, no conflicting serial console.
- The Pico is POWERED BY THE PC: a Zero reboot doesn't affect it.
  It stays USB-enumerated, resumes forwarding as soon as the daemon returns.

## USB recovery at boot (11/12/2025 night)

- Bug: the Logitech dongle (046d:c534) sometimes fails its driver probe at
  boot (error -71 EPROTO, USB enumeration timing) -> no input device.
- Fix: pk-usb-recovery.sh + oneshot service: detects the missing Logitech
  input node despite the dongle being present, unbind/rebind, 3 tries max.
- VALIDATED: the daemon's hotplug automatically grabs devices that
  appear late (proof: hotplug grabbed Logitech live).
- Reboot test #1: service OK, keyboard OK, mouse missing (probe fail) ->
  that was this bug. Manual rebind immediately recovered the mouse.

## Reboot test #2 — FULLY VALIDATED (11/12/2025 night)

Automatic sequence validated after a Zero reboot, zero intervention:
1. boot -> pkdaemon.service starts alone (systemd, Restart=always)
2. the Logitech dongle misses its probe again (kernel/USB timing bug)
3. pk-usb-recovery detects the absence, rebinds -> "recovered after attempt 1"
4. daemon's inotify hotplug grabs the mouse automatically
5. daemon renegotiates UART with the Pico (still powered by the PC)
6. full keyboard+mouse chain functional (mouse ev=795, rel=488)

-> The system is now COMPLETELY autonomous on reboot.

## End-to-end latency measurement (11/12/2025 night) — VALIDATED

Methodology: segments measured separately (no cross-machine clock
sync), summed.

- S1 Zero capture (kernel evdev timestamp CLOCK_MONOTONIC -> daemon):
  min 28us, p50 37us, p95 70us, p99 90us, max 138us (n=2366, reliable)
- S2+S3 UART transport + Pico processing + USB delivery (single firmware
  clock, UART-RX -> USB host transfer completion): ~1ms typical
- Median roundtrip 1.4ms, consistent.
- END-TO-END MEDIAN ESTIMATE: 1.5-2 ms = level of a real USB
  keyboard. VALIDATED by the user, active measurements disabled afterwards.
- Documented caveats: roundtrip distribution queues corrupted by
  unpaired completions (meaningless 100ms+ artifacts),
  fw max 20ms not investigated (probably similar artifact).
- Passive instrumentation kept in STATUS (kernel_evdev percentiles,
  per-device counters) - zero cost. ACK + stats polling disabled.

## Pause key as special modifier — VALIDATED (12/12/2025)

- KEY_PAUSE (119) totally intercepted by the daemon, never forwarded.
- Default shortcuts: pause+1 = wired, pause+2 = wireless, pause+3 =
  both. Configurable/persistent (daemon config + socket SET).
- Digits match the top row AND the keypad.
- The combo suppresses the trigger key + modifiers (no leakage),
  clean release_all on switch.
- Verified by raw evtest: the Evision does emit KEY_PAUSE (press/release/
  repeat) unlike scroll lock.
- Validated live: shortcuts=3, mode_switches=2, no trigger leakage.

## Wireless UDP transport via Zero — VALIDATED (12/12/2025)

- Path: keyboard/mouse USB -> Zero (daemon) -> WiFi UDP -> PC (pkrecv
  uinput). The Pico is NOT involved in this path.
- pkrecv (zero/receiver/pkrecv.c, compiled /usr/local/bin/pkrecv on PC):
  NKRO bitmap keyboard diff, consumer, mouse (buttons/dx/dy/wheel),
  release-all watchdog after 1s of silence, seq gap detection.
- Protocol: magic PK01 + type + seq16 + payload. Types: keyboard(17B),
  consumer(2B), release_all, mouse(4B buttons/dx/dy/wheel).
- Fixed bug: flush_reports spoiled the mouse by wired_active() alone,
  never emitted in wireless mode.
- Persisted daemon config: udp_enabled, udp_target=PC:7210, mode.
- Validated live by the user in pure wireless mode: keyboard + mouse.
- SECURITY NOTE/limits: no encryption or auth on UDP (trusted LAN),
  UDP = possible losses, the protocol tolerates via full states + release
  watchdog. WiFi latency to measure (vs wired 1.5-2ms).
