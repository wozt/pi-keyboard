#!/bin/sh
# installation du compagnon pi-keyboard sur PC linux debian:
# - copie le binaire dans ~/.local/bin
# - installe la regle polkit autorisant le controle de pkrecv.service
#   sans mot de passe pour les utilisateurs locaux actifs
set -eu
cd "$(dirname "$0")"
[ -x pi-keyboard-companion ] || ./build.sh
mkdir -p "$HOME/.local/bin"
cp pi-keyboard-companion "$HOME/.local/bin/"
echo "compagnon installe dans ~/.local/bin/pi-keyboard-companion"
echo "installation de la regle polkit (sudo):"
sudo cp 50-pi-keyboard-pkrecv.rules /etc/polkit-1/rules.d/
sudo systemctl try-restart polkit 2>/dev/null || true
echo "regle polkit installee: controle de pkrecv sans mot de passe"
