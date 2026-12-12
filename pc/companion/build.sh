#!/bin/sh
# build du compagnon GTK3 sur PC linux
set -eu
cd "$(dirname "$0")"
gcc -O2 -Wall -Wextra -o pi-keyboard-companion pi-keyboard-companion.c $(pkg-config --cflags --libs gtk+-3.0)
echo "built: $(ls -la pi-keyboard-companion)"
