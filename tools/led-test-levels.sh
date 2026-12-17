#!/bin/bash
# led-test-levels.sh — quick check of the ACT led at 255, 75, 1, 0
#
# stops pkdaemon, shows each level long enough to look at it
# (Enter to advance, q to bail), restores the trigger and prints the
# command to restart pkdaemon — it does NOT restart it itself.
#
# run:   bash ~/led-test-levels.sh

set -u
LED=/sys/class/leds/ACT

if [ "$(id -u)" -ne 0 ]; then
    exec sudo bash "$0" "$@"
fi

PWM_PID=""
SAVED_TRIGGER=""

cleanup() {
    [ -n "$PWM_PID" ] && kill "$PWM_PID" 2>/dev/null
    wait "$PWM_PID" 2>/dev/null
    echo 1 > "$LED/brightness" 2>/dev/null
    [ -n "$SAVED_TRIGGER" ] && echo "$SAVED_TRIGGER" > "$LED/trigger" 2>/dev/null
    echo ""
    echo "trigger restored. pkdaemon is still stopped — restart it with:"
    echo "  sudo systemctl start pkdaemon"
}
trap cleanup EXIT
trap 'exit 130' INT TERM

echo "stopping pkdaemon..."
systemctl stop pkdaemon
SAVED_TRIGGER=$(grep -o '\[[a-zA-Z0-9_-]*\]' "$LED/trigger" 2>/dev/null | tr -d '[]')
echo none > "$LED/trigger"

# show one level until told to stop — pwm in python: bash sleep
# floors at ~1ms so sub-25% duties were garbage
show_level() {
    local duty=$1
    (
        python3 - "$duty" "$LED" <<'PY'
import sys, time
duty = int(sys.argv[1])
f = open(sys.argv[2] + "/brightness", "w", buffering=1)
on_t = 0.004 * duty / 255; off_t = 0.004 - on_t
if duty >= 255:
    f.write('1'); f.flush(); time.sleep(9999)
elif duty <= 0:
    f.write('0'); f.flush(); time.sleep(9999)
else:
    while True:
        f.write('1'); f.flush(); time.sleep(on_t)
        f.write('0'); f.flush(); time.sleep(off_t)
PY
    ) &
    PWM_PID=$!
}

for level in 255 75 1 0; do
    show_level "$level"
    echo ">>> level $level  (Enter = next, q = quit)"
    read -r ans
    [ "$ans" = "q" ] && break
    kill "$PWM_PID" 2>/dev/null; wait "$PWM_PID" 2>/dev/null
    PWM_PID=""
done
