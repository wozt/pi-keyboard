#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT_DIR/build/pico}"
PICOTOOL="${PICOTOOL:-$ROOT_DIR/../pi-keyboard-external/picotool-2.3.1/picotool/picotool}"

if [[ ! -x "$PICOTOOL" ]]; then
    echo "picotool introuvable: $PICOTOOL" >&2
    exit 1
fi

# Le bootloader et sa table de partitions doivent rester dans l'espace absolu
# at flash start. Without --ignore-partitions, picotool may route the UF2 to
# an application partition when a partition table already exists.
sudo "$PICOTOOL" load --ignore-partitions -v "$BUILD_DIR/pk_bootloader_full.uf2"
sudo "$PICOTOOL" reboot -u
sleep 2

# The CYW43 firmware and the application do use their declared partitions.
sudo "$PICOTOOL" load -v "$BUILD_DIR/pk_bootloader_wifi_firmware.uf2"
sudo "$PICOTOOL" load -v -p 0 "$BUILD_DIR/pk_firmware_0001a.uf2"
sudo "$PICOTOOL" reboot -a
