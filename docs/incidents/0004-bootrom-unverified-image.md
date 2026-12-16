# Incident 0004 — bootrom refuses to chain any app image

## Symptom

After a routine `pkflash update`, the Pico never booted an application
again: it fell back to the UART recovery banner `PI-KEYBOARD-BOOT`
after every reset — power-cycles included. Flashing *known-good*
images (including binaries that had run for days) through the recovery
UART changed nothing, and `picotool` loads of both A/B partitions in
BOOTSEL mode produced the same silence.

## Diagnosis

The bootloader was instrumented (`GET_STATUS` now reports the return
codes of the bootrom calls plus the watchdog-scratch breadcrumbs):

- `rom_pick_ab_partition_during_update()` returned **-17**
  (`BOOTROM_ERROR_NOT_FOUND`) on every attempt, so `rom_chain_image`
  was never even reached.
- `boot_attempts` kept climbing past `PK_BOOT_CONTROL_MAX_ATTEMPTS`,
  so the bootloader eventually stopped trying at all and stayed in
  recovery.

`-17` means the bootrom found no partition whose `IMAGE_DEF` was
"verified". Our images were built without a hash block: the RP2350
bootrom only marks an `IMAGE_DEF` verified when the image carries a
SHA-256 hash (see `pico_hash_binary` / `pico_sign_binary` in the
`pico_w/wifi/ota_update` example). The un-hashed A/B images were
invisible to the A/B picker, hence `NOT_FOUND`.

Confirming test: `picotool seal --hash` on the existing binary
(without rebuilding it) made `rom_pick_ab_partition` accept it
immediately — the device booted on the next reset.

## Fix

`pico_hash_binary(${target})` is now called for both `pk_firmware_*`
targets in `pico/CMakeLists.txt`, so every image gets the trailing
`IMAGE_DEF` + hash block the bootrom requires (`picotool info` shows
`hash: verified`).

## Additional findings while recovering

- **`picotool load` of an `rp2350-arm-s` UF2 redirects into a
  partition** — a bootloader UF2 loaded without
  `--ignore-partitions` gets written into partition B instead of
  absolute `0x10000000`, corrupting it. Always pass
  `--ignore-partitions` for the bootloader/PT UF2.
- After rewriting the partition table, picotool refuses further
  partition loads with `modified data (pt modified since load)`;
  `picotool reboot -u` gives it a fresh BOOTSEL session.
- Only the picotool build at
  `pi-keyboard-external/picotool-2.3.1/picotool/picotool` has USB
  support — the copies under `pico/build/_deps/` were built without
  it and cannot talk to the device in BOOTSEL mode.

## Remaining issue

The restored app still freezes its UART ~1–2 min after boot (USB HID
keeps enumerating, the UART link to the Zero dies). This is a separate
application-level bug — most likely the cyw43/multicore flash deadlock
family already covered by incidents/0003-btpico-rf-wedge.md — not a boot-chain problem.

## Bootloader diagnostics kept

`GET_STATUS` from the bootloader now carries: `rom_load_partition_table`
rc, pick rc, both `rom_chain_image` rcs + partition ids, last boot type,
boot-control snapshot (valid/request/active slot/attempts), the flash
update base, and the watchdog scratch breadcrumbs (`scratch[1]`/
`scratch[2]` app postmortem, `scratch[7]` chain marker written before
every chain attempt).
