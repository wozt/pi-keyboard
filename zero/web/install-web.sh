#!/bin/bash
# installs/updates the pkweb service on the Pi Zero
set -e
DIR="$(cd "$(dirname "$0")" && pwd)"
cp "$DIR/pkweb.service" /etc/systemd/system/pkweb.service
systemctl daemon-reload
systemctl enable --now pkweb.service
echo "pkweb installed and started on port 8080"
