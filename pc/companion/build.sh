#!/bin/sh
# build du compagnon GTK3 sur PC linux
set -eu
cd "$(dirname "$0")"
AI=""
if pkg-config --exists ayatana-appindicator3-0.1 2>/dev/null; then
    AI="-DHAVE_APPINDICATOR $(pkg-config --cflags --libs ayatana-appindicator3-0.1)"
fi
gcc -O2 -Wall -Wextra -o pi-keyboard-companion pi-keyboard-companion.c $(pkg-config --cflags --libs gtk+-3.0) $AI
echo "built: $(ls -la pi-keyboard-companion)"
