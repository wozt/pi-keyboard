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
    uint8_t fns_primary;      /* fonctions réellement portées par ce noeud */
};

/* état des backends observé par le daemon (uart, bt, usbip) */
struct pkg_state {
    int uart_ok;              /* pico joignable et sain */
    int bt_ok;                /* pkbt connecté */
    int udp_enabled;
    int usbip_host;           /* module usbip-host chargé */
    int usbip_vudc;           /* udc virtuel présent */
};

/* Configuration déclarative du graphe persistée par le daemon — source
 * de vérité du routage : le moteur compile ces définitions en routes
 * effectives (pkm_project), il n'existe plus de projection héritée. */
struct pkg_agg_def {
    char id[PKM_ID_LEN];
    char name[PKM_NAME_LEN];
    uint8_t profile;
    uint8_t enabled;
};
struct pkg_agg_input_def {
    char agg_id[PKM_ID_LEN];
    char fn_id[PKM_ID_LEN];
};
struct pkg_agg_output_def {
    char agg_id[PKM_ID_LEN];
    char transport[24];
    char pc_id[PKM_ID_LEN];
    char target[PKM_ADDR_LEN];
    uint8_t backup;
};
struct pkg_pc_meta {
    char id[PKM_ID_LEN];
    char addr[PKM_ADDR_LEN];
    char os[24];
};
struct pkg_graph_config {
    struct pkg_agg_def agg[PKM_MAX_AGGS - 1];
    struct pkg_agg_input_def input[PKM_MAX_AGG_INPUTS];
    struct pkg_agg_output_def output[PKM_MAX_LINKS];
    struct pkg_pc_meta pc_meta[PKM_MAX_PCS];
    int agg_count, input_count, output_count, pc_meta_count;
    int seen_schema;   /* fichier déjà au format graphe → pas de migration */
};

/* inventaire sysfs + fonctions capturées + routeur → modèle complet. */
void pkg_build(struct pkmodel *m,
               const struct pkg_input *inputs, int n_inputs,
               const struct pkrouter *router,
               const struct pkg_state *st,
               const struct pkg_graph_config *cfg);

/* sérialisation json du graphe (devices/fns/transports/pcs/links/caps). */
int pkg_json(const struct pkmodel *m, const struct pkrouter *router,
             const struct pkg_state *st, char *buf, int cap);

#endif
