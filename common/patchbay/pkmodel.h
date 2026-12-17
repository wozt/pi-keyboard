/* pkmodel — patchbay routing graph: devices, hid functions,
 * transports, pcs and links.
 *
 * pure logic (like pkrouter): no I/O, no allocation — the daemon
 * feeds observed state, the engine validates requested links.
 * serializable for the web API and config persistence. */
#ifndef PKMODEL_H
#define PKMODEL_H

#include <stdbool.h>
#include <stdint.h>
#include "pkcap.h"

#define PKM_MAX_DEVS   16
#define PKM_MAX_FNS    48
#define PKM_MAX_AGGS   8
#define PKM_MAX_AGG_INPUTS 64
#define PKM_MAX_PCS    8
#define PKM_MAX_LINKS  64
#define PKM_ID_LEN     64
#define PKM_NAME_LEN   64
#define PKM_ADDR_LEN   96
#define PKM_REASON_LEN 96

/* a decodable hid function — stably identified
 * (<busid>:<kind> e.g. "1-1.4:mouse"), never by eventX */
struct pkfn {
    char    id[PKM_ID_LEN];
    uint8_t kind;                 /* enum pkfn_kind */
    uint8_t active;               /* slot used */
    uint8_t primary;              /* function actually carried by the node */
    int     dev;                  /* parent device index */
    char    name[PKM_NAME_LEN];
};

/* An aggregator is not a USB device. It represents the
 * logical composition of HID reports before a transport exposes them.
 * The production engine currently only consumes the compatibility
 * aggregator created from the historical configuration. */
enum pkagg_profile {
    PKAGG_HID_COMPOSITE = 0,  /* keyboard + mouse + consumer */
    PKAGG_KEYBOARD,
    PKAGG_MOUSE,
    PKAGG_GAMEPAD,
    PKAGG_PROFILE_COUNT
};

struct pkagg {
    char    id[PKM_ID_LEN];
    char    name[PKM_NAME_LEN];
    uint8_t active;
    uint8_t enabled;
    uint8_t profile;           /* enum pkagg_profile */
    uint8_t runtime;           /* 1 = applied by the current router */
};

/* fn == PKM_FN_WILDCARD: all functions whose type is accepted
 * by the aggregator's profile (expanded at projection time). */
#define PKM_FN_WILDCARD (-2)

struct pkagg_input {
    uint8_t active;
    int     agg;
    int     fn;
};

struct pkdevice {
    char    id[PKM_ID_LEN];       /* stable identity (serial or vid:pid+path) */
    char    busid[PKM_ID_LEN];    /* chemin usb courant (ex "1-1.2") — volatile */
    uint8_t active;
    uint8_t cls;                  /* enum pkdev_class */
    char    name[PKM_NAME_LEN];
    uint16_t vid, pid;
    uint8_t connected;

    /* runtime observed by the daemon */
    uint8_t captured;             /* local evdev capture in progress */
    uint8_t usbip_state;          /* enum pkusbip_state */
    uint8_t mounted;              /* locally mounted volumes (storage) */
};

/* real usb/ip export state machine */
enum pkusbip_state {
    PKU_NONE = 0,
    PKU_AVAILABLE,
    PKU_PREPARING,
    PKU_EXPORTED,
    PKU_ATTACHED,
    PKU_RELEASING,
    PKU_DISCONNECTED,
    PKU_ERROR,
    PKU_RECOVERING
};

/* one transport's availability on one pc (enum pkcap_state) — the
 * patchbay renders an input port per present transport. */
struct pkpc_cap {
    uint8_t state;                /* enum pkcap_state */
    uint8_t reported;             /* confirmed by a companion report */
    char    reason[64];           /* why not usable, for the inspector */
};

struct pkpc {
    char    id[PKM_ID_LEN];
    char    name[PKM_NAME_LEN];
    char    addr[PKM_ADDR_LEN];   /* dns/ip */
    char    os[24];               /* declarative metadata */
    uint8_t active;
    uint8_t online;
    uint32_t transports_mask;     /* PKT_* bits: transports usable by this pc */
    struct pkpc_cap cap[PKT_COUNT];
    /* machine identity + companion (PKCAP1 reports) */
    char    machine_id[40];
    char    os_ver[48];           /* reported, e.g. "debian 13" */
    char    arch[16];
    char    companion_ver[16];    /* empty = no companion heard */
    uint8_t companion_online;     /* report seen < 30s ago */
    uint64_t last_seen_ms;        /* last companion report, monotonic */
    uint8_t pico_local;           /* companion detects the pico usb device */
    /* remote access provisioning */
    char    ssh_user[32];
    uint16_t ssh_port;
    uint8_t ssh_ok;               /* key-based ssh verified */
    char    wg_ip[16];            /* configured peer address, no key material */
    uint8_t wg_installed;
    uint8_t wg_configured;
    uint8_t wg_active;            /* last signed capability report used pk0 */
};

#define PKM_LINK_ID_LEN 160         /* "<src>.<transport>><pc>" */

/* a graph link: function → logical transport → pc,
 * or whole device → USBIP_REAL → pc */
struct pklink {
    char    id[PKM_LINK_ID_LEN];
    uint8_t active;
    uint8_t transport;            /* enum pkt_transport */
    uint8_t backup;               /* 1 = fallback (no simultaneous injection) */
    int     fn;                   /* >=0 : source = fonction (logique) */
    int     dev;                  /* >=0: source = device (raw);
                                       always set (dev of the fn) */
    int     agg;                  /* >=0: source = HID aggregator */
    int     pc;                   /* destination pc */
    char    target[PKM_ADDR_LEN]; /* udp host:port, bt addr, usbip vudc… */
    uint8_t proven;               /* observed health feedback */
    uint8_t runtime;              /* 1 = applied by the current router */
    uint8_t pstatus;              /* enum pklink_status — projected decision */
    uint32_t route_kinds;         /* projected function mask carried by this link */
};

/* projected state of a link: the graph→engine projection distinguishes
 * the actually-used path (active/fallback) from the configured
 * waiting path (standby) or the unusable one for lack of a backend
 * (unavailable). */
enum pklink_status {
    PKLS_STANDBY = 0,
    PKLS_ACTIVE,
    PKLS_FALLBACK,
    PKLS_UNAVAILABLE
};

struct pkmodel {
    struct pkdevice dev[PKM_MAX_DEVS];
    struct pkfn     fn[PKM_MAX_FNS];
    struct pkagg    agg[PKM_MAX_AGGS];
    struct pkagg_input agg_input[PKM_MAX_AGG_INPUTS];
    struct pkpc     pc[PKM_MAX_PCS];
    struct pklink   link[PKM_MAX_LINKS];
    int dev_count, fn_count, agg_count, agg_input_count, pc_count, link_count;
};

/* validation return codes — each has an explanatory message */
enum pkl_rc {
    PKL_OK = 0,
    PKL_OK_EXPERIMENTAL,        /* allowed, experimental transport */
    PKL_ERR_UNSUPPORTED,        /* matrice : combinaison impossible */
    PKL_ERR_PLANNED,            /* planned but not implemented */
    PKL_ERR_EXCLUSIVE,          /* real export already attached elsewhere */
    PKL_ERR_CAPTURE_CONFLICT,   /* real export during local capture */
    PKL_ERR_DUP,                /* same (function,transport,pc) exists */
    PKL_ERR_DUP_INJECT,         /* two primary links fn→same pc */
    PKL_ERR_STORAGE_BUSY,       /* volumes mounted — unmount required */
    PKL_ERR_HUB,                /* non-exportable hub */
    PKL_ERR_PROFILE,            /* port incompatible with the HID profile */
    PKL_ERR_FULL,
    PKL_ERR_BADARG
};

void pkm_init(struct pkmodel *m);

struct pkdevice *pkm_dev_add(struct pkmodel *m, const char *id,
                           const char *busid, int cls,
                           uint16_t vid, uint16_t pid, const char *name);
struct pkdevice *pkm_dev_find(struct pkmodel *m, const char *id);
struct pkfn     *pkm_fn_add(struct pkmodel *m, const char *id, int kind,
                          int dev, const char *name);
struct pkagg    *pkm_agg_add(struct pkmodel *m, const char *id,
                           const char *name, int profile, int enabled,
                           int runtime);
struct pkagg    *pkm_agg_find(struct pkmodel *m, const char *id);
int pkm_agg_del(struct pkmodel *m, const char *id);
int pkm_agg_input_validate(const struct pkmodel *m, int agg_idx, int fn_idx,
                           char *reason, int reason_len);
int pkm_agg_input_add(struct pkmodel *m, int agg_idx, int fn_idx,
                      char *reason, int reason_len);
struct pkpc     *pkm_pc_add(struct pkmodel *m, const char *id,
                          const char *name, const char *addr);

/* validates a link before creation. dev_idx>=0 for a real
 * export, fn_idx>=0 for a logical link (dev resolved via the
 * function). fills reason (verbose, for the web inspector)
 * if non-NULL. */
int pkm_link_validate(const struct pkmodel *m, int dev_idx, int fn_idx,
                      int transport, int pc_idx, int backup,
                      const char *target,
                      char *reason, int reason_len);

/* creates the link if validated (PKL_OK / PKL_OK_EXPERIMENTAL). */
int pkm_link_add(struct pkmodel *m, int dev_idx, int fn_idx,
                 int transport, int pc_idx, int backup,
                 const char *target, char *reason, int reason_len);
int pkm_link_del(struct pkmodel *m, const char *link_id);

/* Aggregator → logical HID transport → PC link. */
int pkm_agg_link_validate(const struct pkmodel *m, int agg_idx, int transport,
                          int pc_idx, int backup, const char *target,
                          char *reason, int reason_len);
int pkm_agg_link_add(struct pkmodel *m, int agg_idx, int transport, int pc_idx,
                     int backup, const char *target, int runtime,
                     char *reason, int reason_len);

const char *pkl_rc_name(int rc);
const char *pku_state_name(int state);
const char *pkagg_profile_name(int profile);
const char *pkls_name(int status);

/* 1 if function fn_idx feeds the aggregator (explicit input or
 * wildcard compatible with the profile). */
int pkm_agg_has_fn(const struct pkmodel *m, int agg_idx, int fn_idx);

/* mask of function types the aggregator actually receives
 * (bit 1<<kind; the wildcard resolves over the profile AND
 * the inventory). */
uint32_t pkm_agg_kinds(const struct pkmodel *m, int agg_idx);

/* graph → effective routes projection. env describes the physical
 * reality observed by the daemon; each aggregator link gets a pstatus:
 * - ACTIVE   : usable primary path, reports flow
 * - FALLBACK : primary unavailable, this fallback link emits instead
 * - STANDBY  : configured, waiting (healthy primary or no fallback)
 * - UNAVAILABLE : transport not executable (missing backend, empty
 *   target, usb plugged elsewhere) — no fallback replaces it
 * device→real usbip links follow the same rule (usbip_real
 * available or not). */
struct pkm_env {
    int  usb_owner_pc;       /* index of the pc owning the usb link, -1 none */
    uint8_t usb_healthy;     /* the pico answers / uart healthy */
    uint8_t usb_mounted;     /* the pico's usb cable is enumerated on a host */
    uint8_t udp_enabled;     /* udp output administratively enabled */
    uint8_t bt_connected;    /* bluetooth host actually connected */
    uint8_t btp_connected;   /* bt-pico host attached to the pico's radio */
    uint8_t usbip_virt_ready;/* hidg/usbip-vudc backend operational */
    uint8_t usbip_real_ready;/* usbipd -D + host module loaded */
    int  selected_pc;        /* pc index the user currently controls,
                                -1 = every wired pc may emit */
    int8_t agg_manual_tr[PKM_MAX_AGGS]; /* per-agg manual transport
                                override (PKT_* or -1 = auto priority) */
};

/* global transport failover priority — lower = preferred */
static inline int pkt_priority(int transport)
{
    switch (transport) {
    case PKT_USB_PICO:   return 0;
    case PKT_UDP_ZERO:   return 1;
    case PKT_USBIP_VIRT: return 2;
    case PKT_USBIP_REAL: return 2;
    case PKT_BT_ZERO:    return 3;
    case PKT_BT_PICO:    return 3;
    default:             return 9;
    }
}

/* only the cable and udp may be picked automatically — bt and usbip
 * links stay usable but require an explicit manual selection; they
 * never enter the failover order on their own */
static inline int pkt_auto_eligible(int transport)
{
    return transport == PKT_USB_PICO || transport == PKT_UDP_ZERO;
}

void pkm_project(struct pkmodel *m, const struct pkm_env *env);

#endif
