# pi-keyboard

Hybrid keyboard/mouse bridge — Raspberry Pi Zero 2 W ↔ Pico 2 W.
Physical input devices are captured on the Zero, routed through a
declarative patchbay to per-PC transports, and delivered to target
machines over wired USB, Wi-Fi UDP, BLE HID or USB/IP.

- **Pico 2 W** = wired USB HID bridge: UART reports in (IRQ ring, 240 MHz),
  composite USB HID out (NKRO keyboard + consumer + mouse + gamepads),
  LED back-channel, single-slot update bootloader.
- **Zero 2 W** = all intelligence: evdev capture, routing/failover,
  all wireless transports, web UI, firmware updater.

See `docs/architecture.md` for the full picture.

## Transports

`usb-pico` (wired, <1 ms daemon path) · `udp-zero` (Wi-Fi) · `bt-zero` /
`bt-pico` (BLE HOGP @7.5 ms) · `usbip-virt` / `usbip-real` (real USB device
over TCP). Switch with Pause+N on the keyboard or `PCTR` on the
control socket. All transports are functional and verified.

## Build & flash

```sh
./tools/build/install-deps-debian.sh   # dev PC toolchain
./tools/build/verify-build.sh          # pico build + protocol tests
./tools/build/flash-initial.sh         # Pico in BOOTSEL
```

On the Zero (`tools/build/build-zero.sh` to compile on-device):

```sh
pi-keyboard-flash update build/pico/pk_firmware_0001a.bin
pi-keyboard-flash reboot
```

The PC side needs the patched `bluetoothd` from `pc/bluez/` for BLE
(NFY_MULTI removal + hog-lib backports).

## Documentation

| Doc | Contents |
|---|---|
| `docs/architecture.md` | system design: routing model, transports, protocols, update path |
| `docs/patchbay.md` | declarative connection graph + validation rules |
| `docs/ble-hogp.md` | both BLE transports, GATT layout, pitfalls, lifecycle |
| `docs/usbip.md` | USB/IP real & virtual export design + validation |
| `docs/security.md` | WireGuard overlay, HTTPS, BLE pairing model |
| `docs/build.md` | toolchain versions, reproducible build, flash procedure |
| `docs/incidents/` | post-mortems (UART lockup, HID timeout, RF wedge, bootrom, hogp) |
| `docs/history/` | phase logs and superseded docs — context only |
