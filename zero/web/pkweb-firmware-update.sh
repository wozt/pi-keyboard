#!/bin/bash
# firmware update wrapper used by pkweb: the daemon owns the UART, so it
# must be stopped while pkflash talks to the bootloader, then restarted.
# the keyboard is dead for the duration of the update (a few seconds).
set -u
systemctl stop pkdaemon
sleep 0.5
/usr/local/bin/pkflash --port /dev/serial0 --baud 115200 update "$1"
rc=$?
systemctl start pkdaemon
exit $rc
