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
#
# security: strict host key checking against a dedicated known_hosts;
# password auth only via the SSHPASS env var (never on argv/logs);
# all remote commands run through a fixed whitelist — the web API
# cannot inject shell.
set -eu

PKDIR=${PKDIR:-/etc/pi-keyboard}
KH="$PKDIR/known_hosts"
KEY="$PKDIR/ssh/id_ed25519"
SRC=${PK_SRC:-/home/wozt/pi-keyboard}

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
echo "companion=$(command -v pi-keyboard-companion || echo no)"
echo "companion_svc=$(systemctl --user is-active pi-keyboard-companion 2>/dev/null || echo unknown)"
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
            echo "error=companion-install-not-yet (install via package)"
            exit 2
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
        pkrecv|pi-keyboard-companion|usbipd) ;;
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

uninstall)
    target=${1:?user@host required}; comp=${2:?component}; port=${3:-22}
    case "$comp" in
        pkrecv)
            ssh -o ConnectTimeout=8 -o BatchMode=yes \
                -o UserKnownHostsFile="$KH" -o StrictHostKeyChecking=yes \
                -i "$KEY" -p "$port" "$target" \
                "sudo -n systemctl disable --now pkrecv 2>/dev/null; \
                 sudo -n rm -f /usr/local/bin/pkrecv /etc/systemd/system/pkrecv.service; \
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
                    ~/.config/systemd/user/pi-keyboard-companion.service 2>/dev/null; \
                 echo uninstalled=companion"
            ;;
        *) echo "error=unknown-component"; exit 2 ;;
    esac
    ;;

*) echo "usage: pk-remote {pubkey|fingerprint|trust|key-install|probe|install|svc|uninstall} ..." >&2; exit 2 ;;
esac
