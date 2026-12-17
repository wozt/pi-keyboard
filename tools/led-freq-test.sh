#!/bin/bash
# led-freq-test.sh — hybrid freq+duty "brightness" on the Zero's ACT led
#
# two-segment curve:
#   100       = solid on
#   50..99    = 50% duty blink, frequency = level*2 hz (99→~200hz,
#               50→~100hz — lower gets too blinky so we stop there)
#   1..49     = freq frozen at 100hz, luminosity distributed as duty:
#               level 50 → ~50% duty (seamless with the freq segment),
#               level →0 → near-dark
#   0         = off
#
# stops pkdaemon, interactive arrows, restores trigger on exit and
# prints the restart command — does NOT restart it itself.
#
# keys:  ↑  +8    ↓  -8    →  +1    ←  -1    +/- same    q  quit
# run:   bash ~/led-freq-test.sh   (sudo re-execed automatically)

set -u
LED=/sys/class/leds/ACT
LVL_FILE=$(mktemp /tmp/led-freq.XXXXXX)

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
    rm -f "$LVL_FILE"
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

lvl=50
echo "$lvl" > "$LVL_FILE"

# background blinker: 50% duty, frequency = lvl*2 hz (half-period =
# 1/(lvl*4) s). file read is a builtin; times recompute on change only.
(
    exec 9> "$LED/brightness"
    last=-1
    while :; do
        l=$(<"$LVL_FILE") || l=0
        if [ "$l" != "$last" ]; then
            last=$l
            if [ "$l" -ge 100 ]; then mode=solid
            elif [ "$l" -le 0 ]; then mode=off
            elif [ "$l" -ge 50 ]; then
                mode=pwm
                on_t=$(awk "BEGIN{printf \"%.4f\", 1/($l*4)}")
                off_t=$on_t
            else
                mode=pwm
                on_t=$(awk "BEGIN{printf \"%.4f\", $l*0.0001}")
                off_t=$(awk "BEGIN{printf \"%.4f\", 0.01-$l*0.0001}")
            fi
        fi
        case $mode in
            solid) printf 1 >&9; sleep 0.02 ;;
            off)   printf 0 >&9; sleep 0.02 ;;
            pwm)   printf 1 >&9; sleep "$on_t"
                   printf 0 >&9; sleep "$off_t" ;;
        esac
    done
) &
PWM_PID=$!

tput civis 2>/dev/null
echo "ACT led frequency tuner — level 0-100"
echo "  ↑  +8    ↓  -8    →  +1    ←  -1    +/- same    q  quit"
while :; do
    if [ "$lvl" -ge 100 ]; then desc="solid"
    elif [ "$lvl" -le 0 ]; then desc="off"
    elif [ "$lvl" -ge 50 ]; then desc="$((lvl * 2))hz"
    else desc="${lvl}% duty @100hz"; fi
    printf "\r  level: %3d/100  (%s)   " "$lvl" "$desc"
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
    lvl=$((lvl + key))
    [ "$lvl" -gt 100 ] && lvl=100
    [ "$lvl" -lt 0 ] && lvl=0
    echo "$lvl" > "$LVL_FILE"
done
