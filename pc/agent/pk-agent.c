/* pk-agent — pi-keyboard host agent: headless bt auto-pair + usbip attach.
 *
 * C port of pk-agent.py.  The zero advertises as the feeding
 * aggregator's name while a bt link toward this pc is armed
 * (discoverable + pairable, agent auto-accepts), then dials our mac
 * like a real keyboard.  This agent covers the host side with zero
 * interaction:
 *
 *  - NoInputNoOutput agent on org.bluez: confirmations and service
 *    authorizations are automatic only for the currently solicited
 *    Zero/Pico; unsolicited devices are rejected
 *  - polls the zero's /api/graph (HTTPS over the wireguard overlay):
 *    a bt link "connecting"/"active" for our pc_id means the zero
 *    wants us — bounded discovery, then Pair + Trusted automatically
 *    (trusted is what lets the hid profile in without a prompt).
 *    "bt-zero" advertises the aggregator name, "bt-pico" the same
 *    with a -pico suffix (its own bdaddr, different OUI)
 *  - keeps the local adapter powered (survives reboots, no AutoEnable)
 *  - a usbip-virt link "connecting"/"active" for our pc_id means the
 *    zero exports a virtual device for us: usbip attach --tcp-port
 *    <usbip_port> -d <link target>.  unwired/deselected link -> detach.
 *    needs root (vhci_hcd) — the service is a system unit.
 *
 * conf: /etc/pi-keyboard-agent.conf (root) or
 * ~/.config/pi-keyboard-companion.conf — wg_zero_ip=, api_host=,
 * tls_ca=, pass=, pc_id=, usbip_port= (default 3250).  pc_id must
 * match the zero's model.
 *
 * build: gcc -O2 -o pk-agent pk-agent.c $(pkg-config --cflags --libs
 *        gio-2.0 gio-unix-2.0 libcurl)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <unistd.h>
#include <curl/curl.h>
#include <gio/gio.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define AGENT_PATH   "/org/pikeyboard/agent"
#define ADAPTER_PATH "/org/bluez/hci0"
#define POLL_MS      1000
#define RPI_OUI      "B8:27:EB"
#define USBIP        "/usr/sbin/usbip"
#define USBIP_DEF_PORT "3250"
#define USBIP_DEF_DEV  "usbip-vudc.0"
#define STALE_STRIKES 15 /* ~15s at 1s ticks — a fast-path attach is
                          * ~5s but a full rediscovery after a db-hash
                          * change runs ~7-10s + hogp/uhid on top;
                          * striking earlier kills the attach mid-way,
                          * the cache never refreshes and EVERY retry
                          * rediscovers: a permanent bounce loop */

/* hci0 initiates one le connection at a time and bluetoothd keeps
 * dialling long after our synchronous Connect call has timed out —
 * overlapping attempts on different links only come back InProgress.
 * gate Connect/Pair calls so a wedged link cannot starve the others,
 * and recover the adapter itself when wanted links never converge:
 * a stuck usb dongle accepts hci commands yet never completes a
 * connection, and only a re-enumeration heals it. */
#define CONNECT_SETTLE_MS 30000u
#define RADIO_FAIL_MS     30000u
#define RADIO_RECOVER_MS  120000u

/* ---------- config ---------- */
static char cfg[64][2][128];
static int cfg_n;

static void conf_load(void) {
    const char *path = geteuid() == 0 ? "/etc/pi-keyboard-agent.conf"
        : g_getenv("HOME") ? g_build_filename(g_getenv("HOME"),
            ".config", "pi-keyboard-companion.conf", NULL) : NULL;
    static char dyn[512];
    if (geteuid() != 0 && path) {
        snprintf(dyn, sizeof(dyn), "%s/.config/pi-keyboard-companion.conf",
                 g_getenv("HOME"));
        path = dyn;
    }
    cfg_n = 0;
    FILE *f = path ? fopen(path, "r") : NULL;
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f) && cfg_n < 64) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        g_strstrip(line); g_strstrip(eq + 1);
        snprintf(cfg[cfg_n][0], 128, "%s", line);
        snprintf(cfg[cfg_n][1], 128, "%s", eq + 1);
        cfg_n++;
    }
    fclose(f);
}

static const char *cfg_get(const char *key) {
    for (int i = cfg_n - 1; i >= 0; i--)      /* last wins (appends) */
        if (!strcmp(cfg[i][0], key)) return cfg[i][1];
    return "";
}

/* ---------- graph fetch (https over overlay) ---------- */
static size_t wr_cb(char *p, size_t s, size_t n, void *ud) {
    GString *b = ud; g_string_append_len(b, p, s * n); return s * n;
}

/* NULL = unreachable.  api_host is normally the zero's wireguard
 * address; a CA file is mandatory — accepting an unknown local
 * certificate would defeat TLS. */
static char *graph_fetch(void) {
    const char *host = cfg_get("api_host")[0] ? cfg_get("api_host")
                                              : cfg_get("wg_zero_ip");
    const char *ca = cfg_get("tls_ca")[0] ? cfg_get("tls_ca")
                                        : "/etc/pi-keyboard/ca.crt";
    if (!host[0] || access(ca, R_OK)) return NULL;
    CURL *c = curl_easy_init();
    if (!c) return NULL;
    char url[256];
    snprintf(url, sizeof(url), "https://%s:%s/api/graph", host,
             cfg_get("https_port")[0] ? cfg_get("https_port") : "8443");
    char auth[256];
    /* prefer web password when configured; else the pairing secret —
     * pkweb accepts either (PCAUTH) */
    const char *tok = cfg_get("pass");
    if (!tok[0]) tok = cfg_get("secret");
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", tok);
    GString *body = g_string_new(NULL);
    struct curl_slist *hdr = curl_slist_append(NULL, auth);
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
    curl_easy_setopt(c, CURLOPT_CAINFO, ca);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 3L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, wr_cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, body);
    CURLcode rc = curl_easy_perform(c);
    curl_slist_free_all(hdr);
    curl_easy_cleanup(c);
    if (rc != CURLE_OK) { g_string_free(body, TRUE); return NULL; }
    return g_string_free(body, FALSE);
}

/* ---------- naive json helpers (same trick as the companion) ---------- */
static int obj_str(const char *obj, const char *key, char *out, size_t cap) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(obj, pat);
    if (!p) return 0;
    p += strlen(pat);
    size_t n = 0;
    while (*p && *p != '"' && n + 1 < cap) out[n++] = *p++;
    out[n] = 0;
    return 1;
}

static int obj_int(const char *obj, const char *key) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(obj, pat);
    return p ? (int)strtol(p + strlen(pat), NULL, 10) : 0;
}

/* iterate top-level objects inside the array named `key`; cb(obj) */
static void json_array_objs(const char *doc, const char *key,
                            void (*cb)(const char *obj, void *ud), void *ud) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":[", key);
    const char *p = strstr(doc, pat);
    if (!p) return;
    p += strlen(pat);
    while (*p && (*p == ' ' || *p == '\n' || *p == '\t')) p++;
    while (*p == '{') {
        const char *e = p;
        int depth = 0;
        do {
            if (*e == '{') depth++;
            else if (*e == '}') depth--;
            e++;
        } while (*e && depth > 0);
        char *obj = g_strndup(p, e - p);
        cb(obj, ud);
        g_free(obj);
        while (*e && (*e == ' ' || *e == ',' || *e == '\n' || *e == '\t')) e++;
        p = e;
    }
}

/* ---------- wanted links ---------- */
struct wanted { char name[64]; char transport[24]; char target[64]; };
static struct wanted wanted_v[16];
static int wanted_n;

static struct { char id[64]; char name[64]; } names[64];
static int names_n;

static void name_cb(const char *obj, void *ud) {
    (void)ud;
    if (names_n >= 64) return;
    if (obj_str(obj, "id", names[names_n].id, 64))
        obj_str(obj, "name", names[names_n].name, 64);
    names_n++;
}

static const char *name_of(const char *id) {
    for (int i = 0; i < names_n; i++)
        if (!strcmp(names[i].id, id)) return names[i].name;
    return "";
}

static void link_cb(const char *obj, void *ud) {
    (void)ud;
    if (wanted_n >= 16) return;
    char pc[64], status[24], tr[24];
    if (!obj_str(obj, "pc", pc, sizeof(pc))) return;
    if (strcmp(pc, cfg_get("pc_id"))) return;
    if (!obj_str(obj, "status", status, sizeof(status))) return;
    if (!obj_str(obj, "transport", tr, sizeof(tr))) return;
    if (strcmp(tr, "bt-zero") && strcmp(tr, "bt-pico") &&
        strcmp(tr, "usbip-virt") && strcmp(tr, "usbip-real")) return;
    /* bt links key off "solicit" — their display status folds back to
     * standby once the peer is up, but the solicitation stands */
    int bt = !strncmp(tr, "bt-", 3);
    if (bt ? !obj_int(obj, "solicit")
           : (strcmp(status, "connecting") && strcmp(status, "active")))
        return;
    struct wanted *w = &wanted_v[wanted_n];
    snprintf(w->transport, sizeof(w->transport), "%s", tr);
    obj_str(obj, "target", w->target, sizeof(w->target));
    char src[64];
    if (obj_str(obj, "src", src, sizeof(src))) {
        const char *base = name_of(src);
        if (base[0]) {
            if (!strcmp(tr, "bt-pico"))
                snprintf(w->name, sizeof(w->name), "%s-pico", base);
            else
                snprintf(w->name, sizeof(w->name), "%s", base);
        }
    }
    wanted_n++;
}

/* fills wanted_v/n from the graph doc (possibly 0 wanted) */
static void graph_wanted(const char *doc) {
    names_n = wanted_n = 0;
    json_array_objs(doc, "aggregators", name_cb, NULL);
    json_array_objs(doc, "fns", name_cb, NULL);
    json_array_objs(doc, "functions", name_cb, NULL);
    json_array_objs(doc, "devices", name_cb, NULL);
    json_array_objs(doc, "links", link_cb, NULL);
}

/* ---------- bluez ---------- */
static GDBusConnection *bus;
static char allowed[16][64];
static int allowed_n;

static gboolean dev_allowed(const char *path) {
    GVariant *v = g_dbus_connection_call_sync(
        bus, "org.bluez", path, "org.freedesktop.DBus.Properties",
        "Get", g_variant_new("(ss)", "org.bluez.Device1", "Name"),
        NULL, G_DBUS_CALL_FLAGS_NONE, 3000, NULL, NULL);
    char name[64] = "";
    if (v) {
        GVariant *inner = g_variant_get_child_value(v, 0);
        GVariant *val = g_variant_get_variant(inner);
        g_snprintf(name, sizeof(name), "%s", g_variant_get_string(val, NULL));
        g_variant_unref(val); g_variant_unref(inner); g_variant_unref(v);
    }
    if (!name[0]) {
        v = g_dbus_connection_call_sync(
            bus, "org.bluez", path, "org.freedesktop.DBus.Properties",
            "Get", g_variant_new("(ss)", "org.bluez.Device1", "Alias"),
            NULL, G_DBUS_CALL_FLAGS_NONE, 3000, NULL, NULL);
        if (v) {
            GVariant *inner = g_variant_get_child_value(v, 0);
            GVariant *val = g_variant_get_variant(inner);
            g_snprintf(name, sizeof(name), "%s",
                       g_variant_get_string(val, NULL));
            g_variant_unref(val); g_variant_unref(inner);
            g_variant_unref(v);
        }
    }
    for (int i = 0; i < allowed_n; i++)
        if (!strcmp(allowed[i], name)) return TRUE;
    return FALSE;
}

static void agent_call(GDBusConnection *c, const gchar *sender,
                       const gchar *path, const gchar *iface,
                       const gchar *method, GVariant *params,
                       GDBusMethodInvocation *inv, gpointer ud) {
    (void)c; (void)sender; (void)path; (void)iface; (void)ud;
    const char *dev = "";
    if (params) g_variant_get(params, "(o)", &dev);
    if (!strcmp(method, "RequestPinCode")) {
        if (dev_allowed(dev))
            g_dbus_method_invocation_return_value(inv,
                g_variant_new("(s)", "0000"));
        else
            g_dbus_method_invocation_return_dbus_error(inv,
                "org.bluez.Error.Rejected", "pi-keyboard device not selected");
    } else if (!strcmp(method, "RequestPasskey")) {
        if (dev_allowed(dev))
            g_dbus_method_invocation_return_value(inv,
                g_variant_new("(u)", 0));
        else
            g_dbus_method_invocation_return_dbus_error(inv,
                "org.bluez.Error.Rejected", "pi-keyboard device not selected");
    } else if (!strcmp(method, "RequestConfirmation") ||
               !strcmp(method, "RequestAuthorization") ||
               !strcmp(method, "AuthorizeService")) {
        if (dev_allowed(dev))
            g_dbus_method_invocation_return_value(inv, NULL);
        else
            g_dbus_method_invocation_return_dbus_error(inv,
                "org.bluez.Error.Rejected", "pi-keyboard device not selected");
    } else {
        g_dbus_method_invocation_return_value(inv, NULL); /* Display*, Cancel, Release */
    }
}

static const char *AGENT_XML =
    "<node><interface name='org.bluez.Agent1'>"
    "<method name='Release'/>"
    "<method name='RequestPinCode'>"
    "  <arg name='device' type='o' direction='in'/>"
    "  <arg name='pincode' type='s' direction='out'/></method>"
    "<method name='DisplayPinCode'>"
    "  <arg name='device' type='o' direction='in'/>"
    "  <arg name='pincode' type='s' direction='in'/></method>"
    "<method name='RequestPasskey'>"
    "  <arg name='device' type='o' direction='in'/>"
    "  <arg name='passkey' type='u' direction='out'/></method>"
    "<method name='DisplayPasskey'>"
    "  <arg name='device' type='o' direction='in'/>"
    "  <arg name='passkey' type='u' direction='in'/>"
    "  <arg name='entered' type='q' direction='in'/></method>"
    "<method name='RequestConfirmation'>"
    "  <arg name='device' type='o' direction='in'/>"
    "  <arg name='passkey' type='u' direction='in'/></method>"
    "<method name='RequestAuthorization'>"
    "  <arg name='device' type='o' direction='in'/></method>"
    "<method name='AuthorizeService'>"
    "  <arg name='device' type='o' direction='in'/>"
    "  <arg name='uuid' type='s' direction='in'/></method>"
    "<method name='Cancel'/>"
    "</interface></node>";

static void prop_set_bool(const char *path, const char *iface,
                          const char *prop, gboolean val) {
    GVariant *r = g_dbus_connection_call_sync(
        bus, "org.bluez", path, "org.freedesktop.DBus.Properties",
        "Set", g_variant_new("(ssv)", iface, prop,
                           g_variant_new_boolean(val)),
        NULL, G_DBUS_CALL_FLAGS_NONE, 3000, NULL, NULL);
    if (r) g_variant_unref(r);
}

static gboolean prop_bool(GVariant *props, const char *key) {
    GVariant *v = g_variant_lookup_value(props, key, NULL);
    if (!v) return FALSE;
    gboolean b = FALSE;
    if (g_variant_is_of_type(v, G_VARIANT_TYPE_VARIANT)) {
        GVariant *u = g_variant_get_variant(v);
        if (u) b = g_variant_get_boolean(u);
        if (u) g_variant_unref(u);
    } else {
        /* lookup_value already unwraps 'v' values on the dict — accept
         * the bare value too (observed: a{sv} lookup returns 's'/'b') */
        if (g_variant_is_of_type(v, G_VARIANT_TYPE_BOOLEAN))
            b = g_variant_get_boolean(v);
    }
    g_variant_unref(v);
    return b;
}

static void prop_str(GVariant *props, const char *key, char *out, size_t cap) {
    GVariant *v = g_variant_lookup_value(props, key, NULL);
    out[0] = 0;
    if (!v) return;
    if (g_variant_is_of_type(v, G_VARIANT_TYPE_VARIANT)) {
        GVariant *u = g_variant_get_variant(v);
        if (u) g_snprintf(out, cap, "%s", g_variant_get_string(u, NULL));
        if (u) g_variant_unref(u);
    } else if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING) ||
               g_variant_is_of_type(v, G_VARIANT_TYPE_OBJECT_PATH)) {
        g_snprintf(out, cap, "%s", g_variant_get_string(v, NULL));
    }
    g_variant_unref(v);
}

struct dev_info { char path[128]; char name[64]; char alias[64];
                  char addr[24]; gboolean paired, trusted, connected, resolved, blocked; };

/* our ble peripherals keep a recognisable identity even when the link
 * is not solicited and nothing was learned yet: the pico always
 * advertises "<agg>-pico" (older firmwares: "W66…") from the rpi-oui
 * range, the zero advertises "<agg>" on an rpi-oui adapter.  only
 * paired devices qualify for the unsolicited fallbacks — a never-bonded
 * foreign device is none of our business. */
static int is_pico_named(const char *nm, const char *al) {
    return (nm[0] && (g_str_has_suffix(nm, "-pico") || strstr(nm, "W66"))) ||
           (al[0] && g_str_has_suffix(al, "-pico"));
}

/* device scan.  identity order: the learned remote bdaddr first (a
 * name is only the advertised alias — an aggregator rename must not
 * look like a new device), then the wanted advertised name, then the
 * per-transport peripheral identity so an unsolicited device we
 * previously paired is still found and blocked. */
/* returns 1 on a single unambiguous match, 0 when absent, -1 when
 * several devices satisfy the heuristic — the caller must NOT
 * connect or pair in that case: picking one at random is how a
 * foreign raspberry pi gets bonded */
static int find_dev(const char *want_name, const char *want_addr,
                    int is_pico, struct dev_info *out) {
    GVariant *mo = g_dbus_connection_call_sync(
        bus, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager",
        "GetManagedObjects", NULL, NULL, G_DBUS_CALL_FLAGS_NONE,
        5000, NULL, NULL);
    if (!mo) return 0;
    GVariant *objs = g_variant_get_child_value(mo, 0);
    GVariantIter *it = g_variant_iter_new(objs);
    gchar *path; GVariant *ifaces;
    struct dev_info cand = {0};
    int found = 0, nmatch = 0;
    /* the peripheral advertises "<agg>-<transport>" — compose the
     * suffixed identity alongside the bare aggregator name (kept for
     * devices paired before the rename) */
    char want_full[64] = "";
    if (want_name && want_name[0])
        snprintf(want_full, sizeof(want_full), "%s-%s",
                 want_name, is_pico ? "bt-pico" : "bt-zero");
    while (g_variant_iter_next(it, "{&o@a{sa{sv}}}", &path, &ifaces)) {
        if (!strstr(path, "/hci0/")) { g_variant_unref(ifaces); continue; }
        GVariant *props = g_variant_lookup_value(ifaces, "org.bluez.Device1", NULL);
        if (props) {
            char nm[64] = "", al[64] = "", ad[24] = "";
            prop_str(props, "Name", nm, sizeof(nm));
            prop_str(props, "Alias", al, sizeof(al));
            prop_str(props, "Address", ad, sizeof(ad));
            int paired = prop_bool(props, "Paired");
            int match = 0, by_addr = 0;
            if (want_addr[0] && !strcasecmp(ad, want_addr)) {
                match = by_addr = 1;
            } else if (want_name && (!strcmp(nm, want_name) ||
                                     !strcmp(al, want_name) ||
                                     (want_full[0] &&
                                      (!strcmp(nm, want_full) ||
                                       !strcmp(al, want_full))))) {
                match = 1;
            } else if (is_pico &&
                       (is_pico_named(nm, al) ||
                        (paired && !strncmp(ad, "2C:CF:67", 8)))) {
                match = 1;
            } else if (!is_pico && paired && !strncmp(ad, RPI_OUI, 8) &&
                       !is_pico_named(nm, al)) {
                match = 1;
            }
            if (match) {
                nmatch++;
                snprintf(cand.path, sizeof(cand.path), "%s", path);
                snprintf(cand.name, sizeof(cand.name), "%s", nm);
                snprintf(cand.alias, sizeof(cand.alias), "%s", al);
                snprintf(cand.addr, sizeof(cand.addr), "%s", ad);
                cand.paired = prop_bool(props, "Paired");
                cand.trusted = prop_bool(props, "Trusted");
                cand.connected = prop_bool(props, "Connected");
                cand.resolved = prop_bool(props, "ServicesResolved");
                cand.blocked = prop_bool(props, "Blocked");
                found = 1;
                if (by_addr) {          /* identity beats name */
                    g_variant_unref(props);
                    g_variant_unref(ifaces);
                    nmatch = 1;         /* a mac match is never ambiguous */
                    break;
                }
            }
            g_variant_unref(props);
        }
        g_variant_unref(ifaces);
    }
    g_variant_iter_free(it);
    g_variant_unref(objs);
    g_variant_unref(mo);
    if (found && nmatch == 1) *out = cand;
    return nmatch > 1 ? -1 : found;
}

/* hogp health: a uhid device bound to this remote's bdaddr means the
 * attach completed (report map parsed, device created). connected +
 * resolved with no uhid means the attach silently failed — the link
 * looks alive but bluez drops every notification. dbus Notifying is
 * NOT usable here: it only tracks external dbus notify sessions,
 * hogp's internal subscriptions never set it */
static const char *uhid_devname(const char *remote_addr, char *out,
                                size_t out_sz) {
    if (!remote_addr[0]) return NULL;
    GDir *dir = g_dir_open("/sys/bus/hid/devices", 0, NULL);
    if (!dir) return NULL;
    const gchar *e;
    const char *found = NULL;
    while ((e = g_dir_read_name(dir))) {
        char p[300], buf[4096];
        snprintf(p, sizeof(p), "/sys/bus/hid/devices/%s/uevent", e);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        if (!n) continue;
        buf[n] = 0;
        char *u = strstr(buf, "\nHID_UNIQ=");
        if (!u && !strncmp(buf, "HID_UNIQ=", 9)) u = buf - 1;
        if (u) {
            u += 10;
            char uniq[32] = {0};
            sscanf(u, "%31[^\r\n]", uniq);
            if (!strcasecmp(uniq, remote_addr)) {
                snprintf(out, out_sz, "%s", e);
                found = out;
                break;
            }
        }
    }
    g_dir_close(dir);
    return found;
}
static int hid_streaming(const char *remote_addr) {
    char tmp[48];
    return uhid_devname(remote_addr, tmp, sizeof(tmp)) != NULL;
}

/* stream probe: uhid presence proves the attach RAN, not that it
 * completed — hogp can create the device yet never wire its report
 * callbacks, then every notification dies silently at hci0. the
 * peripherals heartbeat a benign consumer report every ~1s while
 * subscribed, so sustained hidraw silence past the attach window is
 * proof of a dead path rather than an idle user */
#define ATTACH_DEAD_MS 2000u   /* fresh attach: first heartbeat lands
                                * ~1s after resolved — 2s silent means
                                * hogp's notify wiring is dead */
#define STREAM_DEAD_MS 3000u   /* heartbeat period is ~1s — 3 missed
                                * beats is already a dead path */
#define STREAM_HEAL_MS 30000u
struct hidwatch {
    char addr[18];          /* remote bdaddr — empty = free slot */
    char uhid[48];          /* sysfs dev id, e.g. 0005:2E8A:6155.00ED */
    int fd;                 /* O_RDONLY|O_NONBLOCK /dev/hidrawN */
    int armed;              /* ServicesResolved seen — silence counts
                             * only once notify CAN flow */
    int rx_seen;            /* any bytes since armed — fresh attaches
                             * heal on the shorter ATTACH_DEAD window
                             * (hogp creates the uhid ~3s before CCC
                             * arming completes, so a grace that starts
                             * at device creation heals links whose
                             * notify path was about to come up) */
    int learned_dead;       /* this link's first attach is known dead —
                             * skip detection, bounce as soon as armed */
    int bounced;            /* preemptive bounce already fired this
                             * solicit cycle (reset at restoring) */
    int64_t last_rx;        /* ms of last byte seen (0 = never) */
    int64_t last_heal;      /* ms of last forced re-attach */
};
static struct hidwatch hw_v[8];

static struct hidwatch *hidwatch_get(const char *addr) {
    for (int i = 0; i < 8; i++)
        if (!strcmp(hw_v[i].addr, addr)) return &hw_v[i];
    for (int i = 0; i < 8; i++)
        if (!hw_v[i].addr[0]) {
            snprintf(hw_v[i].addr, sizeof(hw_v[i].addr), "%s", addr);
            hw_v[i].fd = -1;
            return &hw_v[i];
        }
    return NULL;
}

static void hidwatch_drop(struct hidwatch *w) {
    if (w->fd >= 0) close(w->fd);
    w->fd = -1;
    w->armed = 0;
    w->rx_seen = 0;
    w->uhid[0] = 0;
    w->last_rx = 0;
}

/* refresh the watch: re-scan the uhid, (re)open its hidraw node,
 * drain whatever reports arrived */
static void hidwatch_refresh(struct hidwatch *w, int64_t now) {
    char dev[48];
    if (!uhid_devname(w->addr, dev, sizeof(dev))) {
        hidwatch_drop(w);
        return;
    }
    if (strcmp(w->uhid, dev)) {
        hidwatch_drop(w);
        snprintf(w->uhid, sizeof(w->uhid), "%s", dev);
        w->last_rx = now;               /* attach grace window */
    }
    if (w->fd < 0) {
        char dp[300];
        snprintf(dp, sizeof(dp), "/sys/bus/hid/devices/%s/hidraw", w->uhid);
        GDir *d = g_dir_open(dp, 0, NULL);
        if (d) {
            const gchar *e = g_dir_read_name(d);
            if (e) {
                snprintf(dp, sizeof(dp), "/dev/%s", e);
                w->fd = open(dp, O_RDONLY | O_NONBLOCK);
            }
            g_dir_close(d);
        }
    }
    if (w->fd >= 0) {
        uint8_t buf[256];
        while (read(w->fd, buf, sizeof(buf)) > 0) {
            w->last_rx = now;
            w->rx_seen = 1;
        }
    }
}

static int radio_wedge;     /* a failed Connect/Pair is the just-in-time
                             * proof the initiator is wedged — recover
                             * immediately instead of ageing a timer */
static void call_noarg_to(const char *path, const char *method, int timeout_ms) {
    GError *err = NULL;
    GVariant *r = g_dbus_connection_call_sync(
        bus, "org.bluez", path, "org.bluez.Device1", method,
        NULL, NULL, G_DBUS_CALL_FLAGS_NONE, timeout_ms, NULL, &err);
    if (err) {
        g_printerr("pk-agent: %s %s failed: %s\n", method, path, err->message);
        if (!strcmp(method, "Connect") || !strcmp(method, "Pair"))
            radio_wedge = 1;
        g_clear_error(&err);
    }
    if (r) g_variant_unref(r);
}
/* Connect gets a short leash: a healthy le connect lands in <3s once
 * the peripheral advertises; when the hci initiator is wedged the call
 * hangs ~19s before abort-by-local, stalling the whole tick — timing
 * out at 8s trips the radio-wedge recovery that actually fixes it */
static void call_noarg(const char *path, const char *method) {
    call_noarg_to(path, method,
                  !strcmp(method, "Connect") ? 8000 : 30000);
}

static gboolean discovering;
static void discovery(gboolean on) {
    if (on == discovering) return;
    GVariant *r = g_dbus_connection_call_sync(
        bus, "org.bluez", ADAPTER_PATH, "org.bluez.Adapter1",
        on ? "StartDiscovery" : "StopDiscovery", NULL, NULL,
        G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL);
    if (r) {
        g_variant_unref(r);
        discovering = on;
        if (on) fprintf(stderr, "pk-agent: discovery on\n");
    }
}

struct strike { char path[128]; int n; };
static struct strike strike_v[16];
static int strike_n;

static int strike_get(const char *path) {
    for (int i = 0; i < strike_n; i++)
        if (!strcmp(strike_v[i].path, path)) return i;
    if (strike_n < 16) {
        snprintf(strike_v[strike_n].path, 128, "%s", path);
        strike_v[strike_n].n = 0;
        return strike_n++;
    }
    return -1;
}

static void strike_clear(const char *path) {
    for (int i = 0; i < strike_n; i++)
        if (!strcmp(strike_v[i].path, path)) {
            memmove(&strike_v[i], &strike_v[i + 1],
                    (strike_n - i - 1) * sizeof(*strike_v));
            strike_n--;
            return;
        }
}

/* ---------- per-transport link state machine ----------
 * the patchbay (zero's graph) is the only truth.  a solicited bt link
 * drives discover/pair/connect; a removed one means disconnect +
 * block — bluez' Blocked property IS the persistence archive: the
 * bond files stay put, the device cannot connect in either direction,
 * and restoring is a property write, never file surgery racing
 * bluetoothd's in-memory view. */
enum btl_state { BTL_IDLE, BTL_BLOCKED, BTL_RESTORING, BTL_PAIRING,
                 BTL_CONNECTING, BTL_CONNECTED, BTL_DISCONNECTING,
                 BTL_ERROR };
struct btlink {
    const char *transport;    /* graph transport name */
    const char *cap_key;      /* PKCAP1 field */
    enum btl_state st;
    char remote_addr[24];     /* learned remote identity (persisted) */
    char want_name[64];       /* advertised name while solicited */
    int  want;
    int  bonded;              /* Paired at last sight — for PKCAP1 */
    int  reconnect;           /* link dropped while wanted — the next
                             * Connect gets a preemptive hci0 cycle:
                             * reconnecting over a just-dropped link
                             * wedges this initiator systematically */
};
static struct btlink btl[] = {
    { "bt-zero", "btz", BTL_IDLE, "", "", 0, 0, 0 },
    { "bt-pico", "btp", BTL_IDLE, "", "", 0, 0, 0 },
};

static const char *btl_name(enum btl_state s) {
    static const char *const n[] = {
        "idle", "blocked", "restoring", "pairing",
        "connecting", "connected", "disconnecting", "error" };
    return n[s];
}

static void btl_set(struct btlink *l, enum btl_state s) {
    if (l->st == s) return;
    l->st = s;
    fprintf(stderr, "pk-agent: %s -> %s\n", l->transport, btl_name(s));
}

/* learned remote identities — 0600, atomic.  keys never leave
 * bluez' store; this only remembers which device entry we manage */
#define BTL_LEDGER "/var/lib/pi-keyboard/pk-agent.state"
static void ledger_save(void) {
    mkdir("/var/lib/pi-keyboard", 0700);
    FILE *f = fopen(BTL_LEDGER ".tmp", "w");
    if (!f) return;
    fchmod(fileno(f), 0600);
    for (int t = 0; t < 2; t++)
        fprintf(f, "%s\t%s\n", btl[t].transport, btl[t].remote_addr);
    for (int i = 0; i < 8; i++)
        if (hw_v[i].addr[0] && hw_v[i].learned_dead)
            fprintf(f, "dead\t%s\n", hw_v[i].addr);
    fclose(f);
    rename(BTL_LEDGER ".tmp", BTL_LEDGER);
}

static void ledger_load(void) {
    FILE *f = fopen(BTL_LEDGER, "r");
    if (!f) return;
    char tr[24], addr[24];
    while (fscanf(f, "%23s %23s", tr, addr) == 2) {
        if (!strcmp(tr, "dead")) {
            /* the learned-dead mark survives restarts so a link whose
             * first attach is always dead keeps the instant bounce */
            struct hidwatch *w = hidwatch_get(addr);
            if (w) w->learned_dead = 1;
            continue;
        }
        for (int t = 0; t < 2; t++)
            if (!strcmp(btl[t].transport, tr) && addr[0])
                snprintf(btl[t].remote_addr, sizeof(btl[t].remote_addr),
                         "%s", addr);
    }
    fclose(f);
}

/* ---------- usbip ---------- */
static char attached[8][64];
static int attached_n;
static int modprobed;

static void spawn_log(char **argv, const char *what) {
    GError *err = NULL;
    gchar *so = NULL, *se = NULL;
    gint rc = 0;
    if (!g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL,
                      &so, &se, &rc, &err) || rc != 0) {
        g_printerr("pk-agent: %s failed rc=%d %s%s\n", what, (int)rc,
                   se ? se : "", err ? err->message : "");
        g_clear_error(&err);
    }
    g_free(so); g_free(se);
}

/* ---------- adapter recovery ----------
 * one in-flight le attempt at a time across every link, then adapter
 * self-healing when nothing converges.  stage1 is a controller power
 * cycle; stage2 toggles the usb device's `authorized` — a full
 * re-enumeration, the exact equivalent of a physical replug, which is
 * the only fix for a dongle wedged hard enough to fail every
 * connection while still answering hci. */
static int64_t now_ms(void) {
    return g_get_monotonic_time() / 1000;
}

static int64_t connect_busy_until;
static char    connect_busy_path[128];
static int64_t radio_fail_since;          /* 0 = converged or idle */
static int64_t radio_recover_until;
static int     radio_stage;

static int write_str(const char *path, const char *val) {
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    fputs(val, f);
    return fclose(f);
}

static void adapter_power_cycle(void) {
    fprintf(stderr, "pk-agent: hci0 power cycle (radio recovery)\n");
    char *a[] = {"hciconfig", "hci0", "reset", NULL};
    spawn_log(a, "hciconfig hci0 reset");
    prop_set_bool(ADAPTER_PATH, "org.bluez.Adapter1", "Powered", FALSE);
    usleep(300000);
    prop_set_bool(ADAPTER_PATH, "org.bluez.Adapter1", "Powered", TRUE);
}

/* /sys/class/bluetooth/hci0/device → …/usbX/<dev>/<dev>:<if> — the
 * parent is the usb device whose `authorized` re-enumerates it. */
static int adapter_usb_replug(void) {
    char dev[PATH_MAX];
    if (!realpath("/sys/class/bluetooth/hci0/device", dev)) return -1;
    char *slash = strrchr(dev, '/');
    if (!slash || !strchr(slash, ':')) return -1;   /* not a usb if */
    *slash = 0;
    char auth[PATH_MAX + 16];
    snprintf(auth, sizeof(auth), "%s/authorized", dev);
    if (access(auth, W_OK) != 0) return -1;
    fprintf(stderr, "pk-agent: usb replug %s (radio recovery)\n", dev);
    if (write_str(auth, "0\n") != 0) return -1;
    sleep(2);
    return write_str(auth, "1\n");
}

static void radio_recover_tick(int any_wanted, int any_connected) {
    if (any_wanted && !any_connected) {
        if (!radio_fail_since) radio_fail_since = now_ms();
    } else {
        radio_fail_since = 0;
        radio_stage = 0;
        return;
    }
    int64_t now = now_ms();
    /* a failed Connect/Pair is the just-in-time proof the initiator is
     * wedged — recover at once; otherwise fall back to the timeout */
    if (!radio_wedge &&
        (now - radio_fail_since < RADIO_FAIL_MS || now < radio_recover_until))
        return;
    radio_wedge = 0;
    radio_fail_since = now;
    radio_recover_until = now + RADIO_RECOVER_MS;
    if (radio_stage++ == 0 || adapter_usb_replug() != 0)
        adapter_power_cycle();
    /* the dongle re-enumerates: every bluez path and strike record is
     * stale — next tick rebuilds from scratch */
    strike_n = 0;
    connect_busy_until = 0;
    connect_busy_path[0] = 0;
}

/* vhci port per exported device: {'usbip-vudc.0': '00'} */
static int usbip_port_of(const char *dev, char *port, size_t cap) {
    gchar *out = NULL;
    if (!g_spawn_command_line_sync(USBIP " port", &out, NULL, NULL, NULL))
        return 0;
    int found = 0;
    char cur[8] = "";
    for (char *l = strtok(out, "\n"); l; l = strtok(NULL, "\n")) {
        int p;
        if (sscanf(l, "Port %d:", &p) == 1)
            snprintf(cur, sizeof(cur), "%02d", p);
        char *u = strstr(l, "usbip://");
        if (u) {
            char *slash = strrchr(u, '/');
            if (slash && !strcmp(slash + 1, dev)) {
                snprintf(port, cap, "%s", cur);
                found = 1;
            }
        }
    }
    g_free(out);
    return found;
}

static int wg_healthy(void) {
    gchar *out = NULL;
    if (!g_spawn_command_line_sync("wg show pk0 latest-handshakes",
                                   &out, NULL, NULL, NULL))
        return 0;
    int ok = 0;
    for (char *l = strtok(out, "\n"); l; l = strtok(NULL, "\n")) {
        long ts = strtol(strchr(l, '\t') ? strchr(l, '\t') + 1 : l, NULL, 10);
        if (ts > 0) ok = 1;
    }
    g_free(out);
    return ok;
}

static void caps_report(void) {
    const char *host = cfg_get("wg_zero_ip"), *pcid = cfg_get("pc_id"),
               *secret = cfg_get("secret");
    if (!host[0] || !pcid[0] || !wg_healthy()) return;
    int i = access(USBIP, X_OK) == 0;
    int c = 0;
    FILE *f = fopen("/proc/modules", "r");
    if (f) {
        char b[256];
        while (fgets(b, sizeof(b), f))
            if (!strncmp(b, "vhci_hcd", 8)) { c = 1; break; }
        fclose(f);
    }
    int a = attached_n > 0;
    char fields[192], msg[256];
    snprintf(fields, sizeof(fields),
             "agent=pk;wg=1,1,1;usbipv=%d,%d,%d;usbipr=%d,%d,%d;"
             "btz=%s,%d;btp=%s,%d", i, c, a, i, c, a,
             btl_name(btl[0].st), btl[0].bonded,
             btl_name(btl[1].st), btl[1].bonded);
    snprintf(msg, sizeof(msg), "PKCAP1|%s|%s|%s", pcid, secret, fields);
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return;
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(7214);
    inet_pton(AF_INET, host, &sa.sin_addr);
    sendto(s, msg, strlen(msg), 0, (struct sockaddr *)&sa, sizeof(sa));
    close(s);
}

/* ---------- ticks ---------- */
static void bt_tick(const char *doc) {
    prop_set_bool(ADAPTER_PATH, "org.bluez.Adapter1", "Powered", TRUE);
    if (!doc) return;                    /* graph down — keep state, keep
                                          * the previous allowed set */
    /* rebuild solicited intents + the allowed set for the Agent1
     * callbacks (only currently-wanted pi-keyboard devices may get
     * pairing/auth confirmations) */
    allowed_n = 0;
    for (int t = 0; t < 2; t++) {
        struct btlink *l = &btl[t];
        l->want = 0;
        l->want_name[0] = 0;
        for (int i = 0; i < wanted_n; i++) {
            if (strcmp(wanted_v[i].transport, l->transport)) continue;
            if (!wanted_v[i].name[0]) continue;
            l->want = 1;
            snprintf(l->want_name, sizeof(l->want_name), "%s",
                     wanted_v[i].name);
            snprintf(allowed[allowed_n++ % 16], 64, "%s", l->want_name);
            /* the peripheral advertises "<agg>-<transport>" — the
             * Agent1 auto-confirm must know that identity too */
            snprintf(allowed[allowed_n++ % 16], 64, "%s-%s",
                     l->want_name, l->transport);
        }
    }
    int missing = 0, any_wanted = 0, any_connected = 0;
    for (int t = 0; t < 2; t++) {
        struct btlink *l = &btl[t];
        struct dev_info d = {0};
        if (l->want) any_wanted = 1;
        /* when unsolicited we only ever touch the device we previously
         * learned — never a foreign one */
        int have = find_dev(l->want ? l->want_name : NULL,
                            l->remote_addr,
                            !strcmp(l->transport, "bt-pico"), &d);
        if (have < 0) {
            /* several candidates fit the heuristic — connecting to
             * the wrong raspberry pi is worse than not connecting */
            fprintf(stderr, "pk-agent: %s ambiguous devices — "
                    "refusing to connect\n", l->transport);
            btl_set(l, BTL_ERROR);
            continue;
        }
        if (!have) {
            if (l->want) {
                missing = 1;
                discovery(TRUE);
                btl_set(l, BTL_PAIRING);
            } else {
                btl_set(l, BTL_IDLE);
                l->bonded = 0;
            }
            continue;
        }
        l->bonded = d.paired;
        if (d.addr[0] && strcasecmp(l->remote_addr, d.addr)) {
            snprintf(l->remote_addr, sizeof(l->remote_addr), "%s", d.addr);
            ledger_save();
        }
        if (!l->want) {
            /* not solicited: nothing may hold this link — disconnect,
             * then archive = Blocked (bond kept, reconnect refused) */
            if (l->st == BTL_CONNECTED || l->st == BTL_DISCONNECTING)
                l->reconnect = 1;   /* was up — next Connect precycles;
                                     * the remote may have already
                                     * dropped the link on un-solicit,
                                     * so key on our own state, not
                                     * d.connected */
            if (d.connected) {
                btl_set(l, BTL_DISCONNECTING);
                call_noarg(d.path, "Disconnect");
            }
            if (!d.blocked)
                prop_set_bool(d.path, "org.bluez.Device1", "Blocked", TRUE);
            btl_set(l, BTL_BLOCKED);
            continue;
        }
        /* solicited */
        if (d.blocked) {
            /* restore: the archived bond comes back without a new
             * pairing — the link keys were never touched */
            prop_set_bool(d.path, "org.bluez.Device1", "Blocked", FALSE);
            btl_set(l, BTL_RESTORING);
            struct hidwatch *hwr = hidwatch_get(d.addr);
            if (hwr) hwr->bounced = 0;   /* new solicit — the next
                                          * fresh attach may bounce */
            fprintf(stderr, "pk-agent: %s restoring %s\n",
                    l->transport, d.path);
            continue;
        }
        if (!d.paired) {
            missing = 1;
            discovery(TRUE);
            btl_set(l, BTL_PAIRING);
            int64_t now = now_ms();
            if (now < connect_busy_until) continue;   /* another link is
                        mid-attempt — pairing also needs an le link;
                        retry next tick instead of failing on a busy
                        initiator */
            snprintf(connect_busy_path, sizeof(connect_busy_path), "%s", d.path);
            connect_busy_until = now + CONNECT_SETTLE_MS;
            fprintf(stderr, "pk-agent: pairing %s (%s)\n",
                    d.path, l->want_name);
            call_noarg(d.path, "Pair");
            struct dev_info d2 = {0};
            if (find_dev(l->want_name, l->remote_addr,
                         !strcmp(l->transport, "bt-pico"), &d2) && d2.paired)
                fprintf(stderr, "pk-agent: paired %s\n", d.path);
            else {
                /* transient pair failure (page timeout, auth timeout):
                 * keep the device entry — removing it also drops the
                 * cached services and starts a discovery+remove loop
                 * that never converges. retry next tick. */
                fprintf(stderr, "pk-agent: pair failed — retry next tick\n");
                btl_set(l, BTL_ERROR);
            }
            continue;
        }
        if (!d.trusted) {
            prop_set_bool(d.path, "org.bluez.Device1", "Trusted", TRUE);
            fprintf(stderr, "pk-agent: trusted %s\n", d.path);
        }
        if (d.connected && d.resolved && hid_streaming(d.addr)) {
            strike_clear(d.path);
            if (!strcasecmp(connect_busy_path, d.path)) {
                connect_busy_until = 0;
                connect_busy_path[0] = 0;
            }
            any_connected = 1;
            btl_set(l, BTL_CONNECTED);
            /* stream probe: a uhid that stays silent past its grace
             * window means hogp attached without wiring the notify
             * path — force a fresh attach, rate-limited */
            struct hidwatch *hw = hidwatch_get(d.addr);
            if (hw) {
                int64_t now = now_ms();
                hidwatch_refresh(hw, now);
                if (!hw->armed) {
                    hw->armed = 1;
                    hw->rx_seen = 0;
                    hw->last_rx = now;   /* resolved just flipped —
                                          * heartbeat needs one period
                                          * before silence is proof */
                    if (hw->learned_dead && !hw->bounced &&
                        !hw->rx_seen &&
                        now - hw->last_heal > STREAM_HEAL_MS) {
                        fprintf(stderr, "pk-agent: %s fresh attach — "
                                "known-dead, preemptive re-attach\n",
                                l->transport);
                        hw->bounced = 1;
                        hw->last_heal = now;
                        hw->last_rx = now;
                        call_noarg(d.path, "Disconnect");
                    }
                }
                if (hw->last_rx &&
                    now - hw->last_rx >
                        (hw->rx_seen ? STREAM_DEAD_MS : ATTACH_DEAD_MS) &&
                    now - hw->last_heal > STREAM_HEAL_MS) {
                    fprintf(stderr, "pk-agent: %s attached but no "
                            "traffic (%llds silent) — fresh attach\n",
                            l->transport,
                            (long long)((now - hw->last_rx) / 1000));
                    if (!hw->rx_seen && !hw->learned_dead) {
                        hw->learned_dead = 1;
                        ledger_save();
                    }
                    hw->last_heal = now;
                    hw->last_rx = now;   /* grace for the re-attach */
                    hw->rx_seen = 0;
                    call_noarg(d.path, "Disconnect");
                }
            }
            continue;
        }
        /* solicited but never streaming: NEVER remove the device —
         * deleting our bond while the remote keeps its own produces a
         * permanent key mismatch each side then heals by re-pairing
         * destructively on the other side (bt-zero death spiral).
         * the recovery is: drop the link, let the next tick reconnect
         * fresh; a genuinely stale key is healed by a normal re-pair,
         * which overwrites the bond in place on both sides. */
        int si = strike_get(d.path);
        if (si >= 0 && ++strike_v[si].n >= STALE_STRIKES) {
            fprintf(stderr, "pk-agent: %s paired but never streams "
                    "(conn=%d res=%d, %d ticks) — reconnecting\n",
                    l->transport, d.connected, d.resolved, strike_v[si].n);
            strike_clear(d.path);
            btl_set(l, BTL_ERROR);
            if (d.connected) call_noarg(d.path, "Disconnect");
            continue;
        }
        if (!d.connected) {
            if (l->st == BTL_CONNECTED || l->st == BTL_DISCONNECTING)
                l->reconnect = 1;   /* just dropped — see btlink */
            struct hidwatch *hw = hidwatch_get(d.addr);
            if (hw) hidwatch_drop(hw);
            int64_t now = now_ms();
            if (now >= connect_busy_until) {
                snprintf(connect_busy_path, sizeof(connect_busy_path),
                         "%s", d.path);
                connect_busy_until = now + CONNECT_SETTLE_MS;
                if (l->reconnect) {
                    l->reconnect = 0;
                    adapter_power_cycle();
                }
                call_noarg(d.path, "Connect");  /* they dial us, but a
                                        nudge heals post-bounce links */
            }
            /* else an attempt is still settling inside bluetoothd —
             * hci0 initiates one le link at a time and a concurrent
             * Connect only returns InProgress, so wait it out */
        }
        btl_set(l, BTL_CONNECTING);
    }
    if (!missing) discovery(FALSE);
    radio_recover_tick(any_wanted, any_connected);
}

static void uv_tick(const char *doc) {
    if (!modprobed) {
        char *a[] = {"modprobe", "vhci_hcd", NULL};
        spawn_log(a, "modprobe vhci_hcd");
        modprobed = 1;
    }
    if (!doc) return;                    /* keep state on graph failure */
    /* USB/IP is pinned to the overlay — no LAN fallback. */
    const char *host = cfg_get("wg_zero_ip");
    if (!host[0] || !wg_healthy()) return;
    /* drop attaches the server forgot (unbind/reset) */
    char port[8];
    for (int i = attached_n - 1; i >= 0; i--)
        if (!usbip_port_of(attached[i], port, sizeof(port))) {
            memmove(&attached[i], &attached[i + 1],
                    (attached_n - i - 1) * sizeof(*attached));
            attached_n--;
        }
    for (int i = 0; i < wanted_n; i++) {
        if (strcmp(wanted_v[i].transport, "usbip-virt") &&
            strcmp(wanted_v[i].transport, "usbip-real")) continue;
        const char *dev, *flag, *pt;
        if (!strcmp(wanted_v[i].transport, "usbip-virt")) {
            dev = wanted_v[i].target[0] &&
                  strcmp(wanted_v[i].target, "any")
                  ? wanted_v[i].target : USBIP_DEF_DEV;
            pt = cfg_get("usbip_port")[0] ? cfg_get("usbip_port")
                                          : USBIP_DEF_PORT;
            flag = "-d";
        } else {
            if (!wanted_v[i].target[0] ||
                !strcmp(wanted_v[i].target, "any")) continue;
            dev = wanted_v[i].target;
            pt = cfg_get("usbip_real_port")[0] ? cfg_get("usbip_real_port")
                                               : "3240";
            flag = "-b";
        }
        int have = 0;
        for (int j = 0; j < attached_n; j++)
            if (!strcmp(attached[j], dev)) have = 1;
        if (have) continue;
        if (usbip_port_of(dev, port, sizeof(port))) {   /* already attached */
            snprintf(attached[attached_n++ % 8], 64, "%s", dev);
            continue;
        }
        char *a[] = {USBIP, "--tcp-port", (char *)pt, "attach", "-r",
                     (char *)host, (char *)flag, (char *)dev, NULL};
        gchar *se = NULL;
        gint rc = 0;
        if (g_spawn_sync(NULL, a, NULL, 0, NULL, NULL, NULL, &se, &rc, NULL)
            && rc == 0) {
            snprintf(attached[attached_n++ % 8], 64, "%s", dev);
            fprintf(stderr, "pk-agent: usbip attached %s (:%s)\n", dev, pt);
        } else {
            char *m[] = {"modprobe", "vhci_hcd", NULL};
            spawn_log(m, "modprobe vhci_hcd (retry)");
            g_printerr("pk-agent: usbip attach %s failed: %s\n",
                       dev, se ? se : "?");
        }
        g_free(se);
    }
    for (int i = attached_n - 1; i >= 0; i--) {
        int want = 0;
        for (int j = 0; j < wanted_n; j++)
            if ((strstr(wanted_v[j].transport, "usbip")) &&
                !strcmp(wanted_v[j].target[0] &&
                        strcmp(wanted_v[j].target, "any")
                        ? wanted_v[j].target : USBIP_DEF_DEV,
                        attached[i])) want = 1;
        if (want) continue;
        if (usbip_port_of(attached[i], port, sizeof(port))) {
            char *a[] = {USBIP, "detach", "-p", port, NULL};
            spawn_log(a, "usbip detach");
            fprintf(stderr, "pk-agent: usbip detached %s (port %s)\n",
                    attached[i], port);
        }
        memmove(&attached[i], &attached[i + 1],
                (attached_n - i - 1) * sizeof(*attached));
        attached_n--;
    }
}

static gboolean tick(gpointer ud) {
    (void)ud;
    conf_load();
    char *doc = graph_fetch();
    if (doc) graph_wanted(doc);          /* doc==NULL → keep state:
                                          * wanted_v stays stale, ticks
                                          * early-return on !doc */
    bt_tick(doc);
    uv_tick(doc);
    caps_report();
    g_free(doc);
    return G_SOURCE_CONTINUE;
}

int main(void) {
    GMainLoop *loop;
    bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
    if (!bus) { g_printerr("pk-agent: no system bus\n"); return 1; }
    GDBusNodeInfo *ni = g_dbus_node_info_new_for_xml(AGENT_XML, NULL);
    static const GDBusInterfaceVTable vt = { agent_call, NULL, NULL, {0} };
    guint rid = g_dbus_connection_register_object(
        bus, AGENT_PATH, ni->interfaces[0], &vt, NULL, NULL, NULL);
    if (!rid) { g_printerr("pk-agent: agent object failed\n"); return 1; }
    GVariant *r = g_dbus_connection_call_sync(
        bus, "org.bluez", "/org/bluez", "org.bluez.AgentManager1",
        "RegisterAgent", g_variant_new("(os)", AGENT_PATH, "NoInputNoOutput"),
        NULL, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL);
    if (r) g_variant_unref(r);
    r = g_dbus_connection_call_sync(
        bus, "org.bluez", "/org/bluez", "org.bluez.AgentManager1",
        "RequestDefaultAgent", g_variant_new("(o)", AGENT_PATH),
        NULL, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL);
    if (r) g_variant_unref(r);
    ledger_load();
    g_timeout_add(POLL_MS, tick, NULL);
    tick(NULL);
    g_printerr("pk-agent: in service\n");
    loop = g_main_loop_new(NULL, FALSE);
    g_main_loop_run(loop);
    return 0;
}
