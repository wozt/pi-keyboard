#!/bin/bash
# installs/updates the pkdaemon systemd service and USB recovery on the Pi Zero
set -e
DIR="$(cd "$(dirname "$0")" && pwd)"
cp "$DIR/pkdaemon.service" /etc/systemd/system/pkdaemon.service
cp "$DIR/pk-usb-recovery.service" /etc/systemd/system/pk-usb-recovery.service
cp "$DIR/pk-usb-recovery.sh" /usr/local/bin/pk-usb-recovery.sh
cp "$DIR/pkusbipd.service" /etc/systemd/system/pkusbipd.service
cp "$DIR/pkusbipd-e.service" /etc/systemd/system/pkusbipd-e.service
chmod +x /usr/local/bin/pk-usb-recovery.sh
systemctl daemon-reload
systemctl enable pk-usb-recovery.service
systemctl enable pkusbipd.service pkusbipd-e.service
systemctl enable --now pkdaemon.service
echo "pkdaemon + usb recovery + usbipd installed"
