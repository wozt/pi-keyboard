/* pkrouter — multi-PC / multi-transport routing engine.
 *
 * pure logic, no I/O or dynamic allocation: the daemon feeds the
 * configuration and the observed transport health; the engine decides
 * for each emission the target list (at most one per PC).
 * testable without hardware (tests/unit/test_pkrouter.c). */
#ifndef PKROUTER_H
#define PKROUTER_H

#include <stdbool.h>
#include <stdint.h>

#define PKRT_MAX_PCS 8
#define PKRT_MAX_EPS 6
#define PKRT_ID_LEN 24
#define PKRT_NAME_LEN 48
#define PKRT_TARGET_LEN 96

/* transport types: the category (usb/udp/usbip/bt) fixes the
 * automatic failover only ever picks USB > UDP — bt and usbip are
 * manual-selection transports: usable and keepable, but never chosen
 * nor promoted by the failover logic on their own. all network
 * transports are emitted by the zero — the pico is only the physical
 * usb bridge now (pico transports: dead end). */
enum pkrt_type {
    PKRT_USB = 0,      /* Pico's HID device, physical and singular */
    PKRT_UDP_ZERO = 1,
    PKRT_USBIP = 2,
    PKRT_BT_ZERO = 3,
    PKRT_BT_PICO = 4,      /* bt served by the pico w's own cyw43439 */
    PKRT_TYPE_COUNT
};

/* categories ordered by decreasing global priority */
enum pkrt_category {
    PKRT_CAT_USB = 0,
    PKRT_CAT_UDP = 1,
    PKRT_CAT_USBIP = 2,
    PKRT_CAT_BT = 3,
    PKRT_CAT_BT_PICO = 4
};

/* displayable states — never "connected" on the sole basis of a
 * local write: PKRTS_AVAILABLE means best-effort with no feedback */
enum pkrt_state {
    PKRTS_DISABLED = 0,
    PKRTS_AVAILABLE,    /* configured, no reception proof */
    PKRTS_PROVEN,       /* reception acks received from the receiver */
    PKRTS_ACTIVE,       /* transport chosen for emissions */
    PKRTS_FALLBACK,     /* chosen by fallback (better transport down) */
    PKRTS_DEGRADED,     /* reception proofs interrupted */
    PKRTS_ERROR
};

/* detailed health fed by the daemon — the healthy/unhealthy binary
 * alone can't distinguish "never proven" from "proofs interrupted" */
enum pkrt_proof {
    PKRT_PROOF_NONE = 0,   /* never acked (v1 receiver or absent) */
    PKRT_PROOF_ACKED,      /* recent acks */
    PKRT_PROOF_LOST        /* acks received then interrupted */
};

struct pkrt_endpoint {
    uint8_t type;                     /* enum pkrt_type */
    uint8_t enabled;
    uint8_t sub_prio;                 /* order within the category, 0 = first */
    uint8_t usbip_real;               /* type == PKRT_USBIP: 1 = real device export */
    char target[PKRT_TARGET_LEN];     /* host:port udp, adresse bt… */
};

struct pkrt_pc {
    char id[PKRT_ID_LEN];
    char name[PKRT_NAME_LEN];
    uint8_t usb_owner;                /* the physical USB path leads to this PC */
    uint8_t broadcast;                /* receives broadcast in multi-PC mode */
    struct pkrt_endpoint ep[PKRT_MAX_EPS];
    int ep_count;

    /* runtime — observed health, fed by the daemon */
    uint8_t ep_healthy[PKRT_MAX_EPS];
    uint64_t ep_healthy_since[PKRT_MAX_EPS];   /* ms monotonique */
    uint8_t ep_proof[PKRT_MAX_EPS];            /* enum pkrt_proof */
    /* current decision: -1 none, -2 usb, else endpoint index */
    int cur;
    uint64_t cur_since;
};

enum pkrt_mode {
    PKRT_SINGLE = 0,     /* a single active PC */
    PKRT_BROADCAST = 1   /* broadcast to every flagged PC */
};

struct pkrouter {
    struct pkrt_pc pc[PKRT_MAX_PCS];
    int pc_count;
    uint8_t mode;
    char active_pc[PKRT_ID_LEN];
    uint8_t pc_switching;             /* 1 while select_pc is mid-swap —
                                         the ui shows the target pc pending */
    uint8_t tr_switching;             /* 1 while select_transport is
                                         mid-swap on the active pc */
    int8_t tr_pending;                /* PKT_* requested, then resolved
                                         emitting transport, -1 none */
    uint32_t settle_ms;               /* promotion hysteresis, default 3000 */
    /* health of the singular USB path + global category enables */
    uint8_t usb_healthy;
    uint64_t usb_healthy_since;
    uint8_t usb_enabled;
    uint8_t udp_enabled;
};

struct pkrt_target {
    int pc_index;          /* index in router->pc */
    int transport;         /* -2 = usb, sinon index endpoint */
};

void pkrt_init(struct pkrouter *r);
struct pkrt_pc *pkrt_pc_add(struct pkrouter *r, const char *id, const char *name);
struct pkrt_pc *pkrt_pc_find(struct pkrouter *r, const char *id);
/* removal: the index of following pcs shifts down by 1 — the caller
 * must translate its own pc-indexed structures (e.g. udp slots) */
int pkrt_pc_del(struct pkrouter *r, const char *id);
int pkrt_ep_add(struct pkrt_pc *pc, int type, const char *target);
int pkrt_ep_del(struct pkrt_pc *pc, int ep);
void pkrt_set_usb_health(struct pkrouter *r, bool healthy, uint64_t now_ms);
void pkrt_set_ep_health(struct pkrt_pc *pc, int ep, bool healthy, uint64_t now_ms);
void pkrt_set_ep_proof(struct pkrt_pc *pc, int ep, int proof);
int pkrt_ep_category(int type);
int pkrt_ep_default_subprio(int type);

/* routing decision: fills out[] with targets to emit to, at most one
 * per PC. returns the target count. side effect: updates each PC's
 * current decision (transitions detectable by comparing
 * successive calls). */
int pkrt_route(struct pkrouter *r, uint64_t now_ms,
               struct pkrt_target *out, int max);

/* displayable state of a transport for the UI */
int pkrt_transport_state(const struct pkrouter *r, const struct pkrt_pc *pc,
                         int transport);

#endif
