#include <ctype.h>
/* pkgraph — voir pkgraph.h */
#include "pkgraph.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---------- helpers sysfs ---------- */

static int read_attr(const char *dir, const char *name, char *out, int cap)
{
    char path[320];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    if (!fgets(out, cap, f)) { fclose(f); return -1; }
    fclose(f);
    out[strcspn(out, "\r\n")] = 0;
    return 0;
}

static int read_hex_or_dec(const char *dir, const char *name)
{
    char buf[32] = {0};
    if (read_attr(dir, name, buf, sizeof(buf)) < 0) return -1;
    return (int)strtol(buf, NULL, 16);     /* bDeviceClass is in hex */
}

/* first relevant non-hid interface class of <busid> —
 * bDeviceClass==0 means "class defined by interface":
 * 03=hid, ff=proprietary (xpad gamepads & co), etc. */
static int dev_interface_class(const char *busid, int *has_hid)
{
    char base[300];
    snprintf(base, sizeof(base), "/sys/bus/usb/devices/%s", busid);
    DIR *d = opendir(base);
    if (!d) return -1;
    struct dirent *e;
    int cls_out = -1;
    *has_hid = 0;
    while ((e = readdir(d))) {
        if (!strchr(e->d_name, ':')) continue;
        char ifdir[360], cls[16] = {0};
        snprintf(ifdir, sizeof(ifdir), "%s/%s", base, e->d_name);
        if (read_attr(ifdir, "bInterfaceClass", cls, sizeof(cls)) < 0) continue;
        if (!strcmp(cls, "03")) { *has_hid = 1; continue; }
        if (cls_out < 0) cls_out = (int)strtol(cls, NULL, 16);
    }
    closedir(d);
    return cls_out;
}

/* is a block volume of this device mounted locally? */
static int dev_has_mounted_block(const char *busid)
{
    DIR *d = opendir("/sys/class/block");
    if (!d) return 0;
    struct dirent *e;
    int mounted = 0;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char link[400], target[512];
        snprintf(link, sizeof(link), "/sys/class/block/%s/device", e->d_name);
        ssize_t n = readlink(link, target, sizeof(target) - 1);
        if (n <= 0) continue;
        target[n] = 0;
        if (!strstr(target, busid)) continue;
        /* volume present — is it in /proc/mounts? */
        FILE *m = fopen("/proc/mounts", "r");
        if (m) {
            char line[512], dev[128];
            snprintf(dev, sizeof(dev), "/dev/%s ", e->d_name);
            while (fgets(line, sizeof(line), m))
                if (!strncmp(line, dev, strlen(dev))) { mounted = 1; break; }
            fclose(m);
        }
        if (mounted) break;
    }
    closedir(d);
    return mounted;
}

static int classify_device(const char *dir)
{
    int cls = read_hex_or_dec(dir, "bDeviceClass");
    switch (cls) {
    case 0x09: return PKDEV_HUB;
    case 0x03: return PKDEV_HID;
    case 0x08: return PKDEV_STORAGE;
    case 0x0e: return PKDEV_VIDEO;
    case 0x01: return PKDEV_AUDIO;
    case 0x07: return PKDEV_PRINTER;
    case 0x02: return PKDEV_NET;
    case 0xff: return PKDEV_PROPRIETARY;
    case 0x00: case 0xef: {
        int has_hid = 0;
        int ic = dev_interface_class(dir + strlen("/sys/bus/usb/devices/"), &has_hid);
        if (has_hid) return PKDEV_COMPOSITE;
        if (ic == 0xff) return PKDEV_PROPRIETARY;
        if (ic == 0x08) return PKDEV_STORAGE;
        if (ic == 0x0e) return PKDEV_VIDEO;
        if (ic == 0x01) return PKDEV_AUDIO;
        return PKDEV_OTHER;
    }
    default:   return PKDEV_OTHER;
    }
}

/* ---------- inventaire usb ---------- */

void pkg_scan_usb(struct pkmodel *m)
{
    const char *root = "/sys/bus/usb/devices";
    DIR *d = opendir(root);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        /* usb device entries: "1-1.2"; skip "usbN" roots
         * (implicit internal hub) and "a-b:c.d" interfaces */
        if (e->d_name[0] == '.' || strchr(e->d_name, ':')) continue;
        if (!strncmp(e->d_name, "usb", 3)) continue;
        if (!isdigit((unsigned char)e->d_name[0])) continue;

        char dir[400];
        snprintf(dir, sizeof(dir), "%s/%s", root, e->d_name);
        char vid[16] = {0}, pid[16] = {0}, name[PKM_NAME_LEN] = {0}, serial[PKM_ID_LEN] = {0};
        if (read_attr(dir, "idVendor", vid, sizeof(vid)) < 0) continue;
        read_attr(dir, "idProduct", pid, sizeof(pid));
        read_attr(dir, "product", name, sizeof(name));
        read_attr(dir, "serial", serial, sizeof(serial));
        /* the pico is the hid bridge itself, not a routable source */
        if (strstr(name, "pico-keyboard")) continue;

        char id[PKM_ID_LEN];
        if (serial[0])
            snprintf(id, sizeof(id), "s:%s", serial);
        else
            snprintf(id, sizeof(id), "v:%s:%s@%s",
                     vid[0] ? vid : "?", pid[0] ? pid : "?", e->d_name);

        int cls = classify_device(dir);
        /* hubs are not routable sources: out of the graph */
        if (cls == PKDEV_HUB) continue;
        struct pkdevice *pd = pkm_dev_add(m, id, e->d_name, cls,
                                        (uint16_t)strtol(vid, NULL, 16),
                                        (uint16_t)strtol(pid, NULL, 16),
                                        name[0] ? name : e->d_name);
        if (pd && cls == PKDEV_STORAGE)
            pd->mounted = dev_has_mounted_block(e->d_name) ? 1 : 0;
    }
    closedir(d);
}

/* ---------- captured functions ---------- */

static void attach_captured(struct pkmodel *m,
                            const struct pkg_input *inputs, int n)
{
    /* per-device displayed-name quality: 0 = sysfs label,
     * 1 = evdev name of a primary node, 2 = evdev name of the primary
     * keyboard node (the most descriptive, e.g. "Microsoft Xbox Series
     * S|X Controller" rather than sysfs's generic "Controller") */
    uint8_t name_src[PKM_MAX_DEVS] = {0};
    for (int i = 0; i < n; i++) {
        const struct pkg_input *in = &inputs[i];
        if (!in->busid[0]) continue;
        /* find the device by busid (volatile but resolved now) */
        struct pkdevice *d = NULL;
        for (int k = 0; k < m->dev_count; k++)
            if (m->dev[k].active && !strcmp(m->dev[k].busid, in->busid)) {
                d = &m->dev[k]; break;
            }
        if (!d) {
            /* captured device outside the usb inventory (virtual, bt…) */
            char id[PKM_ID_LEN];
            snprintf(id, sizeof(id), "ev:%s", in->busid);
            d = pkm_dev_add(m, id, in->busid, PKDEV_HID, 0, 0, in->name);
            if (!d) continue;
        }
        int di = (int)(d - m->dev);
        if (in->fns_primary) {
            int q = (in->fns_primary & (1u << PKFN_KEYBOARD)) ? 2 : 1;
            if (di < PKM_MAX_DEVS && q > name_src[di] &&
                strncmp(d->name, in->name, sizeof(d->name))) {
                snprintf(d->name, sizeof(d->name), "%s", in->name);
                name_src[di] = (uint8_t)q;
            }
        } else if (!strcmp(d->name, d->busid) &&
                   strncmp(d->name, in->name, sizeof(d->name))) {
            /* no product string in sysfs: take the evdev name */
            snprintf(d->name, sizeof(d->name), "%s", in->name);
        }
        d->captured = 1;
        di = (int)(d - m->dev);
        for (int kind = 0; kind < PKFN_COUNT; kind++) {
            if (!(in->fns & (1u << kind))) continue;
            char fid[PKM_ID_LEN];
            /* The visible identity in the graph is the device's,
             * not eventX. The busid only links the current evdev. */
            snprintf(fid, sizeof(fid), "%s:%s", d->id, pkfn_name(kind));
            /* deduplicate: several evdev nodes, same function;
             * primary is an OR over the nodes carrying the function */
            int k;
            for (k = 0; k < m->fn_count; k++)
                if (m->fn[k].active && !strcmp(m->fn[k].id, fid)) break;
            struct pkfn *f = (k < m->fn_count)
                ? &m->fn[k]
                : pkm_fn_add(m, fid, kind, di, in->name);
            if (f && (in->fns_primary & (1u << kind))) f->primary = 1;
        }
    }
    /* specialist device: no node claims a primary
     * function → expose everything (otherwise a real device
     * would show no port) */
    for (int di = 0; di < m->dev_count; di++) {
        if (!m->dev[di].active || !m->dev[di].captured) continue;
        int has_primary = 0, first = -1, last = -1;
        for (int k = 0; k < m->fn_count; k++) {
            if (!m->fn[k].active || m->fn[k].dev != di) continue;
            if (first < 0) first = k;
            last = k;
            if (m->fn[k].primary) has_primary = 1;
        }
        if (first >= 0 && !has_primary)
            for (int k = first; k <= last; k++)
                if (m->fn[k].active && m->fn[k].dev == di) m->fn[k].primary = 1;
    }
}

/* ---------- routeur → pcs + liaisons ---------- */

static const int rt_to_pkt[PKRT_TYPE_COUNT] = {
    PKT_USB_PICO, PKT_UDP_ZERO, PKT_USBIP_VIRT, PKT_BT_ZERO, PKT_BT_PICO,
};

static void attach_router(struct pkmodel *m, const struct pkrouter *r)
{
    for (int i = 0; i < r->pc_count; i++) {
        const struct pkrt_pc *rp = &r->pc[i];
        struct pkpc *p = pkm_pc_add(m, rp->id,
                                  rp->name[0] ? rp->name : rp->id, "");
        if (!p) continue;
        p->online = 1;
        /* usb-pico is not a pc capability: the physical bridge can
         * be replugged to any receiver (usb_owner). the caps pass
         * (attach_pc_caps) restricts this bit to the owner. */
        p->transports_mask = (1u << PKT_USB_PICO);
        /* capability = configured endpoint, even disabled (enabled reflects
         * being referenced by a link, not transport existence) */
        for (int e = 0; e < rp->ep_count; e++) {
            int t = rp->ep[e].type;
            if (t == PKRT_USBIP)
                p->transports_mask |=
                    (1u << (rp->ep[e].usbip_real ? PKT_USBIP_REAL
                                                : PKT_USBIP_VIRT));
            else if (t >= 0 && t < PKRT_TYPE_COUNT)
                p->transports_mask |= (1u << rt_to_pkt[t]);
        }
    }
    /* no more projection of the historical router: the declared graph
     * is the source of truth, pkm_project then marks what executes. */
}

/* companion reports + daemon inference → per-pc per-transport caps.
 * a usable state (>= unconfigured) earns a transports_mask bit: the
 * validation matrix then accepts wiring it. configured endpoints
 * already carry their bit, which keeps persisted cables during a
 * temporary outage — the cable degrades, it is never silently
 * deleted. */
static void attach_pc_caps(struct pkmodel *m, const struct pkg_state *st)
{
    for (int i = 0; i < m->pc_count; i++) {
        struct pkpc *p = &m->pc[i];
        if (!p->active) continue;
        const struct pkg_caps *c = NULL;
        for (int k = 0; k < st->caps_count; k++)
            if (!strcmp(st->caps[k].pc_id, p->id)) { c = &st->caps[k]; break; }
        for (int t = 0; t < PKT_COUNT; t++) {
            p->cap[t].state = c ? c->state[t] : PKCS_UNKNOWN;
            p->cap[t].reported = c ? c->reported[t] : 0;
            if (c) snprintf(p->cap[t].reason, sizeof(p->cap[t].reason),
                            "%s", c->reason[t]);
            int s = p->cap[t].state;
            if (s >= PKCS_UNCONFIGURED && s != PKCS_ERROR)
                p->transports_mask |= (1u << t);
        }
        if (!c) continue;
        snprintf(p->machine_id, sizeof(p->machine_id), "%s", c->machine_id);
        snprintf(p->os_ver, sizeof(p->os_ver), "%s", c->os_ver);
        snprintf(p->arch, sizeof(p->arch), "%s", c->arch);
        snprintf(p->companion_ver, sizeof(p->companion_ver), "%s", c->companion_ver);
        p->companion_online = c->companion_online;
        p->last_seen_ms = c->last_seen_ms;
        p->pico_local = c->pico_local;
        p->ssh_ok = c->ssh_ok;
        p->wg_installed = c->wg_installed;
        p->wg_configured = c->wg_configured;
        p->wg_active = c->wg_active;
        /* the physical usb-pico port exists only where the cable
         * lands (usb_owner); a companion reporting the pico on a
         * non-owner pc = conflicting identities, flagged */
        if (c->usb_owner) {
            int cable = c->uart_ok && st->usb_mounted;
            p->cap[PKT_USB_PICO].state = cable
                ? (p->cap[PKT_USB_PICO].state == PKCS_ACTIVE
                   ? PKCS_ACTIVE : PKCS_AVAILABLE)
                : PKCS_DISCONNECTED;
            snprintf(p->cap[PKT_USB_PICO].reason,
                     sizeof(p->cap[PKT_USB_PICO].reason), "%s",
                     !c->uart_ok ? "uart link down"
                     : !st->usb_mounted ? "usb cable unplugged" : "");
            p->transports_mask |= (1u << PKT_USB_PICO);
        } else if (c->pico_local) {
            p->cap[PKT_USB_PICO].state = PKCS_ERROR;
            snprintf(p->cap[PKT_USB_PICO].reason,
                     sizeof(p->cap[PKT_USB_PICO].reason), "%s",
                     "pico detected here but usb routed to another pc");
            p->transports_mask &= ~(1u << PKT_USB_PICO);
        } else {
            p->cap[PKT_USB_PICO].state = PKCS_UNSUPPORTED;
            snprintf(p->cap[PKT_USB_PICO].reason,
                     sizeof(p->cap[PKT_USB_PICO].reason), "%s",
                     "usb bridge not attached to this pc");
            p->transports_mask &= ~(1u << PKT_USB_PICO);
        }
    }
}

static int transport_from_name(const char *name)
{
    for (int i = 0; i < PKT_COUNT; i++)
        if (!strcmp(name, pkt_name(i))) return i;
    return -1;
}

static int pc_index(const struct pkmodel *m, const char *id)
{
    for (int i = 0; i < m->pc_count; i++)
        if (m->pc[i].active && !strcmp(m->pc[i].id, id)) return i;
    return -1;
}

static int fn_index(const struct pkmodel *m, const char *id)
{
    for (int i = 0; i < m->fn_count; i++)
        if (m->fn[i].active && !strcmp(m->fn[i].id, id)) return i;
    return -1;
}

static void attach_configured_aggregators(struct pkmodel *m,
                                          const struct pkg_graph_config *cfg)
{
    if (!cfg) return;
    for (int i = 0; i < cfg->agg_count; i++)
        pkm_agg_add(m, cfg->agg[i].id, cfg->agg[i].name, cfg->agg[i].profile,
                    cfg->agg[i].enabled, 0);
    for (int i = 0; i < cfg->input_count; i++) {
        struct pkagg *a = pkm_agg_find(m, cfg->input[i].agg_id);
        int fi = !strcmp(cfg->input[i].fn_id, "*")
                 ? PKM_FN_WILDCARD : fn_index(m, cfg->input[i].fn_id);
        char reason[PKM_REASON_LEN];
        if (a && (fi >= 0 || fi == PKM_FN_WILDCARD))
            pkm_agg_input_add(m, (int)(a - m->agg), fi, reason, sizeof(reason));
    }
    for (int i = 0; i < cfg->pc_meta_count; i++) {
        int pi = pc_index(m, cfg->pc_meta[i].id);
        if (pi >= 0) {
            snprintf(m->pc[pi].addr, sizeof(m->pc[pi].addr), "%s",
                     cfg->pc_meta[i].addr);
            snprintf(m->pc[pi].os, sizeof(m->pc[pi].os), "%s",
                     cfg->pc_meta[i].os);
            snprintf(m->pc[pi].ssh_user, sizeof(m->pc[pi].ssh_user), "%s",
                     cfg->pc_meta[i].ssh_user);
            m->pc[pi].ssh_port = cfg->pc_meta[i].ssh_port;
            snprintf(m->pc[pi].wg_ip, sizeof(m->pc[pi].wg_ip), "%s",
                     cfg->pc_meta[i].wg_ip);
        }
    }
    for (int i = 0; i < cfg->output_count; i++) {
        struct pkagg *a = pkm_agg_find(m, cfg->output[i].agg_id);
        int pi = pc_index(m, cfg->output[i].pc_id);
        int tr = transport_from_name(cfg->output[i].transport);
        char reason[PKM_REASON_LEN];
        if (a && pi >= 0 && tr >= 0)
            pkm_agg_link_add(m, (int)(a - m->agg), tr, pi,
                             cfg->output[i].backup, cfg->output[i].target, 0,
                             reason, sizeof(reason));
    }
    /* whole-device links (usbip-real) — raw passthrough. the stored
     * dev_id can go stale when a device re-enumerates without its
     * serial string (flaky reads flip s:<ser> <-> v:<vid>:<pid>@bus);
     * the busid in target is the stable key — match on either. */
    for (int i = 0; i < cfg->devout_count; i++) {
        int di = -1;
        for (int d = 0; d < m->dev_count; d++)
            if (m->dev[d].active &&
                (!strcmp(m->dev[d].id, cfg->devout[i].dev_id) ||
                 (cfg->devout[i].target[0] &&
                  !strcmp(m->dev[d].busid, cfg->devout[i].target))))
                { di = d; break; }
        int pi = pc_index(m, cfg->devout[i].pc_id);
        int tr = transport_from_name(cfg->devout[i].transport);
        char reason[PKM_REASON_LEN];
        if (di >= 0 && pi >= 0 && tr >= 0)
            pkm_link_add(m, di, -1, tr, pi, cfg->devout[i].backup,
                         cfg->devout[i].target, reason, sizeof(reason));
    }
}

const char *pkg_cfg_devname(const struct pkg_graph_config *cfg,
                            uint16_t vid, uint16_t pid)
{
    char q[16];
    snprintf(q, sizeof(q), "%04x:%04x", vid, pid);
    for (int i = 0; i < cfg->devname_count; i++) {
        char k[16];
        snprintf(k, sizeof(k), "%s:%s",
                 cfg->devname[i].vid, cfg->devname[i].pid);
        if (!strcmp(k, q)) return cfg->devname[i].name;
    }
    return NULL;
}

int pkg_cfg_learn_devname(struct pkg_graph_config *cfg,
                          uint16_t vid, uint16_t pid, const char *name)
{
    if (!vid || !pid || !name || !name[0]) return 0;
    for (int i = 0; i < cfg->devname_count; i++) {
        struct pkg_devname_def *d = &cfg->devname[i];
        if ((uint16_t)strtol(d->vid, NULL, 16) == vid &&
            (uint16_t)strtol(d->pid, NULL, 16) == pid) {
            /* keep the richest label seen: sysfs 'Controller' must
             * not overwrite evdev's 'Microsoft Xbox … Controller' */
            if (strlen(name) <= strlen(d->name)) return 0;
            snprintf(d->name, sizeof(d->name), "%s", name);
            return 1;
        }
    }
    if (cfg->devname_count >= PKM_MAX_DEVS) return 0;
    struct pkg_devname_def *d = &cfg->devname[cfg->devname_count++];
    snprintf(d->vid, sizeof(d->vid), "%04x", vid);
    snprintf(d->pid, sizeof(d->pid), "%04x", pid);
    snprintf(d->name, sizeof(d->name), "%s", name);
    return 1;
}

void pkg_build(struct pkmodel *m,
               const struct pkg_input *inputs, int n_inputs,
               const struct pkrouter *router,
               const struct pkg_state *st,
               const struct pkg_graph_config *cfg,
               const struct pkmodel *inv)
{
    pkm_init(m);
    if (inv) {
        for (int i = 0; i < inv->dev_count; i++) {
            const struct pkdevice *s = &inv->dev[i];
            struct pkdevice *d = pkm_dev_add(m, s->id, s->busid, s->cls,
                                             s->vid, s->pid, s->name);
            if (d) d->mounted = s->mounted;
        }
    } else {
        pkg_scan_usb(m);
    }
    attach_captured(m, inputs, n_inputs);
    attach_router(m, router);
    if (st->caps) attach_pc_caps(m, st);
    attach_configured_aggregators(m, cfg);
    /* graph → effective routes projection: each link gets a
     * pstatus (active/fallback/standby/unavailable) from real state */
    struct pkm_env env = {
        .usb_owner_pc = -1,
        .usb_healthy = (uint8_t)st->uart_ok,
        .usb_mounted = (uint8_t)st->usb_mounted,
        .udp_enabled = (uint8_t)st->udp_enabled,
        .bt_connected = (uint8_t)st->bt_ok,
        .btp_connected = (uint8_t)st->btp_host,
        .usbip_virt_ready = (uint8_t)st->usbip_vudc,
        .usbip_real_ready = (uint8_t)st->usbip_host,
        .selected_pc = -1,
    };
    memcpy(env.agg_manual_tr, st->agg_manual_tr, sizeof(env.agg_manual_tr));
    for (int i = 0; i < router->pc_count; i++) {
        if (!router->pc[i].usb_owner) continue;
        for (int k = 0; k < m->pc_count; k++)
            if (!strcmp(m->pc[k].id, router->pc[i].id))
                env.usb_owner_pc = k;
    }
    if (st->active_pc[0])
        for (int k = 0; k < m->pc_count; k++)
            if (m->pc[k].active && !strcmp(m->pc[k].id, st->active_pc)) {
                env.selected_pc = k;
                break;
            }
    pkm_project(m, &env);
}

/* ---------- json ---------- */

static int jesc(char *o, int cap, const char *s)
{
    int n = 0;
    for (; *s && n + 2 < cap; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { o[n++] = '\\'; o[n++] = (char)c; }
        else if (c >= 32) o[n++] = (char)c;
    }
    o[n] = 0;
    return n;
}

int pkg_json(const struct pkmodel *m, const struct pkrouter *r,
             const struct pkg_state *st, char *buf, int cap)
{
    int n = 0;
    char esc[PKM_NAME_LEN * 2];
    n += snprintf(buf + n, cap - n, "{\"devices\":[");
    for (int i = 0; i < m->dev_count; i++) {
        const struct pkdevice *d = &m->dev[i];
        if (!d->active) continue;
        jesc(esc, sizeof(esc), d->name);
        n += snprintf(buf + n, cap - n, "%s{\"id\":\"%s\",\"busid\":\"%s\","
                      "\"cls\":\"%s\",\"name\":\"%s\",\"vid\":\"%04x\","
                      "\"pid\":\"%04x\",\"connected\":%d,\"captured\":%d,"
                      "\"usbip\":\"%s\",\"mounted\":%d,\"fns\":[",
                      i ? "," : "", d->id, d->busid, pkdev_name(d->cls),
                      esc, d->vid, d->pid, d->connected, d->captured,
                      pku_state_name(d->usbip_state), d->mounted);
        int first = 1;
        for (int k = 0; k < m->fn_count; k++) {
            const struct pkfn *f = &m->fn[k];
            if (!f->active || f->dev != i) continue;
            n += snprintf(buf + n, cap - n,
                          "%s{\"id\":\"%s\",\"kind\":\"%s\",\"primary\":%d}",
                          first ? "" : ",", f->id, pkfn_name(f->kind),
                          f->primary ? 1 : 0);
            first = 0;
        }
        n += snprintf(buf + n, cap - n, "]}");
        if (n >= cap) return -1;
    }
    n += snprintf(buf + n, cap - n, "],\"aggregators\":[");
    {
        int first = 1;
        for (int i = 0; i < m->agg_count; i++) {
            const struct pkagg *a = &m->agg[i];
            if (!a->active) continue;
            jesc(esc, sizeof(esc), a->name);
            int8_t mtr = (i < PKM_MAX_AGGS) ? st->agg_manual_tr[i] : -1;
            n += snprintf(buf + n, cap - n,
                          "%s{\"id\":\"%s\",\"name\":\"%s\",\"profile\":\"%s\","
                          "\"enabled\":%d,\"runtime\":%d,"
                          "\"sel_mode\":\"%s\",\"manual_tr\":\"%s\",\"inputs\":[",
                          first ? "" : ",", a->id, esc, pkagg_profile_name(a->profile),
                          a->enabled, a->runtime,
                          mtr >= 0 ? "manual" : "auto",
                          mtr >= 0 ? pkt_name(mtr) : "");
            int input_first = 1;
            for (int k = 0; k < m->agg_input_count; k++) {
                const struct pkagg_input *in = &m->agg_input[k];
                if (!in->active || in->agg != i) continue;
                if (in->fn == PKM_FN_WILDCARD) {
                    n += snprintf(buf + n, cap - n, "%s\"*\"",
                                  input_first ? "" : ",");
                } else if (in->fn >= 0 && in->fn < m->fn_count) {
                    n += snprintf(buf + n, cap - n, "%s\"%s\"",
                                  input_first ? "" : ",", m->fn[in->fn].id);
                } else continue;
                input_first = 0;
            }
            n += snprintf(buf + n, cap - n, "]}");
            first = 0;
        }
    }
    n += snprintf(buf + n, cap - n, "],\"transports\":[");
    {
        static const struct { const char *id; int t; } tt[] = {
            {"usb-pico", PKT_USB_PICO}, {"udp-zero", PKT_UDP_ZERO},
            {"usbip-virt", PKT_USBIP_VIRT}, {"bt-zero", PKT_BT_ZERO},
            {"usbip-real", PKT_USBIP_REAL}, {"bt-pico", PKT_BT_PICO},
        };
        const int avail[] = {
            st->uart_ok, st->udp_enabled, st->usbip_vudc,
            st->bt_ok, st->usbip_host, st->uart_ok,
        };
        for (int i = 0; i < 6; i++)
            n += snprintf(buf + n, cap - n, "%s{\"id\":\"%s\",\"kind\":%d,"
                          "\"available\":%d}",
                          i ? "," : "", tt[i].id, tt[i].t, avail[i]);
    }
    n += snprintf(buf + n, cap - n, "],\"pcs\":[");
    for (int i = 0; i < m->pc_count; i++) {
        const struct pkpc *p = &m->pc[i];
        jesc(esc, sizeof(esc), p->name);
        char addr[PKM_ADDR_LEN * 2];
        char os[sizeof(p->os) * 2];
        char mid[sizeof(p->machine_id) * 2];
        char osv[sizeof(p->os_ver) * 2];
        char arch[sizeof(p->arch) * 2];
        char cver[sizeof(p->companion_ver) * 2];
        char su[sizeof(p->ssh_user) * 2];
        char wgip[sizeof(p->wg_ip) * 2];
        jesc(addr, sizeof(addr), p->addr);
        jesc(os, sizeof(os), p->os);
        jesc(mid, sizeof(mid), p->machine_id);
        jesc(osv, sizeof(osv), p->os_ver);
        jesc(arch, sizeof(arch), p->arch);
        jesc(cver, sizeof(cver), p->companion_ver);
        jesc(su, sizeof(su), p->ssh_user);
        jesc(wgip, sizeof(wgip), p->wg_ip);
        n += snprintf(buf + n, cap - n, "%s{\"id\":\"%s\",\"name\":\"%s\","
                      "\"addr\":\"%s\",\"os\":\"%s\",\"transports\":%u,\"online\":%d,"
                      "\"mid\":\"%s\",\"os_ver\":\"%s\",\"arch\":\"%s\","
                      "\"companion\":\"%s\",\"companion_online\":%d,"
                      "\"seen_ms\":%llu,\"pico_local\":%d,"
                      "\"ssh_user\":\"%s\",\"ssh_port\":%d,\"ssh_ok\":%d,"
                      "\"wg_ip\":\"%s\",\"wg_installed\":%d,\"wg_configured\":%d,\"wg_active\":%d,\"caps\":{",
                      i ? "," : "", p->id, esc, addr, os, p->transports_mask, p->online,
                      mid, osv, arch, cver, p->companion_online,
                      (unsigned long long)p->last_seen_ms, p->pico_local,
                      su, p->ssh_port, p->ssh_ok, wgip, p->wg_installed,
                      p->wg_configured, p->wg_active);
        for (int t = 0; t < PKT_COUNT; t++) {
            char why[128];
            jesc(why, sizeof(why), p->cap[t].reason);
            n += snprintf(buf + n, cap - n, "%s\"%s\":{\"s\":\"%s\",\"rep\":%d,\"why\":\"%s\"}",
                          t ? "," : "", pkt_name(t), pkcs_name(p->cap[t].state),
                          p->cap[t].reported, why);
        }
        n += snprintf(buf + n, cap - n, "}}");
        if (n >= cap) return -1;
    }
    /* router details (endpoints, states) for the inspector — the mode
     * field is still emitted for compat, it is now always "graph" */
    n += snprintf(buf + n, cap - n, "],\"router\":{\"mode\":\"graph\","
                  "\"active_pc\":\"%s\",\"usb_healthy\":%d,"
                  "\"pc_switching\":%d,\"tr_switching\":%d,"
                  "\"tr_pending\":\"%s\",\"pcs\":[",
                  r->active_pc, st->uart_ok, r->pc_switching,
                  r->tr_switching,
                  r->tr_pending >= 0 ? pkt_name(r->tr_pending) : "");
    for (int i = 0; i < r->pc_count; i++) {
        const struct pkrt_pc *rp = &r->pc[i];
        n += snprintf(buf + n, cap - n, "%s{\"id\":\"%s\",\"cur\":%d,"
                      "\"usb_owner\":%d,\"eps\":[",
                      i ? "," : "", rp->id, rp->cur, rp->usb_owner);
        for (int e = 0; e < rp->ep_count; e++) {
            int t = rp->ep[e].type;
            const char *tn = t == PKRT_UDP_ZERO ? "udp-zero" :
                             t == PKRT_BT_ZERO ? "bt-zero" :
                             t == PKRT_BT_PICO ? "bt-pico" :
                             t == PKRT_USBIP ? (rp->ep[e].usbip_real
                                                ? "usbip-real" : "usbip-virt")
                                           : "?";
            jesc(esc, sizeof(esc), rp->ep[e].target);
            n += snprintf(buf + n, cap - n, "%s{\"t\":%d,\"tr\":\"%s\",\"en\":%d,"
                          "\"prio\":%d,\"st\":%d,\"target\":\"%s\"}",
                          e ? "," : "", t, tn, rp->ep[e].enabled,
                          rp->ep[e].sub_prio,
                          rp->ep[e].enabled ? rp->ep_healthy[e] : 0, esc);
        }
        n += snprintf(buf + n, cap - n, "]}");
        if (n >= cap) return -1;
    }
    n += snprintf(buf + n, cap - n, "]},\"links\":[");
    {
        int first = 1;
        for (int i = 0; i < m->link_count; i++) {
            const struct pklink *l = &m->link[i];
            if (!l->active) continue;
            const char *src = l->agg >= 0 ? m->agg[l->agg].id :
                              (l->fn >= 0 ? m->fn[l->fn].id : m->dev[l->dev].id);
            /* a solicited bt link waiting for its host is unavailable
             * to the engine but "connecting" to the user — orange */
            const char *ls = pkls_name(l->pstatus);
            if (l->transport == PKT_BT_ZERO && st->bt_solicit &&
                !st->bt_host && !strcmp(m->pc[l->pc].id, r->active_pc))
                ls = "connecting";
            if (l->transport == PKT_BT_PICO && st->btp_solicit &&
                !st->btp_host && !strcmp(m->pc[l->pc].id, r->active_pc))
                ls = "connecting";
            if (l->transport == PKT_USBIP_VIRT && st->uv_solicit &&
                !st->uv_ready && !strcmp(m->pc[l->pc].id, r->active_pc))
                ls = "connecting";
            /* real export: the parallel path — pink when attached,
             * orange while bound-but-unattached, quiet when the
             * master switch is off */
            if (l->transport == PKT_USBIP_REAL && !st->uvr_on)
                ls = "standby";
            else if (l->transport == PKT_USBIP_REAL && !st->uvr_attached)
                ls = "connecting";
            n += snprintf(buf + n, cap - n, "%s{\"id\":\"%s\",\"src\":\"%s\","
                          "\"transport\":\"%s\",\"pc\":\"%s\",\"backup\":%d,"
                          "\"active\":%d,\"status\":\"%s\",\"runtime\":0,"
                          "\"target\":\"%s\"",
                          first ? "" : ",", l->id, src,
                          pkt_name(l->transport), m->pc[l->pc].id,
                          l->backup,
                          (l->pstatus == PKLS_ACTIVE || l->pstatus == PKLS_FALLBACK)
                              ? 1 : 0,
                          ls, l->target);
            /* bt links carry their real backend state: the patchbay
             * is the truth — a cable only shows "connected" when the
             * radio confirms the solicited peer with encryption */
            if (l->transport == PKT_BT_ZERO || l->transport == PKT_BT_PICO) {
                int tz = l->transport == PKT_BT_ZERO;
                const char *peer = tz ? st->bt_peer : st->btp_peer;
                int enc = tz ? st->bt_peer_enc : st->btp_peer_enc;
                const char *last = tz ? st->bt_last_pc : st->btp_last_pc;
                /* solicitation is the truth the agents act on — it
                 * must not depend on the display status, which folds
                 * back to the route projection once a peer is up */
                int sol = (tz ? st->bt_solicit : st->btp_solicit) &&
                          !strcmp(m->pc[l->pc].id, r->active_pc);
                const char *ast = "";
                int abond = 0;
                if (st->caps)
                    for (int c = 0; c < st->caps_count; c++)
                        if (!strcmp(st->caps[c].pc_id, m->pc[l->pc].id)) {
                            ast = st->caps[c].bt_astate[l->transport];
                            abond = st->caps[c].bt_abond[l->transport];
                            break;
                        }
                const char *bs = "idle";
                if (peer[0] && !strcasecmp(peer, l->target)) bs = "connected";
                else if (ast[0] && strcmp(ast, "idle")) bs = ast;
                else if (!strcmp(ls, "connecting") ||
                         !strcmp(ls, "active")) bs = "connecting";
                char lp[PKM_ID_LEN * 2]; jesc(lp, sizeof(lp), last);
                n += snprintf(buf + n, cap - n,
                              ",\"solicit\":%d,\"bstate\":\"%s\",\"bpeer\":\"%s\",\"benc\":%d,"
                              "\"bbond\":%d,\"blast\":\"%s\"",
                              sol, bs, peer[0] ? peer : "",
                              peer[0] && enc &&
                                  !strcasecmp(peer, l->target) ? 1 : 0,
                              abond, lp);
            }
            n += snprintf(buf + n, cap - n, "}");
            first = 0;
            if (n >= cap) return -1;
        }
    }
    /* compatibility matrices — frontend source of truth too */
    n += snprintf(buf + n, cap - n, "],\"caps\":{\"fn\":[");
    for (int f = 0; f < PKFN_COUNT; f++) {
        n += snprintf(buf + n, cap - n, "%s[", f ? "," : "");
        for (int t = 0; t < PKT_COUNT; t++)
            n += snprintf(buf + n, cap - n, "%s%d", t ? "," : "",
                          pkcap_fn_support(f, t));
        n += snprintf(buf + n, cap - n, "]");
    }
    n += snprintf(buf + n, cap - n, "],\"dev\":[");
    for (int c = 0; c < PKDEV_COUNT; c++) {
        n += snprintf(buf + n, cap - n, "%s[", c ? "," : "");
        for (int t = 0; t < PKT_COUNT; t++)
            n += snprintf(buf + n, cap - n, "%s%d", t ? "," : "",
                          pkcap_dev_support(c, t));
        n += snprintf(buf + n, cap - n, "]");
    }
    n += snprintf(buf + n, cap - n, "]}}");
    return (n < cap) ? n : -1;
}
