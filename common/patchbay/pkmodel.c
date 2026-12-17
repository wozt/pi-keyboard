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
    for (int i = 0; i < PKM_MAX_LINKS; i++)
        m->link[i].agg = m->link[i].fn = m->link[i].dev = m->link[i].pc = -1;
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

const char *pkagg_profile_name(int profile)
{
    static const char *n[] = { "hid-composite", "keyboard", "mouse", "gamepad" };
    if (profile < 0 || profile >= PKAGG_PROFILE_COUNT) return "?";
    return n[profile];
}

static int profile_accepts(int profile, int fn_kind)
{
    switch (profile) {
    case PKAGG_HID_COMPOSITE:
        return fn_kind == PKFN_KEYBOARD || fn_kind == PKFN_MOUSE ||
               fn_kind == PKFN_CONSUMER || fn_kind == PKFN_GAMEPAD;
    case PKAGG_KEYBOARD:
        return fn_kind == PKFN_KEYBOARD || fn_kind == PKFN_CONSUMER;
    case PKAGG_MOUSE:
        return fn_kind == PKFN_MOUSE;
    case PKAGG_GAMEPAD:
        return fn_kind == PKFN_GAMEPAD;
    default:
        return 0;
    }
}

struct pkagg *pkm_agg_add(struct pkmodel *m, const char *id,
                          const char *name, int profile, int enabled,
                          int runtime)
{
    struct pkagg *a;
    if (!m || !id || !id[0] || profile < 0 || profile >= PKAGG_PROFILE_COUNT ||
        m->agg_count >= PKM_MAX_AGGS) return NULL;
    a = pkm_agg_find(m, id);
    if (a) return a;
    a = &m->agg[m->agg_count++];
    memset(a, 0, sizeof(*a));
    snprintf(a->id, sizeof(a->id), "%s", id);
    snprintf(a->name, sizeof(a->name), "%s", name && name[0] ? name : id);
    a->profile = (uint8_t)profile;
    a->enabled = enabled ? 1 : 0;
    a->runtime = runtime ? 1 : 0;
    a->active = 1;
    return a;
}

struct pkagg *pkm_agg_find(struct pkmodel *m, const char *id)
{
    if (!m || !id) return NULL;
    for (int i = 0; i < m->agg_count; i++)
        if (m->agg[i].active && !strcmp(m->agg[i].id, id)) return &m->agg[i];
    return NULL;
}

int pkm_agg_del(struct pkmodel *m, const char *id)
{
    struct pkagg *a = pkm_agg_find(m, id);
    if (!a || a->runtime) return -1;
    int ai = (int)(a - m->agg);
    for (int i = 0; i < m->agg_input_count; i++)
        if (m->agg_input[i].active && m->agg_input[i].agg == ai)
            m->agg_input[i].active = 0;
    for (int i = 0; i < m->link_count; i++)
        if (m->link[i].active && m->link[i].agg == ai) m->link[i].active = 0;
    a->active = 0;
    return 0;
}

int pkm_agg_input_validate(const struct pkmodel *m, int agg_idx, int fn_idx,
                           char *reason, int reason_len)
{
    if (!m || agg_idx < 0 || agg_idx >= m->agg_count ||
        !m->agg[agg_idx].active) {
        set_reason(reason, reason_len, "parametre invalide", 0, 0, 0);
        return PKL_ERR_BADARG;
    }
    if (fn_idx == PKM_FN_WILDCARD) {
        for (int i = 0; i < m->agg_input_count; i++)
            if (m->agg_input[i].active && m->agg_input[i].agg == agg_idx &&
                m->agg_input[i].fn == PKM_FN_WILDCARD) {
                set_reason(reason, reason_len, "wildcard deja connecte", 0, 0, 0);
                return PKL_ERR_DUP;
            }
        set_reason(reason, reason_len, "ok", 0, 0, 0);
        return PKL_OK;
    }
    if (fn_idx < 0 || fn_idx >= m->fn_count || !m->fn[fn_idx].active) {
        set_reason(reason, reason_len, "parametre invalide", 0, 0, 0);
        return PKL_ERR_BADARG;
    }
    if (!m->agg[agg_idx].enabled) {
        set_reason(reason, reason_len, "aggregator %s is disabled",
                   m->agg[agg_idx].name, 0, 0);
        return PKL_ERR_BADARG;
    }
    if (!profile_accepts(m->agg[agg_idx].profile, m->fn[fn_idx].kind)) {
        set_reason(reason, reason_len, "%s does not accept function %s",
                   pkagg_profile_name(m->agg[agg_idx].profile),
                   pkfn_name(m->fn[fn_idx].kind), 0);
        return PKL_ERR_PROFILE;
    }
    for (int i = 0; i < m->agg_input_count; i++)
        if (m->agg_input[i].active && m->agg_input[i].agg == agg_idx &&
            m->agg_input[i].fn == fn_idx) {
            set_reason(reason, reason_len, "entree deja connectee", 0, 0, 0);
            return PKL_ERR_DUP;
        }
    set_reason(reason, reason_len, "ok", 0, 0, 0);
    return PKL_OK;
}

int pkm_agg_input_add(struct pkmodel *m, int agg_idx, int fn_idx,
                      char *reason, int reason_len)
{
    int rc = pkm_agg_input_validate(m, agg_idx, fn_idx, reason, reason_len);
    if (rc != PKL_OK) return rc;
    if (m->agg_input_count >= PKM_MAX_AGG_INPUTS) return PKL_ERR_FULL;
    struct pkagg_input *in = &m->agg_input[m->agg_input_count++];
    in->active = 1; in->agg = agg_idx; in->fn = fn_idx;
    return m->agg_input_count - 1;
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
    p->transports_mask = 0x1f;       /* everything by default — refined by probe */
    return &m->pc[m->pc_count++];
}

int pkm_link_validate(const struct pkmodel *m, int dev_idx, int fn_idx,
                      int transport, int pc_idx, int backup,
                      const char *target,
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

    /* resolve the source device */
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
                       "a real export carries the whole device, "
                       "not a function", 0, 0, 0);
            return PKL_ERR_BADARG;
        }
    } else if (dev_idx >= 0) {
        if (dev_idx >= m->dev_count || !m->dev[dev_idx].active) {
            set_reason(reason, reason_len, "peripherique inconnu", 0, 0, 0);
            return PKL_ERR_BADARG;
        }
        support = pkcap_dev_support(m->dev[dev_idx].cls, transport);
        if (PKT_IS_LOGICAL(transport) && support != PKS_UNSUPPORTED) {
            /* hid/composite: their functions are routed separately —
             * not the whole device. for other classes, the
             * matrix below explains the refusal (real usb/ip required) */
            set_reason(reason, reason_len,
                       "a logical transport carries hid functions, "
                       "not a device", 0, 0, 0);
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

    /* capability matrix */
    if (support == PKS_UNSUPPORTED) {
        if (d->cls == PKDEV_HUB) {
            set_reason(reason, reason_len,
                       "hubs cannot be exported — their children "
                       "restent independants", 0, 0, 0);
            return PKL_ERR_HUB;
        }
        set_reason(reason, reason_len,
                   "%s cannot use %s — this device "
                   "necessite %s", d->name, pkt_name(transport),
                   "usb/ip reel");
        return PKL_ERR_UNSUPPORTED;
    }
    if (support == PKS_PLANNED) {
        set_reason(reason, reason_len,
                   "%s to %s: planned but not implemented",
                   d->name, pkt_name(transport), 0);
        return PKL_ERR_PLANNED;
    }

    /* destination pc capability */
    if (!(pc->transports_mask & (1u << transport))) {
        set_reason(reason, reason_len,
                   "pc %s does not provide %s", pc->name,
                   pkt_name(transport), 0);
        return PKL_ERR_UNSUPPORTED;
    }

    /* real export of a captured device: refuse only when it feeds hid
     * control functions — a captured gamepad is fine, the export takes
     * it whole (the daemon releases its evdev grab during the bind) */
    if (PKT_IS_RAW(transport) && d->captured) {
        for (i = 0; i < m->fn_count; i++)
            if (m->fn[i].active && m->fn[i].dev == dev_idx &&
                m->fn[i].primary &&
                (m->fn[i].kind == PKFN_KEYBOARD ||
                 m->fn[i].kind == PKFN_MOUSE ||
                 m->fn[i].kind == PKFN_CONSUMER)) {
                set_reason(reason, reason_len,
                           "%s feeds local hid control — real export "
                           "requires a confirmed switch", d->name, 0, 0);
                return PKL_ERR_CAPTURE_CONFLICT;
            }
    }

    /* exclusivity + conflicts (walks existing links) */
    for (i = 0; i < m->link_count; i++) {
        const struct pklink *l = &m->link[i];
        if (!l->active) continue;

        /* same link — a different target means another instance of the
         * same transport (e.g. a second udp endpoint): allowed */
        if (l->dev == dev_idx && l->fn == fn_idx &&
            l->transport == transport && l->pc == pc_idx &&
            !strcmp(l->target, target ? target : "")) {
            set_reason(reason, reason_len, "link already exists", 0, 0, 0);
            return PKL_ERR_DUP;
        }

        if (PKT_IS_RAW(transport)) {
            /* real export: a single pc at a time */
            if (l->dev == dev_idx && PKT_IS_RAW(l->transport)) {
                set_reason(reason, reason_len,
                           "%s already exported to %s", d->name,
                           m->pc[l->pc].name, 0);
                return PKL_ERR_EXCLUSIVE;
            }
            if (l->dev == dev_idx && l->fn >= 0) {
                set_reason(reason, reason_len,
                           "%s has active logical routes — switch "
                           "confirmee requise", d->name, 0, 0);
                return PKL_ERR_CAPTURE_CONFLICT;
            }
        } else {
            /* logical: one function feeds one pc — several transports
             * toward that same pc form a failover group, but a second
             * pc would double-inject the same events */
            if (l->fn == fn_idx && l->pc != pc_idx &&
                !l->backup && !backup) {
                set_reason(reason, reason_len,
                           "%s already routes to %s — a second pc "
                           "would double-inject", d->name, m->pc[l->pc].name, 0);
                return PKL_ERR_DUP_INJECT;
            }
        }
    }

    /* storage: export forbidden while a volume is mounted */
    if (PKT_IS_RAW(transport) &&
        (d->cls == PKDEV_STORAGE) && d->mounted) {
        set_reason(reason, reason_len,
                   "%s has mounted volumes — unmount required before "
                   "export", d->name, 0, 0);
        return PKL_ERR_STORAGE_BUSY;
    }

    if (support == PKS_EXPERIMENTAL) {
        set_reason(reason, reason_len,
                   "%s to %s: experimental — compat not "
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
                             backup, target, reason, reason_len);
    if (rc != PKL_OK && rc != PKL_OK_EXPERIMENTAL) return rc;
    if (m->link_count >= PKM_MAX_LINKS) return PKL_ERR_FULL;

    l = &m->link[m->link_count];
    memset(l, 0, sizeof(*l));
    l->active = 1;
    l->transport = (uint8_t)transport;
    l->backup = (uint8_t)backup;
    l->fn = fn_idx;
    l->dev = (fn_idx >= 0) ? m->fn[fn_idx].dev : dev_idx;
    l->agg = -1;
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

int pkm_agg_link_validate(const struct pkmodel *m, int agg_idx, int transport,
                          int pc_idx, int backup, const char *target,
                          char *reason, int reason_len)
{
    if (!m || agg_idx < 0 || agg_idx >= m->agg_count || !m->agg[agg_idx].active ||
        transport < 0 || transport >= PKT_COUNT || pc_idx < 0 ||
        pc_idx >= m->pc_count || !m->pc[pc_idx].active) {
        set_reason(reason, reason_len, "parametre invalide", 0, 0, 0);
        return PKL_ERR_BADARG;
    }
    const struct pkagg *a = &m->agg[agg_idx];
    const struct pkpc *pc = &m->pc[pc_idx];
    if (!a->enabled) {
        set_reason(reason, reason_len, "aggregator %s is disabled", a->name, 0, 0);
        return PKL_ERR_BADARG;
    }
    if (PKT_IS_RAW(transport)) {
        set_reason(reason, reason_len,
                   "a HID aggregator cannot be exported over real usb/ip", 0, 0, 0);
        return PKL_ERR_UNSUPPORTED;
    }
    uint32_t kinds = pkm_agg_kinds(m, agg_idx);
    int routable = 0, planned = 0;
    for (int k = 0; k < PKFN_COUNT; k++) {
        if (!(kinds & (1u << k))) continue;
        int support = pkcap_fn_support(k, transport);
        if (support >= PKS_IMPLEMENTED) routable = 1;
        else if (support == PKS_PLANNED) planned = 1;
    }
    /* A composite output can legitimately carry a subset: for example
     * USB Pico gets keyboard/mouse while UDP gets its gamepad sibling. */
    if (kinds && !routable) {
        set_reason(reason, reason_len, planned ? "%s to %s: planned but not implemented" :
                   "%s cannot use %s", pkfn_name(PKFN_GAMEPAD), pkt_name(transport), 0);
        return planned ? PKL_ERR_PLANNED : PKL_ERR_UNSUPPORTED;
    }
    if (!(pc->transports_mask & (1u << transport))) {
        set_reason(reason, reason_len, "pc %s does not provide %s", pc->name,
                   pkt_name(transport), 0);
        return PKL_ERR_UNSUPPORTED;
    }
    /* a bt link without a pinned host adapter would let ANY bonded pc
     * hold the radio — the rogue-reconnect hole the patchbay gate
     * exists to close */
    if ((transport == PKT_BT_ZERO || transport == PKT_BT_PICO) &&
        (!target || !target[0] || !strcmp(target, "any"))) {
        set_reason(reason, reason_len,
                   "a bluetooth link must pin the host adapter mac", 0, 0, 0);
        return PKL_ERR_BADARG;
    }
    for (int i = 0; i < m->link_count; i++) {
        const struct pklink *l = &m->link[i];
        if (!l->active || l->agg != agg_idx) continue;
        if (l->transport == transport && l->pc == pc_idx &&
            !strcmp(l->target, target ? target : "")) {
            set_reason(reason, reason_len, "link already exists", 0, 0, 0);
            return PKL_ERR_DUP;
        }
        /* an aggregator controls ONE pc at a time: several transports
         * toward that same pc form a natural failover group, but a
         * second pc would mean simultaneous injection — forbidden */
        if (l->pc != pc_idx) {
            set_reason(reason, reason_len,
                       "%s already targets %s — an aggregator controls "
                       "one pc at a time", a->name, m->pc[l->pc].name, 0);
            return PKL_ERR_DUP_INJECT;
        }
    }
    set_reason(reason, reason_len, "ok", 0, 0, 0);
    return PKL_OK;
}

int pkm_agg_link_add(struct pkmodel *m, int agg_idx, int transport, int pc_idx,
                     int backup, const char *target, int runtime,
                     char *reason, int reason_len)
{
    int rc = pkm_agg_link_validate(m, agg_idx, transport, pc_idx, backup,
                                   target, reason, reason_len);
    if (rc != PKL_OK) return rc;
    if (m->link_count >= PKM_MAX_LINKS) return PKL_ERR_FULL;
    struct pklink *l = &m->link[m->link_count];
    memset(l, 0, sizeof(*l));
    l->active = 1; l->transport = (uint8_t)transport; l->backup = backup ? 1 : 0;
    l->agg = agg_idx; l->fn = -1; l->dev = -1; l->pc = pc_idx;
    l->runtime = runtime ? 1 : 0;
    snprintf(l->target, sizeof(l->target), "%s", target ? target : "");
    {
        char agg_id[PKM_ID_LEN], pc_id[PKM_ID_LEN];
        snprintf(agg_id, sizeof(agg_id), "%s", m->agg[agg_idx].id);
        snprintf(pc_id, sizeof(pc_id), "%s", m->pc[pc_idx].id);
        snprintf(l->id, sizeof(l->id), "%s.%s>%s", agg_id,
                 pkt_name(transport), pc_id);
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
    case PKL_ERR_PROFILE: return "profile";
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

const char *pkls_name(int status)
{
    switch (status) {
    case PKLS_ACTIVE: return "active";
    case PKLS_FALLBACK: return "fallback";
    case PKLS_STANDBY: return "standby";
    default: return "unavailable";
    }
}

int pkm_agg_has_fn(const struct pkmodel *m, int agg_idx, int fn_idx)
{
    if (!m || agg_idx < 0 || agg_idx >= m->agg_count ||
        fn_idx < 0 || fn_idx >= m->fn_count ||
        !m->agg[agg_idx].active || !m->fn[fn_idx].active) return 0;
    for (int i = 0; i < m->agg_input_count; i++) {
        const struct pkagg_input *in = &m->agg_input[i];
        if (!in->active || in->agg != agg_idx) continue;
        if (in->fn == fn_idx) return 1;
        if (in->fn == PKM_FN_WILDCARD &&
            profile_accepts(m->agg[agg_idx].profile, m->fn[fn_idx].kind))
            return 1;
    }
    return 0;
}

uint32_t pkm_agg_kinds(const struct pkmodel *m, int agg_idx)
{
    if (!m || agg_idx < 0 || agg_idx >= m->agg_count ||
        !m->agg[agg_idx].active || !m->agg[agg_idx].enabled) return 0;
    uint32_t mask = 0;
    for (int i = 0; i < m->agg_input_count; i++) {
        const struct pkagg_input *in = &m->agg_input[i];
        if (!in->active || in->agg != agg_idx) continue;
        if (in->fn == PKM_FN_WILDCARD) {
            for (int f = 0; f < m->fn_count; f++)
                if (m->fn[f].active &&
                    profile_accepts(m->agg[agg_idx].profile, m->fn[f].kind))
                    mask |= 1u << m->fn[f].kind;
        } else if (in->fn >= 0 && in->fn < m->fn_count && m->fn[in->fn].active) {
            mask |= 1u << m->fn[in->fn].kind;
        }
    }
    return mask;
}

/* is a transport executable to this pc in the current environment? */
static int link_transport_usable(const struct pklink *l, int pc_idx,
                                 const struct pkm_env *env)
{
    switch (l->transport) {
    case PKT_USB_PICO:
        return env->usb_healthy && env->usb_mounted &&
               pc_idx == env->usb_owner_pc;
    case PKT_UDP_ZERO:
        return env->udp_enabled && l->target[0];
    case PKT_BT_ZERO:
        return env->bt_connected;
    case PKT_BT_PICO:
        return env->btp_connected;
    case PKT_USBIP_VIRT:
        return env->usbip_virt_ready;
    case PKT_USBIP_REAL:
        return env->usbip_real_ready;
    default:
        return 0;
    }
}

void pkm_project(struct pkmodel *m, const struct pkm_env *env)
{
    /* First mark links that are physically eligible.  Selection happens
     * below per HID function, not per aggregator: a composite may send
     * keyboard/mouse over Pico while sending gamepad reports over UDP. */
    for (int i = 0; i < m->link_count; i++) {
        struct pklink *l = &m->link[i];
        if (!l->active) continue;
        l->route_kinds = 0;
        l->pstatus = PKLS_STANDBY;

        if (l->agg >= 0) {
            const struct pkagg *a = &m->agg[l->agg];
            /* aggregator off or with no effective input: decorative link */
            if (!a->enabled || !pkm_agg_kinds(m, l->agg)) {
                l->pstatus = PKLS_UNAVAILABLE;
                continue;
            }
            /* only the selected pc may be controlled — links to other
             * pcs wait (never deleted, never emitting) */
            if (env->selected_pc >= 0 && l->pc != env->selected_pc) {
                l->pstatus = PKLS_STANDBY;
                continue;
            }
            int usable = link_transport_usable(l, l->pc, env);
            if (!usable) { l->pstatus = PKLS_UNAVAILABLE; continue; }
        } else if (l->dev >= 0) {
            /* raw export: active if the transport is executable and the
             * device present — exclusivity is guaranteed by
             * validation */
            int usable = link_transport_usable(l, l->pc, env) &&
                         m->dev[l->dev].connected;
            l->pstatus = usable ? PKLS_ACTIVE : PKLS_UNAVAILABLE;
        }
    }

    /* Pick one eligible output for each function of each aggregator/PC.
     * A manual transport applies where it supports that function; otherwise
     * that function falls back independently to the best usable transport. */
    for (int a = 0; a < m->agg_count; a++) {
        uint32_t kinds = pkm_agg_kinds(m, a);
        if (!kinds) continue;
        for (int pc = 0; pc < m->pc_count; pc++) {
            if (env->selected_pc >= 0 && pc != env->selected_pc) continue;
            int want = a < PKM_MAX_AGGS ? env->agg_manual_tr[a] : -1;
            for (int fn = 0; fn < PKFN_COUNT; fn++) {
                if (!(kinds & (1u << fn))) continue;
                int chosen = -1, best = 99;
                for (int i = 0; i < m->link_count; i++) {
                    struct pklink *l = &m->link[i];
                    if (!l->active || l->agg != a || l->pc != pc ||
                        l->pstatus == PKLS_UNAVAILABLE ||
                        pkcap_fn_support(fn, l->transport) < PKS_IMPLEMENTED)
                        continue;
                    if (want >= 0 && l->transport == want) { chosen = i; break; }
                    if (pkt_auto_eligible(l->transport) &&
                        pkt_priority(l->transport) < best) {
                        best = pkt_priority(l->transport); chosen = i;
                    }
                }
                if (chosen >= 0) m->link[chosen].route_kinds |= 1u << fn;
            }
        }
    }
    for (int i = 0; i < m->link_count; i++) {
        struct pklink *l = &m->link[i];
        if (!l->active || l->agg < 0 || l->pstatus == PKLS_UNAVAILABLE) continue;
        l->pstatus = l->route_kinds ? PKLS_ACTIVE : PKLS_STANDBY;
    }
}
