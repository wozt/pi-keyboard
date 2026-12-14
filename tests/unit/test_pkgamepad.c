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
    printf("%d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
