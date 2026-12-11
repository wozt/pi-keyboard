#!/usr/bin/env bash
set -euo pipefail

# Dépendances des composants exécutés sur le Raspberry Pi Zero (Raspberry Pi OS Lite 64 bits / Debian 13 aarch64).
sudo apt-get update
sudo apt-get install -y --no-install-recommends python3 python3-serial python3-flask curl ca-certificates

python3 --version
python3 - <<'PY'
import serial
print(f"pyserial {serial.VERSION}")
try:
    import flask
    print(f"flask {flask.__version__}")
except ImportError:
    print("flask non installé")
PY
