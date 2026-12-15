#!/usr/bin/env bash
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
EXTERNAL_ROOT=${PI_KEYBOARD_EXTERNAL_ROOT:-"$ROOT/../pi-keyboard-external"}
PICO_SDK_DIR=${PICO_SDK_PATH:-"$EXTERNAL_ROOT/pico-sdk"}
PICO_SDK_VERSION=2.3.1
PICOTOOL_VERSION=2.3.1
PICOTOOL_RELEASE_TAG=v2.3.1-0

need_cmd() { command -v "$1" >/dev/null 2>&1; }
missing=()
for cmd in git cmake ninja arm-none-eabi-gcc gcc python3 curl sha256sum; do
  need_cmd "$cmd" || missing+=("$cmd")
done

if ((${#missing[@]})); then
  echo "Installing required Debian packages (missing commands: ${missing[*]})"
  sudo apt-get update
  sudo apt-get install -y --no-install-recommends \
    build-essential cmake ninja-build git curl ca-certificates python3 python3-serial \
    gcc-arm-none-eabi libnewlib-arm-none-eabi libstdc++-arm-none-eabi-newlib \
    libusb-1.0-0 pkg-config libcurl4-openssl-dev libglib2.0-dev
else
  echo "Base Debian packages/tools already present"
fi

mkdir -p "$EXTERNAL_ROOT"
if [[ ! -d "$PICO_SDK_DIR/.git" ]]; then
  git clone https://github.com/raspberrypi/pico-sdk.git "$PICO_SDK_DIR"
fi
cd "$PICO_SDK_DIR"
git fetch --tags origin
git checkout -q "$PICO_SDK_VERSION"
# lib/lwip is required even though firmware builds with CYW43_LWIP=0:
# the SDK only defines pico_cyw43_arch_poll when TARGET pico_lwip exists,
# and without it pico/cyw43_arch.h is not on the include path.  lib/btstack
# provides the BLE stack used by pk_bt.c (pico_btstack_ble/cyw43).
git submodule update --init lib/tinyusb lib/cyw43-driver lib/mbedtls lib/lwip lib/btstack

arch=$(uname -m)
case "$arch" in
  x86_64)
    asset_arch=x86_64
    expected_sha=878a1a1e7d8336b8be60300c7218f366d9790c0d3a211b181d6d172e80b1248e
    ;;
  aarch64)
    asset_arch=aarch64
    expected_sha=8cce5579c92e77c0439f34d4f49d37b1dc7d1e7c455233398f2e7b49599f67aa
    ;;
  *) echo "Architecture unsupported by official picotool binaries: $arch" >&2; exit 1 ;;
esac
asset="picotool-${PICOTOOL_VERSION}-${asset_arch}-lin.tar.gz"
url="https://github.com/raspberrypi/pico-sdk-tools/releases/download/${PICOTOOL_RELEASE_TAG}/${asset}"
dest_dir="$EXTERNAL_ROOT/picotool-$PICOTOOL_VERSION"
archive="$EXTERNAL_ROOT/$asset"
if [[ ! -x "$dest_dir/picotool/picotool" ]]; then
  curl -fL --retry 2 -o "$archive" "$url"
  actual_sha=$(sha256sum "$archive" | awk '{print $1}')
  if [[ "$actual_sha" != "$expected_sha" ]]; then
    echo "SHA256 picotool invalide: $actual_sha != $expected_sha" >&2
    exit 1
  fi
  rm -rf "$dest_dir"
  mkdir -p "$dest_dir"
  tar -xzf "$archive" -C "$dest_dir"
fi

echo "SDK: $(git -C "$PICO_SDK_DIR" describe --tags --always --dirty) ($PICO_SDK_DIR)"
echo "TinyUSB: $(git -C "$PICO_SDK_DIR/lib/tinyusb" rev-parse --short HEAD)"
echo "cyw43-driver: $(git -C "$PICO_SDK_DIR/lib/cyw43-driver" rev-parse --short HEAD)"
echo "picotool: $("$dest_dir/picotool/picotool" version 2>&1 | head -1) ($dest_dir/picotool/picotool)"
echo "arm-none-eabi-gcc: $(arm-none-eabi-gcc --version | head -1)"
echo "cmake: $(cmake --version | head -1)"
echo "ninja: $(ninja --version)"
