#!/bin/bash
# builds and installs the pkweb native service + static files
set -e
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
bash "$SCRIPT_DIR/build.sh"

install -m 0755 "$SCRIPT_DIR/pkweb" /usr/local/bin/pkweb
install -m 0755 "$SCRIPT_DIR/pkweb-firmware-update.sh" /usr/local/bin/pkweb-firmware-update
mkdir -p /usr/local/share/pi-keyboard/web
cp -r "$SCRIPT_DIR/static/." /usr/local/share/pi-keyboard/web/

# pkflash is part of the web firmware-update path: install it too when present
if [ -f "$SCRIPT_DIR/../updater/pkflash" ]; then
    install -m 0755 "$SCRIPT_DIR/../updater/pkflash" /usr/local/bin/pkflash
fi

cp "$SCRIPT_DIR/pkweb.service" /etc/systemd/system/pkweb.service
if [ -x "$SCRIPT_DIR/../security/install-security.sh" ]; then
    "$SCRIPT_DIR/../security/install-security.sh"
    /usr/local/lib/pi-keyboard/enable-https
fi
systemctl daemon-reload
systemctl enable --now pkweb.service
echo "pkweb installed on loopback; HTTPS is served by Caddy on port 8443"
