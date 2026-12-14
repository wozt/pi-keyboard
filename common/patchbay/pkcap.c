#include "pkcap.h"

/* function → transport matrix.
 * column order: USB_PICO, UDP_ZERO, USBIP_VIRT, BT_ZERO, USBIP_REAL.
 *
 * keyboard/mouse/consumer: validated on hardware (real usb/ip = the
 * native device passes by definition).
 * gamepad and specialized hid: logical = planned (extensible profiles
 * not implemented), real = yes (native kept, compat to verify). */
static const uint8_t fn_matrix[PKFN_COUNT][PKT_COUNT] = {
    /*                 PICO  UDP   VIRT  BT    REAL  BTP */
    [PKFN_KEYBOARD] = { PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_IMPLEMENTED },
    [PKFN_MOUSE]    = { PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_IMPLEMENTED },
    [PKFN_CONSUMER] = { PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_IMPLEMENTED },
    /* All logical transports now have a gamepad descriptor/data path.
     * Hardware validation remains a deployment concern, not a reason to
     * silently remove a configured route from the patchbay. */
    [PKFN_GAMEPAD]  = { PKS_IMPLEMENTED, PKS_IMPLEMENTED, PKS_IMPLEMENTED, PKS_IMPLEMENTED, PKS_TESTED, PKS_IMPLEMENTED },
    [PKFN_JOYSTICK] = { PKS_PLANNED, PKS_PLANNED, PKS_PLANNED, PKS_PLANNED, PKS_TESTED, PKS_PLANNED },
    [PKFN_WHEEL]    = { PKS_PLANNED, PKS_PLANNED, PKS_PLANNED, PKS_PLANNED, PKS_TESTED, PKS_PLANNED },
    [PKFN_TABLET]   = { PKS_PLANNED, PKS_PLANNED, PKS_PLANNED, PKS_PLANNED, PKS_TESTED, PKS_PLANNED },
};

/* device class → transport matrix.
 * only real usb/ip exports a raw device; hid classes have
 * their functions routable separately in logical (checked per function).
 * hubs are never exported (their children orphaned). */
static const uint8_t dev_matrix[][PKT_COUNT] = {
    /*                 PICO  UDP   VIRT  BT    REAL  BTP */
    [PKDEV_HID]        = { PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_IMPLEMENTED },
    [PKDEV_COMPOSITE]  = { PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_IMPLEMENTED },
    [PKDEV_HUB]        = { PKS_UNSUPPORTED, PKS_UNSUPPORTED, PKS_UNSUPPORTED,
                           PKS_UNSUPPORTED, PKS_UNSUPPORTED, PKS_UNSUPPORTED },
    [PKDEV_STORAGE]    = { PKS_UNSUPPORTED, PKS_UNSUPPORTED, PKS_UNSUPPORTED,
                           PKS_UNSUPPORTED, PKS_EXPERIMENTAL, PKS_UNSUPPORTED },
    [PKDEV_VIDEO]      = { PKS_UNSUPPORTED, PKS_UNSUPPORTED, PKS_UNSUPPORTED,
                           PKS_UNSUPPORTED, PKS_EXPERIMENTAL, PKS_UNSUPPORTED },
    [PKDEV_AUDIO]      = { PKS_UNSUPPORTED, PKS_UNSUPPORTED, PKS_UNSUPPORTED,
                           PKS_UNSUPPORTED, PKS_EXPERIMENTAL, PKS_UNSUPPORTED },
    [PKDEV_PRINTER]    = { PKS_UNSUPPORTED, PKS_UNSUPPORTED, PKS_UNSUPPORTED,
                           PKS_UNSUPPORTED, PKS_EXPERIMENTAL, PKS_UNSUPPORTED },
    [PKDEV_SERIAL]     = { PKS_UNSUPPORTED, PKS_UNSUPPORTED, PKS_UNSUPPORTED,
                           PKS_UNSUPPORTED, PKS_EXPERIMENTAL, PKS_UNSUPPORTED },
    [PKDEV_NET]        = { PKS_UNSUPPORTED, PKS_UNSUPPORTED, PKS_UNSUPPORTED,
                           PKS_UNSUPPORTED, PKS_EXPERIMENTAL, PKS_UNSUPPORTED },
    [PKDEV_PROPRIETARY]= { PKS_UNSUPPORTED, PKS_UNSUPPORTED, PKS_UNSUPPORTED,
                           PKS_UNSUPPORTED, PKS_TESTED, PKS_UNSUPPORTED },
    [PKDEV_OTHER]      = { PKS_UNSUPPORTED, PKS_UNSUPPORTED, PKS_UNSUPPORTED,
                           PKS_UNSUPPORTED, PKS_EXPERIMENTAL, PKS_UNSUPPORTED },
};

int pkcap_fn_support(int fn_kind, int transport)
{
    if (fn_kind < 0 || fn_kind >= PKFN_COUNT ||
        transport < 0 || transport >= PKT_COUNT)
        return PKS_UNSUPPORTED;
    return fn_matrix[fn_kind][transport];
}

int pkcap_dev_support(int dev_class, int transport)
{
    if (dev_class < 0 || dev_class >= (int)(sizeof(dev_matrix) / sizeof(dev_matrix[0])) ||
        transport < 0 || transport >= PKT_COUNT)
        return PKS_UNSUPPORTED;
    return dev_matrix[dev_class][transport];
}

const char *pkfn_name(int fn_kind)
{
    static const char *n[PKFN_COUNT] = {
        "keyboard", "mouse", "consumer", "gamepad",
        "joystick", "wheel", "tablet",
    };
    if (fn_kind < 0 || fn_kind >= PKFN_COUNT) return "?";
    return n[fn_kind];
}

const char *pkt_name(int transport)
{
    static const char *n[PKT_COUNT] = {
        "usb-pico", "udp-zero", "usbip-virt", "bt-zero", "usbip-real",
        "bt-pico",
    };
    if (transport < 0 || transport >= PKT_COUNT) return "?";
    return n[transport];
}

const char *pkdev_name(int dev_class)
{
    static const char *n[] = {
        "hid", "composite", "hub", "storage", "video", "audio",
        "printer", "serial", "net", "proprietary", "other",
    };
    if (dev_class < 0 || dev_class >= (int)(sizeof(n) / sizeof(n[0]))) return "?";
    return n[dev_class];
}

const char *pks_name(int status)
{
    static const char *n[] = {
        "unsupported", "planned", "experimental", "implemented", "tested",
    };
    if (status < 0 || status > PKS_TESTED) return "?";
    return n[status];
}

const char *pkcs_name(int cap_state)
{
    static const char *n[] = {
        "unknown", "unsupported", "not-installed", "unconfigured",
        "disconnected", "available", "active", "error",
    };
    if (cap_state < 0 || cap_state >= PKCS_COUNT) return "?";
    return n[cap_state];
}
