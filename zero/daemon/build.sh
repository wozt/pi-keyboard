#!/bin/sh
# build pkdaemon natively on the Raspberry Pi Zero (aarch64)
set -eu
cd "$(dirname "$0")"
gcc -O2 -Wall -Wextra -o pkdaemon pkdaemon.c pkrouter.c pkgraph.c pkuv.c \
    ../../common/protocol/src/pk_protocol.c ../../common/patchbay/pkcap.c \
    ../../common/patchbay/pkmodel.c ../../common/gamepad/pkgamepad.c \
    -I../../common/protocol/include -I../../common/patchbay -I../../common/gamepad -I.
echo "built: $(ls -la pkdaemon)"
