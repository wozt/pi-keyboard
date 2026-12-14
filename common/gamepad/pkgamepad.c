#include "pkgamepad.h"

#include <stdbool.h>

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }

int16_t pkgp_normalize_signed(int v, int lo, int hi, int flat) {
    if (hi <= lo) return 0;
    int center = lo + (hi - lo) / 2;
    int d = v - center;
    if (d >= -flat && d <= flat) return 0;
    int span = d < 0 ? center - lo : hi - center;
    if (span <= flat) return d < 0 ? -32767 : 32767;
    int64_t scaled = (int64_t)(d < 0 ? -(d + flat) : d - flat) * 32767;
    int n = (int)(scaled / (span - flat));
    if (d < 0) n = -n;
    if (n > 32767) n = 32767;
    if (n < -32767) n = -32767;
    return (int16_t)n;
}

uint16_t pkgp_normalize_trigger(int v, int lo, int hi, int flat) {
    if (hi <= lo) return 0;
    if (v <= lo + flat) return 0;
    int span = hi - lo - flat;
    if (span <= 0) return 65535;
    int n = (int)(((int64_t)(v - lo - flat) * 65535) / span);
    if (n > 65535) n = 65535;
    return (uint16_t)n;
}

void pkgp_encode(uint8_t out[PKGP_REPORT_LEN], const struct pkgp_report *r) {
    out[0] = (uint8_t)r->buttons; out[1] = (uint8_t)(r->buttons >> 8);
    out[2] = (uint8_t)(r->buttons >> 16); out[3] = (uint8_t)(r->buttons >> 24);
    put16(out + 4, (uint16_t)r->lx); put16(out + 6, (uint16_t)r->ly);
    put16(out + 8, (uint16_t)r->rx); put16(out + 10, (uint16_t)r->ry);
    put16(out + 12, r->lt); put16(out + 14, r->rt);
}

void pkgp_decode(struct pkgp_report *r, const uint8_t in[PKGP_REPORT_LEN]) {
    r->buttons = (uint32_t)in[0] | ((uint32_t)in[1] << 8) |
                 ((uint32_t)in[2] << 16) | ((uint32_t)in[3] << 24);
    r->lx = (int16_t)get16(in + 4); r->ly = (int16_t)get16(in + 6);
    r->rx = (int16_t)get16(in + 8); r->ry = (int16_t)get16(in + 10);
    r->lt = get16(in + 12); r->rt = get16(in + 14);
}

void pkgp_hid_encode(uint8_t out[PKGP_REPORT_LEN], const struct pkgp_report *r) {
    /* HID gamepad button usages map to Linux as:
     * 1 South, 2 East, 3 C, 4 North, 5 West, 6 Z, 7 TL, 8 TR…
     * PKGP_* keeps the evdev naming (NORTH = code 0x133, emitted for the
     * Xbox X button), but browsers map generic pads POSITIONALLY:
     * NORTH is the top face slot (shown "Y"), WEST the left slot ("X").
     * Xbox X must therefore land on usage 5 and Y on usage 4 so the
     * rendered labels match the physical buttons (mozilla #2000789).
     * The C/Z reserved slots stay clear rather than shifting buttons. */
    static const uint8_t hid_bit[] = {
        [PKGP_SOUTH] = 0, [PKGP_EAST] = 1,
        [PKGP_NORTH] = 4, [PKGP_WEST] = 3,
        [PKGP_TL] = 6, [PKGP_TR] = 7,
        [PKGP_TL2] = 8, [PKGP_TR2] = 9,
        [PKGP_SELECT] = 10, [PKGP_START] = 11, [PKGP_MODE] = 12,
        [PKGP_THUMBL] = 13, [PKGP_THUMBR] = 14,
    };
    uint32_t buttons = 0;
    for (unsigned b = PKGP_SOUTH; b <= PKGP_THUMBR; b++)
        if (r->buttons & (1u << b)) buttons |= 1u << hid_bit[b];

    /* HID Hat: 0=up, 1=up/right, … 7=up/left, 8=null. */
    bool up = r->buttons & (1u << PKGP_DPAD_UP);
    bool down = r->buttons & (1u << PKGP_DPAD_DOWN);
    bool left = r->buttons & (1u << PKGP_DPAD_LEFT);
    bool right = r->buttons & (1u << PKGP_DPAD_RIGHT);
    uint8_t hat = 8;
    if (up && !down) hat = right && !left ? 1 : left && !right ? 7 : 0;
    else if (down && !up) hat = right && !left ? 3 : left && !right ? 5 : 4;
    else if (right && !left) hat = 2;
    else if (left && !right) hat = 6;

    out[0] = (uint8_t)buttons;
    out[1] = (uint8_t)(buttons >> 8);
    out[2] = hat;                 /* high nibble is descriptor padding */
    out[3] = 0;
    put16(out + 4, (uint16_t)r->lx); put16(out + 6, (uint16_t)r->ly);
    put16(out + 8, (uint16_t)r->rx); put16(out + 10, (uint16_t)r->ry);
    put16(out + 12, r->lt); put16(out + 14, r->rt);
}
