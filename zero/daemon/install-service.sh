#!/bin/bash
# installs/updates the pkdaemon systemd service on the Pi Zero
set -e
cp "$(dirname "$0")/pkdaemon.service" /etc/systemd/system/pkdaemon.service
systemctl daemon-reload
systemctl enable --now pkdaemon
echo "pkdaemon service installed and started"
