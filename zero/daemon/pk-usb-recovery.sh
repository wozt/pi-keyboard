#!/bin/bash
# pk-usb-recovery: recover USB input devices that fail to probe at boot.
#
# The Logitech nano receiver (046d:c534) intermittently fails its driver
# probe during boot with error -71 (EPROTO) on the Pi Zero USB bus, leaving
# the receiver enumerated but without any input device node. An unbind/bind
# cycle re-triggers the probe and recovers the device. Tries 3 times.
for attempt in 1 2 3; do
    recv_dev=""
    for d in /sys/bus/usb/devices/*; do
        [ -f "$d/idVendor" ] || continue
        if [ "$(cat "$d/idVendor" 2>/dev/null)" = "046d" ] && [ "$(cat "$d/idProduct" 2>/dev/null)" = "c534" ]; then
            recv_dev=$(basename "$d")
            break
        fi
    done
    if [ -z "$recv_dev" ]; then
        sleep 2
        continue
    fi
    if grep -qi logitech /sys/class/input/event*/device/name 2>/dev/null; then
        echo "pk-usb-recovery: logitech input present, nothing to do"
        exit 0
    fi
    echo "pk-usb-recovery: attempt $attempt - rebinding $recv_dev"
    echo "$recv_dev" > /sys/bus/usb/drivers/usb/unbind 2>/dev/null
    sleep 1
    echo "$recv_dev" > /sys/bus/usb/drivers/usb/bind 2>/dev/null
    sleep 3
    if grep -qi logitech /sys/class/input/event*/device/name 2>/dev/null; then
        echo "pk-usb-recovery: recovered after attempt $attempt"
        exit 0
    fi
done
echo "pk-usb-recovery: FAILED after 3 attempts"
exit 1
