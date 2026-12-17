# Build environment

## Retained and verified versions

| Component | Version / commit | Source |
|---|---:|---|
| Raspberry Pi Pico SDK | 2.3.1 — `079c6f39023649b154152db30f1d781e884879bc` | https://github.com/raspberrypi/pico-sdk/releases/tag/2.3.1 |
| picotool | 2.3.1, official `pico-sdk-tools` binary | https://github.com/raspberrypi/picotool/releases/tag/2.3.1 |
| TinyUSB | `86ad6e56c1700e85f1c5678607a762cfe3aa2f47` | SDK 2.3.1 submodule |
| cyw43-driver | `055d64274b014dd7b1c2fc94d26e8a18face7124` | SDK 2.3.1 submodule |
| mbedtls | `0bebf8b8c7f07abe3571ded48a11aa907a1ffb20` | SDK 2.3.1 submodule |
| Pico board | `PICO_BOARD=pico2_w` | official `boards/pico2_w.h` header |
| Debian ARM toolchain | GCC 14.2.1 (`15:14.2.rel1-1`) | Debian 13 package |
| CMake | 3.31.6 | Debian 13 package |
| Ninja | 1.12.1 | Debian 13 package |
| Python | 3.13.5 | Debian 13 PC and Zero |
| pyserial | 3.5 | Debian 13 |

SHA256 fingerprints of the official picotool 2.3.1 archives used by the script:

- x86_64: `878a1a1e7d8336b8be60300c7218f366d9790c0d3a211b181d6d172e80b1248e`
- aarch64: `8cce5579c92e77c0439f34d4f49d37b1dc7d1e7c455233398f2e7b49599f67aa`

## Reproducible installation

Debian 13 development PC:

```sh
./tools/build/install-deps-debian.sh
```

The script:

1. installs the required Debian packages if commands are missing;
2. clones or updates `../pi-keyboard-external/pico-sdk` on the official `2.3.1` tag;
3. initializes only the needed submodules (`tinyusb`, `cyw43-driver`, `mbedtls`);
4. downloads the official picotool 2.3.1 binary, verifies its SHA256 and keeps the CMake tree layout expected by the SDK.

Raspberry Pi OS Lite 64-bit / Debian aarch64 for the Zero:

```sh
./tools/build/install-deps-zero.sh
```

System latency tuning on the Zero (run once, idempotent):

```sh
ZERO_HOST=user@zero-host ./tools/deploy/install-tuning-zero.sh
```

This sets `dwc_otg.nak_holdoff=1` on the kernel cmdline (applied live when
possible — without it the controller waits ~8 ms before re-polling a
NAK'd interrupt endpoint, which halves the effective report rate of
FS receivers behind the hub) and `arm_freq=1300` + `over_voltage=4` in
`/boot/firmware/config.txt`. A reboot is needed for the persisted
cmdline/config.txt changes; the script prints `REBOOT-NEEDED` when it
changed something.

## Build and software verification

```sh
./tools/build/verify-build.sh
```

This command performs:

- CMake configuration with `PICO_BOARD=pico2_w` and SDK 2.3.1;
- build of the bootloader, the `0001-A` firmware, and the separate CYW43 firmware;
- artifact presence check;
- host build of the common C protocol with GCC;
- C protocol unit tests (tests/test_pk_protocol);
- picotool inspection of the main metadata.

`./tools/build/build-pico.sh` and `./tools/build/build-zero.sh` can also be used separately. `CLEAN_BUILD=1 ./tools/build/build-pico.sh` recreates the build directory.

## Currently generated artifacts

Sizes may vary slightly, but the verified build produces:

- `build/pico/pk_bootloader_full.uf2` — bootloader with embedded partition table;
- `build/pico/pk_bootloader_wifi_firmware.uf2` — CYW43 firmware to flash once;
- `build/pico/pk_firmware_0001a.uf2` and `.bin` — application image for the single `pi-keyboard-app` slot.

On the last verified build: bootloader about 35 KiB, applications about 41 KiB, CYW43 firmware about 228 KiB.

## Fixes from the research

1. **picotool too old.** The `Incompatible picotool installation found` error came from the system picotool 2.1.1 while SDK 2.3.1 requires at least 2.3.0. The official variable is `picotool_DIR`, not just `PICOTOOL_EXECUTABLE`.
2. **picotool tree layout.** The official archive must keep its `<prefix>/picotool/picotool` hierarchy; flattened extraction broke `picotoolTargets.cmake`.
3. **Single slot.** The app partition is `pi-keyboard-app` (64 KiB → 1536 KiB); the bootloader jumps straight to `0x10000` — no try-before-you-buy variant is built.
4. **Pico 2 W LED.** It is not on GPIO25 but on `WL_GPIO0` of the CYW43. The official API is `pico_cyw43_arch_none` + `cyw43_arch_gpio_put`.
5. **Size due to CYW43.** The Wi-Fi blob is now placed in dedicated partitions thanks to the official `CYW43_USE_FIRMWARE_PARTITION` support, instead of being embedded in each executable.

## Consulted sources

- Official Pico SDK 2.3.1 documentation: https://www.raspberrypi.com/documentation/pico-sdk/
- SDK 2.3.1 notes: https://github.com/raspberrypi/pico-sdk/releases/tag/2.3.1
- picotool 2.3.1 notes: https://github.com/raspberrypi/picotool/releases/tag/2.3.1
- picotool build guide, notably `picotool_DIR`: https://github.com/raspberrypi/picotool/blob/master/BUILDING.md
- Official RP2350 OTA example: https://github.com/raspberrypi/pico-examples/blob/master/pico_w/wifi/ota_update/README.md
- Official OTA example source: https://github.com/raspberrypi/pico-examples/blob/master/pico_w/wifi/ota_update/picow_ota_update.c
- Wi-Fi partition support, official PR: https://github.com/raspberrypi/pico-sdk/pull/1969
- Official Pico W LED example: https://github.com/raspberrypi/pico-examples/blob/master/pico_w/wifi/blink/picow_blink.c
- `cyw43_arch` API: https://github.com/raspberrypi/pico-sdk/blob/master/src/rp2_common/pico_cyw43_arch/include/pico/cyw43_arch.h
- RP2350 datasheet/bootrom, sections partitions, flash update boot and address translation: https://datasheets.raspberrypi.com/rp2350/rp2350-datasheet.pdf
- RP2350 bootrom UART implementation: https://github.com/raspberrypi/pico-bootrom-rp2350/blob/master/src/nsboot/nsboot_uart_client.S
- picotool/SDK issue on the version error: https://github.com/raspberrypi/pico-sdk/issues/1990

## Remaining limits and blockers

- The build is validated, but **no hardware validation is implied**. UART, HID, watchdog and update tests must be measured on both Raspberry Pis.
- The project's UART bootloader remains a custom implementation. The RP2350 bootrom has an official UART boot, but it uses the QSPI SD2/SD3 lines rather than the existing GPIO0/GPIO1 wiring; it is therefore incompatible with the current hardware constraint.
- The watchdog cannot guarantee recovery from every lockup. An image that corrupts the bootloader, the partition table or the boot mechanism may still require physical BOOTSEL mode.
- The bootloader must not exceed 64 KiB with the current flash map. It measures about 35 KiB after CYW43 firmware externalization.

## Corrected initial flash procedure

Use `./tools/build/flash-initial.sh` when the Pico is in BOOTSEL.

Critical point: the bootloader must be loaded with `--ignore-partitions`. Otherwise, when a partition table is already present, picotool routes the `rp2350-arm-s` UF2 to an application partition instead of the absolute space at flash start. The initial application is deliberately forced into partition 0 with `-p 0` so the active partition is known.
