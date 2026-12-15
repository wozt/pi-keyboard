#!/bin/sh
# Installs pi-keyboard's private-overlay and TLS helpers.  Deliberately no
# nftables/iptables/ufw invocation is present in this installer.
set -eu
DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if ! command -v wg >/dev/null 2>&1; then
  apt-get update
  apt-get install -y wireguard-tools
fi
install -d -m 755 /etc/pi-keyboard
install -d -m 700 /etc/pi-keyboard/wireguard /etc/pi-keyboard/tls
install -d -m 755 /usr/local/lib/pi-keyboard
install -d -m 755 /usr/local/share/pi-keyboard/provision
install -m 700 "$DIR/pk-wg-zero" /usr/local/lib/pi-keyboard/pk-wg-zero
install -m 700 "$DIR/pk-tls-local" /usr/local/lib/pi-keyboard/pk-tls-local
install -m 700 "$DIR/enable-https.sh" /usr/local/lib/pi-keyboard/enable-https
install -m 644 "$DIR/Caddyfile" /etc/pi-keyboard/Caddyfile.template
install -m 700 "$DIR/../../pc/security/pk-wg-peer" /usr/local/share/pi-keyboard/provision/pk-wg-peer
install -m 755 "$DIR/../../pc/agent/pk-agent.c" /usr/local/share/pi-keyboard/provision/pk-agent.c
install -m 755 "$DIR/../../pc/agent/build.sh" /usr/local/share/pi-keyboard/provision/pk-agent-build.sh
install -m 644 "$DIR/../../pc/agent/pk-agent.service" /usr/local/share/pi-keyboard/provision/pk-agent.service
install -m 644 "$DIR/../../pc/companion/50-pi-keyboard-pkrecv.rules" /usr/local/share/pi-keyboard/provision/50-pi-keyboard-pkrecv.rules
if [ ! -e /etc/pi-keyboard/security.env ]; then
  cat > /etc/pi-keyboard/security.env <<'EOF'
# Private pi-keyboard overlay. Change before provisioning peers if it clashes.
PK_WG_NETWORK=10.77.0.0/24
PK_WG_ZERO_IP=10.77.0.1
PK_WG_PORT=51820
PK_TLS_NAME=pi-keyboard.local
PK_TLS_IPS=10.77.0.1
EOF
  chmod 600 /etc/pi-keyboard/security.env
fi
echo 'installed=1'
