#!/bin/sh
# installation du compagnon pi-keyboard sur PC linux debian:
# - binary in ~/.local/bin
# - applications menu entry (.desktop)
# - polkit rule: pkrecv control without password
# - autostart is configured from the companion (checkbox)
set -eu
cd "$(dirname "$0")"
[ -x pi-keyboard-companion ] || ./build.sh
mkdir -p "$HOME/.local/bin"
cp pi-keyboard-companion "$HOME/.local/bin/"
mkdir -p "$HOME/.local/share/icons/hicolor/scalable/apps"
cp pi-keyboard.svg "$HOME/.local/share/icons/hicolor/scalable/apps/"
gtk-update-icon-cache "$HOME/.local/share/icons/hicolor" 2>/dev/null || true
mkdir -p "$HOME/.local/share/applications"
cp pi-keyboard-companion.desktop "$HOME/.local/share/applications/dev.wozt.pi-keyboard-companion.desktop"
rm -f "$HOME/.local/share/applications/pi-keyboard-companion.desktop"
update-desktop-database "$HOME/.local/share/applications" 2>/dev/null || true
echo "compagnon installe: menu applications + ~/.local/bin/pi-keyboard-companion"
if [ ! -f /etc/polkit-1/rules.d/50-pi-keyboard-pkrecv.rules ]; then
    sudo cp 50-pi-keyboard-pkrecv.rules /etc/polkit-1/rules.d/
    sudo systemctl try-restart polkit 2>/dev/null || true
    echo "regle polkit installee"
fi
