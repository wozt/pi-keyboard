#!/bin/sh
# build pk-agent (C, gio+libcurl) on the host pc
set -eu
cd "$(dirname "$0")"
gcc -O2 -Wall -Wextra -o pk-agent pk-agent.c \
    $(pkg-config --cflags --libs gio-2.0 gio-unix-2.0 libcurl)
echo "built: $(ls -la pk-agent)"
