#!/bin/sh
# Apply system-level latency tuning on the Raspberry Pi Zero:
#   - dwc_otg.nak_holdoff=1 on the kernel cmdline (also applied live):
#     the default holdoff of 8 frames throttled re-polling of NAK'd
#     interrupt endpoints, halving the effective HID report rate of FS
#     receivers behind the HS hub (measured 32 Hz -> 59 Hz).
#   - arm_freq=1300 + over_voltage=4 in /boot/firmware/config.txt
#     (Zero 2 W, quad A53 @1.3 GHz).
# Idempotent: re-running only reports state. A reboot is required for
# cmdline/config.txt changes to take effect.
set -eu

ZERO_HOST=${ZERO_HOST:?set ZERO_HOST=user@your-zero-host}

ssh "$ZERO_HOST" 'set -eu
CMDLINE=/boot/firmware/cmdline.txt
CONFIG=/boot/firmware/config.txt
CHANGED=0

if ! grep -q "dwc_otg.nak_holdoff=1" "$CMDLINE"; then
    sudo -n sed -i "s/^console=\S*/& dwc_otg.nak_holdoff=1/" "$CMDLINE"
    CHANGED=1
    echo "cmdline: dwc_otg.nak_holdoff=1 added"
else
    echo "cmdline: dwc_otg.nak_holdoff=1 already present"
fi

# Live-apply when the driver exposes the parameter (no reboot needed
# for the NAK holdoff itself).
if [ -w /sys/module/dwc_otg/parameters/nak_holdoff ]; then
    echo 1 | sudo -n tee /sys/module/dwc_otg/parameters/nak_holdoff >/dev/null
    echo "sysfs: nak_holdoff=1 applied live"
fi

# config.txt is sectioned: settings must land under [all] — the last
# filter header in the file must be [all], otherwise append one.
if [ "$(grep -E "^\[" "$CONFIG" | tail -1)" != "[all]" ]; then
    echo "[all]" | sudo -n tee -a "$CONFIG" >/dev/null
fi

for kv in arm_freq=1300 over_voltage=4; do
    if ! grep -qE "^${kv%%=*}=${kv##*=}([[:space:]#]|$)" "$CONFIG"; then
        # strip stale values for the same key, then append under [all]
        sudo -n sed -i "/^${kv%%=*}=/d" "$CONFIG"
        echo "$kv" | sudo -n tee -a "$CONFIG" >/dev/null
        CHANGED=1
        echo "config.txt: $kv added"
    else
        echo "config.txt: $kv already present"
    fi
done

if [ "$CHANGED" -eq 1 ]; then
    echo "REBOOT-NEEDED: cmdline/config.txt changed"
else
    echo "tuning already applied"
fi'
