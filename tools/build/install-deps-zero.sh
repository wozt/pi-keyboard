#!/usr/bin/env bash
set -euo pipefail

# Dependencies of the components running on the Raspberry Pi Zero (Raspberry Pi OS Lite 64-bit / Debian 13 aarch64).
sudo apt-get update
sudo apt-get install -y --no-install-recommends curl ca-certificates

