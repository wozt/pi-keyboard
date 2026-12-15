/* pi-keyboard-companion — GTK3 companion app for the target PC.
 *
 * - reads the pkrecv receiver status (/run/pi-keyboard-recv/status)
 * - controls the local systemd service
 * - discovers Zeros on the lan (udp/7213 broadcast)
 * - controls multi-PC routing via the Zero's verified HTTPS api (same api as the
 *   web site — a single control path, no parallel protocol)
 * - persistent id of this pc (machine-id), proposed as pc id
 *
 * the app runs unprivileged; systemctl actions depend on the user's
 * permissions and show the real error otherwise — never
 * fake success. closing the window does not stop reception:
 * pkrecv is an independent systemd service.
 *
 * privacy: no keystroke is visible or logged here —
 * the status file only holds counters.
 */
#include <gtk/gtk.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <unistd.h>

static gboolean autostart_enabled(void);
static void on_autostart_toggled(GtkToggleButton *tb, gpointer ud);
static void tray_setup(GtkWidget *win);
#ifdef HAVE_APPINDICATOR
#include <libayatana-appindicator/app-indicator.h>
#endif
#include <arpa/inet.h>
#include <dirent.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define STATUS_PATH "/run/pi-keyboard-recv/status"
#define CONF_PATH ".config/pi-keyboard-companion.conf"
#define COMPANION_VER "0.3.0"

typedef struct {
    GtkWidget *lb_state, *lb_packets, *lb_quality, *lb_emitter, *lb_age, *lb_dup;
    GtkWidget *bt_start, *bt_stop, *bt_restart;
    GtkWidget *entry_host, *entry_pass;
    GtkWidget *lb_disc;
    GtkWidget *pcs_box;
    GtkWidget *lb_route;
    GtkWidget *bt_single, *bt_broadcast;
    GtkWidget *lb_identity;
    GtkWidget *statusbar;
} ui_t;

static char *read_key(const char *path, const char *key, char *out, size_t cap) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    char line[256];
    size_t klen = strlen(key);
    out[0] = 0;
    while (fgets(line, sizeof(line), f)) {
        if (!strncmp(line, key, klen) && line[klen] == '=') {
            snprintf(out, cap, "%s", line + klen + 1);
            out[strcspn(out, "\n")] = 0;
            break;
        }
    }
    fclose(f);
    return out;
}

/* ---------- configuration persistante simple ---------- */

static void conf_path(char *out, size_t cap) {
    snprintf(out, cap, "%s/%s", getenv("HOME") ? getenv("HOME") : "/tmp", CONF_PATH);
}

static void conf_save(ui_t *ui) {
    char path[512];
    conf_path(path, sizeof(path));
    char dir[512];
    snprintf(dir, sizeof(dir), "%s/.config", getenv("HOME") ? getenv("HOME") : "/tmp");
    mkdir(dir, 0755);
    /* Preserve provisioning fields before truncating the file. */
    char pcid[128] = {0}, secret[128] = {0}, wgip[128] = {0}, ca[256] = {0};
    read_key(path, "pc_id", pcid, sizeof(pcid));
    read_key(path, "secret", secret, sizeof(secret));
    read_key(path, "wg_zero_ip", wgip, sizeof(wgip));
    read_key(path, "tls_ca", ca, sizeof(ca));
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "host=%s\n", gtk_entry_get_text(GTK_ENTRY(ui->entry_host)));
    fprintf(f, "pass=%s\n", gtk_entry_get_text(GTK_ENTRY(ui->entry_pass)));
    if (pcid[0]) fprintf(f, "pc_id=%s\n", pcid);
    if (secret[0]) fprintf(f, "secret=%s\n", secret);
    if (wgip[0]) fprintf(f, "wg_zero_ip=%s\n", wgip);
    if (ca[0]) fprintf(f, "tls_ca=%s\n", ca);
    fclose(f);
}

static void conf_load(ui_t *ui) {
    char path[512], val[128];
    conf_path(path, sizeof(path));
    if (read_key(path, "host", val, sizeof(val)) && val[0])
        gtk_entry_set_text(GTK_ENTRY(ui->entry_host), val);
    if (read_key(path, "pass", val, sizeof(val)) && val[0])
        gtk_entry_set_text(GTK_ENTRY(ui->entry_pass), val);
}

/* ---------- PKCAP1 capability reporting ----------
 * every CAPS_PERIOD the companion probes local facts (pkrecv, usbip,
 * bluetooth, pico usb) and announces them to the zero on udp/7214:
 *   PKCAP1|<pc_id>|<secret>|<k=v;k=v;…>
 * the pc_id + secret come from the conf file — written when the pc is
 * paired via the machines tab (PCSECRET shown there, copy it here). */
#define CAPS_PORT 7214
#define CAPS_PERIOD_MS 5000

static gboolean caps_detect_pico(void) {
    /* real usb identity: vid 1209 (pid.codes) + pid 0001, same check the
     * zero-side probe runs — never inferred from names or network */
    const char *base = "/sys/bus/usb/devices";
    DIR *d = opendir(base);
    if (!d) return FALSE;
    struct dirent *de;
    gboolean found = FALSE;
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.') continue;
        char p[512], vid[8] = {0}, pid[8] = {0};
        snprintf(p, sizeof(p), "%s/%s/idVendor", base, de->d_name);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        if (!fgets(vid, sizeof(vid), f)) { fclose(f); continue; }
        fclose(f);
        snprintf(p, sizeof(p), "%s/%s/idProduct", base, de->d_name);
        f = fopen(p, "r");
        if (!f) continue;
        if (!fgets(pid, sizeof(pid), f)) { fclose(f); continue; }
        fclose(f);
        if (!strncmp(vid, "1209", 4) && !strncmp(pid, "0001", 4)) {
            found = TRUE;
            break;
        }
    }
    closedir(d);
    return found;
}

static gboolean sys_probe(const char *sh, char *out, size_t cap) {
    FILE *f = popen(sh, "r");
    if (!f) return FALSE;
    if (!fgets(out, cap, f)) out[0] = 0;
    out[strcspn(out, "\n")] = 0;
    return pclose(f) == 0;
}

static gboolean caps_tick(gpointer data) {
    (void)data;
    char path[512], host[128] = {0}, pcid[64] = {0}, secret[80] = {0};
    conf_path(path, sizeof(path));
    read_key(path, "wg_zero_ip", host, sizeof(host));
    read_key(path, "pc_id", pcid, sizeof(pcid));
    read_key(path, "secret", secret, sizeof(secret));
    if (!host[0] || !pcid[0]) return TRUE;   /* no secure peer — do not leak caps */

    char fields[700], tmp[128], *p = fields;
    p += sprintf(p, "comp=%s", COMPANION_VER);
    char mid[80] = {0};
    FILE *f = fopen("/etc/machine-id", "r");
    if (f) { if (!fgets(mid, sizeof(mid), f)) mid[0] = 0; fclose(f); }
    mid[strcspn(mid, "\n")] = 0;
    p += sprintf(p, ";mid=%.39s", mid);
    if (sys_probe(". /etc/os-release; echo $ID-$VERSION_ID", tmp, sizeof(tmp)))
        p += sprintf(p, ";os=%.47s", tmp);
    if (sys_probe("uname -m", tmp, sizeof(tmp)))
        p += sprintf(p, ";arch=%.15s", tmp);
    p += sprintf(p, ";pico=%d", caps_detect_pico() ? 1 : 0);
    /* udp: pkrecv installed (binary) / configured (unit) / active */
    int u_i = sys_probe("command -v pkrecv >/dev/null && echo 1 || echo 0", tmp, sizeof(tmp)) && tmp[0] == '1';
    int u_c = sys_probe("systemctl cat pkrecv >/dev/null 2>&1 && echo 1 || echo 0", tmp, sizeof(tmp)) && tmp[0] == '1';
    int u_a = sys_probe("systemctl is-active --quiet pkrecv && echo 1 || echo 0", tmp, sizeof(tmp)) && tmp[0] == '1';
    char wg[32] = {0};
    int wg_a = sys_probe("wg show pk0 latest-handshakes 2>/dev/null | awk '$2 > 0 {print 1; exit}'", wg, sizeof(wg)) && wg[0] == '1';
    int wg_i = sys_probe("command -v wg >/dev/null && echo 1 || echo 0", tmp, sizeof(tmp)) && tmp[0] == '1';
    int wg_c = sys_probe("ip link show pk0 >/dev/null 2>&1 && echo 1 || echo 0", tmp, sizeof(tmp)) && tmp[0] == '1';
    if (!wg_a) return TRUE;          /* never send PKCAP outside a live tunnel */
    p += sprintf(p, ";udp=%d,%d,%d;wg=%d,%d,%d", u_i, u_c, u_a, wg_i, wg_c, wg_a);
    int v_i = sys_probe("test -x /usr/sbin/usbip || command -v usbip >/dev/null; echo $?", tmp, sizeof(tmp)) && tmp[0] == '0';
    int v_c = sys_probe("lsmod | grep -q '^vhci_hcd' && echo 1 || echo 0", tmp, sizeof(tmp)) && tmp[0] == '1';
    p += sprintf(p, ";usbipv=%d,%d,0;usbipr=%d,0,0", v_i, v_c, v_i);
    int b_i = sys_probe("hciconfig 2>/dev/null | grep -q '^hci' && echo 1 || echo 0", tmp, sizeof(tmp)) && tmp[0] == '1';
    int b_a = sys_probe("bluetoothctl show 2>/dev/null | grep -q 'Powered: yes' && echo 1 || echo 0", tmp, sizeof(tmp)) && tmp[0] == '1';
    p += sprintf(p, ";bt=%d,%d,0", b_i, b_a);

    char msg[900];
    int n = snprintf(msg, sizeof(msg), "PKCAP1|%s|%s|%s", pcid, secret, fields);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return TRUE;
    struct sockaddr_in sin = {0};
    sin.sin_family = AF_INET;
    sin.sin_port = htons(CAPS_PORT);
    struct hostent *he = gethostbyname(host);
    if (he) {
        memcpy(&sin.sin_addr, he->h_addr_list[0], (size_t)he->h_length);
        sendto(fd, msg, (size_t)n, 0, (struct sockaddr *)&sin, sizeof(sin));
    }
    close(fd);
    return TRUE;
}

/* ---------- bluetooth auto-pair (swift-pair style) ---------- */

static int http_req(const char *host, const char *method, const char *path,
                    const char *token, const char *body, char *out, size_t cap);
extern char g_token[];

/* while the zero arms a bt link toward this pc it advertises as the
 * feeding aggregator's name, powered + pairable, and dials our mac
 * every few seconds like a real keyboard reconnecting. this module
 * covers the host half of the first pairing — fully automatic:
 *  - a NoInputNoOutput agent auto-accepts the ssp confirmation in
 *    both directions (no dialog, no click)
 *  - the zero's graph tells us a bt link is "connecting" for our
 *    pc_id → bounded discovery → Pair + Trusted
 * after that the zero's own outbound dial brings the hid channels up
 * on every solicitation — the host never has to do anything again. */
#define BT_AGENT_PATH "/org/pikeyboard/agent"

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

static GDBusConnection *bt_bus;
static GDBusNodeInfo *bt_agent_info;
static guint bt_agent_regid;
static gboolean bt_agent_default;
static gboolean bt_discovering;

static void bt_agent_call(GDBusConnection *c, const gchar *sender,
                          const gchar *path, const gchar *iface,
                          const gchar *method, GVariant *params,
                          GDBusMethodInvocation *inv, gpointer ud) {
    (void)c; (void)sender; (void)path; (void)iface; (void)ud;
    /* NoInputNoOutput: confirmations and authorizations return empty
     * — i.e. accepted; pin/passkey fall back to the usual defaults */
    if (!strcmp(method, "RequestPinCode"))
        g_dbus_method_invocation_return_value(inv, g_variant_new("(s)", "0000"));
    else if (!strcmp(method, "RequestPasskey"))
        g_dbus_method_invocation_return_value(inv, g_variant_new("(u)", 0));
    else
        g_dbus_method_invocation_return_value(inv, NULL);
    (void)params;
}

static gboolean bt_ensure_agent(void) {
    if (!bt_bus) {
        bt_bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
        if (!bt_bus) return FALSE;
    }
    if (!bt_agent_info)
        bt_agent_info = g_dbus_node_info_new_for_xml(AGENT_XML, NULL);
    if (!bt_agent_regid && bt_agent_info) {
        static const GDBusInterfaceVTable vt = { bt_agent_call, NULL, NULL, {0} };
        GError *err = NULL;
        bt_agent_regid = g_dbus_connection_register_object(
            bt_bus, BT_AGENT_PATH, bt_agent_info->interfaces[0], &vt,
            NULL, NULL, &err);
        if (!bt_agent_regid) {
            g_clear_error(&err);
            return FALSE;
        }
    }
    if (!bt_agent_default) {
        GVariant *r = g_dbus_connection_call_sync(
            bt_bus, "org.bluez", "/org/bluez", "org.bluez.AgentManager1",
            "RegisterAgent",
            g_variant_new("(os)", BT_AGENT_PATH, "NoInputNoOutput"),
            NULL, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL);
        if (r) {
            g_variant_unref(r);
            r = g_dbus_connection_call_sync(
                bt_bus, "org.bluez", "/org/bluez", "org.bluez.AgentManager1",
                "RequestDefaultAgent", g_variant_new("(o)", BT_AGENT_PATH),
                NULL, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL);
            if (r) { g_variant_unref(r); bt_agent_default = TRUE; }
        }
    }
    return bt_agent_default;
}

/* naive extraction inside an object substring — same trick as json_str
 * but bounded to one json object copied out of the graph document */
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

/* copies the {…} object enclosing pos into dst */
static int graph_obj_at(const char *doc, const char *pos, char *dst, size_t cap) {
    const char *a = pos;
    while (a > doc && *a != '{') a--;
    const char *b = pos;
    int depth = 0;
    for (const char *q = a; *q; q++) {
        if (*q == '{') depth++;
        else if (*q == '}' && --depth == 0) { b = q; break; }
    }
    if (b <= a) return 0;
    size_t n = (size_t)(b - a + 1);
    if (n >= cap) return 0;
    memcpy(dst, a, n); dst[n] = 0;
    return 1;
}

/* what the zero wants from us: scans the graph for a bt link on our
 * pc that is solicited (connecting) and resolves the advertised
 * alias from the feeding aggregator's name */
static int bt_wanted(char *adv_name, size_t cap) {
    adv_name[0] = 0;
    char path[512], host[128] = {0}, pcid[64] = {0}, pass[128] = {0};
    conf_path(path, sizeof(path));
    read_key(path, "host", host, sizeof(host));
    read_key(path, "pc_id", pcid, sizeof(pcid));
    read_key(path, "pass", pass, sizeof(pass));
    const char *tok = g_token[0] ? g_token : pass;
    if (!host[0] || !pcid[0]) return 0;
    char *out = malloc(131072);
    if (!out) return 0;
    int want = 0;
    if (http_req(host, "GET", "/api/graph", tok, NULL, out, 131072) == 0) {
        for (const char *p = out; (p = strstr(p, "\"transport\":\"bt-zero\"")); p++) {
            char obj[1024], pc[64] = "", st[32] = "", src[80] = "";
            if (!graph_obj_at(out, p, obj, sizeof(obj))) continue;
            obj_str(obj, "pc", pc, sizeof(pc));
            obj_str(obj, "status", st, sizeof(st));
            obj_str(obj, "src", src, sizeof(src));
            if (strcmp(pc, pcid) ||
                (strcmp(st, "connecting") && strcmp(st, "active"))) continue;
            want = 1;
            /* advertised alias = the source aggregator's display name */
            char pat[128];
            snprintf(pat, sizeof(pat), "\"id\":\"%s\"", src);
            const char *ag = strstr(out, "\"aggregators\":[");
            const char *hit = ag ? strstr(ag, pat) : NULL;
            if (hit) {
                char aobj[512];
                if (graph_obj_at(out, hit, aobj, sizeof(aobj)))
                    obj_str(aobj, "name", adv_name, cap);
            }
            break;
        }
    }
    free(out);
    return want;
}

static GVariant *bt_call(const char *path, const char *iface,
                         const char *method, GVariant *args, int timeout) {
    return g_dbus_connection_call_sync(
        bt_bus, "org.bluez", path, iface, method, args, NULL,
        G_DBUS_CALL_FLAGS_NONE, timeout, NULL, NULL);
}

static void bt_stop_discovery(void) {
    if (!bt_discovering) return;
    GVariant *r = bt_call("/org/bluez/hci0", "org.bluez.Adapter1",
                          "StopDiscovery", NULL, 5000);
    if (r) g_variant_unref(r);
    bt_discovering = FALSE;
}

static gboolean bt_tick(gpointer ud) {
    (void)ud;
    if (!bt_ensure_agent()) return G_SOURCE_CONTINUE;

    char want_name[96];
    int want = bt_wanted(want_name, sizeof(want_name));
    if (!want) { bt_stop_discovery(); return G_SOURCE_CONTINUE; }

    /* look for the zero among known devices: advertised alias matches
     * the feeding aggregator's name, else fall back to the rpi oui */
    GVariant *mo = bt_call("/", "org.freedesktop.DBus.ObjectManager",
                           "GetManagedObjects", NULL, 5000);
    if (!mo) return G_SOURCE_CONTINUE;
    GVariantIter *paths;
    const gchar *dpath;
    GVariant *ifaces;
    char found[128] = "";
    gboolean paired = FALSE, trusted = FALSE;
    g_variant_get(mo, "(a{oa{sa{sv}}})", &paths);
    while (!found[0] && g_variant_iter_next(paths, "{o@a{sa{sv}}}", &dpath, &ifaces)) {
        if (!strstr(dpath, "/org/bluez/hci0/dev_")) { g_variant_unref(ifaces); continue; }
        GVariantIter *ii;
        const gchar *iname;
        GVariant *props;
        g_variant_get(ifaces, "a{sa{sv}}", &ii);
        while (g_variant_iter_next(ii, "{s@a{sv}}", &iname, &props)) {
            if (strcmp(iname, "org.bluez.Device1")) { g_variant_unref(props); continue; }
            const gchar *addr = NULL, *name = NULL, *alias = NULL;
            g_variant_lookup(props, "Address", "&s", &addr);
            g_variant_lookup(props, "Name", "&s", &name);
            g_variant_lookup(props, "Alias", "&s", &alias);
            g_variant_lookup(props, "Paired", "b", &paired);
            g_variant_lookup(props, "Trusted", "b", &trusted);
            gboolean nm = want_name[0] &&
                ((name && !strcmp(name, want_name)) ||
                 (alias && !strcmp(alias, want_name)));
            gboolean oui = addr && !strncmp(addr, "B8:27:EB", 8);
            if (nm || oui) snprintf(found, sizeof(found), "%s", dpath);
            g_variant_unref(props);
        }
        g_variant_iter_free(ii);
        g_variant_unref(ifaces);
    }
    g_variant_iter_free(paths);
    g_variant_unref(mo);

    if (found[0]) {
        if (!paired) {
            fprintf(stderr, "bt-pair: pairing %s (%s)\n", found, want_name);
            GVariant *r = bt_call(found, "org.bluez.Device1", "Pair",
                                  NULL, 25000);
            if (r) { g_variant_unref(r); fprintf(stderr, "bt-pair: paired %s\n", found); }
            else {
                /* stale host-side key vs a reborn zero — forget and let
                 * the next tick rediscover + pair cleanly */
                fprintf(stderr, "bt-pair: pair failed on %s — removing\n", found);
                GVariant *rr = bt_call("/org/bluez/hci0", "org.bluez.Adapter1",
                                       "RemoveDevice",
                                       g_variant_new("(o)", found), 5000);
                if (rr) g_variant_unref(rr);
            }
        } else if (!trusted) {
            GVariant *r = bt_call(found, "org.freedesktop.DBus.Properties",
                                  "Set",
                                  g_variant_new("(ssv)", "org.bluez.Device1",
                                                "Trusted",
                                                g_variant_new_boolean(TRUE)),
                                  5000);
            if (r) { g_variant_unref(r); fprintf(stderr, "bt-pair: trusted %s\n", found); }
        }
        /* paired + trusted → the zero dials us itself every few
         * seconds; nothing else to do here */
        bt_stop_discovery();
    } else if (!bt_discovering) {
        GVariant *r = bt_call("/org/bluez/hci0", "org.bluez.Adapter1",
                              "StartDiscovery", NULL, 5000);
        if (r) { g_variant_unref(r); bt_discovering = TRUE;
                 fprintf(stderr, "bt-pair: discovery on (%s)\n", want_name); }
    }
    return G_SOURCE_CONTINUE;
}

/* ---------- minimal HTTPS client to the zero's api ----------
 * The local CA is mandatory.  There is intentionally no HTTP fallback and
 * no certificate-validation bypass. */
static int http_req(const char *host, const char *method, const char *path,
                    const char *token, const char *body, char *out, size_t cap) {
    char conf[512], ca[512] = {0};
    conf_path(conf, sizeof(conf));
    read_key(conf, "tls_ca", ca, sizeof(ca));
    if (!ca[0]) snprintf(ca, sizeof(ca), "%s", "/etc/pi-keyboard/ca.crt");
    if (!ca[0] || !g_file_test(ca, G_FILE_TEST_IS_REGULAR)) return -1;
    GError *err = NULL;
    GSocketClient *client = g_socket_client_new();
    g_socket_client_set_timeout(client, 3);
    GSocketConnection *raw = g_socket_client_connect_to_host(client, host, 8443,
                                                               NULL, &err);
    if (!raw) { g_clear_error(&err); g_object_unref(client); return -1; }
    GSocketConnectable *identity = G_SOCKET_CONNECTABLE(g_network_address_new(host, 8443));
    GTlsClientConnection *tls = G_TLS_CLIENT_CONNECTION(
        g_tls_client_connection_new(G_IO_STREAM(raw), identity, &err));
    g_object_unref(identity);
    g_object_unref(raw);
    if (!tls) { g_clear_error(&err); g_object_unref(client); return -1; }
    GTlsDatabase *db = g_tls_file_database_new(ca, &err);
    if (!db) { g_clear_error(&err); g_object_unref(tls); g_object_unref(client); return -1; }
    g_tls_connection_set_database(G_TLS_CONNECTION(tls), db);
    g_object_unref(db);
    if (!g_tls_connection_handshake(G_TLS_CONNECTION(tls), NULL, &err)) {
        g_clear_error(&err); g_object_unref(tls); g_object_unref(client); return -1;
    }
    char req[2048];
    int blen = body ? (int)strlen(body) : 0;
    int n = snprintf(req, sizeof(req),
                     "%s %s HTTP/1.0\r\nHost: %s\r\n%s%s%s%sContent-Length: %d\r\n\r\n%s",
                     method, path, host,
                     token && token[0] ? "Authorization: Bearer " : "",
                     token && token[0] ? token : "",
                     token && token[0] ? "\r\n" : "",
                     blen ? "Content-Type: application/json\r\n" : "",
                     blen, body ? body : "");
    gsize written = 0;
    if (!g_output_stream_write_all(g_io_stream_get_output_stream(G_IO_STREAM(tls)),
                                   req, (gsize)n, &written, NULL, &err)) {
        g_clear_error(&err); g_object_unref(tls); g_object_unref(client); return -1;
    }
    /* response: skip headers, keep the body */
    size_t total = 0;
    static char buf[131072];
    for (;;) {
        gssize r = g_input_stream_read(g_io_stream_get_input_stream(G_IO_STREAM(tls)),
                                        buf + total, sizeof(buf) - 1 - total,
                                        NULL, &err);
        if (r <= 0) break;
        total += (size_t)r;
        if (total >= sizeof(buf) - 1) break;
    }
    g_clear_error(&err);
    g_io_stream_close(G_IO_STREAM(tls), NULL, NULL);
    g_object_unref(tls);
    g_object_unref(client);
    buf[total] = 0;
    char *sep = strstr(buf, "\r\n\r\n");
    if (!sep) return -1;
    snprintf(out, cap, "%s", sep + 4);
    return 0;
}

/* naive extraction of a json string field — enough for the pkweb api */
static int json_str(const char *json, const char *key, char *out, size_t cap) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p += strlen(pat);
    size_t n = 0;
    while (*p && *p != '"' && n + 1 < cap) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') { out[n++] = '\n'; p++; continue; }
        }
        out[n++] = *p++;
    }
    out[n] = 0;
    return 1;
}

static void set_state_markup(GtkWidget *w, gboolean ok, const char *text);

/* ---------- service pkrecv local ---------- */

static void service_state(char *out, size_t cap) {
    FILE *p = popen("systemctl is-active pkrecv 2>/dev/null", "r");
    if (!p) { snprintf(out, cap, "inconnu"); return; }
    if (!fgets(out, (int)cap, p)) snprintf(out, cap, "inconnu");
    out[strcspn(out, "\n")] = 0;
    pclose(p);
}

static gboolean refresh(gpointer data) {
    ui_t *ui = data;
    char val[128], state[64], buf[512];
    service_state(state, sizeof(state));
    snprintf(buf, sizeof(buf), "%s", state);
    set_state_markup(ui->lb_state, !strcmp(state, "active"), buf);

    if (!read_key(STATUS_PATH, "packets", val, sizeof(val))) {
        set_state_markup(ui->lb_packets, FALSE, "no status — receiver stopped");
        gtk_label_set_text(GTK_LABEL(ui->lb_quality), "—");
        gtk_label_set_text(GTK_LABEL(ui->lb_emitter), "—");
        gtk_label_set_text(GTK_LABEL(ui->lb_age), "—");
        return G_SOURCE_CONTINUE;
    }
    char gaps[64], reordered[64], stale[64], dup[64], sessions[64], emitters[64];
    read_key(STATUS_PATH, "gaps", gaps, sizeof(gaps));
    read_key(STATUS_PATH, "reordered", reordered, sizeof(reordered));
    read_key(STATUS_PATH, "stale", stale, sizeof(stale));
    read_key(STATUS_PATH, "duplicates", dup, sizeof(dup));
    read_key(STATUS_PATH, "sessions", sessions, sizeof(sessions));
    read_key(STATUS_PATH, "emitters", emitters, sizeof(emitters));
    snprintf(buf, sizeof(buf), "<b>%s</b> packets · %s sessions · %s emitters", val, sessions, emitters);
    gtk_label_set_markup(GTK_LABEL(ui->lb_packets), buf);
    {
        long g = atol(gaps);
        const char *col = g == 0 ? "#4ecb8d" : "#e0a64e";
        snprintf(buf, sizeof(buf),
                 "<span foreground='%s'>%s gaps</span> · %s reordered · %s duplicates dropped · %s stale",
                 col, gaps, reordered, dup, stale);
        gtk_label_set_markup(GTK_LABEL(ui->lb_quality), buf);
    }
    char em[64], gen[64];
    read_key(STATUS_PATH, "emitter", em, sizeof(em));
    read_key(STATUS_PATH, "generation", gen, sizeof(gen));
    snprintf(buf, sizeof(buf), "%s · generation %s", em, gen);
    gtk_label_set_text(GTK_LABEL(ui->lb_emitter), buf);
    char age[64];
    read_key(STATUS_PATH, "last_packet_age_ms", age, sizeof(age));
    {
        long ms = atol(age);
        if (ms > 60000)
            snprintf(buf, sizeof(buf), "%ld min ago — normal if you're wired", ms / 60000);
        else if (ms > 1000)
            snprintf(buf, sizeof(buf), "%ld s ago", ms / 1000);
        else
            snprintf(buf, sizeof(buf), "<span foreground='#4ecb8d'>live</span> (%s ms)", age);
        gtk_label_set_markup(GTK_LABEL(ui->lb_age), buf);
    }
    return G_SOURCE_CONTINUE;
}

static void run_ctl(GtkWidget *w, gpointer data) {
    ui_t *ui = data;
    const char *action = w == ui->bt_start ? "start" : w == ui->bt_stop ? "stop" : "restart";
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "systemctl %s pkrecv 2>&1", action);
    FILE *p = popen(cmd, "r");
    char err[256] = "";
    if (p) {
        if (!fgets(err, sizeof(err), p)) err[0] = 0;
        pclose(p);
    }
    if (err[0]) {
        GtkWidget *d = gtk_message_dialog_new(NULL, 0, GTK_MESSAGE_WARNING, GTK_BUTTONS_CLOSE,
                                              "systemctl: %s", err);
        gtk_dialog_run(GTK_DIALOG(d));
        gtk_widget_destroy(d);
    }
    refresh(ui);
}

/* ---------- zero discovery on the lan ---------- */

/* simple and safe version: quick synchronous discovery in the handler —
 * the local udp broadcast answers in a few ms, 300ms timeout */
static void do_discover(GtkWidget *w, gpointer data) {
    ui_t *ui = data;
    (void)w;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
    struct timeval tv = { .tv_sec = 0, .tv_usec = 300000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(7213);
    dst.sin_addr.s_addr = INADDR_BROADCAST;
    sendto(fd, "PKDISCOVER", 10, 0, (struct sockaddr *)&dst, sizeof(dst));
    char found[1024] = "";
    int cnt = 0;
    for (;;) {
        char buf[256];
        struct sockaddr_in src = {0};
        socklen_t sl = sizeof(src);
        ssize_t n = recvfrom(fd, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&src, &sl);
        if (n <= 0) break;
        buf[n] = 0;
        if (strncmp(buf, "PKZERO|", 7)) continue;
        char ip[64];
        snprintf(ip, sizeof(ip), "%s", inet_ntoa(src.sin_addr));
        char line[256];
        snprintf(line, sizeof(line), "%s (%s)  ", buf + 7, ip);
        if (!strstr(found, ip)) {
            strncat(found, line, sizeof(found) - strlen(found) - 1);
            cnt++;
        }
    }
    close(fd);
    gtk_label_set_text(GTK_LABEL(ui->lb_disc), cnt ? found : "no zero found");
}

/* ---------- routing control via the http api ---------- */

char g_token[128];

static int zero_post(ui_t *ui, const char *path, const char *body, char *out, size_t cap) {
    const char *host = gtk_entry_get_text(GTK_ENTRY(ui->entry_host));
    return http_req(host, "POST", path, g_token, body, out, cap);
}

static void set_status(ui_t *ui, const char *msg) {
    gtk_label_set_text(GTK_LABEL(ui->statusbar), msg);
}

/* parses the daemon's line format (in the "raw" field of /api/pcs) and
 * rebuilds the pc list in the ui */
static void refresh_pcs(ui_t *ui) {
    /* clear the list */
    GList *children = gtk_container_get_children(GTK_CONTAINER(ui->pcs_box));
    for (GList *c = children; c; c = c->next) gtk_widget_destroy(GTK_WIDGET(c->data));
    g_list_free(children);

    char out[32768], raw[16384];
    const char *host = gtk_entry_get_text(GTK_ENTRY(ui->entry_host));
    if (http_req(host, "GET", "/api/pcs", g_token, NULL, out, sizeof(out)) < 0) {
        set_status(ui, "zero injoignable");
        return;
    }
    if (!json_str(out, "raw", raw, sizeof(raw))) {
        set_status(ui, "daemon offline or not authenticated");
        return;
    }
    /* lignes: routemode=, activepc=, pc=..., ep… */
    char *save = NULL;
    char rm[64] = "?", ap[64] = "?";
    char *lines[64];
    int nl = 0;
    for (char *ln = strtok_r(raw, "\n", &save); ln && nl < 64; ln = strtok_r(NULL, "\n", &save))
        lines[nl++] = ln;
    for (int i = 0; i < nl; i++) {
        if (!strncmp(lines[i], "routemode=", 10)) snprintf(rm, sizeof(rm), "%s", lines[i] + 10);
        if (!strncmp(lines[i], "activepc=", 9)) snprintf(ap, sizeof(ap), "%s", lines[i] + 9);
    }
    char buf[256];
    snprintf(buf, sizeof(buf), "mode : %s — pc actif : %s",
             !strcmp(rm, "broadcast") ? "diffusion multi-pc" : "pc unique", ap);
    gtk_label_set_text(GTK_LABEL(ui->lb_route), buf);

    char curid[64] = "";
    for (int i = 0; i < nl; i++) {
        if (!strncmp(lines[i], "pc=", 3)) {
            /* pc=<id>|name=<n>|usb=<u>|broadcast=<b>|cur=<c> */
            char id[64] = "", name[96] = "";
            int cur = -1, bcast = 0, usb = 0;
            char *toksave = NULL;
            char *tmp = strdup(lines[i] + 3);
            for (char *t = strtok_r(tmp, "|", &toksave); t; t = strtok_r(NULL, "|", &toksave)) {
                if (!strncmp(t, "pc=", 3)) {}
                else if (!strncmp(t, "name=", 5)) snprintf(name, sizeof(name), "%s", t + 5);
                else if (!strncmp(t, "usb=", 4)) usb = t[4] == '1';
                else if (!strncmp(t, "broadcast=", 10)) bcast = t[10] == '1';
                else if (!strncmp(t, "cur=", 4)) cur = atoi(t + 4);
            }
            /* first token = the id itself (pc=xxx|...) */
            snprintf(id, sizeof(id), "%s", lines[i] + 3);
            char *pipe = strchr(id, '|');
            if (pipe) *pipe = 0;
            free(tmp);
            snprintf(curid, sizeof(curid), "%s", id);

            GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
            char label[512];
            snprintf(label, sizeof(label), "%s%s%s%s",
                     name[0] ? name : id,
                     cur != -1 ? "  ●" : "",
                     usb ? "  [usb]" : "",
                     bcast ? "  [diffusion]" : "");
            GtkWidget *lb = gtk_label_new(label);
            gtk_label_set_xalign(GTK_LABEL(lb), 0);
            gtk_box_pack_start(GTK_BOX(row), lb, TRUE, TRUE, 0);
            gtk_container_add(GTK_CONTAINER(ui->pcs_box), row);
        } else if (!strncmp(lines[i], "  ep", 4) && curid[0]) {
            GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
            char label[512];
            snprintf(label, sizeof(label), "    %s", lines[i] + 2);
            GtkWidget *lb = gtk_label_new(label);
            gtk_label_set_xalign(GTK_LABEL(lb), 0);
            gtk_box_pack_start(GTK_BOX(row), lb, TRUE, TRUE, 0);
            gtk_container_add(GTK_CONTAINER(ui->pcs_box), row);
        }
    }
    gtk_widget_show_all(ui->pcs_box);
    set_status(ui, "ok");
}

static void on_connect(GtkWidget *w, gpointer data) {
    ui_t *ui = data;
    (void)w;
    const char *pass = gtk_entry_get_text(GTK_ENTRY(ui->entry_pass));
    if (!pass[0])
        set_status(ui, "enter the zero's web password (default: changeme)");
    snprintf(g_token, sizeof(g_token), "%s", pass);
    conf_save(ui);
    refresh_pcs(ui);
}

static void on_routemode(GtkWidget *w, gpointer data) {
    ui_t *ui = data;
    const char *m = w == ui->bt_broadcast ? "broadcast" : "single";
    char body[128], out[4096];
    snprintf(body, sizeof(body), "{\"cmd\":\"ROUTEMODE %s\"}", m);
    if (zero_post(ui, "/api/pc-cmd", body, out, sizeof(out)) == 0)
        refresh_pcs(ui);
    else set_status(ui, "zero injoignable");
}

static void on_activate_pc(GtkWidget *w, gpointer data) {
    ui_t *ui = data;
    const char *id = g_object_get_data(G_OBJECT(w), "pcid");
    char body[256], out[4096];
    snprintf(body, sizeof(body), "{\"cmd\":\"PCACTIVE %s\"}", id);
    if (zero_post(ui, "/api/pc-cmd", body, out, sizeof(out)) == 0)
        refresh_pcs(ui);
}

static void open_web(GtkWidget *w, gpointer data) {
    ui_t *ui = data;
    (void)w;
    const char *host = gtk_entry_get_text(GTK_ENTRY(ui->entry_host));
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "xdg-open 'https://%s:8443' >/dev/null 2>&1 &", host);
    if (system(cmd)) { /* best effort */ }
}

/* ---------- interface ---------- */

/* label + value line: the label explains, the value is colored
 * by state — consistent presentation across the app */
static GtkWidget *row_pair(GtkWidget *grid, int row, const char *label,
                           GtkWidget **store, const char *tooltip) {
    GtkWidget *l = gtk_label_new(NULL);
    char m[256];
    snprintf(m, sizeof(m), "<span foreground='#7d8aa0'>%s</span>", label);
    gtk_label_set_markup(GTK_LABEL(l), m);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_grid_attach(GTK_GRID(grid), l, 0, row, 1, 1);
    *store = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(*store), 0);
    gtk_label_set_selectable(GTK_LABEL(*store), TRUE);
    if (tooltip) gtk_widget_set_tooltip_text(GTK_WIDGET(*store), tooltip);
    gtk_grid_attach(GTK_GRID(grid), *store, 1, row, 2, 1);
    return *store;
}

/* colored status dot + text in pango markup */
static void set_state_markup(GtkWidget *w, gboolean ok, const char *text) {
    char m[512];
    snprintf(m, sizeof(m), "<span foreground='%s'>●</span> %s",
             ok ? "#4ecb8d" : "#e06c6c", text);
    gtk_label_set_markup(GTK_LABEL(w), m);
}

static void activate(GtkApplication *app, gpointer data) {
    (void)data;
    ui_t *ui = g_new0(ui_t, 1);

    GtkWidget *win = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(win), "pi-keyboard — compagnon");
    gtk_window_set_icon_name(GTK_WINDOW(win), "pi-keyboard");
    gtk_window_set_default_size(GTK_WINDOW(win), 400, -1);
    gtk_container_set_border_width(GTK_CONTAINER(win), 8);

    GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_add(GTK_CONTAINER(win), vbox);

    /* --- local receiver --- */
    GtkWidget *fr_rx = gtk_frame_new("Wireless reception on this PC");
    gtk_box_pack_start(GTK_BOX(vbox), fr_rx, FALSE, FALSE, 0);
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 3);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 6);
    gtk_container_set_border_width(GTK_CONTAINER(grid), 6);
    gtk_container_add(GTK_CONTAINER(fr_rx), grid);

    int row = 0;
    row_pair(grid, row++, "Service pkrecv", &ui->lb_state,
             "status of the wireless event reception service on this pc");
    row_pair(grid, row++, "Reception", &ui->lb_packets,
             "hid packets received, tracked udp v2 sessions, known emitters");
    row_pair(grid, row++, "Transmission quality", &ui->lb_quality,
             "gaps = lost packets · reordered = out of order arrivals ·\n"
             "duplicates dropped = mouse/keyboard protection · stale = too old");
    row_pair(grid, row++, "Session courante", &ui->lb_emitter,
             "emitter id and session generation —\n"
             "the generation changes on every zero restart");
    row_pair(grid, row++, "Last activity", &ui->lb_age,
             "wired usb being preferred, wireless may stay\n"
             "silent for a long time in normal operation");

    ui->bt_start = gtk_button_new_with_label("Start");
    ui->bt_stop = gtk_button_new_with_label("Stop");
    ui->bt_restart = gtk_button_new_with_label("Restart");
    g_signal_connect(ui->bt_start, "clicked", G_CALLBACK(run_ctl), ui);
    g_signal_connect(ui->bt_stop, "clicked", G_CALLBACK(run_ctl), ui);
    g_signal_connect(ui->bt_restart, "clicked", G_CALLBACK(run_ctl), ui);
    gtk_grid_attach(GTK_GRID(grid), ui->bt_start, 0, row, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), ui->bt_stop, 1, row, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), ui->bt_restart, 2, row++, 1, 1);

    /* --- zero / routage --- */
    GtkWidget *fr_zero = gtk_frame_new("Zero control — multi-PC routing");
    gtk_box_pack_start(GTK_BOX(vbox), fr_zero, FALSE, FALSE, 0);
    GtkWidget *zgrid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(zgrid), 3);
    gtk_grid_set_column_spacing(GTK_GRID(zgrid), 6);
    gtk_container_set_border_width(GTK_CONTAINER(zgrid), 6);
    gtk_container_add(GTK_CONTAINER(fr_zero), zgrid);

    int zr = 0;
    gtk_grid_attach(GTK_GRID(zgrid), gtk_label_new("host:"), 0, zr, 1, 1);
    ui->entry_host = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(ui->entry_host), "10.77.0.1");
    gtk_grid_attach(GTK_GRID(zgrid), ui->entry_host, 1, zr, 2, 1);
    zr++;
    GtkWidget *lpass = gtk_label_new("web password:");
    gtk_grid_attach(GTK_GRID(zgrid), lpass, 0, zr, 1, 1);
    ui->entry_pass = gtk_entry_new();
    gtk_entry_set_visibility(GTK_ENTRY(ui->entry_pass), FALSE);
    gtk_widget_set_tooltip_text(ui->entry_pass,
        "the zero web ui password — NOT your linux password.\n"
        "on first install it is 'changeme'; the web ui requires\n"
        "changing it at first login.");
    gtk_grid_attach(GTK_GRID(zgrid), ui->entry_pass, 1, zr, 1, 1);
    GtkWidget *btconn = gtk_button_new_with_label("Connexion");
    g_signal_connect(btconn, "clicked", G_CALLBACK(on_connect), ui);
    gtk_grid_attach(GTK_GRID(zgrid), btconn, 2, zr++, 1, 1);

    GtkWidget *hint = gtk_label_new("");
    gtk_label_set_markup(GTK_LABEL(hint),
        "<span foreground='#7d8aa0' size='small'>this is the zero web ui password "
        "(factory default: changeme) —\nnot your linux session password</span>");
    gtk_label_set_xalign(GTK_LABEL(hint), 0);
    gtk_grid_attach(GTK_GRID(zgrid), hint, 0, zr++, 3, 1);

    GtkWidget *cbauto = gtk_check_button_new_with_label("launch the companion automatically at login");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(cbauto), autostart_enabled());
    g_signal_connect(cbauto, "toggled", G_CALLBACK(on_autostart_toggled), NULL);
    gtk_grid_attach(GTK_GRID(zgrid), cbauto, 0, zr++, 3, 1);

    GtkWidget *btdisc = gtk_button_new_with_label("Discover zeros");
    g_signal_connect(btdisc, "clicked", G_CALLBACK(do_discover), ui);
    gtk_grid_attach(GTK_GRID(zgrid), btdisc, 0, zr, 1, 1);
    ui->lb_disc = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(ui->lb_disc), 0);
    gtk_grid_attach(GTK_GRID(zgrid), ui->lb_disc, 1, zr++, 2, 1);

    ui->lb_route = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(ui->lb_route), 0);
    gtk_grid_attach(GTK_GRID(zgrid), ui->lb_route, 0, zr++, 3, 1);

    ui->bt_single = gtk_button_new_with_label("PC unique");
    ui->bt_broadcast = gtk_button_new_with_label("Diffusion");
    g_signal_connect(ui->bt_single, "clicked", G_CALLBACK(on_routemode), ui);
    g_signal_connect(ui->bt_broadcast, "clicked", G_CALLBACK(on_routemode), ui);
    gtk_grid_attach(GTK_GRID(zgrid), ui->bt_single, 0, zr, 1, 1);
    gtk_grid_attach(GTK_GRID(zgrid), ui->bt_broadcast, 1, zr++, 1, 1);

    ui->pcs_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_grid_attach(GTK_GRID(zgrid), ui->pcs_box, 0, zr++, 3, 1);

    GtkWidget *btweb = gtk_button_new_with_label("Full web interface");
    g_signal_connect(btweb, "clicked", G_CALLBACK(open_web), ui);
    gtk_grid_attach(GTK_GRID(zgrid), btweb, 0, zr++, 3, 1);

    /* --- identity of this pc --- */
    GtkWidget *fr_id = gtk_frame_new("Identity of this PC");
    gtk_box_pack_start(GTK_BOX(vbox), fr_id, FALSE, FALSE, 0);
    ui->lb_identity = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(ui->lb_identity), 0);
    gtk_widget_set_margin_start(ui->lb_identity, 6); gtk_widget_set_margin_end(ui->lb_identity, 6);
    gtk_container_add(GTK_CONTAINER(fr_id), ui->lb_identity);
    {
        char mid[128] = "inconnu";
        FILE *f = fopen("/etc/machine-id", "r");
        if (f) {
            if (!fgets(mid, sizeof(mid), f)) strcpy(mid, "inconnu");
            fclose(f);
        }
        mid[strcspn(mid, "\n")] = 0;
        char hostn[128] = "pc";
        gethostname(hostn, sizeof(hostn) - 1);
        char buf[512];
        snprintf(buf, sizeof(buf),
                 "suggested name: %s\nmachine-id: %.12s…\n"
                 "associate this pc in the 'PC & Routing' tab of the web ui",
                 hostn, mid);
        gtk_label_set_text(GTK_LABEL(ui->lb_identity), buf);
    }

    ui->statusbar = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(ui->statusbar), 0);
    gtk_box_pack_start(GTK_BOX(vbox), ui->statusbar, FALSE, FALSE, 0);

    conf_load(ui);
    g_timeout_add(1000, refresh, ui);
    g_timeout_add(CAPS_PERIOD_MS, caps_tick, NULL);
    g_timeout_add(4000, bt_tick, NULL);
    caps_tick(NULL);
    refresh(ui);
#ifdef HAVE_APPINDICATOR
    tray_setup(win);
#endif
    gtk_widget_show_all(win);
    (void)on_activate_pc;
}


/* ---------- autostart ---------- */
#define AUTOSTART_NAME "pi-keyboard-companion.desktop"
static char *autostart_path(void) {
    return g_build_filename(g_get_user_config_dir(), "autostart", AUTOSTART_NAME, NULL);
}
static gboolean autostart_enabled(void) {
    char *p = autostart_path();
    gboolean r = g_file_test(p, G_FILE_TEST_EXISTS);
    g_free(p);
    return r;
}
static void autostart_set(gboolean on) {
    char *p = autostart_path();
    if (on) {
        g_mkdir_with_parents(g_path_get_dirname(p), 0755);
        char exe[1024] = {0};
        ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        const char *cmd = n > 0 ? exe : "pi-keyboard-companion";
        char *content = g_strdup_printf(
            "[Desktop Entry]\nType=Application\nName=pi-keyboard companion\n"
            "Exec=%s\nX-GNOME-Autostart-enabled=true\n", cmd);
        g_file_set_contents(p, content, -1, NULL);
        g_free(content);
    } else {
        g_remove(p);
    }
    g_free(p);
}
static void on_autostart_toggled(GtkToggleButton *tb, gpointer ud) {
    (void)ud;
    autostart_set(gtk_toggle_button_get_active(tb));
}

/* ---------- notification area ---------- */
#ifdef HAVE_APPINDICATOR
static AppIndicator *g_indicator = NULL;
static GtkWidget *g_mainwin = NULL;
static void tray_show(GtkMenuItem *it, gpointer ud) {
    (void)it; (void)ud;
    gtk_window_present(GTK_WINDOW(g_mainwin));
}
static void tray_quit(GtkMenuItem *it, gpointer ud) {
    (void)it; (void)ud;
    gtk_main_quit();
}
static void tray_setup(GtkWidget *win) {
    g_mainwin = win;
    g_indicator = app_indicator_new("pi-keyboard-companion", "pi-keyboard",
                                    APP_INDICATOR_CATEGORY_HARDWARE);
    const char *home = g_get_home_dir();
    if (home) {
        char *ip = g_build_filename(home, ".local", "share", "icons", NULL);
        app_indicator_set_icon_theme_path(g_indicator, ip);
        g_free(ip);
    }
    app_indicator_set_status(g_indicator, APP_INDICATOR_STATUS_ACTIVE);
    app_indicator_set_title(g_indicator, "pi-keyboard");
    GtkWidget *menu = gtk_menu_new();
    GtkWidget *mshow = gtk_menu_item_new_with_label("Show the companion");
    g_signal_connect(mshow, "activate", G_CALLBACK(tray_show), NULL);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), mshow);
    GtkWidget *mquit = gtk_menu_item_new_with_label("Quitter");
    g_signal_connect(mquit, "activate", G_CALLBACK(tray_quit), NULL);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), mquit);
    gtk_widget_show_all(menu);
    app_indicator_set_menu(g_indicator, GTK_MENU(menu));
}
#endif

int main(int argc, char **argv) {
    /* --service: background capability reporter only, no window —
     * for systemd --user; the gtk app keeps reporting while open */
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--service")) {
            /* headless: glib main loop only — no gtk_init, works in a
             * systemd --user service without a display */
            g_timeout_add(CAPS_PERIOD_MS, caps_tick, NULL);
            g_timeout_add(4000, bt_tick, NULL);
            caps_tick(NULL);
            GMainLoop *loop = g_main_loop_new(NULL, FALSE);
            g_main_loop_run(loop);
            return 0;
        }
    gtk_window_set_default_icon_name("pi-keyboard");
    GtkApplication *app = gtk_application_new("dev.wozt.pi-keyboard-companion", G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    int rc = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);
    return rc;
}
