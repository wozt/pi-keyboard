#!/bin/sh
# pk-remote — remote provisioning of pi-keyboard PCs over ssh.
# invoked by pkweb with a whitelisted operation; never runs arbitrary
# remote commands — every op maps to a fixed command set here.
#
# usage:
#   pk-remote fingerprint <host> [port]        (first-contact key scan)
#   pk-remote trust <host> [port]              (accept shown key → known_hosts)
#   pk-remote pubkey                           (zero's public key, generate if needed)
#   pk-remote key-install <user@host> [port]   (needs SSHPASS env: password auth)
#   pk-remote probe <user@host> [port]         (read-only discovery, key auth)
#   pk-remote install <user@host> <comp> [port]
#   pk-remote svc <user@host> <unit> <action> [port]
#   pk-remote secure <user@host> <pc-id> <overlay-ip> [port]
#
# security: strict host key checking against a dedicated known_hosts;
# password auth only via the SSHPASS env var (never on argv/logs);
# all remote commands run through a fixed whitelist — the web API
# cannot inject shell.
set -eu

PKDIR=${PKDIR:-/etc/pi-keyboard}
KH="$PKDIR/known_hosts"
KEY="$PKDIR/ssh/id_ed25519"
SRC=${PK_SRC:-$HOME/pi-keyboard}
PAYLOAD=${PK_PAYLOAD:-/usr/local/share/pi-keyboard/provision}

mkdir -p "$PKDIR/ssh"
touch "$KH"
chmod 700 "$PKDIR/ssh" 2>/dev/null || true
chmod 600 "$KH" 2>/dev/null || true

base_ssh() {
    # base_ssh <password-auth?> <port> [extra opts...]
    pw=$1; port=$2; shift 2
    opts="-o ConnectTimeout=8 -o UserKnownHostsFile=$KH \
-o StrictHostKeyChecking=yes -o NumberOfPasswordPrompts=1"
    if [ "$pw" = "pw" ]; then
        # sshpass reads the password from env only — never argv.
        # temporary password auth: first contact before key install.
        exec env SSHPASS="$SSHPASS" sshpass -e ssh $opts \
            -o PubkeyAuthentication=no -o PreferredAuthentications=password \
            -p "$port" "$@"
    else
        exec ssh $opts -o BatchMode=yes -i "$KEY" -p "$port" "$@"
    fi
}

gen_key() {
    if [ ! -f "$KEY" ]; then
        ssh-keygen -t ed25519 -N "" -f "$KEY" -C "pi-keyboard-zero" >/dev/null
        chmod 600 "$KEY"
    fi
}

pc_secret() {
    # The secret is read over the local Unix control socket and is written to
    # the peer only on SSH stdin. It is never an argv value, API response, or
    # diagnostic line.
    python3 - "$1" <<'PY'
import socket, sys
for path in ("/run/pi-keyboard/control.sock", "/tmp/pi-keyboard-control.sock"):
    try:
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.connect(path)
        s.sendall(("PCSECRET " + sys.argv[1] + "\n").encode())
        value = s.recv(256).decode().strip()
        s.close()
        if value and not value.startswith("ERR"):
            print(value)
            raise SystemExit(0)
    except OSError:
        pass
raise SystemExit("error=pc-secret-unavailable")
PY
}

pcwg() {
    # PCWG <id>|<overlay-ip> registers the peer's WireGuard address with the
    # daemon — required before it accepts PKCAP1 from that peer.
    python3 - "$1" "$2" <<'PY'
import socket, sys
for path in ("/run/pi-keyboard/control.sock", "/tmp/pi-keyboard-control.sock"):
    try:
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.connect(path)
        s.sendall(("PCWG " + sys.argv[1] + "|" + sys.argv[2] + "\n").encode())
        value = s.recv(256).decode().strip()
        s.close()
        if value == "OK":
            raise SystemExit(0)
        print("error=" + value)
        raise SystemExit(1)
    except OSError:
        pass
raise SystemExit("error=control-socket-unavailable")
PY
}

# read-only discovery script pushed on stdin — fixed content, runs
# unprivileged; prints key=value facts consumed by the machines api.
probe_script() {
    cat <<'PROBE'
set +e
echo "os_id=$( . /etc/os-release 2>/dev/null; echo "${ID:-unknown} ${VERSION_ID:-}" )"
echo "kernel=$(uname -sr 2>/dev/null)"
echo "arch=$(uname -m 2>/dev/null)"
echo "hostname=$(hostname 2>/dev/null)"
echo "machine_id=$(cat /etc/machine-id 2>/dev/null)"
echo "pkrecv_bin=$(command -v pkrecv || echo no)"
echo "pkrecv_unit=$(systemctl is-enabled pkrecv 2>/dev/null || echo missing)"
echo "pkrecv_active=$(systemctl is-active pkrecv 2>/dev/null || echo inactive)"
echo "usbip_bin=$(command -v usbip || echo no)"
echo "vhci_hcd=$(lsmod 2>/dev/null | awk '/vhci_hcd/{print "yes"}' | head -1)"
echo "usbip_host=$(lsmod 2>/dev/null | awk '/usbip_host/{print "yes"}' | head -1)"
echo "bt_adapter=$(hciconfig 2>/dev/null | awk '/^hci/{print $1}' | head -1)"
echo "bt_powered=$(bluetoothctl show 2>/dev/null | awk '/Powered:/{print $2}' | head -1)"
echo "companion=$(command -v pi-keyboard-companion || command -v "$HOME/.local/bin/pi-keyboard-companion" 2>/dev/null || echo no)"
echo "companion_svc=$(systemctl --user is-active pi-keyboard-companion 2>/dev/null || echo unknown)"
echo "agent_bin=$(command -v pk-agent || echo no)"
echo "agent_active=$(systemctl is-active pk-agent 2>/dev/null || echo inactive)"
echo "wg_conf=$(sudo -n test -f /etc/wireguard/pk0.conf 2>/dev/null && echo yes || echo no)"
echo "wg_up=$(sudo -n wg show interfaces 2>/dev/null | grep -qw pk0 && echo yes || echo no)"
# pico usb detection: pid.codes vid + our product id
pico=no
for d in /sys/bus/usb/devices/*/idVendor; do
    [ -f "$d" ] || continue
    [ "$(cat "$d" 2>/dev/null)" = "1209" ] || continue
    pdir=$(dirname "$d")
    [ "$(cat "$pdir/idProduct" 2>/dev/null)" = "0001" ] && pico=yes
done
echo "pico=$pico"
echo "sudo_nopass=$(sudo -n true 2>/dev/null && echo yes || echo no)"
PROBE
}

cmd=${1:-}; shift || true
case "$cmd" in

pubkey)
    gen_key
    cat "$KEY.pub"
    ;;

fingerprint)
    host=${1:?host required}; port=${2:-22}
    # scan the server's host key and print its fingerprint —
    # the caller displays it for confirmation, nothing is trusted yet
    tmp=$(mktemp)
    ssh-keyscan -T 8 -p "$port" "$host" >"$tmp" 2>/dev/null || {
        rm -f "$tmp"; echo "error=unreachable"; exit 1; }
    ssh-keygen -lf "$tmp" | awk '{print "fingerprint="$2" type="$4}'
    cat "$tmp"   # caller verifies the fingerprint, then calls trust
    rm -f "$tmp"
    ;;

trust)
    host=${1:?host required}; port=${2:-22}
    # explicit confirmation: the user approved the fingerprint — append
    tmp=$(mktemp)
    ssh-keyscan -T 8 -p "$port" "$host" >"$tmp" 2>/dev/null || {
        rm -f "$tmp"; echo "error=unreachable"; exit 1; }
    sort -u "$KH" "$tmp" -o "$KH"
    rm -f "$tmp"
    echo "trusted=$host"
    ;;

key-install)
    target=${1:?user@host required}; port=${2:-22}
    [ -n "${SSHPASS:-}" ] || { echo "error=no-password"; exit 1; }
    gen_key
    pub=$(cat "$KEY.pub")
    # password auth for this one call: installs the zero's key
    env SSHPASS="$SSHPASS" sshpass -e ssh \
        -o ConnectTimeout=8 -o UserKnownHostsFile="$KH" \
        -o StrictHostKeyChecking=yes -o PubkeyAuthentication=no \
        -o PreferredAuthentications=password -p "$port" "$target" \
        "mkdir -p ~/.ssh && chmod 700 ~/.ssh && \
         grep -qF '$pub' ~/.ssh/authorized_keys 2>/dev/null || \
         echo '$pub' >> ~/.ssh/authorized_keys && \
         chmod 600 ~/.ssh/authorized_keys && echo key_installed=yes"
    ;;

probe)
    target=${1:?user@host required}; port=${2:-22}
    if [ -n "${SSHPASS:-}" ]; then
        probe_script | env SSHPASS="$SSHPASS" sshpass -e ssh \
            -o ConnectTimeout=8 -o UserKnownHostsFile="$KH" \
            -o StrictHostKeyChecking=yes -o PubkeyAuthentication=no \
            -o PreferredAuthentications=password -p "$port" "$target" "sh -s"
    else
        probe_script | ssh -o ConnectTimeout=8 -o BatchMode=yes \
            -o UserKnownHostsFile="$KH" -o StrictHostKeyChecking=yes \
            -i "$KEY" -p "$port" "$target" "sh -s"
    fi
    ;;

install)
    target=${1:?user@host required}; comp=${2:?component}; port=${3:-22}
    case "$comp" in
        pkrecv)
            # upload sources + service unit, compile and install as root —
            # needs passwordless sudo on the remote
            tmpd=$(mktemp -d)
            cp "$SRC/zero/receiver/pkrecv.c" "$SRC/zero/receiver/pkrecv_core.c" \
               "$SRC/zero/receiver/pkrecv_core.h" "$SRC/zero/receiver/pk_hid_to_linux.h" \
               "$SRC/zero/receiver/pkrecv.service" "$tmpd/" 2>/dev/null || true
            mkdir -p "$tmpd/common/gamepad"
            cp "$SRC/common/gamepad/pkgamepad.c" "$SRC/common/gamepad/pkgamepad.h" "$tmpd/common/gamepad/"
            tar -cz -C "$tmpd" . | ssh -o ConnectTimeout=8 -o BatchMode=yes \
                -o UserKnownHostsFile="$KH" -o StrictHostKeyChecking=yes \
                -i "$KEY" -p "$port" "$target" \
                "rm -rf /tmp/pk-recv-inst && mkdir -p /tmp/pk-recv-inst && \
                 tar -xz -C /tmp/pk-recv-inst && cd /tmp/pk-recv-inst && \
                 gcc -O2 -Icommon/gamepad -o pkrecv pkrecv.c pkrecv_core.c common/gamepad/pkgamepad.c 2>&1 && \
                 sudo -n install -m755 pkrecv /usr/local/bin/pkrecv && \
                 sudo -n cp pkrecv.service /etc/systemd/system/ && \
                 sudo -n systemctl daemon-reload && \
                 sudo -n systemctl enable --now pkrecv && \
                 echo installed=pkrecv"
            rc=$?
            rm -rf "$tmpd"
            exit $rc
            ;;
        companion)
            # upload the prebuilt binary + desktop assets — user-level
            # install (no sudo except the optional polkit rule)
            tmpd=$(mktemp -d)
            csrc="$SRC/pc/companion"
            cp "$csrc/pi-keyboard-companion" "$csrc/pi-keyboard-companion.desktop" \
               "$csrc/pi-keyboard.svg" "$tmpd/" 2>/dev/null || {
                echo "error=companion-assets-missing"; rm -rf "$tmpd"; exit 2; }
            cp "$csrc/50-pi-keyboard-pkrecv.rules" "$tmpd/" 2>/dev/null || true
            tar -cz -C "$tmpd" . | ssh -o ConnectTimeout=8 -o BatchMode=yes \
                -o UserKnownHostsFile="$KH" -o StrictHostKeyChecking=yes \
                -i "$KEY" -p "$port" "$target" \
                "rm -rf /tmp/pk-comp-inst && mkdir -p /tmp/pk-comp-inst && \
                 tar -xz -C /tmp/pk-comp-inst && \
                 mkdir -p ~/.local/bin ~/.local/share/applications \
                    ~/.local/share/icons/hicolor/scalable/apps && \
                 install -m755 /tmp/pk-comp-inst/pi-keyboard-companion ~/.local/bin/ && \
                 install -m644 /tmp/pk-comp-inst/pi-keyboard-companion.desktop \
                    ~/.local/share/applications/dev.pikeyboard.companion.desktop && \
                 install -m644 /tmp/pk-comp-inst/pi-keyboard.svg \
                    ~/.local/share/icons/hicolor/scalable/apps/ && \
                 update-desktop-database ~/.local/share/applications 2>/dev/null; \
                 if [ -f /tmp/pk-comp-inst/50-pi-keyboard-pkrecv.rules ]; then \
                    sudo -n cp /tmp/pk-comp-inst/50-pi-keyboard-pkrecv.rules \
                        /etc/polkit-1/rules.d/ 2>/dev/null || true; fi; \
                 rm -rf /tmp/pk-comp-inst && echo installed=companion"
            rc=$?
            rm -rf "$tmpd"
            exit $rc
            ;;
        usbip)
            ssh -o ConnectTimeout=8 -o BatchMode=yes \
                -o UserKnownHostsFile="$KH" -o StrictHostKeyChecking=yes \
                -i "$KEY" -p "$port" "$target" \
                "sudo -n apt-get install -y usbip 2>&1 && \
                 sudo -n modprobe vhci-hcd 2>&1 && \
                 echo vhci_hcd=\$(lsmod | awk '/vhci_hcd/{print \$1}') && \
                 echo installed=usbip"
            exit $?
            ;;
        *) echo "error=unknown-component"; exit 2 ;;
    esac
    ;;

svc)
    target=${1:?user@host required}; unit=${2:?unit}; act=${3:?action}; port=${4:-22}
    case "$unit" in
        pkrecv|pi-keyboard-companion|usbipd|pk-agent) ;;
        *) echo "error=unit-not-allowed"; exit 2 ;;
    esac
    case "$act" in
        start|stop|restart|enable|disable|status) ;;
        *) echo "error=action-not-allowed"; exit 2 ;;
    esac
    ssh -o ConnectTimeout=8 -o BatchMode=yes \
        -o UserKnownHostsFile="$KH" -o StrictHostKeyChecking=yes \
        -i "$KEY" -p "$port" "$target" \
        "sudo -n systemctl $act $unit 2>&1; \
         echo svc_state=\$(systemctl is-active $unit 2>/dev/null)"
    ;;

secure)
    # SSH is the authenticated bootstrap channel.  Only public WireGuard
    # keys cross it; each private key is generated and stays on its own host.
    target=${1:?user@host required}; pcid=${2:?pc id}; peer_ip=${3:?overlay ip}; port=${4:-22}
    remote_user=${target%@*}
    case "$pcid:$peer_ip" in *[!A-Za-z0-9_.:\-]*|*..*) echo "error=invalid-peer"; exit 2;; esac
    case "$remote_user" in *[!A-Za-z0-9_.-]*|"") echo "error=invalid-user"; exit 2;; esac
    [ -x /usr/local/lib/pi-keyboard/pk-wg-zero ] || { echo "error=zero-security-not-installed"; exit 2; }
    tmpd=$(mktemp -d)
    # The deployer installs these fixed payloads on the Zero.  Do not depend
    # on a developer checkout being present on an appliance.
    if [ -r "$PAYLOAD/pk-wg-peer" ]; then
        cp "$PAYLOAD/pk-wg-peer" "$tmpd/pk-wg-peer"
        cp "$PAYLOAD/pk-agent.c" "$PAYLOAD/pk-agent.service" "$PAYLOAD/pk-agent-build.sh" "$tmpd/"
    else
        cp "$SRC/pc/security/pk-wg-peer" "$tmpd/pk-wg-peer"
        cp "$SRC/pc/agent/pk-agent.c" "$SRC/pc/agent/pk-agent.service" "$tmpd/"
        cp "$SRC/pc/agent/build.sh" "$tmpd/pk-agent-build.sh"
    fi
    if [ -r "$PAYLOAD/50-pi-keyboard-pkrecv.rules" ]; then
        cp "$PAYLOAD/50-pi-keyboard-pkrecv.rules" "$tmpd/"
    elif [ -r "$SRC/pc/companion/50-pi-keyboard-pkrecv.rules" ]; then
        cp "$SRC/pc/companion/50-pi-keyboard-pkrecv.rules" "$tmpd/"
    fi
    tar -cz -C "$tmpd" . | ssh -o ConnectTimeout=8 -o BatchMode=yes \
        -o UserKnownHostsFile="$KH" -o StrictHostKeyChecking=yes -i "$KEY" -p "$port" "$target" \
        "rm -rf /tmp/pk-security-inst && mkdir -p /tmp/pk-security-inst && tar -xz -C /tmp/pk-security-inst && \
         sudo -n apt-get update -qq && sudo -n apt-get install -y -qq wireguard-tools curl gcc pkg-config libcurl4-openssl-dev libglib2.0-dev libnss3-tools && \
         sudo -n install -d -m700 /etc/pi-keyboard/wireguard && sudo -n install -d -m755 /usr/local/lib/pi-keyboard && \
         sudo -n install -m700 /tmp/pk-security-inst/pk-wg-peer /usr/local/lib/pi-keyboard/pk-wg-peer && \
         gcc -O2 -o /tmp/pk-security-inst/pk-agent /tmp/pk-security-inst/pk-agent.c \
             \$(pkg-config --cflags --libs gio-2.0 gio-unix-2.0 libcurl) && \
         sudo -n install -m755 /tmp/pk-security-inst/pk-agent /usr/local/bin/pk-agent && \
         sudo -n install -m644 /tmp/pk-security-inst/pk-agent.service /etc/systemd/system/pk-agent.service && \
         sudo -n install -d -m755 /etc/polkit-1/rules.d 2>/dev/null; \
         sudo -n install -m644 /tmp/pk-security-inst/50-pi-keyboard-pkrecv.rules /etc/polkit-1/rules.d/ 2>/dev/null; \
         sudo -n systemctl daemon-reload && sudo -n systemctl enable pk-agent && \
         sudo -n /usr/local/lib/pi-keyboard/pk-wg-peer prepare"
    rc=$?; rm -rf "$tmpd"; [ $rc -eq 0 ] || exit $rc
    # Repeat a tiny fixed command to read the public key.  Its format is
    # validated before it reaches the local WireGuard helper.
    peer_pub=$(ssh -o ConnectTimeout=8 -o BatchMode=yes -o UserKnownHostsFile="$KH" \
        -o StrictHostKeyChecking=yes -i "$KEY" -p "$port" "$target" \
        "sudo -n /usr/local/lib/pi-keyboard/pk-wg-peer prepare" | sed -n 's/^public_key=//p' | head -n1)
    case "$peer_pub" in [A-Za-z0-9+/]*=) ;; *) echo "error=bad-peer-public-key"; exit 1;; esac
    /usr/local/lib/pi-keyboard/pk-wg-zero init >/dev/null
    zero_pub=$(/usr/local/lib/pi-keyboard/pk-wg-zero add-peer "$pcid" "$peer_pub" "$peer_ip" | sed -n 's/^zero_public_key=//p' | head -n1)
    zero_ip=$(/usr/local/lib/pi-keyboard/pk-wg-zero status | awk -F= '/^zero_address=/{print $2; exit}')
    pcwg "$pcid" "$peer_ip" || exit 1
    # The endpoint is only the WireGuard outer UDP carrier. The protected
    # transports themselves use zero_ip and never the LAN address.
    zero_lan=$(ip route get "${target#*@}" 2>/dev/null | awk '/src/{for(i=1;i<=NF;i++)if($i=="src"){print $(i+1);exit}}')
    [ -n "$zero_lan" ] || { echo "error=cannot-detect-zero-lan-address"; exit 1; }
    ssh -o ConnectTimeout=8 -o BatchMode=yes -o UserKnownHostsFile="$KH" \
        -o StrictHostKeyChecking=yes -i "$KEY" -p "$port" "$target" \
        "sudo -n /usr/local/lib/pi-keyboard/pk-wg-peer configure '$peer_ip' '$zero_pub' '$zero_ip' '$zero_lan' 51820"
    # pkrecv only accepts reports on the overlay after provisioning.  This
    # does not filter LAN ports; it simply prevents this application from
    # consuming a clear-text report on another local address.
    ssh -o ConnectTimeout=8 -o BatchMode=yes -o UserKnownHostsFile="$KH" \
        -o StrictHostKeyChecking=yes -i "$KEY" -p "$port" "$target" \
        "sudo -n install -d -m755 /etc/pi-keyboard && \
         printf '%s\\n' 'PKRECV_BIND=--bind $peer_ip' | sudo -n tee /etc/pi-keyboard/receiver.env >/dev/null && \
         sudo -n systemctl try-restart pkrecv || true"
    # Trust anchor distribution is authenticated by the same verified SSH
    # host key. The CA private key is never copied.
    ssh -o ConnectTimeout=8 -o BatchMode=yes -o UserKnownHostsFile="$KH" \
        -o StrictHostKeyChecking=yes -i "$KEY" -p "$port" "$target" \
        "sudo -n install -d -m755 /etc/pi-keyboard && sudo -n tee /etc/pi-keyboard/ca.crt >/dev/null && sudo -n chmod 644 /etc/pi-keyboard/ca.crt" \
        < /etc/pi-keyboard/tls/ca.crt
    # Firefox keeps a separate NSS trust store on many Debian desktops.
    # Install the public CA in every existing profile; the CA private key
    # never leaves the Zero.
    ssh -o ConnectTimeout=8 -o BatchMode=yes -o UserKnownHostsFile="$KH" \
        -o StrictHostKeyChecking=yes -i "$KEY" -p "$port" "$target" \
        "for p in /home/$remote_user/.mozilla/firefox/*.default*; do \
           [ -d \"\$p\" ] || continue; \
           sudo -n -u $remote_user certutil -d sql:\"\$p\" -D -n 'pi-keyboard local CA' 2>/dev/null || true; \
           sudo -n -u $remote_user certutil -d sql:\"\$p\" -A -n 'pi-keyboard local CA' -t 'C,,' -i /etc/pi-keyboard/ca.crt; \
         done"
    secret=$(pc_secret "$pcid") || exit 1
    # Existing web password stays untouched. The pairing secret follows the
    # verified SSH channel on stdin, never command arguments or JSON.
    printf '%s\n' "pc_id=$pcid" "secret=$secret" "wg_zero_ip=$zero_ip" "api_host=$zero_ip" "https_port=8443" "tls_ca=/etc/pi-keyboard/ca.crt" | \
        ssh -o ConnectTimeout=8 -o BatchMode=yes -o UserKnownHostsFile="$KH" \
            -o StrictHostKeyChecking=yes -i "$KEY" -p "$port" "$target" \
            "sudo -n tee -a /etc/pi-keyboard-agent.conf >/dev/null && sudo -n chmod 600 /etc/pi-keyboard-agent.conf && \
             sudo -n systemctl restart pk-agent && \
             curl --cacert /etc/pi-keyboard/ca.crt -sS -o /dev/null -I https://$zero_ip:8443/"
    echo "secure=ok"; echo "wg_address=$peer_ip"; echo "zero_wg_address=$zero_ip"
    ;;

uninstall)
    target=${1:?user@host required}; comp=${2:?component}; port=${3:-22}
    case "$comp" in
        pkrecv)
            ssh -o ConnectTimeout=8 -o BatchMode=yes \
                -o UserKnownHostsFile="$KH" -o StrictHostKeyChecking=yes \
                -i "$KEY" -p "$port" "$target" \
                "sudo -n systemctl disable --now pkrecv 2>/dev/null; \
                 sudo -n rm -f /usr/local/bin/pkrecv /etc/systemd/system/pkrecv.service \
                    /etc/pi-keyboard/receiver.env; \
                 sudo -n systemctl daemon-reload; echo uninstalled=pkrecv"
            ;;
        usbip)
            ssh -o ConnectTimeout=8 -o BatchMode=yes \
                -o UserKnownHostsFile="$KH" -o StrictHostKeyChecking=yes \
                -i "$KEY" -p "$port" "$target" \
                "sudo -n modprobe -r vhci-hcd 2>/dev/null; \
                 sudo -n apt-get remove -y usbip 2>&1 | tail -2; \
                 echo uninstalled=usbip"
            ;;
        companion)
            ssh -o ConnectTimeout=8 -o BatchMode=yes \
                -o UserKnownHostsFile="$KH" -o StrictHostKeyChecking=yes \
                -i "$KEY" -p "$port" "$target" \
                "systemctl --user disable --now pi-keyboard-companion 2>/dev/null; \
                 rm -f ~/.local/bin/pi-keyboard-companion \
                    ~/.config/systemd/user/pi-keyboard-companion.service \
                    ~/.local/share/applications/dev.pikeyboard.companion.desktop \
                    ~/.local/share/icons/hicolor/scalable/apps/pi-keyboard.svg 2>/dev/null; \
                 update-desktop-database ~/.local/share/applications 2>/dev/null; \
                 echo uninstalled=companion"
            ;;
        agent|secure)
            # full deprovisioning: agent service + wireguard overlay +
            # trust anchor + agent/receiver conf — the secure op can
            # then be re-tested from scratch
            ssh -o ConnectTimeout=8 -o BatchMode=yes \
                -o UserKnownHostsFile="$KH" -o StrictHostKeyChecking=yes \
                -i "$KEY" -p "$port" "$target" \
                "sudo -n systemctl disable --now pk-agent 2>/dev/null; \
                 sudo -n rm -f /usr/local/bin/pk-agent /usr/local/bin/pk-agent.py \
                    /etc/systemd/system/pk-agent.service; \
                 sudo -n systemctl disable --now wg-quick@pk0 2>/dev/null; \
                 sudo -n rm -f /etc/wireguard/pk0.conf \
                    /etc/pi-keyboard-agent.conf /etc/pi-keyboard/receiver.env; \
                 sudo -n rm -rf /etc/pi-keyboard/wireguard /etc/pi-keyboard/ca.crt \
                    /etc/pi-keyboard/ca.key; \
                 sudo -n rm -f /usr/local/lib/pi-keyboard/pk-wg-peer; \
                 sudo -n systemctl daemon-reload; sudo -n systemctl try-restart pkrecv || true; \
                 echo uninstalled=agent"
            ;;
        *) echo "error=unknown-component"; exit 2 ;;
    esac
    ;;

*) echo "usage: pk-remote {pubkey|fingerprint|trust|key-install|probe|install|svc|secure|uninstall} ..." >&2; exit 2 ;;
esac
