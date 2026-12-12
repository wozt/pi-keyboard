#!/bin/bash
# builds pkflash (native C firmware updater)
set -e
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
cc -Wall -Wextra -O2 \
    -o "$SCRIPT_DIR/pkflash" \
    "$SCRIPT_DIR/pkflash.c" \
    "$ROOT/common/protocol/src/pk_protocol.c" \
    "$ROOT/common/sha256/sha256.c" \
    -I"$ROOT/common/protocol/include" \
    -I"$ROOT/common/sha256"
echo "built: $SCRIPT_DIR/pkflash"
