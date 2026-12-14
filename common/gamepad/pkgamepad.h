/* Stable, transport-neutral logical gamepad report.
 *
 * The wire report deliberately has no USB report-id: UDP adds the logical
 * controller id before it and the virtual HID gadget uses the same 16 bytes.
 */
#ifndef PKGAMEPAD_H
#define PKGAMEPAD_H

#include <stdint.h>

#define PKGP_REPORT_LEN 16

struct pkgp_report {
    uint32_t buttons;             /* little endian on the wire */
    int16_t lx, ly, rx, ry;       /* -32767 .. 32767 */
    uint16_t lt, rt;              /* 0 .. 65535 */
};

enum pkgp_button {
    PKGP_SOUTH = 0, PKGP_EAST, PKGP_NORTH, PKGP_WEST,
    PKGP_TL, PKGP_TR, PKGP_TL2, PKGP_TR2,
    PKGP_SELECT, PKGP_START, PKGP_MODE, PKGP_THUMBL, PKGP_THUMBR,
    PKGP_DPAD_UP, PKGP_DPAD_DOWN, PKGP_DPAD_LEFT, PKGP_DPAD_RIGHT,
};

int16_t pkgp_normalize_signed(int value, int minimum, int maximum, int flat);
uint16_t pkgp_normalize_trigger(int value, int minimum, int maximum, int flat);
void pkgp_encode(uint8_t out[PKGP_REPORT_LEN], const struct pkgp_report *r);
void pkgp_decode(struct pkgp_report *r, const uint8_t in[PKGP_REPORT_LEN]);

/* Encode the semantic report for the HID Gamepad descriptors used by Pico,
 * USB/IP virtual and Bluetooth.  Linux's HID button numbering reserves C
 * and Z between the Xbox face buttons and shoulders; the d-pad is a Hat,
 * not four unrelated buttons. */
void pkgp_hid_encode(uint8_t out[PKGP_REPORT_LEN], const struct pkgp_report *r);

#endif
