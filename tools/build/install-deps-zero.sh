#!/usr/bin/env bash
set -euo pipefail

# Dépendances des composants exécutés sur le Raspberry Pi Zero (Raspberry Pi OS Lite 64 bits / Debian 13 aarch64).
sudo apt-get update
sudo apt-get install -y --no-install-recommends curl ca-certificates

