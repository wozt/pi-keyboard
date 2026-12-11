#!/usr/bin/env bash
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
EXTERNAL_ROOT=${PI_KEYBOARD_EXTERNAL_ROOT:-"$ROOT/../pi-keyboard-external"}
BUILD_DIR=${BUILD_DIR:-"$ROOT/build/pico"}
export PICO_SDK_PATH=${PICO_SDK_PATH:-"$EXTERNAL_ROOT/pico-sdk"}
PICOTOOL=${PICOTOOL:-"$EXTERNAL_ROOT/picotool-2.3.1/picotool/picotool"}
EXPECTED_SDK=2.3.1

fail() { echo "error: $*" >&2; exit 1; }
[[ -f "$PICO_SDK_PATH/external/pico_sdk_import.cmake" ]] || fail "Pico SDK introuvable: $PICO_SDK_PATH (exécuter tools/build/install-deps-debian.sh)"
[[ -x "$PICOTOOL" ]] || fail "picotool 2.3.1 introuvable: $PICOTOOL (exécuter tools/build/install-deps-debian.sh)"
command -v arm-none-eabi-gcc >/dev/null || fail "toolchain ARM absente"
command -v cmake >/dev/null || fail "cmake absent"
command -v ninja >/dev/null || fail "ninja absent"
[[ -d "$PICO_SDK_PATH/lib/tinyusb/src" ]] || fail "sous-module TinyUSB absent"
[[ -d "$PICO_SDK_PATH/lib/cyw43-driver/src" ]] || fail "sous-module cyw43-driver absent"

sdk_version=$(git -C "$PICO_SDK_PATH" describe --tags --exact-match 2>/dev/null || git -C "$PICO_SDK_PATH" describe --tags --always 2>/dev/null || echo unknown)
[[ "$sdk_version" == "$EXPECTED_SDK" ]] || fail "SDK $sdk_version != $EXPECTED_SDK"
picotool_version=$("$PICOTOOL" version 2>&1 | sed -n 's/.*v\([0-9][0-9.]*\).*/\1/p' | head -1)
[[ "$picotool_version" == "2.3.1" ]] || fail "picotool $picotool_version != 2.3.1"

# Les releases du SDK recommandent de recréer le dossier CMake après mise à jour.
if [[ -f "$BUILD_DIR/CMakeCache.txt" ]] && ! grep -q "$PICO_SDK_PATH" "$BUILD_DIR/CMakeCache.txt"; then
  rm -rf "$BUILD_DIR"
fi
if [[ "${CLEAN_BUILD:-0}" == "1" ]]; then
  rm -rf "$BUILD_DIR"
fi

cmake -S "$ROOT/pico" -B "$BUILD_DIR" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DPICO_SDK_PATH="$PICO_SDK_PATH" \
  -DPICOTOOL_EXECUTABLE="$PICOTOOL" \
  -Dpicotool_DIR="$EXTERNAL_ROOT/picotool-2.3.1/picotool"
cmake --build "$BUILD_DIR"

artifacts=(
  "$BUILD_DIR/pk_bootloader_full.uf2"
  "$BUILD_DIR/pk_bootloader_wifi_firmware.uf2"
  "$BUILD_DIR/pk_firmware_0001a.uf2"
  "$BUILD_DIR/pk_firmware_0001a.bin"
  "$BUILD_DIR/pk_firmware_0001b.uf2"
  "$BUILD_DIR/pk_firmware_0001b.bin"
)
for artifact in "${artifacts[@]}"; do
  [[ -s "$artifact" ]] || fail "artefact manquant: $artifact"
done

printf 'Environnement validé:\n'
printf '  SDK %s\n' "$sdk_version"
printf '  TinyUSB %s\n' "$(git -C "$PICO_SDK_PATH/lib/tinyusb" rev-parse --short HEAD)"
printf '  cyw43-driver %s\n' "$(git -C "$PICO_SDK_PATH/lib/cyw43-driver" rev-parse --short HEAD)"
printf '  %s\n' "$("$PICOTOOL" version 2>&1 | head -1)"
printf '  %s\n' "$(arm-none-eabi-gcc --version | head -1)"
printf '  %s\n' "$(cmake --version | head -1)"
printf '  ninja %s\n' "$(ninja --version)"
printf 'Artefacts:\n'
ls -lh "${artifacts[@]}"
