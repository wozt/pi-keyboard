#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
python3 -m compileall -q "$ROOT/common/protocol/python" "$ROOT/zero/updater"
mkdir -p "$ROOT/build/host"
gcc -std=c11 -Wall -Wextra -Werror -O2 \
  -I"$ROOT/common/protocol/include" \
  "$ROOT/tests/test_pk_protocol.c" "$ROOT/common/protocol/src/pk_protocol.c" \
  -o "$ROOT/build/host/test_pk_protocol"
"$ROOT/build/host/test_pk_protocol"
python3 -m unittest discover -s "$ROOT/tests" -p 'test_*.py' -v
echo "Composants Zero/Python validés syntaxiquement et tests unitaires exécutés"
