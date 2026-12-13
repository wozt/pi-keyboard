# pi-keyboard

Hybrid keyboard/mouse — Raspberry Pi Zero 2 W ↔ Raspberry Pi Pico 2 W.

**Architecture**: the Pico is a pure physical USB HID bridge — it receives
HID reports over UART and emits them to the PC over USB (NKRO, mouse,
consumer control). The Zero carries all the intelligence: capture,
multi-PC routing, failover, network transports (wi-fi UDP, Bluetooth HID,
USB/IP coming). The Pico's native transports (wi-fi, bluetooth, usbip)
are abandoned — see `docs/phase-0004-progress.md` (hardware dead end).

## Main commands

```sh
./tools/build/install-deps-debian.sh
./tools/build/verify-build.sh
./tools/build/flash-initial.sh   # Pico in BOOTSEL
```

On the Zero, after syncing the repo:

```sh
pi-keyboard-flash info
pi-keyboard-flash update build/pico/pk_firmware_0001b.bin
pi-keyboard-flash reboot
```

Documentation:

- `docs/build-environment.md`: versions, sources, dependencies, flash procedure;
- `docs/phase-0001-validation.md`: experimental results and limits.
