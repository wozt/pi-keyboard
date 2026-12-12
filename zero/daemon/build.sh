#!/bin/sh
# build pkdaemon natively on the Raspberry Pi Zero (aarch64)
set -eu
cd "$(dirname "$0")"
gcc -O2 -Wall -Wextra -o pkdaemon pkdaemon.c pkrouter.c ../../common/protocol/src/pk_protocol.c \
    -I../../common/protocol/include -I.
echo "built: $(ls -la pkdaemon)"
