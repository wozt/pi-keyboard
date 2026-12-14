#!/bin/bash
# installs pkrecv + systemd service on the destination PC (run as root)
set -e
DIR="$(cd "$(dirname "$0")" && pwd)"
gcc -O2 -Wall -Wextra -I"$DIR/../../common/gamepad" -o /usr/local/bin/pkrecv \
    "$DIR/pkrecv.c" "$DIR/pkrecv_core.c" "$DIR/../../common/gamepad/pkgamepad.c"
cp "$DIR/pkrecv.service" /etc/systemd/system/pkrecv.service
systemctl daemon-reload
systemctl enable --now pkrecv
echo "pkrecv receiver installed and started"
