#include "pkcap.h"

/* matrice fonction → transport.
 * ordre des colonnes : USB_PICO, UDP_ZERO, USBIP_VIRT, BT_ZERO, USBIP_REAL.
 *
 * clavier/souris/consumer : validés matériellement (usb/ip réel = le
 * périphérique natif passe par définition).
 * gamepad et hid spécialisés : logique = prévu (profils extensibles non
 * implémentés), réel = oui (natif conservé, compatibilité à vérifier). */
static const uint8_t fn_matrix[PKFN_COUNT][PKT_COUNT] = {
    /*                 PICO  UDP   VIRT  BT    REAL */
    [PKFN_KEYBOARD] = { PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_TESTED },
    [PKFN_MOUSE]    = { PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_TESTED },
    [PKFN_CONSUMER] = { PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_TESTED },
    [PKFN_GAMEPAD]  = { PKS_PLANNED, PKS_PLANNED, PKS_PLANNED, PKS_PLANNED, PKS_TESTED },
    [PKFN_JOYSTICK] = { PKS_PLANNED, PKS_PLANNED, PKS_PLANNED, PKS_PLANNED, PKS_TESTED },
    [PKFN_WHEEL]    = { PKS_PLANNED, PKS_PLANNED, PKS_PLANNED, PKS_PLANNED, PKS_TESTED },
    [PKFN_TABLET]   = { PKS_PLANNED, PKS_PLANNED, PKS_PLANNED, PKS_PLANNED, PKS_TESTED },
};

/* matrice classe de périphérique → transport.
 * seul usb/ip réel exporte un périphérique brut ; les classes hid ont
 * leurs fonctions routables séparément en logique (vérifiée par fonction).
 * les hubs ne s'exportent jamais (orphelins des enfants). */
static const uint8_t dev_matrix[][PKT_COUNT] = {
    /*                 PICO  UDP   VIRT  BT    REAL */
    [PKDEV_HID]        = { PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_TESTED },
    [PKDEV_COMPOSITE]  = { PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_TESTED, PKS_TESTED },
    [PKDEV_HUB]        = { PKS_UNSUPPORTED, PKS_UNSUPPORTED, PKS_UNSUPPORTED,
                           PKS_UNSUPPORTED, PKS_UNSUPPORTED },
    [PKDEV_STORAGE]    = { PKS_UNSUPPORTED, PKS_UNSUPPORTED, PKS_UNSUPPORTED,
                           PKS_UNSUPPORTED, PKS_EXPERIMENTAL },
    [PKDEV_VIDEO]      = { PKS_UNSUPPORTED, PKS_UNSUPPORTED, PKS_UNSUPPORTED,
                           PKS_UNSUPPORTED, PKS_EXPERIMENTAL },
    [PKDEV_AUDIO]      = { PKS_UNSUPPORTED, PKS_UNSUPPORTED, PKS_UNSUPPORTED,
                           PKS_UNSUPPORTED, PKS_EXPERIMENTAL },
    [PKDEV_PRINTER]    = { PKS_UNSUPPORTED, PKS_UNSUPPORTED, PKS_UNSUPPORTED,
                           PKS_UNSUPPORTED, PKS_EXPERIMENTAL },
    [PKDEV_SERIAL]     = { PKS_UNSUPPORTED, PKS_UNSUPPORTED, PKS_UNSUPPORTED,
                           PKS_UNSUPPORTED, PKS_EXPERIMENTAL },
    [PKDEV_NET]        = { PKS_UNSUPPORTED, PKS_UNSUPPORTED, PKS_UNSUPPORTED,
                           PKS_UNSUPPORTED, PKS_EXPERIMENTAL },
    [PKDEV_PROPRIETARY]= { PKS_UNSUPPORTED, PKS_UNSUPPORTED, PKS_UNSUPPORTED,
                           PKS_UNSUPPORTED, PKS_TESTED },
    [PKDEV_OTHER]      = { PKS_UNSUPPORTED, PKS_UNSUPPORTED, PKS_UNSUPPORTED,
                           PKS_UNSUPPORTED, PKS_EXPERIMENTAL },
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
