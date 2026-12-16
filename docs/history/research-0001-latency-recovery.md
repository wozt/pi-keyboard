> _Historical document — kept for context. Current state: `docs/architecture.md`._

# Phase 0001 research — latency and automatic recovery

## Consulted sources

1. ARM PrimeCell UART PL011 Technical Reference Manual (DDI0183G) — https://support.arm.com/documentation/ddi0183/g/I30238
2. RP2350 datasheet, section 12.1 UART — the RP2350 UART is a PL011 r1p5, 32-byte TX/RX FIFO, max baud UARTCLK/16 (~7.8 Mbaud at 125 MHz clk_peri, more at 150 MHz)
3. Raspberry Pi forums, "CM4: Uart maximum baudrate" — https://forums.raspberrypi.com/viewtopic.php?t=338722 : UART0 (ttyAMA0) clocked at 48 MHz by default (`init_uart_clock`), max baud = clock/16
4. Raspberry Pi config.txt documentation (`init_uart_clock`, default 48000000)
5. TinyUSB issue #239 — https://github.com/hathach/tinyusb/issues/239 : bInterval 1 = 1 ms in full-speed, only 125 µs in high-speed
6. UltimateHackingKeyboard firmware issue #282 — real 1000 Hz keyboard polling measurements
7. USB 2.0 spec §5.7.4 / HID 1.11 : interrupt IN endpoint full-speed, linear bInterval 1–255 frames of 1 ms
8. RP2350 bootrom A/B — datasheet section 5.1 : bootrom prefers the higher version of an A/B pair, TBYB protects against unvalidated images; official pico-examples `ota_update` example
9. ticktrace.io RP2350 UART cookbook — verified divider table for 150 MHz clk_peri

## Retained facts

### UART baud rates

Both ends are PL011 with 32-byte FIFOs:

| Baud | Zero (UARTCLK 48 MHz) | RP2350 (clk_peri 150 MHz) | Error |
|---|---|---|---|
| 460800 | divisor 6.51 (error ~0.2 %) | 20 + 22/64, +0.01 % | OK |
| 921600 | 3.25 → 923077, +0.16 % | 10 + 11/64, +0.01 % | OK |
| 1000000 | 3.0 exact | 9 + 24/64, 0.00 % | exact |
| 2000000 | 1.5 exact | 4 + 44/64, ~0.1 % | near exact |

The final choice will depend on measured reliability on the real wiring (untwisted wires, no flow control).

### USB physical limit

The RP2350 is full-speed only: one USB frame = 1 ms, bInterval=1 already configured. Even with a perfect system, HID transmission undergoes 0 to 1 ms of frame wait plus transfer time (~50 µs for 8 bytes). Total added latency therefore cannot be guaranteed under 1 ms in the worst case; we will measure min/mean/median/P95/P99/max and compare against this limit.

### A/B recovery

The bootrom's TBYB mechanism prevents booting an unvalidated image in normal boot, but doesn't count repeated failures: a validated firmware that crashes after validation can loop indefinitely. The attempt counter must be implemented in the bootloader, in the flash control block (persistent, survives watchdog resets and power cuts).
