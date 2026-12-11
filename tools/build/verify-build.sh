#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
"$ROOT/tools/build/build-pico.sh"
"$ROOT/tools/build/build-zero.sh"
PICOTOOL=${PICOTOOL:-"${PI_KEYBOARD_EXTERNAL_ROOT:-$ROOT/../pi-keyboard-external}/picotool-2.3.1/picotool/picotool"}
echo "Inspection picotool des images principales:"
"$PICOTOOL" info "$ROOT/build/pico/pk_bootloader_full.uf2" | sed -n '1,45p'
"$PICOTOOL" info "$ROOT/build/pico/pk_firmware_0001a.uf2" | sed -n '1,32p'
"$PICOTOOL" info "$ROOT/build/pico/pk_firmware_0001b.uf2" | sed -n '1,32p'
