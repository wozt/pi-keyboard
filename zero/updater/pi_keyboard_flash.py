#!/bin/bash
# pi-keyboard-flash: compatibility wrapper around the native pkflash binary.
# historically this was a python script; the implementation is now pure C.
exec "$(dirname "$(readlink -f "$0")")/pkflash" "$@"
