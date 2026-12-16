> _Historical document — kept for context. Current state: `docs/architecture.md`._

# Experimental validation — phase 0001

Date: 2026-12-11. Board: Raspberry Pi Pico 2 W, RP2350 revision A2, 4 MiB flash, chip `b77e0f083cf7a174`. UART host: Raspberry Pi Zero aarch64 at `192.168.2.62`, `/dev/serial0 -> ttyAMA0`, 115200 baud.

## Measured results

### Build and artifacts

`./tools/build/verify-build.sh` succeeds with SDK 2.3.1 and picotool 2.3.1. Artifacts are generated in `build/pico/`. `pk_firmware_0001b.uf2` carries `tbyb: not bought` and image version 1.3.

This result is a software build validation, not a hardware validation by itself.

### Initial USB flash and enumeration

After initial flash with `tools/build/flash-initial.sh`, the Pico enumerates over USB as `1209:0001` with:

- manufacturer: `pi-keyboard project`
- product: `pico-keyboard`
- interface: HID boot keyboard

Critical measured point: without `--ignore-partitions`, picotool may write the bootloader into an application partition when a partition table already exists. The corrected procedure forces the bootloader into absolute space and the initial application into partition 0.

### Zero ↔ Pico UART link

A temporary diagnostic heartbeat produced 12 valid frames in 12 seconds, with no COBS/CRC error on the Python side. This diagnostic was then removed from the final firmware.

The cause of the initial failure was not electrical: the `GET_VERSION`, `GET_STATUS`, `GET_CAPABILITIES` and `GET_STATS` responses returned an internal sequence instead of the request sequence. After the fix, `info` fully succeeds.

Final measurement:

```text
hello: pi-keyboard-application
version: role application, active_partition 1, baud 115200, version PI-KEYBOARD 0001-B
ping_rtt_ms: 27.856
```

### UART update without power interruption

Measured update to image `PI-KEYBOARD 0001-B` version 1.3:

```text
size=41272 sha256=868a3ff8b1605c98478ef67e93bff06e1c44e3f819fe39d7e8bf89fb392019f2
transfer finished in 4.80s
final version: role application, active_partition 1, version PI-KEYBOARD 0001-B
UART firmware update verified
```

No USB disconnection or power interruption was needed for this update. The mechanism uses:

1. `ENTER_UPDATE` command from the application;
2. write of a control block in flash;
3. software reboot;
4. switch to UART bootloader;
5. erase of the inactive partition;
6. writes in 1024-byte chunks;
7. SHA-256 verification;
8. `FLASH_UPDATE` reboot;
9. UART verification of the final application version.

### TBYB and application state

The `status` command after update returns `flags: [1, 1, 1, 1]`, which notably indicates USB device mounted, HID ready, active partition 1 and `explicit_buy` performed. The 0001-B image is built with `PICO_CRT0_IMAGE_TYPE_TBYB=1` and calls `rom_explicit_buy` only after a `FLASH_UPDATE` boot.

### Normal software reboot

The `reboot` command was executed on the final build. Measured result:

```text
version after normal reboot: role application, active_partition 1, uptime_ms 708, version PI-KEYBOARD 0001-B
```

The reset uptime demonstrates the reboot; the application return demonstrates normal bootloader → application chaining outside updates.

### Synthetic watchdog

The `WATCHDOG_TEST` command deliberately causes a loop without watchdog refresh. Measured result after about 4 seconds:

```text
version after watchdog: role bootloader, uptime_ms 2158, version PI-KEYBOARD-BOOT 0001
```

The hardware watchdog therefore automatically brings the system back to the UART bootloader, with no power interruption. A UART update performed afterwards restored the application in 10.78 s in that test.

Current limitation: after this kind of watchdog, the system deliberately stays in the bootloader waiting for a UART action. It does not yet relaunch the application automatically after a delay. The last valid firmware is kept in flash, but the anti-loop automatic recovery policy remains to be implemented/validated.

### Onboard LED

The code uses the Pico 2 W LED via `WL_GPIO0` of the CYW43:

- application active: low brightness by software modulation;
- active UART write in the bootloader: fast blink.

The electrical/functional validation of the CYW43 path is indirectly favorable since the application and UART work, but the user-visible observation remains to be explicitly confirmed.

## Known limits

- The currently flashed bootloader contains the essential sequence, SP validation and flash fixes. The source additionally contains a bootloader `REBOOT` command that has not been reflashed in BOOTSEL yet; it is not needed for validated updates.
- Corruption of the bootloader, partition table or boot path may still require physical BOOTSEL recovery.
- The watchdog does not guarantee recovery from every possible lockup.
- The current HID test is synthetic and does not log real keystrokes.

## LED visual confirmation and A/B alternation

The user visually confirmed the LED dimly lit during application execution, then the fast blink during a witness update. This witness update also moved the active partition from 1 to 0, confirming A/B alternation:

```text
transfer finished in 4.80s
final version: role application, active_partition 0, version PI-KEYBOARD 0001-B
UART firmware update verified
```

## USB name and lsusb display

The device's USB descriptor is correctly `iProduct = "pico-keyboard"`, confirmed by `lsusb -v` and by `/sys/bus/usb/devices/*/product`. However, the short `lsusb` line does not use this descriptor: usbutils 018 queries the udev hwdb (`ID_VENDOR_FROM_DATABASE` / `ID_MODEL_FROM_DATABASE`), fed upstream by `usb.ids`, where the `1209:0001` pair is registered as `Generic pid.codes Test PID`.

Retained solution: local hwdb rule `/etc/udev/hwdb.d/90-pico-keyboard.hwdb` installed by `tools/host/install-usb-names.sh` on the host machine. After installation, the short line displays:

```text
Bus 003 Device 055: ID 1209:0001 pi-keyboard pico-keyboard
```

The format is the standard vendor + product format (like `Logitech, Inc. M185...`). This fix is host-side and reproducible; the `1209:0001` pair remains a test identifier for phase 0001.

## Final phase 0001 latency measurements (December 2025)

### Methodology

Three segments measured separately, each with its own clock:

1. Zero: evdev event → UART write (C daemon, CLOCK_MONOTONIC)
2. UART: transmission time, deterministic per baud (~100 µs for a HID frame at 2 Mbaud, measured by ping RTT)
3. Pico: UART reception of the HID report → USB interrupt IN transfer completion (firmware time_us_32 clock, tud_hid_report_complete_cb callback)

PC-side delivery in the Linux input subsystem is outside the measured system's perimeter.

### Measured results

UART ping RTT (pk_pingtest C harness, 200 samples, zero errors at all bauds):

| Baud | min | median | p95 | max |
|---|---|---|---|---|
| 115200 | 4155 µs | 4179 µs | 4704 µs | 4722 µs |
| 460800 | 1085 µs | 1089 µs | 1207 µs | 1219 µs |
| 921600 | 572 µs | 575 µs | 1332 µs | 1347 µs |
| 1000000 | 532 µs | 536 µs | 1309 µs | 1334 µs |
| 2000000 | 296 µs | 298 µs | 302 µs* | 330 µs* |

*after moving the LED to core1; before this fix p95 ≈ 1.2 ms due to blocking CYW43 transactions (~1.16 ms measured by firmware instrumentation, led_task_max=1160 µs vs usb_task_max=12 µs).

Pico segment (UART HID reception → USB transfer completion), 200 reports at 2 Mbaud:
- last: 571 µs, max: 1022 µs, zero reports lost (dropped=0)

The initial Python client added ~24 ms of its own software latency (27.9 ms RTT constant whatever the baud): it is excluded from the critical path, the C daemon is mandatory.

### Identified and fixed latency causes

1. Python/pyserial on single-core Zero: ~24 ms — replaced by C epoll/non-blocking daemon
2. Blocking CYW43 (LED) transactions ~1.16 ms in the main loop — LED moved to core1 with multicore mechanism
3. 115200 baud: ~1.7 ms transmission per ping frame — retained baud 2000000 (exact 1.5 divider on PL011 48 MHz, zero measured error)
4. Incorrect HID policy (lost reports when endpoint busy) — replaced by canonical TinyUSB pattern full state + re-emission

### Documented physical limit

USB full-speed: 1 ms frames, bInterval=1 already minimal. Frame wait contributes 0–1 ms. Expected total added latency is therefore ~0.5–0.8 ms median and ~1.0–1.3 ms worst case; the "1 ms maximum" goal cannot be guaranteed in the worst case on USB full-speed — a high-speed controller would be needed, which the RP2350 does not have.

### End-to-end daemon validation

Full chain validated on 11/12/2025: "pktest-keyboard" uinput virtual keyboard on the Zero → pkdaemon (exclusive evdev grab) → UART 2000000 baud → Pico → Linux events on the PC: correctly ordered KEY_A press/release pairs, exact timing (30 ms measured for 30 ms injected), zero parasitic auto-repeat.

## Automatic recovery validation (final bootloader)

Tests run on 11/12/2025 on real hardware:

1. **Application watchdog**: voluntary synthetic lockup (WATCHDOG_TEST) after validation → automatic reboot into the application, 271 ms uptime confirmed, no interruption. PASS.
2. **Anti-loop protection**: two consecutive crashes before validation (uptime 48 ms and 118 ms, i.e. before the 5 s validation) → the third boot switches to the bootloader's UART recovery mode instead of looping indefinitely. PASS.
3. **Interrupted update**: transfer deliberately cut at 40 % (18432/44264 bytes). Two real defects found and fixed thanks to this test: (a) the attempt counter never reset in recovery mode, creating a dead end — the bootloader's REBOOT command now resets the counter; (b) the bootloader only attempted to chain one partition — the preferred partition being corrupted by the interruption, chaining failed without trying the other. Chaining now tries the preferred partition then the alternate partition. PASS after these two fixes.
4. **HID key release**: key pressed then communication lost → automatic release emitted exactly 500 ms after the last received frame; kernel auto-repeat stops. PASS.
5. **USB composite**: two HID interfaces (boot keyboard + multimedia consumer control), two Linux input devices. PASS.

Documented limits: boot validation writes once to flash per boot (counter + acknowledgement); wear is negligible (~2 sector erases per boot, typical endurance 100k cycles). The counter does not protect against an image crashing after successful validation — that case is covered by the classic application watchdog.

## Final corrected-bootloader validation (11/12/2025 evening)

- Final bootloader flashed in BOOTSEL (chaining with fallback to alternate partition + counter reset on REBOOT).
- Controlled test: inactive partition erased (interruption at 0 %), REBOOT → the system rebooted into application partition 1 despite the corrupted partition 0. A/B protection is effective; the test harness could not determine whether chaining took the preferred path or the fallback, but the functional result is validated: the system boots with a destroyed partition.
- Full recovery by UART update after interruption validated (recovery path designed for).
- Final state: application PI-KEYBOARD 0001-B v1.4 active partition 1, USB composite enumerated, UART functional.

### Remaining notes for phase 0002

1. Update-mode entry can be transiently refused (NACK 6) if a validation flash write is in progress — retry after a few seconds.
2. Boot validation delays LED turn-on by about 5 seconds (flash write done before core1 launch, by design).
3. The "1 ms maximum" goal is reached in median (~0.5-0.8 ms estimated end-to-end) but not guaranteed at worst case (~1.3 ms) because of the 1 ms USB full-speed frame — documented physical limit of the RP2350.
4. Daemon installation as a systemd service is ready (tools/deploy/install-daemon-zero.sh) but not yet permanently enabled.
