#include "pkmodel.h"

#include <stdio.h>
#include <string.h>

static void set_reason(char *r, int rl, const char *fmt, const char *a,
                       const char *b, const char *c)
{
    if (!r || rl <= 0) return;
    snprintf(r, rl, fmt, a ? a : "", b ? b : "", c ? c : "");
}

void pkm_init(struct pkmodel *m)
{
    memset(m, 0, sizeof(*m));
}

struct pkdevice *pkm_dev_add(struct pkmodel *m, const char *id,
                           const char *busid, int cls,
                           uint16_t vid, uint16_t pid, const char *name)
{
    struct pkdevice *d;
    if (m->dev_count >= PKM_MAX_DEVS || !id) return NULL;
    d = &m->dev[m->dev_count];
    snprintf(d->id, sizeof(d->id), "%s", id);
    snprintf(d->busid, sizeof(d->busid), "%s", busid ? busid : "");
    snprintf(d->name, sizeof(d->name), "%s", name ? name : id);
    d->cls = (uint8_t)cls;
    d->vid = vid; d->pid = pid;
    d->active = 1; d->connected = 1;
    d->usbip_state = PKU_AVAILABLE;
    return &m->dev[m->dev_count++];
}

struct pkdevice *pkm_dev_find(struct pkmodel *m, const char *id)
{
    int i;
    for (i = 0; i < m->dev_count; i++)
        if (m->dev[i].active && !strcmp(m->dev[i].id, id)) return &m->dev[i];
    return NULL;
}

struct pkfn *pkm_fn_add(struct pkmodel *m, const char *id, int kind,
                      int dev, const char *name)
{
    struct pkfn *f;
    if (m->fn_count >= PKM_MAX_FNS || !id || dev < 0 || dev >= m->dev_count)
        return NULL;
    f = &m->fn[m->fn_count];
    snprintf(f->id, sizeof(f->id), "%s", id);
    snprintf(f->name, sizeof(f->name), "%s", name ? name : id);
    f->kind = (uint8_t)kind;
    f->dev = dev;
    f->active = 1;
    return &m->fn[m->fn_count++];
}

struct pkpc *pkm_pc_add(struct pkmodel *m, const char *id,
                      const char *name, const char *addr)
{
    struct pkpc *p;
    if (m->pc_count >= PKM_MAX_PCS || !id) return NULL;
    p = &m->pc[m->pc_count];
    snprintf(p->id, sizeof(p->id), "%s", id);
    snprintf(p->name, sizeof(p->name), "%s", name ? name : id);
    snprintf(p->addr, sizeof(p->addr), "%s", addr ? addr : "");
    p->active = 1;
    p->transports_mask = 0x1f;       /* tout par défaut — affiné par sonde */
    return &m->pc[m->pc_count++];
}

int pkm_link_validate(const struct pkmodel *m, int dev_idx, int fn_idx,
                      int transport, int pc_idx, int backup,
                      char *reason, int reason_len)
{
    const struct pkdevice *d;
    int support, i;

    if (!m || transport < 0 || transport >= PKT_COUNT ||
        pc_idx < 0 || pc_idx >= m->pc_count || !m->pc[pc_idx].active) {
        set_reason(reason, reason_len, "parametre invalide", 0, 0, 0);
        return PKL_ERR_BADARG;
    }
    const struct pkpc *pc = &m->pc[pc_idx];

    /* résolution du périphérique source */
    if (fn_idx >= 0) {
        const struct pkfn *f;
        if (fn_idx >= m->fn_count || !m->fn[fn_idx].active) {
            set_reason(reason, reason_len, "fonction inconnue", 0, 0, 0);
            return PKL_ERR_BADARG;
        }
        f = &m->fn[fn_idx];
        dev_idx = f->dev;
        support = pkcap_fn_support(f->kind, transport);

        if (PKT_IS_RAW(transport)) {
            set_reason(reason, reason_len,
                       "un export reel porte le peripherique entier, "
                       "pas une fonction", 0, 0, 0);
            return PKL_ERR_BADARG;
        }
    } else if (dev_idx >= 0) {
        if (dev_idx >= m->dev_count || !m->dev[dev_idx].active) {
            set_reason(reason, reason_len, "peripherique inconnu", 0, 0, 0);
            return PKL_ERR_BADARG;
        }
        support = pkcap_dev_support(m->dev[dev_idx].cls, transport);
        if (PKT_IS_LOGICAL(transport) && support != PKS_UNSUPPORTED) {
            /* hid/composite : leurs fonctions se routent séparément —
             * pas le périphérique entier. pour les autres classes, la
             * matrice ci-dessous explique le refus (usb/ip réel requis) */
            set_reason(reason, reason_len,
                       "un transport logique porte des fonctions hid, "
                       "pas un peripherique", 0, 0, 0);
            return PKL_ERR_BADARG;
        }
    } else {
        set_reason(reason, reason_len, "source absente", 0, 0, 0);
        return PKL_ERR_BADARG;
    }
    d = &m->dev[dev_idx];

    if (!d->connected) {
        set_reason(reason, reason_len, "%s deconnecte", d->name, 0, 0);
        return PKL_ERR_BADARG;
    }

    /* matrice de capacités */
    if (support == PKS_UNSUPPORTED) {
        if (d->cls == PKDEV_HUB) {
            set_reason(reason, reason_len,
                       "les hubs ne s'exportent pas — leurs enfants "
                       "restent independants", 0, 0, 0);
            return PKL_ERR_HUB;
        }
        set_reason(reason, reason_len,
                   "%s ne peut pas utiliser %s — ce peripherique "
                   "necessite %s", d->name, pkt_name(transport),
                   "usb/ip reel");
        return PKL_ERR_UNSUPPORTED;
    }
    if (support == PKS_PLANNED) {
        set_reason(reason, reason_len,
                   "%s vers %s : prevu mais non implemente",
                   d->name, pkt_name(transport), 0);
        return PKL_ERR_PLANNED;
    }

    /* capacité du pc destinataire */
    if (!(pc->transports_mask & (1u << transport))) {
        set_reason(reason, reason_len,
                   "le pc %s ne fournit pas %s", pc->name,
                   pkt_name(transport), 0);
        return PKL_ERR_UNSUPPORTED;
    }

    /* exclusivité + conflits (parcourt les liaisons existantes) */
    for (i = 0; i < m->link_count; i++) {
        const struct pklink *l = &m->link[i];
        if (!l->active) continue;

        /* même liaison */
        if (l->dev == dev_idx && l->fn == fn_idx &&
            l->transport == transport && l->pc == pc_idx) {
            set_reason(reason, reason_len, "liaison deja existante", 0, 0, 0);
            return PKL_ERR_DUP;
        }

        if (PKT_IS_RAW(transport)) {
            /* export réel : un seul pc à la fois, jamais pendant
             * la capture locale */
            if (l->dev == dev_idx && PKT_IS_RAW(l->transport)) {
                set_reason(reason, reason_len,
                           "%s deja exporte vers %s", d->name,
                           m->pc[l->pc].name, 0);
                return PKL_ERR_EXCLUSIVE;
            }
            if (d->captured) {
                set_reason(reason, reason_len,
                           "%s est capture localement — l'export reel "
                           "exige une bascule confirmee", d->name, 0, 0);
                return PKL_ERR_CAPTURE_CONFLICT;
            }
            if (l->dev == dev_idx && l->fn >= 0) {
                set_reason(reason, reason_len,
                           "%s a des routes logiques actives — bascule "
                           "confirmee requise", d->name, 0, 0);
                return PKL_ERR_CAPTURE_CONFLICT;
            }
        } else {
            /* logique : pas deux liaisons primaires de la même
             * fonction vers le même pc (injection double) */
            if (l->fn == fn_idx && l->pc == pc_idx &&
                !l->backup && !backup) {
                set_reason(reason, reason_len,
                           "%s a deja une liaison primaire vers %s — "
                           "marquer en repli", d->name, pc->name, 0);
                return PKL_ERR_DUP_INJECT;
            }
        }
    }

    /* stockage : export interdit tant qu'un volume est monté */
    if (PKT_IS_RAW(transport) &&
        (d->cls == PKDEV_STORAGE) && d->mounted) {
        set_reason(reason, reason_len,
                   "%s a des volumes montes — demontage requis avant "
                   "export", d->name, 0, 0);
        return PKL_ERR_STORAGE_BUSY;
    }

    if (support == PKS_EXPERIMENTAL) {
        set_reason(reason, reason_len,
                   "%s vers %s : experimental — compatibilite non "
                   "garantie", d->name, pkt_name(transport), 0);
        return PKL_OK_EXPERIMENTAL;
    }
    set_reason(reason, reason_len, "ok", 0, 0, 0);
    return PKL_OK;
}

int pkm_link_add(struct pkmodel *m, int dev_idx, int fn_idx,
                 int transport, int pc_idx, int backup,
                 const char *target, char *reason, int reason_len)
{
    struct pklink *l;
    int rc = pkm_link_validate(m, dev_idx, fn_idx, transport, pc_idx,
                             backup, reason, reason_len);
    if (rc != PKL_OK && rc != PKL_OK_EXPERIMENTAL) return rc;
    if (m->link_count >= PKM_MAX_LINKS) return PKL_ERR_FULL;

    l = &m->link[m->link_count];
    memset(l, 0, sizeof(*l));
    l->active = 1;
    l->transport = (uint8_t)transport;
    l->backup = (uint8_t)backup;
    l->fn = fn_idx;
    l->dev = (fn_idx >= 0) ? m->fn[fn_idx].dev : dev_idx;
    l->pc = pc_idx;
    snprintf(l->target, sizeof(l->target), "%s", target ? target : "");
    {
        char src_id[PKM_ID_LEN], pc_id[PKM_ID_LEN];
        snprintf(src_id, sizeof(src_id), "%s",
                 (fn_idx >= 0) ? m->fn[fn_idx].id : m->dev[dev_idx].id);
        snprintf(pc_id, sizeof(pc_id), "%s", m->pc[pc_idx].id);
        snprintf(l->id, sizeof(l->id), "%s.%s>%s",
                 src_id, pkt_name(transport), pc_id);
    }
    return m->link_count++;
}

int pkm_link_del(struct pkmodel *m, const char *link_id)
{
    int i;
    for (i = 0; i < m->link_count; i++)
        if (m->link[i].active && !strcmp(m->link[i].id, link_id)) {
            m->link[i].active = 0;
            return 0;
        }
    return -1;
}

const char *pkl_rc_name(int rc)
{
    switch (rc) {
    case PKL_OK: return "ok";
    case PKL_OK_EXPERIMENTAL: return "ok-experimental";
    case PKL_ERR_UNSUPPORTED: return "unsupported";
    case PKL_ERR_PLANNED: return "planned";
    case PKL_ERR_EXCLUSIVE: return "exclusive";
    case PKL_ERR_CAPTURE_CONFLICT: return "capture-conflict";
    case PKL_ERR_DUP: return "duplicate";
    case PKL_ERR_DUP_INJECT: return "duplicate-injection";
    case PKL_ERR_STORAGE_BUSY: return "storage-busy";
    case PKL_ERR_HUB: return "hub";
    case PKL_ERR_FULL: return "full";
    default: return "bad-arg";
    }
}

const char *pku_state_name(int state)
{
    static const char *n[] = {
        "none", "available", "preparing", "exported", "attached",
        "releasing", "disconnected", "error", "recovering",
    };
    if (state < 0 || state > PKU_RECOVERING) return "?";
    return n[state];
}
