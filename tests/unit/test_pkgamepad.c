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
    CK(wire[0] == 0x49 && wire[1] == 0 && wire[2] == 0 && wire[3] == 0);
    in.buttons = 0; pkgp_hid_encode(wire, &in);
    CK(wire[2] == 8); /* neutral Hat uses HID null state */
    printf("%d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
