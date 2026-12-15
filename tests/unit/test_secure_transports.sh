#!/bin/sh
# Fast structural regressions for the security boundary; no network changes.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
cd "$root"

sh -n zero/security/pk-wg-zero zero/security/pk-tls-local \
  zero/security/enable-https.sh pc/security/pk-wg-peer tools/pk-remote.sh
cc -fsyntax-only -Wall -Wextra pc/agent/pk-agent.c \
  $(pkg-config --cflags gio-2.0 gio-unix-2.0 libcurl 2>/dev/null)

# Sensitive clients must neither use the old HTTP endpoint nor turn off TLS
# verification. SVG XML namespaces are intentionally outside this check.
! grep -Eq 'http://.*:8080|verify=False|CERT_NONE|curl -k' \
  pc/agent/pk-agent.c pc/companion/pi-keyboard-companion.c tools/pk-remote.sh
grep -Eq -- '--bind 127\.0\.0\.1' zero/web/pkweb.service
grep -Fq '{{PK_TLS_SITES}}' zero/security/Caddyfile
grep -Eq 'https://\$PK_TLS_NAME:8443' zero/security/enable-https.sh

# These helpers must never become a hidden firewall installer and overlay
# routes must not be disabled by a Table=off setting.
! grep -rIEq '\b(nft|iptables|ufw|firewall-cmd)\b' \
  zero/security pc/security tools/pk-remote.sh
! grep -rIEq 'Table[[:space:]]*=[[:space:]]*off' zero/security pc/security

# The daemon owns the no-fallback policy; changing just the agent is unsafe.
grep -Eq 'pc_wg_target_ok' zero/daemon/pkdaemon.c
grep -Eq 'PKCAP1 outside WireGuard' zero/daemon/pkdaemon.c
# Pairing secrets are used internally by SSH provisioning, never by pkweb.
! grep -Eq '"PCSECRET "' zero/web/pkweb.c
echo 'secure transport checks: ok'
