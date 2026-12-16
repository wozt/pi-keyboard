#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
"$ROOT/tools/build/build-pico.sh"
"$ROOT/tools/build/build-zero.sh"
PICOTOOL=${PICOTOOL:-"${PI_KEYBOARD_EXTERNAL_ROOT:-$ROOT/../pi-keyboard-external}/picotool-2.3.1/picotool/picotool"}
echo "Inspection picotool des images principales:"
"$PICOTOOL" info "$ROOT/build/pico/pk_bootloader_full.uf2" | sed -n '1,45p'
# l'app vit dans son slot fixe a 0x10000 (saut vector-table du
# bootloader): picotool inspecte le .bin, pas l'uf2
"$PICOTOOL" info "$ROOT/build/pico/pk_firmware_0001a.bin" -t bin | sed -n '1,32p'
arm-none-eabi-nm "$ROOT/build/pico/pk_firmware_0001a.elf" | grep " __logical_binary_start$"
