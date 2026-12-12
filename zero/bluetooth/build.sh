#!/bin/sh
# build pkbt sur le Zero (nécessite libglib2.0-dev)
set -eu
cd "$(dirname "$0")"
gcc -O2 -Wall -Wextra -o pkbt pkbt.c $(pkg-config --cflags --libs gio-2.0 gio-unix-2.0 glib-2.0) -lbluetooth
echo "built: $(ls -la pkbt)"
