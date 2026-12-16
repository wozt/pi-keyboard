/* pkbt — BLE HID-over-GATT service of the Zero (0004-D).
 *
 * hid-over-gatt composite peripheral (NKRO keyboard + mouse +
 * consumer + gamepads) registered through bluez's official dbus apis:
 * - org.bluez.GattManager1: the hid service 0x1812 built from
 *   pk_composite_desc — same map as the pico firmware (bt-pico)
 * - org.bluez.LEAdvertisingManager1: advertisement under the
 *   aggregator's name while the daemon solicits us
 * - org.bluez.Agent1 NoInputNoOutput: automatic pairing, limited to
 *   the commanded association window
 *
 * connection/reconnection semantics mirror the pico firmware:
 * we never dial — the host is the ble central and initiates. while
 * solicited we advertise continuously; only the daemon's target mac
 * or an already-bonded peer may hold a connection, others are
 * dropped before pairing can start. bonded hosts restore encryption
 * themselves; the pc agent pairs fresh devices inside the open pair
 * window. bonds are bluez-managed under /var/lib/bluetooth — unlike
 * the pico they survive reboots.
 *
 * control plane with pkdaemon via /run/pi-keyboard/pkbt.sock:
 *   frames [type:1][len:1][payload]
 *   daemon -> pkbt : KBD=1(17B) CONSUMER=2(2B) MOUSE=3(4B) GAMEPAD=4(17B)
 *                    PAIR_ON=10 PAIR_OFF=11 STATUS=12
 *                    UP=30 "seed|name|target" DOWN=31
 *   pkbt -> daemon : LED=20(1B) HOSTSTATE=21(1B: 0/1)
 *
 * no keystroke data is logged — counters only.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define PKBT_SOCK   "/run/pi-keyboard/pkbt.sock"
#define PAIR_WINDOW_MS 60000
#define APP_ROOT    "/org/pikeyboard/gatt"
#define ADV_PATH    "/org/pikeyboard/adv0"
#define AGENT_PATH  "/org/pikeyboard/agent"
#define ADAPTER     "/org/bluez/hci0"
#define HID_UUID16  "00001812-0000-1000-8000-00805f9b34fb"

/* ---------- composite HID report descriptor ----------
 * shared with the pico firmware (bt-pico serves the same composite) */
#include "../../common/hid/pk_composite_desc.h"

/* filtered view of pk_composite_desc — the daemon's UP payload carries
 * the live gamepad-slot count; the served map only carries that many
 * gamepad collections so the host sees one controller per live
 * source, not a fixed bank of eight.
 * IMPORTANT: the characteristic SET is declared from the full
 * descriptor (handles stay stable across count changes — a bonded
 * host's cached att db keeps working); only the map VALUE is trimmed */
static const uint8_t gp_map_block[] = { PK_GP_REPORT_DESC(0x04) };
#define GP_MAP_HEAD ((uint16_t)(sizeof(pk_composite_desc) - 8 * sizeof(gp_map_block)))
#define GP_ID_OFF   7u    /* report-id byte offset inside a gp block */

static uint8_t report_desc[sizeof(pk_composite_desc)];
static uint16_t report_desc_len;
static uint8_t gp_count = 8;

static void build_report_desc(void) {
    memcpy(report_desc, pk_composite_desc, GP_MAP_HEAD);
    report_desc_len = GP_MAP_HEAD;
    for (uint8_t i = 0; i < gp_count; i++) {
        memcpy(report_desc + report_desc_len, gp_map_block, sizeof(gp_map_block));
        report_desc[report_desc_len + GP_ID_OFF] = (uint8_t)(4 + i);
        report_desc_len += (uint16_t)sizeof(gp_map_block);
    }
}

/* the gatt tree is registered once — a count change at runtime goes
 * through a persisted value + a restart (daemon re-pushes UP on the
 * socket reconnect) */
static void gp_count_load(void) {
    FILE *f = fopen("/run/pi-keyboard/pkbt-gpcount", "r");
    if (!f) return;
    int v;
    if (fscanf(f, "%d", &v) == 1 && v >= 0 && v <= 8) gp_count = (uint8_t)v;
    fclose(f);
}
static void gp_count_store(uint8_t v) {
    FILE *f = fopen("/run/pi-keyboard/pkbt-gpcount", "w");
    if (f) { fprintf(f, "%d", v); fclose(f); }
}

/* ---------- state ---------- */
static GDBusConnection *bus;
static GMainLoop *loop;
static int daemon_fd = -1, listen_fd = -1;
static gboolean host_connected;
static gboolean pairing_mode;
static guint pair_timer;
static uint64_t stat_sent, stat_dropped, stat_led, stat_pairings;
static uint64_t stat_rejected, stat_notify;

/* peer gate: the daemon's target mac (or an already-bonded peer) may
 * hold a connection — one host at a time */
static gboolean solicited;
static char dev_seed[128];
static char dev_name[64];
static char dev_target[18];             /* "" = no gate */
static gboolean have_target;
static char cur_peer[18];               /* authorized connected host */
static char cur_peer_path[80];          /* its Device1 object path */
static gboolean peer_live;
static gboolean peer_bonded_at_admit;   /* Paired flag when it connected */
static gboolean peer_svc_resolved;      /* ServicesResolved seen on link */
static int peer_strikes;                /* flap cycles without resolution */
static int notify_count;

enum { MSG_LED = 20, MSG_HOSTSTATE = 21 };
enum { MSG_UP = 30, MSG_DOWN = 31 };

/* current hid state — last copy of the daemon's reports */
static uint8_t cur_kbd[17];
static uint8_t cur_consumer[2];
static uint8_t cur_mouse[4];
static uint8_t cur_gamepad[8][16];
/* pending state: daemon reports arrive per evdev event — far faster
 * than att notifications drain on a loaded 2.4GHz band. each report
 * carries complete state (kbd/cons/gamepad) or relative deltas
 * (mouse), so we coalesce: latest state wins, mouse deltas
 * accumulate, and a 4ms flush emits one report per changed
 * report-id. */
static uint8_t pend_kbd, pend_cons, pend_mouse, pend_gp;
static int pend_mx, pend_my, pend_mw;
static int64_t hb_last_ms;
/* stream rx buffer for the daemon socket (frames may split across reads) */
static uint8_t rxbuf[4096];
static size_t rxlen;

static void reeval_hoststate(void);

/* ---------- messages to the daemon ---------- */
static void to_daemon(uint8_t type, uint8_t val) {
    if (daemon_fd < 0) return;
    uint8_t m[3] = { type, 1, val };
    send(daemon_fd, m, 3, MSG_DONTWAIT);
}

/* extended host state: [connected, encrypted, peer_addr 6] — the
 * daemon derives link state + the security padlock from this */
static void to_daemon_hoststate(void) {
    if (daemon_fd < 0) return;
    uint8_t m[10] = { MSG_HOSTSTATE, 8, 0 };
    m[2] = host_connected ? 1 : 0;
    m[3] = (peer_live && peer_bonded_at_admit && peer_svc_resolved) ? 1 : 0;
    if (peer_live) {
        unsigned a[6];
        if (sscanf(cur_peer, "%x:%x:%x:%x:%x:%x",
                   &a[0], &a[1], &a[2], &a[3], &a[4], &a[5]) == 6)
            for (int i = 0; i < 6; i++) m[4 + i] = (uint8_t)a[i];
    }
    send(daemon_fd, m, 10, MSG_DONTWAIT);
}

/* ---------- gatt object model ----------
 * flat table of objects under APP_ROOT; bluez discovers the tree via
 * GetManagedObjects and calls ReadValue/WriteValue/StartNotify on
 * each characteristic object. notify-capable characteristics get
 * their cccd auto-added by bluez. */
enum { K_SVC, K_CHAR, K_DESC };
typedef struct {
    char *path;
    int kind;
    const char *uuid;
    const char *parent;                 /* service or char path */
    const char *const *flags;           /* NULL-terminated */
    uint8_t value[1024];
    size_t vlen;
    gboolean notifying;
    uint8_t rep_id, rep_type;           /* report reference */
} gobj;
#define MAX_GOBJS 40
static gobj gobjs[MAX_GOBJS];
static int ngobjs;
static gobj *svc_hid;
static gobj *report_in[16];             /* input report char per id */
static gobj *report_out[16];            /* output report char per id */

static gobj *gobj_new(const char *path, int kind, const char *uuid,
                      const char *parent, const char *const *flags) {
    if (ngobjs >= MAX_GOBJS) return NULL;
    gobj *o = &gobjs[ngobjs++];
    memset(o, 0, sizeof(*o));
    o->path = g_strdup(path);
    o->kind = kind;
    o->uuid = uuid;
    o->parent = parent;
    o->flags = flags;
    return o;
}

static const char *svc_path(int n) {
    static char p[80];
    g_snprintf(p, sizeof(p), "%s/svc%d", APP_ROOT, n);
    return p;
}
static const char *char_path(int s, int c) {
    static char p[96];
    g_snprintf(p, sizeof(p), "%s/svc%d/char%d", APP_ROOT, s, c);
    return p;
}
static const char *desc_path(int s, int c, int d) {
    static char p[110];
    g_snprintf(p, sizeof(p), "%s/svc%d/char%d/desc%d", APP_ROOT, s, c, d);
    return p;
}

/* ---------- hid report map parse (same as the pico firmware) ---------- */
typedef struct { uint8_t id, type; } rep_t;
static rep_t ble_reps[16];
static int nble_reps;

static void parse_report_map(void) {
    nble_reps = 0;
    uint8_t current_id = 0;
    /* the characteristic set is built from the FULL descriptor —
     * stable handles, only the served map value is trimmed */
    const uint8_t *d = pk_composite_desc;
    for (uint16_t i = 0; i < sizeof(pk_composite_desc);) {
        uint8_t item = d[i];
        uint16_t size = item & 0x03;
        if (size == 3) size = 4;
        uint8_t type = item & 0xFC;
        if (type == 0x84) {              /* report id */
            if (i + 1u < sizeof(pk_composite_desc)) current_id = d[i + 1];
        } else if (type == 0x80 || type == 0x90 || type == 0xB0) {
            uint8_t rt = (type == 0x80) ? 1 : (type == 0x90) ? 2 : 3;
            gboolean found = FALSE;
            for (int r = 0; r < nble_reps; r++)
                if (ble_reps[r].id == current_id && ble_reps[r].type == rt)
                    { found = TRUE; break; }
            if (!found && nble_reps < 16)
                ble_reps[nble_reps++] = (rep_t){ current_id, rt };
        }
        i += size + 1;
    }
}

/* ---------- gatt tree construction ---------- */
static const char *fl_read[]            = { "read", NULL };
static const char *fl_wwr[]             = { "write-without-response", NULL };
static const char *fl_read_wwr[]        = { "read", "write-without-response", NULL };
static const char *fl_enc_read_notify[] = { "encrypt-read", "encrypt-notify", NULL };
static const char *fl_enc_rw[]          = { "encrypt-read", "encrypt-write", NULL };
static const char *fl_svc[]             = { NULL };

static void build_gatt(void) {
    parse_report_map();
    /* hid service 0x1812 — gap/dis are provided by bluez itself */
    gobj *s = gobj_new(svc_path(0), K_SVC, HID_UUID16, NULL, fl_svc);
    svc_hid = s;
    int ci = 0;
    gobj *o;

    /* hid information 0x2a4a: bcdHID 0x0111, country 0, flags 0x02 */
    o = gobj_new(char_path(0, ci++), K_CHAR, "00002a4a-0000-1000-8000-00805f9b34fb",
                 s->path, fl_read);
    static const uint8_t hid_info[] = {0x11, 0x01, 0x00, 0x02};
    memcpy(o->value, hid_info, 4); o->vlen = 4;

    /* protocol mode 0x2a4e */
    o = gobj_new(char_path(0, ci++), K_CHAR, "00002a4e-0000-1000-8000-00805f9b34fb",
                 s->path, fl_read_wwr);
    o->value[0] = 1; o->vlen = 1;   /* report protocol mode */

    /* hid control point 0x2a4c */
    o = gobj_new(char_path(0, ci++), K_CHAR, "00002a4c-0000-1000-8000-00805f9b34fb",
                 s->path, fl_wwr);
    o->vlen = 1;

    /* report map 0x2a4b — plaintext readable so hosts can identify
     * the composite before pairing */
    o = gobj_new(char_path(0, ci++), K_CHAR, "00002a4b-0000-1000-8000-00805f9b34fb",
                 s->path, fl_read);
    memcpy(o->value, report_desc, report_desc_len);
    o->vlen = report_desc_len;

    /* reports 0x2a4d — one characteristic per report id/type with a
     * report-reference descriptor. encrypt-*: subscribing the cccd
     * is what triggers pairing on a fresh host */
    for (int i = 0; i < nble_reps; i++) {
        int c = ci++;
        o = gobj_new(char_path(0, c), K_CHAR,
                     "00002a4d-0000-1000-8000-00805f9b34fb", s->path,
                     ble_reps[i].type == 1 ? fl_enc_read_notify : fl_enc_rw);
        o->rep_id = ble_reps[i].id;
        o->rep_type = ble_reps[i].type;
        if (o->rep_type == 1) report_in[o->rep_id & 0x0f] = o;
        else if (o->rep_type == 2) report_out[o->rep_id & 0x0f] = o;
        gobj *dr = gobj_new(desc_path(0, c, 0), K_DESC,
                            "00002908-0000-1000-8000-00805f9b34fb",
                            o->path, fl_read);
        dr->value[0] = ble_reps[i].id;
        dr->value[1] = ble_reps[i].type;
        dr->vlen = 2;
    }

    /* ppcp 0x2a04 — appended LAST so every existing handle keeps its
     * index (host caches stay valid). without it the central picks
     * comfortable ~30-50ms conn params → choppy mouse; bluez reads
     * this during discovery, stores it in the device's info block and
     * applies it on subsequent connects. same values as bt-pico */
    o = gobj_new(char_path(0, ci++), K_CHAR, "00002a04-0000-1000-8000-00805f9b34fb",
                 s->path, fl_read);
    static const uint8_t ppcp[] = {0x0a,0x00, 0x0c,0x00, 0x00,0x00, 0x90,0x01};
    memcpy(o->value, ppcp, sizeof(ppcp));
    o->vlen = sizeof(ppcp);
}

/* ---------- object property helpers ---------- */
static GVariant *props_svc(gobj *o) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&b, "{sv}", "UUID", g_variant_new_string(o->uuid));
    g_variant_builder_add(&b, "{sv}", "Primary", g_variant_new_boolean(TRUE));
    GVariantBuilder ch;
    g_variant_builder_init(&ch, G_VARIANT_TYPE("ao"));
    for (int i = 0; i < ngobjs; i++)
        if (gobjs[i].kind == K_CHAR && gobjs[i].parent == o->path)
            g_variant_builder_add(&ch, "o", gobjs[i].path);
    g_variant_builder_add(&b, "{sv}", "Characteristics",
                          g_variant_builder_end(&ch));
    return g_variant_builder_end(&b);
}

static GVariant *props_char(gobj *o) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&b, "{sv}", "UUID", g_variant_new_string(o->uuid));
    g_variant_builder_add(&b, "{sv}", "Service", g_variant_new_object_path(o->parent));
    GVariantBuilder f;
    g_variant_builder_init(&f, G_VARIANT_TYPE("as"));
    for (int i = 0; o->flags[i]; i++)
        g_variant_builder_add(&f, "s", o->flags[i]);
    g_variant_builder_add(&b, "{sv}", "Flags", g_variant_builder_end(&f));
    GVariantBuilder ds;
    g_variant_builder_init(&ds, G_VARIANT_TYPE("ao"));
    for (int i = 0; i < ngobjs; i++)
        if (gobjs[i].kind == K_DESC && gobjs[i].parent == o->path)
            g_variant_builder_add(&ds, "o", gobjs[i].path);
    g_variant_builder_add(&b, "{sv}", "Descriptors", g_variant_builder_end(&ds));
    g_variant_builder_add(&b, "{sv}", "Value",
        g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, o->value, o->vlen, 1));
    g_variant_builder_add(&b, "{sv}", "Notifying",
                          g_variant_new_boolean(o->notifying));
    return g_variant_builder_end(&b);
}

static GVariant *props_desc(gobj *o) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&b, "{sv}", "UUID", g_variant_new_string(o->uuid));
    g_variant_builder_add(&b, "{sv}", "Characteristic",
                          g_variant_new_object_path(o->parent));
    GVariantBuilder f;
    g_variant_builder_init(&f, G_VARIANT_TYPE("as"));
    for (int i = 0; o->flags[i]; i++)
        g_variant_builder_add(&f, "s", o->flags[i]);
    g_variant_builder_add(&b, "{sv}", "Flags", g_variant_builder_end(&f));
    g_variant_builder_add(&b, "{sv}", "Value",
        g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, o->value, o->vlen, 1));
    return g_variant_builder_end(&b);
}

/* ---------- gatt method + property handlers ---------- */
static uint16_t opts_offset(GVariant *params, int idx) {
    GVariant *opts = g_variant_get_child_value(params, idx);
    uint16_t off = 0;
    if (opts) {
        GVariant *ov = g_variant_lookup_value(opts, "offset", G_VARIANT_TYPE_UINT16);
        if (ov) { off = g_variant_get_uint16(ov); g_variant_unref(ov); }
        g_variant_unref(opts);
    }
    return off;
}

static void read_reply(gobj *o, GVariant *params,
                       GDBusMethodInvocation *inv) {
    uint16_t off = opts_offset(params, 0);
    if (off > o->vlen) {
        g_dbus_method_invocation_return_dbus_error(inv,
            "org.bluez.Error.InvalidOffset", "offset beyond value");
        return;
    }
    g_dbus_method_invocation_return_value(inv,
        g_variant_new("(@ay)",
            g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE,
                                      o->value + off, o->vlen - off, 1)));
}

static void hid_led_write(gobj *o, GVariant *params);
static void proto_mode_write(gobj *o, GVariant *params);

static void char_call(GDBusConnection *conn, const gchar *sender,
    const gchar *path, const gchar *iface, const gchar *method,
    GVariant *params, GDBusMethodInvocation *inv, gpointer data) {
    (void)conn; (void)sender; (void)path; (void)iface;
    gobj *o = data;
    if (!strcmp(method, "ReadValue")) {
        read_reply(o, params, inv);
    } else if (!strcmp(method, "WriteValue")) {
        GVariant *vv = g_variant_get_child_value(params, 0);
        gsize n = 0;
        const uint8_t *bytes = g_variant_get_fixed_array(vv, &n, 1);
        if (o->rep_id == 1 && o->rep_type == 2) {
            hid_led_write(o, params);
        } else if (!strncmp(o->uuid + 4, "2a4e", 4)) {
            proto_mode_write(o, params);
        } else if (n > sizeof(o->value)) {
            g_variant_unref(vv);
            g_dbus_method_invocation_return_dbus_error(inv,
                "org.bluez.Error.InvalidValueLength", "too long");
            return;
        } else {
            memcpy(o->value, bytes, n);
            o->vlen = n;
        }
        g_variant_unref(vv);
        g_dbus_method_invocation_return_value(inv, NULL);
    } else if (!strcmp(method, "StartNotify")) {
        if (!o->notifying) {
            o->notifying = TRUE;
            notify_count++;
            stat_notify++;
            reeval_hoststate();
        }
        g_dbus_method_invocation_return_value(inv, NULL);
    } else if (!strcmp(method, "StopNotify")) {
        if (o->notifying) {
            o->notifying = FALSE;
            if (notify_count > 0) notify_count--;
            reeval_hoststate();
        }
        g_dbus_method_invocation_return_value(inv, NULL);
    } else {
        g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR,
            G_DBUS_ERROR_UNKNOWN_METHOD, "unknown method");
    }
}

static void hid_led_write(gobj *o, GVariant *params) {
    GVariant *vv = g_variant_get_child_value(params, 0);
    gsize n = 0;
    const uint8_t *bytes = g_variant_get_fixed_array(vv, &n, 1);
    if (n >= 1) {
        memcpy(o->value, bytes, n < sizeof(o->value) ? n : sizeof(o->value));
        o->vlen = n < sizeof(o->value) ? n : sizeof(o->value);
        stat_led++;
        to_daemon(MSG_LED, bytes[0]);
    }
    g_variant_unref(vv);
}

static void proto_mode_write(gobj *o, GVariant *params) {
    GVariant *vv = g_variant_get_child_value(params, 0);
    gsize n = 0;
    const uint8_t *bytes = g_variant_get_fixed_array(vv, &n, 1);
    if (n >= 1) o->value[0] = bytes[0];
    g_variant_unref(vv);
}

static void desc_call(GDBusConnection *conn, const gchar *sender,
    const gchar *path, const gchar *iface, const gchar *method,
    GVariant *params, GDBusMethodInvocation *inv, gpointer data) {
    (void)conn; (void)sender; (void)path; (void)iface;
    gobj *o = data;
    if (!strcmp(method, "ReadValue")) {
        read_reply(o, params, inv);
        return;
    }
    g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR,
        G_DBUS_ERROR_UNKNOWN_METHOD, "unknown method");
}

static void svc_call(GDBusConnection *conn, const gchar *sender,
    const gchar *path, const gchar *iface, const gchar *method,
    GVariant *params, GDBusMethodInvocation *inv, gpointer data) {
    (void)conn; (void)sender; (void)path; (void)iface; (void)method;
    (void)params; (void)data;
    g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR,
        G_DBUS_ERROR_UNKNOWN_METHOD, "unknown method");
}

static GVariant *obj_prop(gobj *o, const gchar *name) {
    if (!strcmp(name, "UUID")) return g_variant_new_string(o->uuid);
    if (!strcmp(name, "Flags")) {
        GVariantBuilder f;
        g_variant_builder_init(&f, G_VARIANT_TYPE("as"));
        for (int i = 0; o->flags[i]; i++) g_variant_builder_add(&f, "s", o->flags[i]);
        return g_variant_builder_end(&f);
    }
    if (!strcmp(name, "Value"))
        return g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, o->value, o->vlen, 1);
    if (!strcmp(name, "Notifying")) return g_variant_new_boolean(o->notifying);
    if (!strcmp(name, "Service")) return g_variant_new_object_path(o->parent);
    if (!strcmp(name, "Characteristic")) return g_variant_new_object_path(o->parent);
    if (!strcmp(name, "Primary")) return g_variant_new_boolean(TRUE);
    if (!strcmp(name, "Descriptors")) {
        GVariantBuilder ds;
        g_variant_builder_init(&ds, G_VARIANT_TYPE("ao"));
        for (int i = 0; i < ngobjs; i++)
            if (gobjs[i].kind == K_DESC && gobjs[i].parent == o->path)
                g_variant_builder_add(&ds, "o", gobjs[i].path);
        return g_variant_builder_end(&ds);
    }
    if (!strcmp(name, "Characteristics")) {
        GVariantBuilder ch;
        g_variant_builder_init(&ch, G_VARIANT_TYPE("ao"));
        for (int i = 0; i < ngobjs; i++)
            if (gobjs[i].kind == K_CHAR && gobjs[i].parent == o->path)
                g_variant_builder_add(&ch, "o", gobjs[i].path);
        return g_variant_builder_end(&ch);
    }
    return NULL;
}

static GVariant *get_prop(GDBusConnection *conn, const gchar *sender,
    const gchar *path, const gchar *iface, const gchar *prop,
    GError **err, gpointer data) {
    (void)conn; (void)sender; (void)path; (void)iface; (void)err;
    return obj_prop(data, prop);
}

static gboolean set_prop(GDBusConnection *conn, const gchar *sender,
    const gchar *path, const gchar *iface, const gchar *prop,
    GVariant *value, GError **err, gpointer data) {
    (void)conn; (void)sender; (void)path; (void)iface; (void)prop;
    (void)value; (void)data;
    g_set_error(err, G_DBUS_ERROR, G_DBUS_ERROR_PROPERTY_READ_ONLY,
                "read-only property");
    return FALSE;
}

/* ---------- object manager ---------- */
static void om_call(GDBusConnection *conn, const gchar *sender,
    const gchar *path, const gchar *iface, const gchar *method,
    GVariant *params, GDBusMethodInvocation *inv, gpointer data) {
    (void)conn; (void)sender; (void)path; (void)iface; (void)params; (void)data;
    if (strcmp(method, "GetManagedObjects")) {
        g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR,
            G_DBUS_ERROR_UNKNOWN_METHOD, "unknown method");
        return;
    }
    GVariantBuilder objs;
    g_variant_builder_init(&objs, G_VARIANT_TYPE("a{oa{sa{sv}}}"));
    for (int i = 0; i < ngobjs; i++) {
        const char *iname = gobjs[i].kind == K_SVC ? "org.bluez.GattService1"
                          : gobjs[i].kind == K_CHAR ? "org.bluez.GattCharacteristic1"
                          : "org.bluez.GattDescriptor1";
        GVariant *props = gobjs[i].kind == K_SVC ? props_svc(&gobjs[i])
                        : gobjs[i].kind == K_CHAR ? props_char(&gobjs[i])
                        : props_desc(&gobjs[i]);
        GVariantBuilder ifaces;
        g_variant_builder_init(&ifaces, G_VARIANT_TYPE("a{sa{sv}}"));
        g_variant_builder_open(&ifaces, G_VARIANT_TYPE("{sa{sv}}"));
        g_variant_builder_add_value(&ifaces, g_variant_new_string(iname));
        g_variant_builder_add_value(&ifaces, props);
        g_variant_builder_close(&ifaces);
        g_variant_builder_open(&objs, G_VARIANT_TYPE("{oa{sa{sv}}}"));
        g_variant_builder_add_value(&objs,
                                    g_variant_new_object_path(gobjs[i].path));
        g_variant_builder_add_value(&objs, g_variant_builder_end(&ifaces));
        g_variant_builder_close(&objs);
    }
    g_dbus_method_invocation_return_value(inv,
        g_variant_new("(a{oa{sa{sv}}})", &objs));
}

/* ---------- introspection ---------- */
static const gchar om_xml[] =
    "<node><interface name='org.freedesktop.DBus.ObjectManager'>"
    "<method name='GetManagedObjects'><arg type='a{oa{sa{sv}}}' direction='out'/></method>"
    "</interface></node>";

static const gchar svc_xml[] =
    "<node><interface name='org.bluez.GattService1'>"
    "<property name='UUID' type='s' access='read'/>"
    "<property name='Primary' type='b' access='read'/>"
    "<property name='Characteristics' type='ao' access='read'/>"
    "</interface></node>";

static const gchar char_xml[] =
    "<node><interface name='org.bluez.GattCharacteristic1'>"
    "<method name='ReadValue'><arg type='ay' direction='out'/>"
    "<arg type='a{sv}' direction='in'/></method>"
    "<method name='WriteValue'><arg type='ay' direction='in'/>"
    "<arg type='a{sv}' direction='in'/></method>"
    "<method name='StartNotify'/><method name='StopNotify'/>"
    "<property name='UUID' type='s' access='read'/>"
    "<property name='Service' type='o' access='read'/>"
    "<property name='Flags' type='as' access='read'/>"
    "<property name='Descriptors' type='ao' access='read'/>"
    "<property name='Value' type='ay' access='read'/>"
    "<property name='Notifying' type='b' access='read'/>"
    "</interface></node>";

static const gchar desc_xml[] =
    "<node><interface name='org.bluez.GattDescriptor1'>"
    "<method name='ReadValue'><arg type='ay' direction='out'/>"
    "<arg type='a{sv}' direction='in'/></method>"
    "<method name='WriteValue'><arg type='ay' direction='in'/>"
    "<arg type='a{sv}' direction='in'/></method>"
    "<property name='UUID' type='s' access='read'/>"
    "<property name='Characteristic' type='o' access='read'/>"
    "<property name='Flags' type='as' access='read'/>"
    "<property name='Value' type='ay' access='read'/>"
    "</interface></node>";

/* ---------- notification emission ---------- */
static gboolean notify_value(gobj *o, const uint8_t *val, size_t len) {
    if (!o->notifying) { stat_dropped++; return FALSE; }
    memcpy(o->value, val, len < sizeof(o->value) ? len : sizeof(o->value));
    o->vlen = len < sizeof(o->value) ? len : sizeof(o->value);
    GVariantBuilder changed;
    g_variant_builder_init(&changed, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&changed, "{sv}", "Value",
        g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, o->value, o->vlen, 1));
    GVariantBuilder inv;
    g_variant_builder_init(&inv, G_VARIANT_TYPE("as"));
    g_dbus_connection_emit_signal(bus, NULL, o->path,
        "org.freedesktop.DBus.Properties", "PropertiesChanged",
        g_variant_new("(sa{sv}as)", "org.bluez.GattCharacteristic1",
                      &changed, &inv),
        NULL);
    stat_sent++;
    return TRUE;
}

static gboolean hid_send(int report_id, const uint8_t *payload, size_t len) {
    gobj *o = report_in[report_id & 0x0f];
    if (!o || !peer_live) { stat_dropped++; return FALSE; }
    return notify_value(o, payload, len);
}

static int8_t clamp_i8(int v) {
    return v > 127 ? 127 : (v < -128 ? -128 : (int8_t)v);
}

/* emit the latest coalesced state at a fixed cadence; a report stays
 * pending until it actually went out so a congested link retries with
 * the freshest state rather than queueing stale packets */
static gboolean flush_tick(gpointer data) {
    (void)data;
    gboolean sent = FALSE;
    /* latency-sensitive first: gamepads and mouse, then keyboard
     * state (already complete bitmaps) and consumer keys */
    for (int i = 0; i < 8 && pend_gp; i++)
        if ((pend_gp & (1u << i)) && hid_send(4 + i, cur_gamepad[i], 16)) {
            pend_gp &= ~(1u << i);
            sent = TRUE;
        }
    if (pend_mouse) {
        int ex = clamp_i8(pend_mx), ey = clamp_i8(pend_my), ew = clamp_i8(pend_mw);
        uint8_t m[4] = { cur_mouse[0], (uint8_t)ex, (uint8_t)ey, (uint8_t)ew };
        if (hid_send(3, m, 4)) {
            pend_mx -= ex; pend_my -= ey; pend_mw -= ew;
            pend_mouse = (pend_mx || pend_my || pend_mw);
            sent = TRUE;
        }
    }
    if (pend_kbd && hid_send(1, cur_kbd, 17)) { pend_kbd = 0; sent = TRUE; }
    if (pend_cons && hid_send(2, cur_consumer, 2)) { pend_cons = 0; sent = TRUE; }
    /* heartbeat: while the host subscribes, emit a benign consumer
     * report every ~1s so the pc agent can prove the notify path is
     * live end-to-end — hogp's silent partial-attach drops reports
     * with no other host-visible symptom, and an idle user produces
     * no traffic to tell the two apart. usage 0 = nothing pressed */
    int64_t now = g_get_monotonic_time() / 1000;
    if (sent) hb_last_ms = now;
    if (now - hb_last_ms > 1000 && report_in[2] && report_in[2]->notifying) {
        hb_last_ms = now;
        uint8_t z[2] = {0, 0};
        hid_send(2, z, 2);
    }
    return G_SOURCE_CONTINUE;
}

static gboolean stats_tick(gpointer data) {
    (void)data;
    fprintf(stderr, "pkbt: stats sent=%llu dropped=%llu pend=%02x/%02x "
            "notify=%d rxbuf=%zu\n",
            (unsigned long long)stat_sent, (unsigned long long)stat_dropped,
            pend_kbd | (pend_cons << 1) | (pend_mouse << 2), pend_gp,
            notify_count, rxlen);
    return G_SOURCE_CONTINUE;
}

/* ---------- adapter helpers ---------- */
static void adapter_set(const char *prop, gboolean val) {
    GError *err = NULL;
    g_dbus_connection_call_sync(bus, "org.bluez", ADAPTER,
        "org.freedesktop.DBus.Properties", "Set",
        g_variant_new("(ssv)", "org.bluez.Adapter1", prop, g_variant_new_boolean(val)),
        NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, &err);
    if (err) {
        fprintf(stderr, "pkbt: adapter %s: %s\n", prop, err->message);
        g_error_free(err);
    }
}

static void adapter_set_str(const char *prop, const char *val) {
    GError *err = NULL;
    g_dbus_connection_call_sync(bus, "org.bluez", ADAPTER,
        "org.freedesktop.DBus.Properties", "Set",
        g_variant_new("(ssv)", "org.bluez.Adapter1", prop, g_variant_new_string(val)),
        NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, &err);
    if (err) {
        fprintf(stderr, "pkbt: adapter %s: %s\n", prop, err->message);
        g_error_free(err);
    }
}

static gboolean adapter_get_bool(const char *prop) {
    GError *err = NULL;
    GVariant *res = g_dbus_connection_call_sync(bus, "org.bluez", ADAPTER,
        "org.freedesktop.DBus.Properties", "Get",
        g_variant_new("(ss)", "org.bluez.Adapter1", prop),
        NULL, G_DBUS_CALL_FLAGS_NONE, 1500, NULL, &err);
    if (err) { g_error_free(err); return FALSE; }
    GVariant *inner = NULL;
    g_variant_get(res, "(v)", &inner);
    gboolean v = inner && g_variant_get_boolean(inner);
    if (inner) g_variant_unref(inner);
    g_variant_unref(res);
    return v;
}

static void dev_call(const char *path, const char *method) {
    GError *err = NULL;
    g_dbus_connection_call_sync(bus, "org.bluez", path,
        "org.bluez.Device1", method, NULL,
        NULL, G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &err);
    if (err) g_error_free(err);
}

/* ---------- peer gate ----------
 * the patchbay is the only truth: while a target mac is set, ONLY it
 * may hold a connection — a bonded peer that lost its solicitation is
 * dropped like any stranger. with no target, bonded peers may attach;
 * unbonded ones need the explicit pairing window */
static gboolean peer_authorized(const char *addr, gboolean paired) {
    if (have_target) return !strcmp(addr, dev_target);
    return paired || pairing_mode;
}

static void device_disconnect(const char *path, const char *addr) {
    stat_rejected++;
    fprintf(stderr, "pkbt: host refused: %s\n", addr);
    dev_call(path, "Disconnect");
}

static void drop_peer(void) {
    if (cur_peer_path[0]) dev_call(cur_peer_path, "Disconnect");
}

/* a bonded peer reconnects with its CCCDs already enabled — bluez
 * restores the subscription state without emitting StartNotify, so
 * notify_count would stay 0 forever and the stream would never open.
 * once services resolve, hogp semantics guarantee every input report
 * is subscribed (it writes all CCCDs on attach, transition or not) —
 * restore the flags so emission resumes on reconnected links */
static void restore_notify(void) {
    if (!peer_live || !peer_svc_resolved) return;
    for (int i = 0; i < 16; i++) {
        gobj *o = report_in[i];
        if (o && !o->notifying) {
            o->notifying = TRUE;
            notify_count++;
        }
    }
}

/* the operational state towards the daemon: an authorized peer with
 * at least one subscribed report — that is the "stream can flow" edge */
static void reeval_hoststate(void) {
    restore_notify();
    gboolean full = peer_live && notify_count > 0;
    if (full != host_connected) {
        host_connected = full;
        fprintf(stderr, "pkbt: hote %s (%s)\n",
                full ? "connecte" : "deconnecte",
                cur_peer[0] ? cur_peer : "?");
        to_daemon_hoststate();
    }
}

static void peer_gone(void) {
    if (!peer_live && !cur_peer[0]) return;
    fprintf(stderr, "pkbt: peer parti (%s)\n", cur_peer);
    peer_live = FALSE;
    /* a peer we think is bonded but which never resolves services on
     * each connect is counted for diagnostics only — never removed:
     * deleting our LTK while the host keeps its own produces the
     * asymmetric-key death spiral seen in incident 0005. a genuinely
     * stale key heals by re-pairing, which overwrites the bond in
     * place on both sides. */
    if (peer_bonded_at_admit && !peer_svc_resolved) {
        peer_strikes++;
        if (peer_strikes >= 3)
            fprintf(stderr, "pkbt: peer %s non resolu %d fois "
                    "(bond conserve)\n", cur_peer, peer_strikes);
    } else {
        peer_strikes = 0;
    }
    cur_peer[0] = 0;
    cur_peer_path[0] = 0;
    peer_svc_resolved = FALSE;
    notify_count = 0;
    for (int i = 0; i < ngobjs; i++) gobjs[i].notifying = FALSE;
    /* never send stale input after a reconnection */
    pend_kbd = pend_cons = pend_mouse = pend_gp = 0;
    pend_mx = pend_my = pend_mw = 0;
    reeval_hoststate();
}

/* device1 property bag from a PropertiesChanged payload or fresh read */
static void dev_eval_connected(const char *path, gboolean connected) {
    if (!connected) {
        if (cur_peer_path[0] && !strcmp(path, cur_peer_path)) peer_gone();
        return;
    }
    /* connected: fetch address + paired */
    GError *err = NULL;
    GVariant *res = g_dbus_connection_call_sync(bus, "org.bluez", path,
        "org.freedesktop.DBus.Properties", "GetAll",
        g_variant_new("(s)", "org.bluez.Device1"),
        NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, &err);
    if (err) { g_error_free(err); return; }
    if (!res) return;
    GVariant *props = g_variant_get_child_value(res, 0);
    const char *addr = "";
    gboolean paired = FALSE;
    GVariant *a = g_variant_lookup_value(props, "Address", G_VARIANT_TYPE_STRING);
    GVariant *pr = g_variant_lookup_value(props, "Paired", G_VARIANT_TYPE_BOOLEAN);
    if (a) addr = g_variant_get_string(a, NULL);
    if (pr) paired = g_variant_get_boolean(pr);
    if (!peer_authorized(addr, paired) ||
        (peer_live && strcmp(addr, cur_peer))) {
        /* uninvited, or a second host while one is already held */
        device_disconnect(path, addr);
    } else if (!peer_live) {
        snprintf(cur_peer, sizeof(cur_peer), "%s", addr);
        snprintf(cur_peer_path, sizeof(cur_peer_path), "%s", path);
        peer_live = TRUE;
        peer_bonded_at_admit = paired;
        /* a peer admitted from the startup scan may have resolved its
         * services during our restart window — the property is right
         * here in the GetAll, read it instead of waiting for a signal
         * that already fired */
        GVariant *sv = g_variant_lookup_value(props, "ServicesResolved",
                                              G_VARIANT_TYPE_BOOLEAN);
        peer_svc_resolved = sv && g_variant_get_boolean(sv);
        if (sv) g_variant_unref(sv);
        fprintf(stderr, "pkbt: peer admis (%s, %s)\n",
                addr, paired ? "bonded" : "pairing");
    }
    if (a) g_variant_unref(a);
    if (pr) g_variant_unref(pr);
    g_variant_unref(props);
    g_variant_unref(res);
    reeval_hoststate();
}

/* hosts can connect while we are down (restart) or in the window
 * before our signal subscription — re-evaluate every Device1 already
 * Connected through the same gate: the solicited peer is admitted,
 * anything else is dropped */
static void scan_devices(void) {
    GError *err = NULL;
    GVariant *mo = g_dbus_connection_call_sync(bus, "org.bluez", "/",
        "org.freedesktop.DBus.ObjectManager", "GetManagedObjects",
        NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &err);
    if (!mo) { if (err) g_error_free(err); return; }
    GVariant *objs = g_variant_get_child_value(mo, 0);
    GVariantIter *it = g_variant_iter_new(objs);
    gchar *path; GVariant *ifaces;
    while (g_variant_iter_next(it, "{&o@a{sa{sv}}}", &path, &ifaces)) {
        if (strncmp(path, ADAPTER "/dev_", strlen(ADAPTER) + 5)) {
            g_variant_unref(ifaces);
            continue;
        }
        GVariant *props = g_variant_lookup_value(ifaces,
                                               "org.bluez.Device1", NULL);
        if (props) {
            GVariant *cv = g_variant_lookup_value(props, "Connected",
                                                  G_VARIANT_TYPE_BOOLEAN);
            if (cv && g_variant_get_boolean(cv))
                dev_eval_connected(path, TRUE);
            if (cv) g_variant_unref(cv);
            g_variant_unref(props);
        }
        g_variant_unref(ifaces);
    }
    g_variant_iter_free(it);
    g_variant_unref(objs);
    g_variant_unref(mo);
}

static void on_props_changed(GDBusConnection *conn, const gchar *sender,
    const gchar *path, const gchar *iface, const gchar *signal,
    GVariant *params, gpointer data) {
    (void)conn; (void)sender; (void)iface; (void)signal; (void)data;
    const gchar *iname = NULL;
    GVariant *changed = NULL, *inv = NULL;
    g_variant_get(params, "(&s@a{sv}@as)", &iname, &changed, &inv);
    if (!strcmp(iname, "org.bluez.Device1")) {
        GVariant *cv = g_variant_lookup_value(changed, "Connected",
                                              G_VARIANT_TYPE_BOOLEAN);
        if (cv) {
            dev_eval_connected(path, g_variant_get_boolean(cv));
            g_variant_unref(cv);
        }
        GVariant *sv = g_variant_lookup_value(changed, "ServicesResolved",
                                              G_VARIANT_TYPE_BOOLEAN);
        if (sv) {
            /* the flag alone is dead code: without the re-eval,
             * restore_notify() never runs — a bonded peer whose CCCDs
             * bluez restored silently (no StartNotify) stayed at
             * notify=0 forever, no heartbeat flowed, and the agent
             * heal-bounced the link every ~60s */
            if (g_variant_get_boolean(sv)) {
                peer_svc_resolved = TRUE;
                reeval_hoststate();
            }
            g_variant_unref(sv);
        }
    }
    g_variant_unref(changed);
    g_variant_unref(inv);
}

/* ---------- advertisement ---------- */
static const gchar adv_xml[] =
    "<node><interface name='org.bluez.LEAdvertisement1'>"
    "<method name='Release'/>"
    "<property name='Type' type='s' access='read'/>"
    "<property name='ServiceUUIDs' type='as' access='read'/>"
    "<property name='LocalName' type='s' access='read'/>"
    "<property name='Appearance' type='q' access='read'/>"
    "<property name='Discoverable' type='b' access='read'/>"
    "<property name='MinInterval' type='u' access='read'/>"
    "<property name='MaxInterval' type='u' access='read'/>"
    "</interface></node>";

static gboolean adv_registered;

static void adv_call(GDBusConnection *conn, const gchar *sender,
    const gchar *path, const gchar *iface, const gchar *method,
    GVariant *params, GDBusMethodInvocation *inv, gpointer data) {
    (void)conn; (void)sender; (void)path; (void)iface; (void)params; (void)data;
    if (!strcmp(method, "Release")) {
        adv_registered = FALSE;
        fprintf(stderr, "pkbt: advertisement released by bluez\n");
    }
    g_dbus_method_invocation_return_value(inv, NULL);
}

static GVariant *adv_prop(const gchar *prop) {
    if (!strcmp(prop, "Type")) return g_variant_new_string("peripheral");
    if (!strcmp(prop, "ServiceUUIDs")) {
        GVariantBuilder f;
        g_variant_builder_init(&f, G_VARIANT_TYPE("as"));
        g_variant_builder_add(&f, "s", HID_UUID16);
        return g_variant_builder_end(&f);
    }
    if (!strcmp(prop, "LocalName")) return g_variant_new_string(dev_name);
    if (!strcmp(prop, "Appearance")) return g_variant_new_uint16(0x03C0);
    if (!strcmp(prop, "Discoverable")) return g_variant_new_boolean(TRUE);
    /* the default 1280 ms interval misses the host's short
     * background-connect scan windows — advertise at keyboard pace */
    if (!strcmp(prop, "MinInterval")) return g_variant_new_uint32(50);
    if (!strcmp(prop, "MaxInterval")) return g_variant_new_uint32(100);
    return NULL;
}

static GVariant *adv_get_prop(GDBusConnection *conn, const gchar *sender,
    const gchar *path, const gchar *iface, const gchar *prop,
    GError **err, gpointer data) {
    (void)conn; (void)sender; (void)path; (void)iface; (void)err; (void)data;
    return adv_prop(prop);
}

static void adv_unregister(void) {
    if (!adv_registered) return;
    g_dbus_connection_call(bus, "org.bluez", ADAPTER,
        "org.bluez.LEAdvertisingManager1", "UnregisterAdvertisement",
        g_variant_new("(o)", ADV_PATH),
        NULL, G_DBUS_CALL_FLAGS_NONE, 3000, NULL, NULL, NULL);
    adv_registered = FALSE;
}

static void adv_reg_done(GObject *src, GAsyncResult *res, gpointer data) {
    (void)src; (void)data;
    GError *err = NULL;
    GVariant *r = g_dbus_connection_call_finish(bus, res, &err);
    if (r) g_variant_unref(r);
    if (err) {
        fprintf(stderr, "pkbt: adv register: %s\n", err->message);
        g_error_free(err);
        return;
    }
    adv_registered = TRUE;
    fprintf(stderr, "pkbt: advertising as '%s'\n", dev_name);
}

/* async: bluez queries the advertisement object's properties during
 * RegisterAdvertisement — a sync call would deadlock on our own
 * method handlers */
static void adv_register(void) {
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    g_dbus_connection_call(bus, "org.bluez", ADAPTER,
        "org.bluez.LEAdvertisingManager1", "RegisterAdvertisement",
        g_variant_new("(oa{sv})", ADV_PATH, &opts),
        NULL, G_DBUS_CALL_FLAGS_NONE, 10000, NULL, adv_reg_done, NULL);
}

static gboolean adapter_powered(void) {
    GVariant *r = g_dbus_connection_call_sync(bus, "org.bluez", ADAPTER,
        "org.freedesktop.DBus.Properties", "Get",
        g_variant_new("(ss)", "org.bluez.Adapter1", "Powered"),
        NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
    if (!r) return FALSE;
    GVariant *v = g_variant_get_child_value(r, 0);
    GVariant *b = g_variant_get_variant(v);
    gboolean on = b && g_variant_get_boolean(b);
    if (b) g_variant_unref(b);
    g_variant_unref(v); g_variant_unref(r);
    return on;
}

/* RegisterAdvertisement accepted while the adapter is still powering on
 * gets silently dropped by bluetoothd (registered on D-Bus, never
 * on-air — zero adv instances).  Wait for Powered before registering. */
static guint adv_retry_timer;
static int adv_retry_n;
static gboolean adv_retry(gpointer data) {
    (void)data;
    if (!solicited || adv_registered) { adv_retry_timer = 0; return G_SOURCE_REMOVE; }
    if (!adapter_powered()) {
        if (++adv_retry_n > 200) {
            fprintf(stderr, "pkbt: adapter still unpowered — adv register deferred\n");
            adv_retry_n = 0;
        }
        return G_SOURCE_CONTINUE;
    }
    adv_retry_timer = 0; adv_retry_n = 0;
    adv_register();
    return G_SOURCE_REMOVE;
}

/* ---------- pairing window ---------- */
static gboolean pairing_expire(gpointer data) {
    (void)data;
    pairing_mode = FALSE;
    adapter_set("Discoverable", FALSE);
    adapter_set("Pairable", FALSE);
    if (!solicited) adapter_set("Powered", FALSE);
    fprintf(stderr, "pkbt: fenetre d'association fermee\n");
    pair_timer = 0;
    return G_SOURCE_REMOVE;
}

static void pairing_start(void) {
    pairing_mode = TRUE;
    adapter_set("Powered", TRUE);
    adapter_set("Pairable", TRUE);
    if (pair_timer) g_source_remove(pair_timer);
    pair_timer = g_timeout_add(PAIR_WINDOW_MS, pairing_expire, NULL);
    fprintf(stderr, "pkbt: fenetre d'association ouverte (%ds)\n", PAIR_WINDOW_MS / 1000);
}

static void pairing_stop(void) {
    if (pair_timer) { g_source_remove(pair_timer); pair_timer = 0; }
    pairing_mode = FALSE;
    adapter_set("Pairable", FALSE);
    if (!solicited) adapter_set("Powered", FALSE);
}

/* ---------- solicitation (UP/DOWN) ---------- */
static void solicit_up(const uint8_t *pl, int len) {
    char buf[128];
    int n = len < (int)sizeof(buf) - 1 ? len : (int)sizeof(buf) - 1;
    memcpy(buf, pl, n); buf[n] = 0;
    /* payload "seed|name|target[|gpcount]" — name feeds the advertised
     * local name, target the only host mac allowed to connect
     * (empty = any), gpcount the gamepad slots to expose */
    char *a = strchr(buf, '|'), *b = a ? strchr(a + 1, '|') : NULL;
    if (!a || !b) return;
    char *gpc = strchr(b + 1, '|');
    *a = *b = 0;
    if (gpc) {
        *gpc = 0;
        int n = atoi(gpc + 1);
        if (n < 0 || n > 8) n = 8;
        if (n != gp_count) {
            /* the gatt tree is built once at startup — persist the
             * new shape and restart: the daemon re-pushes UP on the
             * socket reconnect */
            gp_count_store((uint8_t)n);
            fprintf(stderr, "pkbt: gamepad slots %d -> %d — restart\n",
                    gp_count, n);
            exit(1);
        }
    }
    snprintf(dev_seed, sizeof(dev_seed), "%s", buf);
    /* "<agg>-bt-zero" — the device name carries the transport tag so
     * the host sees one device per path */
    char want[sizeof(dev_name)];
    snprintf(want, sizeof(want), "%s-bt-zero", a + 1);
    gboolean renamed = strcmp(dev_name, want);
    snprintf(dev_name, sizeof(dev_name), "%s", want);
    snprintf(dev_target, sizeof(dev_target), "%s", b + 1);
    have_target = dev_target[0] && strcmp(dev_target, "any");
    /* retarget: the solicited pc changed — drop the held peer when it
     * fails the new gate before it can keep streaming */
    if (peer_live && !peer_authorized(cur_peer, peer_bonded_at_admit))
        device_disconnect(cur_peer_path, cur_peer);
    adapter_set_str("Alias", dev_name);
    solicited = TRUE;
    adapter_set("Powered", TRUE);
    adapter_set("Connectable", TRUE);
    adapter_set("Pairable", TRUE);
    fprintf(stderr, "pkbt: sollicite (%s, %s, %s)\n", dev_seed, dev_name,
            dev_target[0] ? dev_target : "any");
    if (adv_registered && renamed) adv_unregister();
    if (!adv_registered && !adv_retry_timer)
        adv_retry_timer = g_timeout_add(100, adv_retry, NULL);
    scan_devices();       /* a peer may already hold the link */
}

static void solicit_down(void) {
    /* unconditional — the daemon's first DOWN must still switch the
     * adapter off when no bt link is solicited */
    solicited = FALSE;
    dev_seed[0] = dev_target[0] = 0;
    have_target = FALSE;
    pairing_stop();
    if (adv_retry_timer) { g_source_remove(adv_retry_timer); adv_retry_timer = 0; }
    adv_unregister();
    drop_peer();
    peer_gone();
    adapter_set("Pairable", FALSE);
    adapter_set("Connectable", FALSE);
    adapter_set("Powered", FALSE);
    fprintf(stderr, "pkbt: relache — adaptateur eteint\n");
}

/* ---------- socket daemon ---------- */
static void daemon_msg(uint8_t type, const uint8_t *pl, uint8_t len) {
    switch (type) {
        case 1: if (len == 17) { memcpy(cur_kbd, pl, 17); pend_kbd = 1; } break;
        case 2: if (len == 2) { memcpy(cur_consumer, pl, 2); pend_cons = 1; } break;
        case 3:
            if (len == 4) {
                cur_mouse[0] = pl[0];
                pend_mx += (int8_t)pl[1];
                pend_my += (int8_t)pl[2];
                pend_mw += (int8_t)pl[3];
                pend_mouse = 1;
            }
            break;
        case 4:
            if (len == 17 && pl[0] < 8) {
                memcpy(cur_gamepad[pl[0]], pl + 1, 16);
                pend_gp |= 1u << pl[0];
            }
            break;
        case 10: pairing_start(); break;
        case 11: pairing_stop(); break;
        case 12: to_daemon_hoststate(); break;
        case MSG_UP: if (len) solicit_up(pl, len); break;
        case MSG_DOWN: solicit_down(); break;
    }
}

static void daemon_io(void) {
    for (;;) {
        ssize_t n = recv(daemon_fd, rxbuf + rxlen, sizeof(rxbuf) - rxlen,
                         MSG_DONTWAIT);
        if (n == 0) { close(daemon_fd); daemon_fd = -1; return; }
        if (n < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                close(daemon_fd);
                daemon_fd = -1;
            }
            break;
        }
        rxlen += (size_t)n;
        if (rxlen == sizeof(rxbuf)) break;
    }
    size_t off = 0;
    while (off + 2 <= rxlen) {
        uint8_t len = rxbuf[off + 1];
        if (off + 2 + len > rxlen) break;
        daemon_msg(rxbuf[off], rxbuf + off + 2, len);
        off += 2 + len;
    }
    memmove(rxbuf, rxbuf + off, rxlen - off);
    rxlen -= off;
}

static gboolean io_watch(GIOChannel *ch, GIOCondition cond, gpointer data) {
    (void)ch; (void)data;
    if (cond & (G_IO_HUP | G_IO_ERR)) {
        close(daemon_fd); daemon_fd = -1;
        return G_SOURCE_REMOVE;
    }
    daemon_io();
    if (daemon_fd < 0) return G_SOURCE_REMOVE;
    return G_SOURCE_CONTINUE;
}

static gboolean listen_accept(GIOChannel *ch, GIOCondition cond, gpointer data) {
    (void)ch; (void)cond; (void)data;
    int fd = accept4(listen_fd, NULL, NULL, SOCK_NONBLOCK);
    if (fd < 0) return G_SOURCE_CONTINUE;
    if (daemon_fd >= 0) close(daemon_fd);
    daemon_fd = fd;
    fprintf(stderr, "pkbt: daemon connecte\n");
    GIOChannel *dch = g_io_channel_unix_new(fd);
    g_io_add_watch(dch, G_IO_IN | G_IO_HUP | G_IO_ERR, io_watch, NULL);
    g_io_channel_unref(dch);
    to_daemon_hoststate();
    return G_SOURCE_CONTINUE;
}

/* ---------- agent1 noinputnooutput ---------- */
static const gchar agent_xml[] =
    "<node><interface name='org.bluez.Agent1'>"
    "<method name='Release'/>"
    "<method name='RequestPinCode'><arg type='o' direction='in'/><arg type='s' direction='out'/></method>"
    "<method name='DisplayPinCode'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>"
    "<method name='RequestPasskey'><arg type='o' direction='in'/><arg type='u' direction='out'/></method>"
    "<method name='DisplayPasskey'><arg type='o' direction='in'/><arg type='u' direction='in'/><arg type='q' direction='in'/></method>"
    "<method name='RequestConfirmation'><arg type='o' direction='in'/><arg type='u' direction='in'/></method>"
    "<method name='RequestAuthorization'><arg type='o' direction='in'/></method>"
    "<method name='AuthorizeService'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>"
    "<method name='Cancel'/>"
    "</interface></node>";

static void agent_call(GDBusConnection *conn, const gchar *sender,
    const gchar *path, const gchar *iface, const gchar *method,
    GVariant *params, GDBusMethodInvocation *inv, gpointer data) {
    (void)conn; (void)sender; (void)path; (void)iface; (void)params; (void)data;
    fprintf(stderr, "pkbt: agent call %s\n", method);
    if (!strcmp(method, "RequestPinCode"))
        g_dbus_method_invocation_return_value(inv, g_variant_new("(s)", "0000"));
    else if (!strcmp(method, "RequestPasskey"))
        g_dbus_method_invocation_return_value(inv, g_variant_new("(u)", 0));
    else {
        if (!strcmp(method, "AuthorizeService") || !strcmp(method, "RequestConfirmation"))
            stat_pairings++;
        g_dbus_method_invocation_return_value(inv, NULL);
    }
}

/* ---------- bluez registration ---------- */
static GDBusNodeInfo *info_svc, *info_char, *info_desc, *info_om,
                     *info_adv, *info_agent;
static gboolean bluez_up;
static guint retry_timer;
static gboolean bluez_retry(gpointer data);

static gboolean register_objects(void) {
    static const GDBusInterfaceVTable svc_vt   = { svc_call, get_prop, set_prop };
    static const GDBusInterfaceVTable char_vt  = { char_call, get_prop, set_prop };
    static const GDBusInterfaceVTable desc_vt  = { desc_call, get_prop, set_prop };
    for (int i = 0; i < ngobjs; i++) {
        GDBusNodeInfo *info = gobjs[i].kind == K_SVC ? info_svc
                            : gobjs[i].kind == K_CHAR ? info_char : info_desc;
        const GDBusInterfaceVTable *vt = gobjs[i].kind == K_SVC ? &svc_vt
                                       : gobjs[i].kind == K_CHAR ? &char_vt : &desc_vt;
        GError *err = NULL;
        guint r = g_dbus_connection_register_object(bus, gobjs[i].path,
            info->interfaces[0], vt, &gobjs[i], NULL, &err);
        if (!r) {
            fprintf(stderr, "pkbt: register %s: %s\n", gobjs[i].path,
                    err->message);
            g_error_free(err);
            return FALSE;
        }
    }
    return TRUE;
}

static void gatt_reg_done(GObject *src, GAsyncResult *res, gpointer data) {
    (void)src; (void)data;
    GError *err = NULL;
    GVariant *r = g_dbus_connection_call_finish(bus, res, &err);
    if (r) g_variant_unref(r);
    if (err) {
        if (strstr(err->message, "AlreadyExists")) {
            g_error_free(err);
        } else {
            fprintf(stderr, "pkbt: gatt register: %s\n", err->message);
            g_error_free(err);
            retry_timer = g_timeout_add(3000, bluez_retry, NULL);
            return;
        }
    }
    bluez_up = TRUE;
    fprintf(stderr, "pkbt: gatt hid application registered\n");
    /* re-arm the advertisement if a solicitation was already active —
     * through the powered-gate so a mid-power-on register can't be
     * dropped by bluetoothd */
    if (solicited && !adv_registered && !adv_retry_timer)
        adv_retry_timer = g_timeout_add(100, adv_retry, NULL);
}

/* async: bluez calls GetManagedObjects on our object manager during
 * RegisterApplication — a sync call would deadlock on our own method
 * handlers. completion lands in gatt_reg_done. */
static void gatt_register(void) {
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    g_dbus_connection_call(bus, "org.bluez", ADAPTER,
        "org.bluez.GattManager1", "RegisterApplication",
        g_variant_new("(oa{sv})", APP_ROOT, &opts),
        NULL, G_DBUS_CALL_FLAGS_NONE, 10000, NULL, gatt_reg_done, NULL);
}

/* registration with bluez — reusable after a bluetoothd restart.
 * local objects stay registered on the bus; only the calls towards
 * bluez need replaying. */
static gboolean bluez_register(void) {
    GError *err = NULL;

    adapter_set("Powered", TRUE);
    adapter_set("Discoverable", FALSE);
    adapter_set("Pairable", FALSE);
    adapter_set("Connectable", TRUE);

    g_dbus_connection_call_sync(bus, "org.bluez", "/org/bluez",
        "org.bluez.AgentManager1", "RegisterAgent",
        g_variant_new("(os)", AGENT_PATH, "NoInputNoOutput"),
        NULL, G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &err);
    if (err) {
        fprintf(stderr, "pkbt: register agent: %s\n", err->message);
        g_error_free(err);
        err = NULL;
    }
    g_dbus_connection_call_sync(bus, "org.bluez", "/org/bluez",
        "org.bluez.AgentManager1", "RequestDefaultAgent",
        g_variant_new("(o)", AGENT_PATH),
        NULL, G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &err);
    if (err) {
        fprintf(stderr, "pkbt: default agent: %s\n", err->message);
        g_error_free(err);
        err = NULL;
    }

    if (!adapter_get_bool("Powered") || !adapter_get_bool("Connectable")) {
        fprintf(stderr, "pkbt: adapter not ready yet — retrying\n");
        return FALSE;
    }
    gatt_register();
    return TRUE;
}

static gboolean bluez_retry(gpointer data) {
    (void)data;
    retry_timer = 0;
    if (bluez_register()) {
        bluez_up = TRUE;
        fprintf(stderr, "pkbt: bluez operationnel\n");
        return G_SOURCE_REMOVE;
    }
    retry_timer = g_timeout_add(3000, bluez_retry, NULL);
    return G_SOURCE_REMOVE;
}

/* watching bluez disappearance/reappearance on the bus:
 * after a bluetoothd restart the application and agent registrations
 * are lost — we replay them automatically. */
static void bluez_owner_changed(GDBusConnection *conn, const gchar *sender,
    const gchar *path, const gchar *iface, const gchar *signal,
    GVariant *params, gpointer data) {
    (void)conn; (void)sender; (void)path; (void)iface; (void)signal; (void)data;
    const gchar *name = NULL, *oldo = NULL, *newo = NULL;
    g_variant_get(params, "(&s&s&s)", &name, &oldo, &newo);
    if (strcmp(name, "org.bluez")) return;
    if (!newo[0] && oldo[0]) {
        bluez_up = FALSE;
        adv_registered = FALSE;
        fprintf(stderr, "pkbt: bluez a disparu — enregistrement suspendu\n");
    } else if (newo[0] && !oldo[0]) {
        fprintf(stderr, "pkbt: bluez reapparu — reenregistrement\n");
        if (!retry_timer) retry_timer = g_timeout_add(500, bluez_retry, NULL);
    }
}

int main(void) {
    GError *err = NULL;
    bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &err);
    if (!bus) {
        fprintf(stderr, "pkbt: system bus: %s\n", err->message);
        return 1;
    }

    info_svc   = g_dbus_node_info_new_for_xml(svc_xml, NULL);
    info_char  = g_dbus_node_info_new_for_xml(char_xml, NULL);
    info_desc  = g_dbus_node_info_new_for_xml(desc_xml, NULL);
    info_om    = g_dbus_node_info_new_for_xml(om_xml, NULL);
    info_adv   = g_dbus_node_info_new_for_xml(adv_xml, NULL);
    info_agent = g_dbus_node_info_new_for_xml(agent_xml, NULL);

    gp_count_load();
    build_report_desc();
    build_gatt();
    if (!register_objects()) return 1;

    static const GDBusInterfaceVTable om_vt = { om_call, NULL, NULL };
    if (!g_dbus_connection_register_object(bus, APP_ROOT,
            info_om->interfaces[0], &om_vt, NULL, NULL, &err)) {
        fprintf(stderr, "pkbt: object manager: %s\n", err->message);
        return 1;
    }
    static const GDBusInterfaceVTable adv_vt = { adv_call, adv_get_prop, NULL };
    if (!g_dbus_connection_register_object(bus, ADV_PATH,
            info_adv->interfaces[0], &adv_vt, NULL, NULL, &err)) {
        fprintf(stderr, "pkbt: adv object: %s\n", err->message);
        return 1;
    }
    static const GDBusInterfaceVTable agent_vt = { agent_call, NULL, NULL };
    if (!g_dbus_connection_register_object(bus, AGENT_PATH,
            info_agent->interfaces[0], &agent_vt, NULL, NULL, &err)) {
        fprintf(stderr, "pkbt: agent object: %s\n", err->message);
        return 1;
    }

    g_dbus_connection_signal_subscribe(bus, "org.freedesktop.DBus",
        "org.freedesktop.DBus", "NameOwnerChanged", "/org/freedesktop/DBus",
        "org.bluez", G_DBUS_SIGNAL_FLAGS_NONE, bluez_owner_changed, NULL, NULL);
    g_dbus_connection_signal_subscribe(bus, "org.bluez",
        "org.freedesktop.DBus.Properties", "PropertiesChanged", NULL,
        "org.bluez.Device1", G_DBUS_SIGNAL_FLAGS_NONE,
        on_props_changed, NULL, NULL);

    if (bluez_register()) {
        bluez_up = TRUE;
        scan_devices();
    } else {
        fprintf(stderr, "pkbt: bluez unavailable — background retries\n");
        retry_timer = g_timeout_add(3000, bluez_retry, NULL);
    }

    /* socket daemon */
    mkdir("/run/pi-keyboard", 0755);
    listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    struct sockaddr_un un = {0};
    un.sun_family = AF_UNIX;
    unlink(PKBT_SOCK);
    snprintf(un.sun_path, sizeof(un.sun_path), "%s", PKBT_SOCK);
    if (bind(listen_fd, (struct sockaddr *)&un, sizeof(un)) < 0 ||
        listen(listen_fd, 1) < 0) {
        fprintf(stderr, "pkbt: sock: %s\n", strerror(errno));
        return 1;
    }
    chmod(PKBT_SOCK, 0660);
    GIOChannel *lch = g_io_channel_unix_new(listen_fd);
    g_io_add_watch(lch, G_IO_IN, listen_accept, NULL);
    g_io_channel_unref(lch);

    g_timeout_add(4, flush_tick, NULL);
    g_timeout_add_seconds(30, stats_tick, NULL);

    loop = g_main_loop_new(NULL, FALSE);
    fprintf(stderr, "pkbt: in service (ble hogp)\n");
    g_main_loop_run(loop);
    return 0;
}
