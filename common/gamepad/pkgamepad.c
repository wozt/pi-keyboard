#include "pkgamepad.h"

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
