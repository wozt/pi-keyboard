/* pkuv — usbip-virt gadget manager (phase 0004-F).
 *
 * a usbip-virt link on the selected pc materializes a virtual USB
 * composite HID device: configfs gadget bound to usbip-vudc.N,
 * exported by usbipd -e (port 3250). the pc's client attaches and
 * sees a real keyboard/mouse; the engine's reports are written to
 * the gadget's /dev/hidgN functions. */
#ifndef PKUV_H
#define PKUV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* solicitation: want=1 arms the gadget (build if needed + bind udc),
 * want=0 unbinds it (host sees a detach). prod_name becomes the
 * gadget's product string — the feeding source's name; a change
 * rebuilds the gadget. */
void uv_wanted(bool want, const char *prod_name);

/* armed and writable: gadget bound + hidg channels open */
bool uv_ready(void);

/* kind: 0 keyboard, 1 consumer, 2 mouse — same order as the gadget
 * functions. returns 0 on write, -1 if not armed/write failed. */
int uv_emit(int kind, const uint8_t *payload, size_t len);

/* the device name a remote client attaches (e.g. "usbip-vudc.0") */
const char *uv_device(void);

#endif
