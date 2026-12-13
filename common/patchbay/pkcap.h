/* pkcap — matrice de compatibilité centralisée du patchbay.
 *
 * logique pure, sans I/O : utilisée par le daemon (validation des liaisons),
 * par pkweb (exposition via l'API) et par les tests. les colonnes
 * représentent les capacités réelles du système — pas les possibilités
 * théoriques universelles de HID. « prévu » n'est jamais « utilisable ». */
#ifndef PKCAP_H
#define PKCAP_H

#include <stdint.h>

/* fonctions HID décodables — les routes logiques portent des fonctions,
 * jamais un périphérique entier */
enum pkfn_kind {
    PKFN_KEYBOARD = 0,
    PKFN_MOUSE,
    PKFN_CONSUMER,
    PKFN_GAMEPAD,      /* générique — profil requis, désactivé tant que
                          le backend logique n'est pas implémenté */
    PKFN_JOYSTICK,     /* prévu */
    PKFN_WHEEL,        /* prévu */
    PKFN_TABLET,       /* prévu */
    PKFN_COUNT
};

/* classe d'un périphérique usb — détermine l'éligibilité usb/ip réel
 * (seul transport possible pour le non-HID) */
enum pkdev_class {
    PKDEV_HID = 0,        /* fonctions hid routables en logique */
    PKDEV_COMPOSITE,      /* plusieurs interfaces dont hid */
    PKDEV_HUB,
    PKDEV_STORAGE,
    PKDEV_VIDEO,          /* webcam — compatibilité à vérifier */
    PKDEV_AUDIO,          /* idem */
    PKDEV_PRINTER,
    PKDEV_SERIAL,
    PKDEV_NET,
    PKDEV_PROPRIETARY,    /* protocole propriétaire (xpad & co) */
    PKDEV_OTHER,
    PKDEV_COUNT
};

/* transports — 4 logiques (rapports hid reconstruits) + 1 brut.
 * pkrt_type reste le type runtime du routeur ; on ajoute la distinction
 * usbip réel/virtuel qui ne change pas la catégorie pkrt (usbip). */
enum pkt_transport {
    PKT_USB_PICO = 0,     /* pont usb hid physique */
    PKT_UDP_ZERO,
    PKT_USBIP_VIRT,       /* gadget configfs → vudc → usbipd -e */
    PKT_BT_ZERO,
    PKT_USBIP_REAL,       /* usbipd -D — usb brut, exclusif */
    PKT_COUNT
};

/* niveau de prise en charge — toute valeur < PLANNED est refusable
 * comme « pas encore utilisable » ; la matrice distingue prévu
 * d'implémenté et expérimental de validé. */
enum pks_status {
    PKS_UNSUPPORTED = 0,
    PKS_PLANNED,        /* prévu mais non implémenté — refus explicite */
    PKS_EXPERIMENTAL,   /* implémenté, non validé — autorisé avec avertissement */
    PKS_IMPLEMENTED,    /* implémenté */
    PKS_TESTED          /* implémenté et validé sur matériel */
};

/* compatibilité d'une fonction hid vers un transport logique/brut.
 * retourne PKS_* — l'appelant décide du seuil (>= IMPLEMENTED = ok). */
int pkcap_fn_support(int fn_kind, int transport);

/* compatibilité d'une classe de périphérique (export brut ou fonctions).
 * pour PKDEV_HID/COMPOSITE sur transport logique : retourne le meilleur
 * support possible — la vérification fine se fait par fonction. */
int pkcap_dev_support(int dev_class, int transport);

/* noms courts pour l'UI/journaux */
const char *pkfn_name(int fn_kind);
const char *pkt_name(int transport);
const char *pkdev_name(int dev_class);
const char *pks_name(int status);

/* un transport logique reconstruit des rapports hid ; usb/ip réel
 * exporte le périphérique brut (exclusif, pas de capture locale) */
#define PKT_IS_LOGICAL(t) ((t) != PKT_USBIP_REAL)
#define PKT_IS_RAW(t)     ((t) == PKT_USBIP_REAL)

/* la fonction est-elle routable en l'état ? (>= implemented) */
#define PKCAP_FN_OK(fn, t) (pkcap_fn_support((fn), (t)) >= PKS_IMPLEMENTED)

#endif
