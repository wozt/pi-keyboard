/* pkgraph — alimente le modèle patchbay depuis l'état réel du daemon :
 * inventaire usb sysfs, périphériques capturés (evdev), routeur.
 * sérialise le graphe en json pour l'api web. */
#ifndef PKGRAPH_H
#define PKGRAPH_H

#include "../../common/patchbay/pkmodel.h"
#include "pkrouter.h"

/* un périphérique evdev capturé par le daemon */
struct pkg_input {
    char name[256];
    char busid[PKM_ID_LEN];   /* "1-1.4" — résolu via sysfs à la capture */
    uint8_t fns;              /* masque de bits enum pkfn_kind */
};

/* état des backends observé par le daemon (uart, bt, usbip) */
struct pkg_state {
    int uart_ok;              /* pico joignable et sain */
    int bt_ok;                /* pkbt connecté */
    int udp_enabled;
    int usbip_host;           /* module usbip-host chargé */
    int usbip_vudc;           /* udc virtuel présent */
};

/* inventaire sysfs + fonctions capturées + routeur → modèle complet. */
void pkg_build(struct pkmodel *m,
               const struct pkg_input *inputs, int n_inputs,
               const struct pkrouter *router,
               const struct pkg_state *st);

/* sérialisation json du graphe (devices/fns/transports/pcs/links/caps). */
int pkg_json(const struct pkmodel *m, const struct pkrouter *router,
             const struct pkg_state *st, char *buf, int cap);

#endif
