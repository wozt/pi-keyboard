#!/bin/sh
# Install pkdaemon on the Raspberry Pi Zero: build natively, install binary
# and systemd unit, enable and start the service.
set -eu

ZERO_HOST=${ZERO_HOST:?set ZERO_HOST=user@your-zero-host}
ROOT_DIR="$(cd "$(dirname "$0")/../.." && pwd)"

ssh "$ZERO_HOST" 'mkdir -p pi-keyboard/daemon pi-keyboard/protocol'
scp -q "$ROOT_DIR/zero/daemon/pkdaemon.c" "$ROOT_DIR/zero/daemon/pk_keymap.h" "$ZERO_HOST:pi-keyboard/daemon/"
scp -q "$ROOT_DIR/common/protocol/src/pk_protocol.c" "$ROOT_DIR/common/protocol/include/pk_protocol.h" "$ZERO_HOST:pi-keyboard/protocol/"

ssh "$ZERO_HOST" 'cd pi-keyboard/daemon && gcc -O2 -Wall -Wextra -o pkdaemon pkdaemon.c ../protocol/pk_protocol.c -I../protocol -I.'
scp -q "$ROOT_DIR/zero/systemd/pi-keyboard.service" "$ZERO_HOST:/tmp/pi-keyboard.service"
ssh "$ZERO_HOST" 'sudo -n cp pi-keyboard/daemon/pkdaemon /opt/pi-keyboard/pkdaemon 2>/dev/null || { sudo -n mkdir -p /opt/pi-keyboard && sudo -n cp pi-keyboard/daemon/pkdaemon /opt/pi-keyboard/pkdaemon; }; sudo -n cp /tmp/pi-keyboard.service /etc/systemd/system/ && sudo -n systemctl daemon-reload && echo installed'
echo "Enable with: ssh $ZERO_HOST sudo systemctl enable --now pi-keyboard"
