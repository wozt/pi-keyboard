#!/bin/bash
# builds and installs the pkflash native updater + the pi-keyboard-flash wrapper
set -e
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
bash "$SCRIPT_DIR/build.sh"
install -m 0755 "$SCRIPT_DIR/pkflash" /usr/local/bin/pkflash
# compatibility wrapper preserving the historical command name
cat > /usr/local/bin/pi-keyboard-flash <<'WRAP'
#!/bin/bash
exec /usr/local/bin/pkflash "$@"
WRAP
chmod 0755 /usr/local/bin/pi-keyboard-flash
echo "pkflash installed (pi-keyboard-flash wrapper updated)"
