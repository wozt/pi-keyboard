#!/bin/sh
# Explicit HTTPS activation for pkweb.  No packet filter is installed or
# changed: Caddy only terminates TLS and proxies to loopback pkweb.
set -eu
ENV=/etc/pi-keyboard/security.env
[ -r "$ENV" ] && . "$ENV"
: "${PK_TLS_NAME:=pi-keyboard.local}"
command -v caddy >/dev/null 2>&1 || {
  apt-get update && apt-get install -y caddy
}
/usr/local/lib/pi-keyboard/pk-tls-local
install -d -o root -g caddy -m 750 /etc/pi-keyboard/tls
chown root:caddy /etc/pi-keyboard/tls
chmod 750 /etc/pi-keyboard/tls
chown root:caddy /etc/pi-keyboard/tls/server.key /etc/pi-keyboard/tls/server.crt
chmod 640 /etc/pi-keyboard/tls/server.key
case "$PK_TLS_NAME" in *[!A-Za-z0-9.-]*|"") echo 'error=invalid-tls-name' >&2; exit 2;; esac
sites="https://$PK_TLS_NAME, https://$PK_TLS_NAME:8443"
for ip in ${PK_TLS_IPS:-10.77.0.1} $(ip -o -4 addr show scope global 2>/dev/null | awk '{sub(/\/.*/, "", $4); print $4}'); do
  case "$ip" in *[!0-9.]*|"") ;; *) sites="$sites, https://$ip, https://$ip:8443";; esac
done
sed "s|{{PK_TLS_SITES}}|$sites|" /etc/pi-keyboard/Caddyfile.template \
  >/etc/caddy/Caddyfile
chmod 644 /etc/caddy/Caddyfile
caddy fmt --overwrite /etc/caddy/Caddyfile
systemctl enable caddy
# apt may already have started Caddy with its distribution default before
# this file was written; force the newly generated proxy configuration live.
systemctl reload-or-restart caddy
caddy validate --config /etc/caddy/Caddyfile --adapter caddyfile
echo "https=https://$PK_TLS_NAME:8443"
