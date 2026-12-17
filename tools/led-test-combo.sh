#!/bin/bash
# led-test-combo.sh — compare the ACT led at: 255 solid, 1 solid,
# duty-1 inside a 100hz blink, duty-1 inside a 50hz blink.
#
# stops pkdaemon, each state stays until Enter (q to bail), restores
# the trigger and prints the restart command — does NOT restart it.
#
# run:   bash ~/led-test-combo.sh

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

# show <duty 0-255> <blink half-period ms, 0 = continuous>
# pwm in python: bash sleep floors at ~1ms so sub-25% duties were
# garbage — python reaches the ~100us pulses the daemon produces
show() {
    local duty=$1 bh=$2
    (
        python3 - "$duty" "$bh" "$LED" <<'PY'
import sys, time
duty = int(sys.argv[1]); bh = float(sys.argv[2]) / 1000
f = open(sys.argv[3] + "/brightness", "w", buffering=1)
on_t = 0.004 * duty / 255; off_t = 0.004 - on_t
if duty >= 255:
    f.write('1'); f.flush(); time.sleep(9999)
elif duty <= 0:
    f.write('0'); f.flush(); time.sleep(9999)
elif bh <= 0:
    while True:
        f.write('1'); f.flush(); time.sleep(on_t)
        f.write('0'); f.flush(); time.sleep(off_t)
else:
    while True:
        t = time.time()
        while time.time() < t + bh:
            f.write('1'); f.flush(); time.sleep(on_t)
            f.write('0'); f.flush(); time.sleep(off_t)
        f.write('0'); f.flush(); time.sleep(bh)
PY
    ) &
    PWM_PID=$!
}

echo "Enter = next level, q = quit"
for spec in "255 solid" "1 solid (4ms pwm)" "1 inside 100hz blink" "1 inside 50hz blink"; do
    case "$spec" in
        "255 solid")            show 255 0 ;;
        "1 solid (4ms pwm)")    show 1 0 ;;
        "1 inside 100hz blink") show 1 5 ;;
        "1 inside 50hz blink")  show 1 10 ;;
    esac
    echo ">>> $spec"
    read -r ans
    [ "$ans" = "q" ] && break
    kill "$PWM_PID" 2>/dev/null; wait "$PWM_PID" 2>/dev/null
    PWM_PID=""
done
