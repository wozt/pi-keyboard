#!/bin/sh
# Install a udev hwdb rule so that lsusb displays the pi-keyboard product
# name instead of the generic pid.codes test entry for VID 1209 PID 0001.
# This only affects the host machine where the script is run; the Pico
# already exposes iProduct = "pico-keyboard" in its USB descriptors.
set -eu

if [ "$(id -u)" -ne 0 ]; then
    echo "this script must be run as root (sudo $0)" >&2
    exit 1
fi

cat > /etc/udev/hwdb.d/90-pico-keyboard.hwdb <<'HWDB'
usb:v1209p0001*
 ID_MODEL_FROM_DATABASE=pico-keyboard

usb:v1209*
 ID_VENDOR_FROM_DATABASE=pi-keyboard
HWDB

if command -v systemd-hwdb >/dev/null 2>&1; then
    systemd-hwdb update
else
    udevadm hwdb --update
fi

echo "hwdb updated; verify with: lsusb -d 1209:0001"
