#include "../../common/gamepad/pkgamepad.h"
#include <stdio.h>
#include <string.h>

static int checks, fails;
#define CK(x) do { checks++; if (!(x)) { fails++; printf("FAIL %d: %s\n", checks, #x); } } while (0)

int main(void) {
    CK(pkgp_normalize_signed(-32768, -32768, 32767, 0) == -32767);
    CK(pkgp_normalize_signed(0, -32768, 32767, 1000) == 0);
    CK(pkgp_normalize_signed(32767, -32768, 32767, 0) == 32767);
    CK(pkgp_normalize_trigger(0, 0, 255, 4) == 0);
    CK(pkgp_normalize_trigger(255, 0, 255, 4) == 65535);
    struct pkgp_report in = { .buttons = 0x12345, .lx = -123, .ly = 456,
                              .rx = -789, .ry = 321, .lt = 42, .rt = 65535 }, out;
    uint8_t wire[PKGP_REPORT_LEN];
    pkgp_encode(wire, &in); pkgp_decode(&out, wire);
    CK(!memcmp(&in, &out, sizeof(in)));
    in.buttons = (1u << PKGP_SOUTH) | (1u << PKGP_NORTH) |
                 (1u << PKGP_TL) | (1u << PKGP_DPAD_UP);
    pkgp_hid_encode(wire, &in);
    /* positional output: SOUTH→bit0, NORTH(=X phys)→bit4, TL→bit6, hat up→0 */
    CK(wire[0] == 0x51 && wire[1] == 0 && wire[2] == 0 && wire[3] == 0);
    in.buttons = 0; pkgp_hid_encode(wire, &in);
    CK(wire[2] == 8); /* neutral Hat uses HID null state */
    /* Full button/hat regression */
    {
        const unsigned hid_bits[13] = {0,1,4,3,6,7,8,9,10,11,12,13,14};
        struct pkgp_report gp = {0};
        for (unsigned i = 0; i < 13; ++i) {
            gp.buttons = 1u << i;
            pkgp_hid_encode(wire, &gp);
            unsigned bits = (unsigned)wire[0] | ((unsigned)wire[1] << 8);
            CK(bits == (1u << hid_bits[i]));
            CK(wire[2] == 8 && wire[3] == 0);
        }
        const unsigned dpad[4] = {PKGP_DPAD_UP, PKGP_DPAD_RIGHT,
                                  PKGP_DPAD_DOWN, PKGP_DPAD_LEFT};
        for (unsigned i = 0; i < 4; ++i) {
            gp.buttons = 1u << dpad[i];
            pkgp_hid_encode(wire, &gp);
            CK(wire[2] == i*2);
            CK(wire[0] == 0 && wire[1] == 0);
        }
        gp.buttons = (1u << PKGP_DPAD_UP) | (1u << PKGP_DPAD_RIGHT);
        pkgp_hid_encode(wire, &gp); CK(wire[2] == 1);
        gp.buttons = (1u << PKGP_DPAD_DOWN) | (1u << PKGP_DPAD_RIGHT);
        pkgp_hid_encode(wire, &gp); CK(wire[2] == 3);
        gp.buttons = (1u << PKGP_DPAD_DOWN) | (1u << PKGP_DPAD_LEFT);
        pkgp_hid_encode(wire, &gp); CK(wire[2] == 5);
        gp.buttons = (1u << PKGP_DPAD_UP) | (1u << PKGP_DPAD_LEFT);
        pkgp_hid_encode(wire, &gp); CK(wire[2] == 7);
        gp.buttons = 0; gp.lx = -123; gp.lt = 42; gp.rt = 65535;
        pkgp_hid_encode(wire, &gp);
        CK(wire[4] == 0x85 && wire[5] == 0xff);
        CK(wire[12] == 42 && wire[13] == 0);
        CK(wire[14] == 0xff && wire[15] == 0xff);
    }
    /* Regression: face-button positions are positional on the wire —
     * PKGP_NORTH (xpad X) must land on usage 5 / WEST slot and
     * PKGP_WEST (xpad Y) on usage 4 / NORTH slot. */
    in.buttons = 1u << PKGP_WEST; /* physical Y (top face button) */
    pkgp_hid_encode(wire, &in);
    CK((wire[0] & (1u << 3)) != 0);
    CK((wire[0] & (1u << 4)) == 0);
    in.buttons = 1u << PKGP_NORTH; /* physical X (left face button) */
    pkgp_hid_encode(wire, &in);
    CK((wire[0] & (1u << 4)) != 0);
    CK((wire[0] & (1u << 3)) == 0);
    /* Hat value must be 8 at rest and 0..7 for the eight directions. */
    in.buttons = 0;
    pkgp_hid_encode(wire, &in);
    CK(wire[2] == 8);
    in.buttons = 1u << PKGP_DPAD_LEFT;
    pkgp_hid_encode(wire, &in);
    CK(wire[2] == 6);
    in.buttons = 1u << PKGP_DPAD_RIGHT;
    pkgp_hid_encode(wire, &in);
    CK(wire[2] == 2);
    in.buttons = 1u << PKGP_DPAD_UP;
    pkgp_hid_encode(wire, &in);
    CK(wire[2] == 0);
    in.buttons = 1u << PKGP_DPAD_DOWN;
    pkgp_hid_encode(wire, &in);
    CK(wire[2] == 4);
    /* Combo: A + RT + down-right cohabitent — boutons, gâchette et hat. */
    in.buttons = (1u << PKGP_SOUTH) | (1u << PKGP_DPAD_DOWN) |
                 (1u << PKGP_DPAD_RIGHT);
    in.rt = 40000;
    pkgp_hid_encode(wire, &in);
    CK((wire[0] & 0x01) != 0 && wire[2] == 3 &&
       wire[14] == (40000 & 0xff) && wire[15] == (40000 >> 8));
    printf("%d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
