/* pkcap — centralized patchbay compatibility matrix.
 *
 * pure logic, no I/O: used by the daemon (link validation),
 * by pkweb (API exposure) and by the tests. columns
 * represent the system's real capabilities — not HID's
 * theoretical possibilities. "planned" never means "usable". */
#ifndef PKCAP_H
#define PKCAP_H

#include <stdint.h>

/* decodable HID functions — logical routes carry functions,
 * never a whole device */
enum pkfn_kind {
    PKFN_KEYBOARD = 0,
    PKFN_MOUSE,
    PKFN_CONSUMER,
    PKFN_GAMEPAD,      /* generic — profile required, disabled until
                          the logical backend is implemented */
    PKFN_JOYSTICK,     /* planned */
    PKFN_WHEEL,        /* planned */
    PKFN_TABLET,       /* planned */
    PKFN_COUNT
};

/* usb device class — determines real usb/ip eligibility
 * (the only possible transport for non-HID) */
enum pkdev_class {
    PKDEV_HID = 0,        /* hid functions routable logically */
    PKDEV_COMPOSITE,      /* several interfaces including hid */
    PKDEV_HUB,
    PKDEV_STORAGE,
    PKDEV_VIDEO,          /* webcam — compat to verify */
    PKDEV_AUDIO,          /* idem */
    PKDEV_PRINTER,
    PKDEV_SERIAL,
    PKDEV_NET,
    PKDEV_PROPRIETARY,    /* proprietary protocol (xpad & co) */
    PKDEV_OTHER,
    PKDEV_COUNT
};

/* transports — 4 logical (rebuilt hid reports) + 1 raw.
 * pkrt_type stays the router's runtime type; we add the
 * real/virtual usbip distinction which doesn't change the
 * pkrt (usbip) category. */
enum pkt_transport {
    PKT_USB_PICO = 0,     /* pont usb hid physique */
    PKT_UDP_ZERO,
    PKT_USBIP_VIRT,       /* gadget configfs → vudc → usbipd -e */
    PKT_BT_ZERO,
    PKT_USBIP_REAL,       /* usbipd -D — usb brut, exclusif */
    PKT_BT_PICO,          /* bt servi par le cyw43439 du pico w (spi, antenne dédiée) */
    PKT_COUNT
};

/* per-pc availability state of one transport — the patchbay renders
 * one input port per transport the pc can actually use. fed by
 * companion reports (PKCAP1) and daemon observation. */
enum pkcap_state {
    PKCS_UNKNOWN = 0,      /* never probed, no companion report */
    PKCS_UNSUPPORTED,      /* hardware/os cannot do it */
    PKCS_NOT_INSTALLED,    /* required software absent on the pc */
    PKCS_UNCONFIGURED,     /* installed, not set up */
    PKCS_DISCONNECTED,     /* configured, currently unreachable */
    PKCS_AVAILABLE,        /* ready to carry a link */
    PKCS_ACTIVE,           /* carrying traffic right now */
    PKCS_ERROR,
    PKCS_COUNT
};

/* support level — any value < PLANNED can be refused
 * as "not usable yet"; the matrix distinguishes planned
 * from implemented and experimental from validated. */
enum pks_status {
    PKS_UNSUPPORTED = 0,
    PKS_PLANNED,        /* planned but not implemented — explicit refusal */
    PKS_EXPERIMENTAL,   /* implemented, not validated — allowed with warning */
    PKS_IMPLEMENTED,    /* implemented */
    PKS_TESTED          /* implemented and validated on hardware */
};

/* compatibility of a hid function towards a logical/raw transport.
 * returns PKS_* — the caller decides the threshold (>= IMPLEMENTED = ok). */
int pkcap_fn_support(int fn_kind, int transport);

/* compatibility of a device class (raw export or functions).
 * for PKDEV_HID/COMPOSITE on a logical transport: returns the best
 * possible support — the fine check is done per function. */
int pkcap_dev_support(int dev_class, int transport);

/* short names for UI/logs */
const char *pkfn_name(int fn_kind);
const char *pkt_name(int transport);
const char *pkdev_name(int dev_class);
const char *pks_name(int status);
const char *pkcs_name(int cap_state);

/* a logical transport rebuilds hid reports; real usb/ip
 * exports the raw device (exclusive, no local capture) */
#define PKT_IS_LOGICAL(t) ((t) != PKT_USBIP_REAL)
#define PKT_IS_RAW(t)     ((t) == PKT_USBIP_REAL)

/* is the function routable as-is? (>= implemented) */
#define PKCAP_FN_OK(fn, t) (pkcap_fn_support((fn), (t)) >= PKS_IMPLEMENTED)

#endif
