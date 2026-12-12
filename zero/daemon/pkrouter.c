#include "pkrouter.h"

#include <stdio.h>
#include <string.h>

void pkrt_init(struct pkrouter *r) {
    memset(r, 0, sizeof(*r));
    r->mode = PKRT_SINGLE;
    r->settle_ms = 3000;
    r->usb_enabled = 1;
    r->udp_enabled = 1;
    r->usb_healthy = 1;
    for (int i = 0; i < PKRT_MAX_PCS; i++) r->pc[i].cur = -1;
}

struct pkrt_pc *pkrt_pc_add(struct pkrouter *r, const char *id, const char *name) {
    struct pkrt_pc *pc = pkrt_pc_find(r, id);
    if (pc) return pc;
    if (r->pc_count >= PKRT_MAX_PCS) return NULL;
    pc = &r->pc[r->pc_count++];
    memset(pc, 0, sizeof(*pc));
    pc->cur = -1;
    snprintf(pc->id, sizeof(pc->id), "%s", id);
    snprintf(pc->name, sizeof(pc->name), "%s", name && name[0] ? name : id);
    return pc;
}

struct pkrt_pc *pkrt_pc_find(struct pkrouter *r, const char *id) {
    for (int i = 0; i < r->pc_count; i++)
        if (!strcmp(r->pc[i].id, id)) return &r->pc[i];
    return NULL;
}

int pkrt_pc_del(struct pkrouter *r, const char *id) {
    int idx = -1;
    for (int i = 0; i < r->pc_count; i++)
        if (!strcmp(r->pc[i].id, id)) { idx = i; break; }
    if (idx < 0) return -1;
    memmove(&r->pc[idx], &r->pc[idx + 1],
            (size_t)(r->pc_count - idx - 1) * sizeof(r->pc[0]));
    r->pc_count--;
    memset(&r->pc[r->pc_count], 0, sizeof(r->pc[0]));
    r->pc[r->pc_count].cur = -1;
    if (!strcmp(r->active_pc, id)) {
        /* le pc actif disparaît : repli sur le premier restant */
        if (r->pc_count > 0) snprintf(r->active_pc, sizeof(r->active_pc), "%s", r->pc[0].id);
        else r->active_pc[0] = 0;
    }
    return idx;
}

/* type -> catégorie de priorité globale */
int pkrt_ep_category(int type) {
    switch (type) {
        case PKRT_USB: return PKRT_CAT_USB;
        case PKRT_UDP_ZERO:
        case PKRT_UDP_PICO: return PKRT_CAT_UDP;
        case PKRT_USBIP: return PKRT_CAT_USBIP;
        case PKRT_BT_ZERO:
        case PKRT_BT_PICO: return PKRT_CAT_BT;
    }
    return 99;
}

/* ordre par défaut dans la catégorie : l'émetteur zero d'abord, le pico
 * ensuite — échangeable en configurant sub_prio sur les endpoints */
int pkrt_ep_default_subprio(int type) {
    switch (type) {
        case PKRT_UDP_ZERO:
        case PKRT_BT_ZERO: return 0;
        case PKRT_UDP_PICO:
        case PKRT_BT_PICO: return 8;
    }
    return 0;
}

int pkrt_ep_add(struct pkrt_pc *pc, int type, const char *target) {
    for (int i = 0; i < pc->ep_count; i++)
        if (pc->ep[i].type == type && !strcmp(pc->ep[i].target, target)) return i;
    if (pc->ep_count >= PKRT_MAX_EPS) return -1;
    int i = pc->ep_count++;
    struct pkrt_endpoint *ep = &pc->ep[i];
    memset(ep, 0, sizeof(*ep));
    ep->type = (uint8_t)type;
    ep->enabled = 1;
    ep->sub_prio = (uint8_t)pkrt_ep_default_subprio(type);
    snprintf(ep->target, sizeof(ep->target), "%s", target);
    /* udp est best-effort sans retour: sain par défaut tant que configuré */
    pc->ep_healthy[i] = 1;
    return i;
}

void pkrt_set_ep_proof(struct pkrt_pc *pc, int ep, int proof) {
    if (ep < 0 || ep >= pc->ep_count) return;
    pc->ep_proof[ep] = (uint8_t)proof;
}

void pkrt_set_usb_health(struct pkrouter *r, bool healthy, uint64_t now_ms) {
    if ((bool)r->usb_healthy != healthy) {
        r->usb_healthy = healthy ? 1 : 0;
        r->usb_healthy_since = now_ms;
    }
}

void pkrt_set_ep_health(struct pkrt_pc *pc, int ep, bool healthy, uint64_t now_ms) {
    if (ep < 0 || ep >= pc->ep_count) return;
    if ((bool)pc->ep_healthy[ep] != healthy) {
        pc->ep_healthy[ep] = healthy ? 1 : 0;
        pc->ep_healthy_since[ep] = now_ms;
    }
}

/* priorité d'un transport : catégorie d'abord, sous-priorité ensuite.
 * retourne un score croissant, plus petit = meilleur. -1 si inéligible. */
static int transport_prio(const struct pkrouter *r, const struct pkrt_pc *pc,
                          int transport, uint64_t now_ms, bool require_settled) {
    if (transport == -2) {
        if (!pc->usb_owner || !r->usb_enabled || !r->usb_healthy) return -1;
        if (require_settled && now_ms - r->usb_healthy_since < r->settle_ms) return -1;
        return PKRT_CAT_USB * 64; /* catégorie 0, toujours la meilleure */
    }
    if (transport < 0 || transport >= pc->ep_count) return -1;
    const struct pkrt_endpoint *ep = &pc->ep[transport];
    if (!ep->enabled || !pc->ep_healthy[transport]) return -1;
    if ((ep->type == PKRT_UDP_ZERO || ep->type == PKRT_UDP_PICO) && !r->udp_enabled) return -1;
    if (require_settled && now_ms - pc->ep_healthy_since[transport] < r->settle_ms) return -1;
    /* score = catégorie (ordre global figé) puis sous-priorité configurable
     * — udp zero et udp pico sont dans la MEME catégorie et leur ordre
     * relatif ne dépend que de sub_prio, pas de la valeur de l'enum */
    return pkrt_ep_category(ep->type) * 64 + ep->sub_prio;
}

/* meilleur transport immédiatement éligible pour un PC (-1 si aucun) */
static int best_transport(const struct pkrouter *r, const struct pkrt_pc *pc, uint64_t now_ms) {
    /* bestp < 0 = aucun candidat (attention: -2 est la valeur usb, pas
     * un sentinel d'absence) */
    int best = -1, bestp = -1;
    int p = transport_prio(r, pc, -2, now_ms, false);
    if (p >= 0) { best = -2; bestp = p; }
    for (int i = 0; i < pc->ep_count; i++) {
        p = transport_prio(r, pc, i, now_ms, false);
        if (p >= 0 && (bestp < 0 || p < bestp)) { best = i; bestp = p; }
    }
    return best;
}

static int decide_one(struct pkrouter *r, struct pkrt_pc *pc, uint64_t now_ms) {
    /* pas de transport courant: prendre le meilleur disponible */
    if (pc->cur == -1) {
        int b = best_transport(r, pc, now_ms);
        if (b != -1) { pc->cur = b; pc->cur_since = now_ms; }
        return pc->cur;
    }
    int curp = transport_prio(r, pc, pc->cur, now_ms, false);
    if (curp < 0) {
        /* transport courant en panne: bascule immédiate sur le meilleur sain */
        int b = best_transport(r, pc, now_ms);
        pc->cur = b;
        pc->cur_since = now_ms;
        return pc->cur;
    }
    /* un meilleur transport existe-t-il, stabilisé depuis settle_ms ?
     * candidats: -2 (usb) puis les endpoints 0..ep_count-1 */
    int best = -1, bestp = -1;
    for (int t = -2; t < pc->ep_count; t++) {
        int p = transport_prio(r, pc, t, now_ms, true);
        if (p >= 0 && (bestp < 0 || p < bestp)) { best = t; bestp = p; }
    }
    if (bestp >= 0 && bestp < curp) {
        pc->cur = best;
        pc->cur_since = now_ms;
    }
    return pc->cur;
}

int pkrt_route(struct pkrouter *r, uint64_t now_ms,
               struct pkrt_target *out, int max) {
    int n = 0;
    for (int i = 0; i < r->pc_count && n < max; i++) {
        struct pkrt_pc *pc = &r->pc[i];
        if (r->mode == PKRT_SINGLE) {
            if (strcmp(pc->id, r->active_pc) != 0) {
                pc->cur = -1;
                continue;
            }
        } else if (!pc->broadcast) {
            pc->cur = -1;
            continue;
        }
        int t = decide_one(r, pc, now_ms);
        if (t != -1) {
            out[n].pc_index = i;
            out[n].transport = t;
            n++;
        }
    }
    return n;
}

int pkrt_transport_state(const struct pkrouter *r, const struct pkrt_pc *pc,
                         int transport) {
    if (transport == -2) {
        if (!pc->usb_owner) return PKRTS_DISABLED;
        if (!r->usb_enabled || !r->usb_healthy) return PKRTS_ERROR;
        return pc->cur == -2 ? PKRTS_ACTIVE : PKRTS_AVAILABLE;
    }
    if (transport < 0 || transport >= pc->ep_count) return PKRTS_DISABLED;
    const struct pkrt_endpoint *ep = &pc->ep[transport];
    if (!ep->enabled) return PKRTS_DISABLED;
    if (!pc->ep_healthy[transport]) {
        /* preuves reçues puis interrompues = dégradé, jamais prouvé = erreur */
        return pc->ep_proof[transport] == PKRT_PROOF_LOST ? PKRTS_DEGRADED : PKRTS_ERROR;
    }
    if (pc->cur == transport) {
        /* repli si un meilleur transport est simplement indisponible */
        int best = best_transport(r, pc, 0);
        return best == transport ? PKRTS_ACTIVE : PKRTS_FALLBACK;
    }
    if (pc->ep_proof[transport] == PKRT_PROOF_ACKED) return PKRTS_PROVEN;
    return PKRTS_AVAILABLE;
}
