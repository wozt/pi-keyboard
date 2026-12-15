#!/bin/sh
# Installs the PC-side helper; it does not change firewall policy.
set -eu
DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
install -d -m 700 /etc/pi-keyboard/wireguard
install -d -m 755 /usr/local/lib/pi-keyboard
install -m 700 "$DIR/pk-wg-peer" /usr/local/lib/pi-keyboard/pk-wg-peer
echo 'installed=1'
