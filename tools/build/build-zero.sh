#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)

# native components
bash "$ROOT/zero/updater/build.sh"
bash "$ROOT/zero/web/build.sh"

# protocol unit tests (C)
mkdir -p "$ROOT/build/host"
gcc -std=c11 -Wall -Wextra -Werror -O2 \
  -I"$ROOT/common/protocol/include" \
  "$ROOT/tests/test_pk_protocol.c" "$ROOT/common/protocol/src/pk_protocol.c" \
  -o "$ROOT/build/host/test_pk_protocol"
"$ROOT/build/host/test_pk_protocol"
echo "Zero components validated: pkflash, pkweb, C protocol tests"
