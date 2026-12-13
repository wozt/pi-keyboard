/* pkgraph — feeds the patchbay model from real daemon state:
 * sysfs usb inventory, captured devices (evdev), router.
 * serializes the graph as json for the web api. */
#ifndef PKGRAPH_H
#define PKGRAPH_H

#include "../../common/patchbay/pkmodel.h"
#include "pkrouter.h"

/* an evdev device captured by the daemon */
struct pkg_input {
    char name[256];
    char busid[PKM_ID_LEN];   /* "1-1.4" — resolved via sysfs at capture time */
    uint8_t fns;              /* bitmask of enum pkfn_kind */
    uint8_t fns_primary;      /* functions actually carried by this node */
};

/* backend state observed by the daemon (uart, bt, usbip) */
struct pkg_state {
    int uart_ok;              /* pico reachable and healthy */
    int bt_ok;                /* pkbt connected */
    int udp_enabled;
    int usbip_host;           /* usbip-host module loaded */
    int usbip_vudc;           /* virtual udc present */
};

/* Declarative graph configuration persisted by the daemon — routing
 * source of truth: the engine compiles these definitions into
 * effective routes (pkm_project); there is no legacy projection. */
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
    int seen_schema;   /* file already in graph format → no migration */
};

/* sysfs inventory + captured functions + router → full model. */
void pkg_build(struct pkmodel *m,
               const struct pkg_input *inputs, int n_inputs,
               const struct pkrouter *router,
               const struct pkg_state *st,
               const struct pkg_graph_config *cfg);

/* json serialization of the graph (devices/fns/transports/pcs/links/caps). */
int pkg_json(const struct pkmodel *m, const struct pkrouter *router,
             const struct pkg_state *st, char *buf, int cap);

#endif
