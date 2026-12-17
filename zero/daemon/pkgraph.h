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

/* per-pc transport capabilities observed by the daemon — companion
 * reports (PKCAP1) + inference (udp acks, pkbt, usb owner, backends).
 * matched to model pcs by id. */
struct pkg_caps {
    char pc_id[PKM_ID_LEN];
    uint8_t state[PKT_COUNT];         /* enum pkcap_state */
    uint8_t reported[PKT_COUNT];      /* set by a companion report */
    char reason[PKT_COUNT][64];
    char machine_id[40];
    char os_ver[48];
    char arch[16];
    char companion_ver[16];
    uint8_t companion_online;
    uint64_t last_seen_ms;
    uint8_t pico_local;               /* companion detects the pico usb dev */
    uint8_t usb_owner;                /* router-declared pico attachment */
    uint8_t uart_ok;                  /* copy for cap derivation display */
    uint8_t ssh_ok;                   /* key-based ssh verified */
    uint8_t wg_installed;
    uint8_t wg_configured;
    uint8_t wg_active;                /* report arrived via the overlay */
    /* pk-agent's per-bt-transport live state: idle/blocked/pairing/
     * connecting/connected/error + bonded flag */
    char bt_astate[PKT_COUNT][16];
    uint8_t bt_abond[PKT_COUNT];
};

/* backend state observed by the daemon (uart, bt, usbip) */
struct pkg_state {
    int uart_ok;              /* pico reachable and healthy */
    int usb_mounted;          /* pico's usb cable enumerated on a host */
    int bt_ok;                /* pkbt connected */
    int bt_solicit;           /* daemon soliciting the bt adapter */
    int bt_host;              /* bt host fully connected (2 channels) */
    int btp_solicit;          /* daemon arming the pico's bt service */
    int btp_host;             /* bt host attached to the pico's radio */
    int uv_solicit;           /* usbip-virt gadget armed (solicited) */
    int uv_ready;             /* gadget bound + hidg writable */
    int uvr_exported;         /* usbip-real device bound to usbip-host */
    int uvr_attached;         /* remote client holds it (usbip_status 2) */
    int uvr_on;               /* master switch (Pause+5) — export armed */
    int udp_enabled;
    int usbip_host;           /* usbip-host module loaded */
    int usbip_vudc;           /* virtual udc present */
    /* bt link observability — the connected peer + encryption as the
     * backend sees it, and the last pc that actually held each link */
    char bt_peer[PKM_ADDR_LEN];
    int  bt_peer_enc;
    char btp_peer[PKM_ADDR_LEN];
    int  btp_peer_enc;
    char bt_last_pc[PKM_ID_LEN];
    char btp_last_pc[PKM_ID_LEN];
    const struct pkg_caps *caps;      /* per-pc capabilities, or NULL */
    int caps_count;
    int8_t agg_manual_tr[PKM_MAX_AGGS]; /* protocol override, -1 = auto */
    char active_pc[PKM_ID_LEN];         /* logically selected pc */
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
/* whole-device link (usbip-real) — src is a device id, never an
 * aggregator: raw passthrough, no failover group */
struct pkg_dev_output_def {
    char dev_id[PKM_ID_LEN];
    char transport[24];
    char pc_id[PKM_ID_LEN];
    char target[PKM_ADDR_LEN];   /* the exported busid, e.g. "1-1.2" */
    uint8_t backup;
};
struct pkg_pc_meta {
    char id[PKM_ID_LEN];
    char addr[PKM_ADDR_LEN];
    char os[24];
    char ssh_user[32];            /* remote access provisioning */
    uint16_t ssh_port;
    char secret[24];              /* PKCAP1 pairing token */
    char wg_ip[16];               /* WireGuard peer address; never a key */
};
/* learned display name for a vid:pid — flaky devices enumerate with
 * unreadable strings; the last good name keeps the label stable */
struct pkg_devname_def {
    char vid[8], pid[8];
    char name[PKM_NAME_LEN];
};
struct pkg_graph_config {
    struct pkg_agg_def agg[PKM_MAX_AGGS - 1];
    struct pkg_agg_input_def input[PKM_MAX_AGG_INPUTS];
    struct pkg_agg_output_def output[PKM_MAX_LINKS];
    struct pkg_dev_output_def devout[PKM_MAX_LINKS];
    struct pkg_pc_meta pc_meta[PKM_MAX_PCS];
    struct pkg_devname_def devname[PKM_MAX_DEVS];
    int agg_count, input_count, output_count, devout_count, pc_meta_count;
    int devname_count;
    int seen_schema;   /* file already in graph format → no migration */
};

/* sysfs inventory scan into m->dev[] (the expensive part — callers may
 * cache the resulting device list and pass it back via inv). */
void pkg_scan_usb(struct pkmodel *m);

/* sysfs inventory + captured functions + router → full model. inv:
 * a pre-scanned device inventory (NULL = scan live). */
void pkg_build(struct pkmodel *m,
               const struct pkg_input *inputs, int n_inputs,
               const struct pkrouter *router,
               const struct pkg_state *st,
               const struct pkg_graph_config *cfg,
               const struct pkmodel *inv);

/* json serialization of the graph (devices/fns/transports/pcs/links/caps). */
int pkg_json(const struct pkmodel *m, const struct pkrouter *router,
             const struct pkg_state *st, char *buf, int cap);

/* learned display names (vid:pid → name) */
const char *pkg_cfg_devname(const struct pkg_graph_config *cfg,
                            uint16_t vid, uint16_t pid);
int pkg_cfg_learn_devname(struct pkg_graph_config *cfg,
                          uint16_t vid, uint16_t pid, const char *name);

#endif
