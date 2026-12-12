#!/bin/bash
# builds pkweb (native C web backend)
set -e
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
cc -Wall -Wextra -O2 -pthread \
    -o "$SCRIPT_DIR/pkweb" \
    "$SCRIPT_DIR/pkweb.c" \
    "$ROOT/common/sha256/sha256.c" \
    -I"$ROOT/common/sha256"
echo "built: $SCRIPT_DIR/pkweb"
