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
    return (int)strtol(buf, NULL, 16);     /* bDeviceClass est en hex */
}

/* première classe d'interface non-hid pertinente de <busid> —
 * bDeviceClass==0 signifie « classe définie par interface » :
 * 03=hid, ff=propriétaire (manette xpad & co), etc. */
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

/* un volume bloc de ce périphérique est-il monté localement ? */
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
        /* volume présent — est-il dans /proc/mounts ? */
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

static void usb_scan(struct pkmodel *m)
{
    const char *root = "/sys/bus/usb/devices";
    DIR *d = opendir(root);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        /* entrées de périphériques usb : "1-1.2" ; on saute les racines
         * "usbN" (hub interne implicite) et les interfaces "a-b:c.d" */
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
        /* le pico est le pont hid lui-même, pas une source routable */
        if (strstr(name, "pico-keyboard")) continue;

        char id[PKM_ID_LEN];
        if (serial[0])
            snprintf(id, sizeof(id), "s:%s", serial);
        else
            snprintf(id, sizeof(id), "v:%s:%s@%s",
                     vid[0] ? vid : "?", pid[0] ? pid : "?", e->d_name);

        int cls = classify_device(dir);
        struct pkdevice *pd = pkm_dev_add(m, id, e->d_name, cls,
                                        (uint16_t)strtol(vid, NULL, 16),
                                        (uint16_t)strtol(pid, NULL, 16),
                                        name[0] ? name : e->d_name);
        if (pd && cls == PKDEV_STORAGE)
            pd->mounted = dev_has_mounted_block(e->d_name) ? 1 : 0;
    }
    closedir(d);
}

/* ---------- fonctions capturées ---------- */

static void attach_captured(struct pkmodel *m,
                            const struct pkg_input *inputs, int n)
{
    for (int i = 0; i < n; i++) {
        const struct pkg_input *in = &inputs[i];
        if (!in->busid[0]) continue;
        /* retrouve le device par busid (volatile mais résolu maintenant) */
        struct pkdevice *d = NULL;
        for (int k = 0; k < m->dev_count; k++)
            if (m->dev[k].active && !strcmp(m->dev[k].busid, in->busid)) {
                d = &m->dev[k]; break;
            }
        if (!d) {
            /* périphérique capturé hors inventaire usb (virtuel, bt…) */
            char id[PKM_ID_LEN];
            snprintf(id, sizeof(id), "ev:%s", in->busid);
            d = pkm_dev_add(m, id, in->busid, PKDEV_HID, 0, 0, in->name);
            if (!d) continue;
        } else if (!strcmp(d->name, d->busid)) {
            /* pas de chaîne product en sysfs : prendre le nom evdev */
            snprintf(d->name, sizeof(d->name), "%s", in->name);
        }
        d->captured = 1;
        int di = (int)(d - m->dev);
        for (int kind = 0; kind < PKFN_COUNT; kind++) {
            if (!(in->fns & (1u << kind))) continue;
            char fid[PKM_ID_LEN];
            snprintf(fid, sizeof(fid), "%s:%s", in->busid, pkfn_name(kind));
            /* déduplique : plusieurs noeuds evdev, même fonction */
            int dup = 0;
            for (int k = 0; k < m->fn_count; k++)
                if (m->fn[k].active && !strcmp(m->fn[k].id, fid)) { dup = 1; break; }
            if (!dup)
                pkm_fn_add(m, fid, kind, di, in->name);
        }
    }
}

/* ---------- routeur → pcs + liaisons ---------- */

static const int rt_to_pkt[PKRT_TYPE_COUNT] = {
    PKT_USB_PICO, PKT_UDP_ZERO, PKT_USBIP_VIRT, PKT_BT_ZERO,
};

static void attach_router(struct pkmodel *m, const struct pkrouter *r)
{
    for (int i = 0; i < r->pc_count; i++) {
        const struct pkrt_pc *rp = &r->pc[i];
        struct pkpc *p = pkm_pc_add(m, rp->id,
                                  rp->name[0] ? rp->name : rp->id, "");
        if (!p) continue;
        p->online = 1;
        /* usb-pico n'est pas une capacité du pc : le pont physique peut
         * être rebranché vers n'importe quel destinataire (usb_owner) */
        p->transports_mask = (1u << PKT_USB_PICO);
        for (int e = 0; e < rp->ep_count; e++) {
            int t = rp->ep[e].type;
            if (t >= 0 && t < PKRT_TYPE_COUNT && rp->ep[e].enabled)
                p->transports_mask |= (1u << rt_to_pkt[t]);
        }
    }
    /* liaisons dérivées de l'état effectif du moteur : un câble par
     * (périphérique capturé, endpoint activé, pc) — la granularité par
     * fonction est l'étape C ; aujourd'hui le moteur route par pc. */
    for (int i = 0; i < r->pc_count; i++) {
        const struct pkrt_pc *rp = &r->pc[i];
        int pc_idx = -1;
        for (int k = 0; k < m->pc_count; k++)
            if (!strcmp(m->pc[k].id, rp->id)) { pc_idx = k; break; }
        if (pc_idx < 0) continue;
        /* chemin usb physique : le pc marqué usb_owner reçoit les
         * fonctions capturées via le pico quand le transport est sain */
        if (rp->usb_owner && r->usb_enabled && r->usb_healthy) {
            for (int f = 0; f < m->fn_count && m->link_count < PKM_MAX_LINKS; f++) {
                if (!m->fn[f].active) continue;
                struct pklink *l = &m->link[m->link_count];
                memset(l, 0, sizeof(*l));
                l->active = 1;
                l->transport = PKT_USB_PICO;
                l->backup = (rp->cur != -2);
                l->fn = f;
                l->dev = m->fn[f].dev;
                l->pc = pc_idx;
                l->proven = (rp->cur == -2);
                snprintf(l->id, sizeof(l->id), "%s.usb-pico>%s",
                         m->fn[f].id, rp->id);
                m->link_count++;
            }
        }
        for (int e = 0; e < rp->ep_count; e++) {
            if (!rp->ep[e].enabled) continue;
            int t = rp->ep[e].type;
            if (t < 0 || t >= PKRT_TYPE_COUNT) continue;
            int tr = rt_to_pkt[t];
            /* une liaison par fonction capturée : le graphe montre la
             * granularité cible (étape C) ; le moteur route aujourd'hui
             * toutes les fonctions ensemble vers la cible choisie. */
            for (int f = 0; f < m->fn_count; f++) {
                if (!m->fn[f].active) continue;
                if (m->link_count >= PKM_MAX_LINKS) break;
                struct pklink *l = &m->link[m->link_count];
                memset(l, 0, sizeof(*l));
                l->active = 1;
                l->transport = (uint8_t)tr;
                l->backup = (rp->cur != e);
                l->fn = f;
                l->dev = m->fn[f].dev;
                l->pc = pc_idx;
                l->proven = (rp->cur == e);
                snprintf(l->target, sizeof(l->target), "%s", rp->ep[e].target);
                snprintf(l->id, sizeof(l->id), "%s.%s>%s",
                         m->fn[f].id, pkt_name(tr), rp->id);
                m->link_count++;
            }
        }
    }
}

void pkg_build(struct pkmodel *m,
               const struct pkg_input *inputs, int n_inputs,
               const struct pkrouter *router,
               const struct pkg_state *st)
{
    (void)st;
    pkm_init(m);
    usb_scan(m);
    attach_captured(m, inputs, n_inputs);
    attach_router(m, router);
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
            n += snprintf(buf + n, cap - n, "%s{\"id\":\"%s\",\"kind\":\"%s\"}",
                          first ? "" : ",", f->id, pkfn_name(f->kind));
            first = 0;
        }
        n += snprintf(buf + n, cap - n, "]}");
        if (n >= cap) return -1;
    }
    n += snprintf(buf + n, cap - n, "],\"transports\":[");
    {
        static const struct { const char *id; int t; } tt[] = {
            {"usb-pico", PKT_USB_PICO}, {"udp-zero", PKT_UDP_ZERO},
            {"usbip-virt", PKT_USBIP_VIRT}, {"bt-zero", PKT_BT_ZERO},
            {"usbip-real", PKT_USBIP_REAL},
        };
        const int avail[] = {
            st->uart_ok, st->udp_enabled, st->usbip_vudc,
            st->bt_ok, st->usbip_host,
        };
        for (int i = 0; i < 5; i++)
            n += snprintf(buf + n, cap - n, "%s{\"id\":\"%s\",\"kind\":%d,"
                          "\"available\":%d}",
                          i ? "," : "", tt[i].id, tt[i].t, avail[i]);
    }
    n += snprintf(buf + n, cap - n, "],\"pcs\":[");
    for (int i = 0; i < m->pc_count; i++) {
        const struct pkpc *p = &m->pc[i];
        jesc(esc, sizeof(esc), p->name);
        n += snprintf(buf + n, cap - n, "%s{\"id\":\"%s\",\"name\":\"%s\","
                      "\"transports\":%u,\"online\":%d}",
                      i ? "," : "", p->id, esc, p->transports_mask, p->online);
        if (n >= cap) return -1;
    }
    /* détails routeur (endpoints, états) pour l'inspecteur */
    n += snprintf(buf + n, cap - n, "],\"router\":{\"mode\":\"%s\","
                  "\"active_pc\":\"%s\",\"usb_healthy\":%d,\"pcs\":[",
                  r->mode == PKRT_BROADCAST ? "broadcast" : "single",
                  r->active_pc, r->usb_healthy);
    for (int i = 0; i < r->pc_count; i++) {
        const struct pkrt_pc *rp = &r->pc[i];
        n += snprintf(buf + n, cap - n, "%s{\"id\":\"%s\",\"cur\":%d,"
                      "\"usb_owner\":%d,\"eps\":[",
                      i ? "," : "", rp->id, rp->cur, rp->usb_owner);
        for (int e = 0; e < rp->ep_count; e++) {
            int t = rp->ep[e].type;
            jesc(esc, sizeof(esc), rp->ep[e].target);
            n += snprintf(buf + n, cap - n, "%s{\"t\":%d,\"en\":%d,"
                          "\"prio\":%d,\"st\":%d,\"target\":\"%s\"}",
                          e ? "," : "", t, rp->ep[e].enabled,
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
            const char *src = (l->fn >= 0) ? m->fn[l->fn].id : m->dev[l->dev].id;
            n += snprintf(buf + n, cap - n, "%s{\"id\":\"%s\",\"src\":\"%s\","
                          "\"transport\":\"%s\",\"pc\":\"%s\",\"backup\":%d,"
                          "\"active\":%d,\"target\":\"%s\"}",
                          first ? "" : ",", l->id, src,
                          pkt_name(l->transport), m->pc[l->pc].id,
                          l->backup, l->proven, l->target);
            first = 0;
            if (n >= cap) return -1;
        }
    }
    /* matrices de compatibilité — source de vérité côté frontend aussi */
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
