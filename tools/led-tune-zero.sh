#!/bin/bash
# led-tune-zero.sh — ACT led brightness tuner for the Pi Zero
#
# pkdaemon owns /sys/class/leds/ACT (pwm activity led), so this tool
# stops the daemon, takes the led, and lets you step the perceived
# brightness 0-255 with keys while watching the real led. the number
# is a pwm duty on a 0-255 scale (≈ %). on quit the trigger is
# restored and the command to restart pkdaemon is printed — it does
# NOT restart it itself.
#
# keys:  ↑  +8    ↓  -8    →  +1    ←  -1    +/- same    q  quit
# run:   bash ~/led-tune-zero.sh   (sudo is re-execed automatically)

set -u
LED=/sys/class/leds/ACT
DUTY_FILE=$(mktemp /tmp/led-tune-duty.XXXXXX)

if [ "$(id -u)" -ne 0 ]; then
    exec sudo bash "$0" "$@"
fi
if [ ! -d "$LED" ]; then
    echo "error: $LED not found" >&2
    exit 1
fi

PWM_PID=""
SAVED_TRIGGER=""

cleanup() {
    [ -n "$PWM_PID" ] && kill "$PWM_PID" 2>/dev/null
    wait "$PWM_PID" 2>/dev/null
    echo 1 > "$LED/brightness" 2>/dev/null
    [ -n "$SAVED_TRIGGER" ] && echo "$SAVED_TRIGGER" > "$LED/trigger" 2>/dev/null
    rm -f "$DUTY_FILE"
    tput cnorm 2>/dev/null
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

val=1
echo "$val" > "$DUTY_FILE"

# background pwm: duty = val/255 over a 4ms period — in python, since
# bash sleep floors at ~1ms and makes every duty below ~25% way too
# bright (that's why "1" looked nothing like the daemon's 1%)
python3 - "$DUTY_FILE" "$LED" <<'PY' &
import sys, time
duty_file, led = sys.argv[1], sys.argv[2]
f = open(led + "/brightness", "w", buffering=1)
on_t = off_t = 0
last = -1
while True:
    try:
        duty = int(open(duty_file).read().strip())
    except Exception:
        duty = 0
    if duty != last:
        last = duty
        on_t = 0.004 * duty / 255
        off_t = 0.004 - on_t
    if duty >= 255:
        f.write('1'); f.flush(); time.sleep(0.02)
    elif duty <= 0:
        f.write('0'); f.flush(); time.sleep(0.02)
    else:
        f.write('1'); f.flush(); time.sleep(on_t)
        f.write('0'); f.flush(); time.sleep(off_t)
PY
PWM_PID=$!
PWM_PID=$!

tput civis 2>/dev/null
echo "ACT led tuner — brightness 0-255 (pwm duty)"
echo "  ↑  +8    ↓  -8    →  +1    ←  -1    +/- same    q  quit"
while :; do
    printf "\r  brightness: %3d/255  (%3d%%)   " "$val" $((val * 100 / 255))
    IFS= read -rsn1 key || break
    case "$key" in
        $'\x1b')
            IFS= read -rsn2 seq || break
            case "$seq" in
                "[A") key=+8 ;;
                "[B") key=-8 ;;
                "[C") key=+1 ;;
                "[D") key=-1 ;;
                *)    continue ;;
            esac ;;
        +) key=+8 ;;
        -) key=-8 ;;
        q|x) break ;;
        *) continue ;;
    esac
    val=$((val + key))
    [ "$val" -gt 255 ] && val=255
    [ "$val" -lt 0 ] && val=0
    echo "$val" > "$DUTY_FILE"
done
