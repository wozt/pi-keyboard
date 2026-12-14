/* pkbt — Bluetooth HID service of the Zero (0004-C).
 *
 * classic (BR/EDR) composite HID device NKRO keyboard + mouse +
 * consumer, registered with BlueZ through its official D-Bus api:
 * - SDP record via org.bluez.ProfileManager1 (announcement/discovery)
 * - own L2CAP sockets on psm 17 (control) and 19 (interrupt):
 *   bluez does not bind psms for external profiles, so accepting
 *   is done directly here
 * - org.bluez.Agent1 NoInputNoOutput: automatic pairing, limited to
 *   the commanded association window
 *
 * control plane with pkdaemon via /run/pi-keyboard/pkbt.sock:
 *   frames [type:1][len:1][payload]
 *   daemon -> pkbt : KBD=1(17B) CONSUMER=2(2B) MOUSE=3(4B)
 *                    PAIR_ON=10 PAIR_OFF=11 STATUS=12
 *   pkbt -> daemon : LED=20(1B) HOSTSTATE=21(1B: 0/1)
 *
 * no keystroke data is logged — counters only.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <bluetooth/bluetooth.h>
#include <bluetooth/l2cap.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define PKBT_SOCK "/run/pi-keyboard/pkbt.sock"
#define HID_UUID "00001124-0000-1000-8000-00805f9b34fb"
#define PAIR_WINDOW_MS 60000

/* ---------- composite HID report descriptor ----------
 * id 1: nkro keyboard (1B mods + 16B bitmap) + leds output (5 bits)
 * id 2: consumer control (16-bit usage)
 * id 3: relative mouse (5 buttons, x/y/wheel 8-bit signed)
 * ids 4..11: independent logical gamepads (HID buttons + Hat + 6 axes). */
#define BT_GAMEPAD_REPORT(ID) \
    0x05,0x01, 0x09,0x05, 0xa1,0x01, 0x85,(ID), \
    0x05,0x09, 0x19,0x01, 0x29,0x0f, 0x15,0x00, 0x25,0x01, \
    0x75,0x01, 0x95,0x0f, 0x81,0x02, 0x95,0x01, 0x75,0x01, 0x81,0x01, \
    0x05,0x01, 0x09,0x39, 0x15,0x00, 0x25,0x07, 0x35,0x00, 0x46,0x3b,0x01, 0x65,0x14, \
    0x95,0x01, 0x75,0x04, 0x81,0x42, 0x95,0x01, 0x75,0x04, 0x81,0x01, \
    0x95,0x01, 0x75,0x08, 0x81,0x01, \
    0x05,0x01, 0x09,0x30, 0x09,0x31, 0x09,0x33, 0x09,0x34, \
    0x16,0x01,0x80, 0x26,0xff,0x7f, 0x75,0x10, 0x95,0x04, 0x81,0x02, \
    0x09,0x32, 0x09,0x35, 0x15,0x00, 0x26,0xff,0xff, \
    0x75,0x10, 0x95,0x02, 0x81,0x02, 0xc0
static const uint8_t report_desc[] = {
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01,
    0x85, 0x01,
    0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7,
    0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x19, 0x00, 0x29, 0x7f,
    0x75, 0x01, 0x95, 0x80, 0x81, 0x02,
    0x05, 0x08, 0x19, 0x01, 0x29, 0x05,
    0x75, 0x01, 0x95, 0x05, 0x91, 0x02,
    0x75, 0x03, 0x95, 0x01, 0x91, 0x01,
    0xc0,
    0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01,
    0x85, 0x02,
    0x15, 0x00, 0x26, 0xff, 0x03,
    0x19, 0x00, 0x2a, 0xff, 0x03,
    0x75, 0x10, 0x95, 0x01, 0x81, 0x00,
    0xc0,
    0x05, 0x01, 0x09, 0x02, 0xa1, 0x01,
    0x85, 0x03,
    0x09, 0x01, 0xa1, 0x00,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x05,
    0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x05, 0x81, 0x02,
    0x75, 0x03, 0x95, 0x01, 0x81, 0x01,
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x09, 0x38,
    0x15, 0x81, 0x25, 0x7f,
    0x75, 0x08, 0x95, 0x03, 0x81, 0x06,
    0xc0,
    0xc0,
    /* One application collection per aggregate gives Linux independent
     * gamepad devices rather than a single merged controller. */
    BT_GAMEPAD_REPORT(0x04), BT_GAMEPAD_REPORT(0x05),
    BT_GAMEPAD_REPORT(0x06), BT_GAMEPAD_REPORT(0x07),
    BT_GAMEPAD_REPORT(0x08), BT_GAMEPAD_REPORT(0x09),
    BT_GAMEPAD_REPORT(0x0a), BT_GAMEPAD_REPORT(0x0b)
};
#undef BT_GAMEPAD_REPORT

/* ---------- state ---------- */
static GDBusConnection *bus;
static GMainLoop *loop;
static int ctrl_fd = -1, intr_fd = -1;
static int daemon_fd = -1, listen_fd = -1;
static gboolean host_connected;
static gboolean pairing_mode;
static guint pair_timer;
static uint64_t stat_sent, stat_dropped, stat_led, stat_pairings;
static uint64_t stat_rejected;

/* connection security: both channels must come from the same host,
 * authorized (paired in bluez) or accepted during the pairing window.
 * a connection is operational only when control AND interrupt
 * are established — a lone channel is a partial connection, purged
 * after PARTIAL_TIMEOUT_MS. */
#define PARTIAL_TIMEOUT_MS 5000
static bdaddr_t ctrl_addr, intr_addr;
static guint partial_timer;
static gboolean bluez_up;

enum { MSG_LED = 20, MSG_HOSTSTATE = 21 };
/* daemon -> pkbt: UP=30 "id|name|target" (solicit the link: power on,
 * advertise under the aggregator's name, reconnect to the target
 * host when a mac is given), DOWN=31 (not our turn: drop the host,
 * power the adapter off) */
enum { MSG_UP = 30, MSG_DOWN = 31 };

/* current hid state — last copy of the daemon's reports */
static uint8_t cur_kbd[17];
static uint8_t cur_consumer[2];
static uint8_t cur_mouse[4];
static uint8_t cur_gamepad[8][16];
/* pending state: daemon reports arrive per evdev event — far faster
 * than the l2cap interrupt channel drains when the 2.4GHz band is
 * contended. each report carries complete state (kbd/cons/gamepad)
 * or relative deltas (mouse), so we coalesce: latest state wins,
 * mouse deltas accumulate, and a 4ms flush emits one report per
 * changed report-id. keeps latency bounded instead of growing a
 * backlog in the unix socket. */
static uint8_t pend_kbd, pend_cons, pend_mouse, pend_gp;
static int pend_mx, pend_my, pend_mw;
/* stream rx buffer for the daemon socket (frames may split across reads) */
static uint8_t rxbuf[4096];
static size_t rxlen;

/* solicitation state — driven by UP/DOWN from the daemon */
#define PKRT_SEED_LEN 128
static gboolean solicited;
static char dev_seed[PKRT_SEED_LEN];    /* link source id → bdaddr */
static char dev_target[18];             /* host mac to dial, "" = any */
static guint reconnect_timer;
static char applied_seed[PKRT_SEED_LEN];

/* ---------- messages to the daemon ---------- */
static void to_daemon(uint8_t type, uint8_t val) {
    if (daemon_fd < 0) return;
    uint8_t m[3] = { type, 1, val };
    send(daemon_fd, m, 3, MSG_DONTWAIT);
}

/* ---------- hidp ---------- */
#define HIDP_HANDSHAKE    0x0
#define HIDP_HID_CONTROL  0x1
#define HIDP_GET_REPORT   0x4
#define HIDP_SET_REPORT   0x5
#define HIDP_GET_PROTOCOL 0x6
#define HIDP_SET_PROTOCOL 0x7
#define HIDP_DATA         0xa
#define HIDP_DT_INPUT     0x1
#define HIDP_DT_OUTPUT    0x2
#define HIDP_DT_OTHER     0x3

static void hs_reply(uint8_t result) {
    uint8_t msg = (uint8_t)((HIDP_HANDSHAKE << 4) | result);
    send(ctrl_fd, &msg, 1, MSG_DONTWAIT);
}


static void watch_fd(int fd, int what);
static void reeval_hoststate(void);

/* peer address of an l2cap socket */
static void peer_addr(int fd, bdaddr_t *out) {
    struct sockaddr_l2 sa = {0};
    socklen_t sl = sizeof(sa);
    bacpy(out, BDADDR_ANY);
    if (getpeername(fd, (struct sockaddr *)&sa, &sl) == 0)
        bacpy(out, &sa.l2_bdaddr);
}

static void fmt_addr(const bdaddr_t *a, char out[18]) {
    ba2str(a, out);
}

/* is the host authorized? paired in bluez (paired/trusted) or
 * the pairing window is open (new host explicitly invited) */
static gboolean host_authorized(const bdaddr_t *addr) {
    if (pairing_mode) return TRUE;
    char str[18];
    fmt_addr(addr, str);
    if (!strcmp(str, "00:00:00:00:00:00")) return FALSE;
    gchar path[64];
    g_snprintf(path, sizeof(path), "/org/bluez/hci0/dev_%s", str);
    for (char *p = path; *p; p++) if (*p == ':') *p = '_';
    GError *err = NULL;
    GVariant *res = g_dbus_connection_call_sync(bus, "org.bluez", path,
        "org.freedesktop.DBus.Properties", "Get",
        g_variant_new("(ss)", "org.bluez.Device1", "Paired"),
        NULL, G_DBUS_CALL_FLAGS_NONE, 1500, NULL, &err);
    if (err) {
        g_error_free(err);
        return FALSE; /* host unknown to bluez = never paired */
    }
    GVariant *inner = NULL;
    g_variant_get(res, "(v)", &inner);
    gboolean paired = inner && g_variant_get_boolean(inner);
    if (inner) g_variant_unref(inner);
    g_variant_unref(res);
    return paired;
}

/* purge the partial timer when the connection completes or drops */
static void partial_clear(void) {
    if (partial_timer) { g_source_remove(partial_timer); partial_timer = 0; }
}

static gboolean partial_expire(gpointer data) {
    (void)data;
    partial_timer = 0;
    char a[18];
    fmt_addr(&ctrl_addr, a);
    fprintf(stderr, "pkbt: connexion partielle expiree (%s) — purge\n",
            ctrl_fd >= 0 ? a : "?");
    if (ctrl_fd >= 0) { close(ctrl_fd); ctrl_fd = -1; }
    if (intr_fd >= 0) { close(intr_fd); intr_fd = -1; }
    reeval_hoststate();
    return G_SOURCE_REMOVE;
}

static void partial_arm(void) {
    if (!partial_timer && (ctrl_fd >= 0) != (intr_fd >= 0))
        partial_timer = g_timeout_add(PARTIAL_TIMEOUT_MS, partial_expire, NULL);
}

/* the state towards the daemon only reflects real operational: two channels */
static void reeval_hoststate(void) {
    gboolean full = (ctrl_fd >= 0 && intr_fd >= 0);
    if (full) partial_clear(); else partial_arm();
    if (full != host_connected) {
        host_connected = full;
        char a[18];
        fmt_addr(&ctrl_addr, a);
        fprintf(stderr, "pkbt: hote %s (%s)\n", full ? "connecte" : "deconnecte", a);
        to_daemon(MSG_HOSTSTATE, full ? 1 : 0);
    }
}

/* unified channel acceptance — filtering, coherence, anti-replacement.
 * returns TRUE if the fd was adopted (it must not be closed). */
static gboolean channel_adopt(int fd, int what) {
    bdaddr_t peer;
    peer_addr(fd, &peer);
    char str[18];
    fmt_addr(&peer, str);

    /* 1) autorisation */
    if (!host_authorized(&peer)) {
        stat_rejected++;
        fprintf(stderr, "pkbt: host refused (not authorized): %s\n", str);
        return FALSE;
    }
    /* 2) coherence with the other already-established channel */
    if (what == 0 && intr_fd >= 0 && bacmp(&peer, &intr_addr)) {
        /* complete or partial connection from another host: refuse unless
         * it's a reconnect of the same host on the dead control channel */
        stat_rejected++;
        fprintf(stderr, "pkbt: control refused: another host already present (%s)\n", str);
        return FALSE;
    }
    if (what == 1 && ctrl_fd >= 0 && bacmp(&peer, &ctrl_addr)) {
        stat_rejected++;
        fprintf(stderr, "pkbt: interrupt refused: another host already present (%s)\n", str);
        return FALSE;
    }
    /* 3) adoption — the same host may replace its own channel (reconnect) */
    if (what == 0) {
        if (ctrl_fd >= 0) close(ctrl_fd);
        ctrl_fd = fd;
        bacpy(&ctrl_addr, &peer);
        watch_fd(fd, 0);
    } else {
        if (intr_fd >= 0) close(intr_fd);
        intr_fd = fd;
        bacpy(&intr_addr, &peer);
        /* cap the kernel send queue: the default ~180KB sndbuf can hold
         * thousands of HID reports = seconds of stale input on a slow
         * link. a small buffer makes send() fail fast so flush_tick
         * retries with the latest state instead of draining a backlog */
        int sndbuf = 2048;
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
        watch_fd(fd, 1);
    }
    reeval_hoststate();
    return TRUE;
}

/* channel hardening: encryption required once paired.
 * medium level = encrypt, consistent with the classic hid profile. */
static void l2cap_harden(int fd) {
    struct bt_security sec = { .level = BT_SECURITY_MEDIUM };
    setsockopt(fd, SOL_BLUETOOTH, BT_SECURITY, &sec, sizeof(sec));
}

/* ---------- l2cap listeners (psm 17 control / 19 interrupt) ----------
 * bluez creates no listeners for external profiles: we accept
 * ourselves. one host at a time — a new connection on an
 * established channel replaces the old one (reconnect). */
static int l2cap_listen(int psm) {
    int fd = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, BTPROTO_L2CAP);
    if (fd < 0) return -1;
    struct sockaddr_l2 addr = {0};
    addr.l2_family = AF_BLUETOOTH;
    addr.l2_psm = htobs(psm);
    bacpy(&addr.l2_bdaddr, BDADDR_ANY);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(fd, 1) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static gboolean l2cap_accept(GIOChannel *ch, GIOCondition cond, gpointer data) {
    (void)cond;
    int what = GPOINTER_TO_INT(data);
    int lfd = g_io_channel_unix_get_fd(ch);
    int fd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) return G_SOURCE_CONTINUE;
    l2cap_harden(fd);
    if (!channel_adopt(fd, what)) close(fd);
    return G_SOURCE_CONTINUE;
}

static void host_drop(void) {
    if (ctrl_fd >= 0) close(ctrl_fd);
    if (intr_fd >= 0) close(intr_fd);
    ctrl_fd = intr_fd = -1;
    bacpy(&ctrl_addr, BDADDR_ANY);
    bacpy(&intr_addr, BDADDR_ANY);
    partial_clear();
    if (host_connected) {
        host_connected = FALSE;
        to_daemon(MSG_HOSTSTATE, 0);
    }
    fprintf(stderr, "pkbt: hote deconnecte\n");
}

/* eof or error on a channel: only that channel is closed —
 * the host may re-establish the other; the partial timer purges else. */
static void channel_lost(int what) {
    if (what == 0 && ctrl_fd >= 0) { close(ctrl_fd); ctrl_fd = -1; }
    if (what == 1 && intr_fd >= 0) { close(intr_fd); intr_fd = -1; }
    gboolean was = host_connected;
    host_connected = FALSE;
    if (was) {
        fprintf(stderr, "pkbt: canal perdu — connexion incomplete\n");
        to_daemon(MSG_HOSTSTATE, 0);
    }
    partial_arm();
}

static void ctrl_io(void) {
    uint8_t buf[64];
    ssize_t n = recv(ctrl_fd, buf, sizeof(buf), MSG_DONTWAIT);
    if (n == 0) { channel_lost(0); return; }
    if (n < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK) channel_lost(0);
        return;
    }
    uint8_t type = buf[0] >> 4, param = buf[0] & 0xf;
    switch (type) {
        case HIDP_GET_PROTOCOL:
            hs_reply(0x0);
            {
                /* report protocol mode = 1 */
                uint8_t dm[2] = { (uint8_t)((HIDP_DATA << 4) | HIDP_DT_OTHER), 0x01 };
                send(ctrl_fd, dm, 2, MSG_DONTWAIT);
            }
            break;
        case HIDP_SET_PROTOCOL:
            hs_reply(0x0);
            break;
        case HIDP_GET_REPORT:
            if (param == HIDP_DT_INPUT && n >= 2) {
                uint8_t out[24];
                size_t len = 0;
                out[0] = (uint8_t)((HIDP_DATA << 4) | HIDP_DT_INPUT);
                if (buf[1] == 1) {
                    out[1] = 1;
                    memcpy(out + 2, cur_kbd, 17);
                    len = 19;
                } else if (buf[1] == 3) {
                    out[1] = 3;
                    memcpy(out + 2, cur_mouse, 4);
                    len = 6;
                }
                if (len) {
                    send(ctrl_fd, out, len, MSG_DONTWAIT);
                    break;
                }
            }
            hs_reply(0x3); /* unsupported report */
            break;
        case HIDP_SET_REPORT:
            hs_reply(0x0);
            /* set_report output may carry the leds: [hdr][id][leds] */
            if (param == HIDP_DT_OUTPUT && n >= 3 && buf[1] == 1) {
                stat_led++;
                to_daemon(MSG_LED, buf[2]);
            }
            break;
        case HIDP_HID_CONTROL:
            if (param == 0x5) host_drop(); /* virtual cable unplug */
            break;
        default:
            hs_reply(0x4); /* err invalid parameter */
            break;
    }
}

static void intr_io(void) {
    uint8_t buf[64];
    ssize_t n = recv(intr_fd, buf, sizeof(buf), MSG_DONTWAIT);
    if (n == 0) { channel_lost(1); return; }
    if (n < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK) channel_lost(1);
        return;
    }
    if (n < 3) return;
    uint8_t type = buf[0] >> 4, dt = buf[0] & 0xf;
    if (type == HIDP_DATA && dt == HIDP_DT_OUTPUT && buf[1] == 1) {
        stat_led++;
        to_daemon(MSG_LED, buf[2]);
    }
}

/* ---------- hid emission ---------- */
static gboolean hid_send(int report_id, const uint8_t *payload, size_t len) {
    if (intr_fd < 0 || !host_connected) {
        stat_dropped++;
        return FALSE;
    }
    uint8_t out[32];
    if (len + 2 > sizeof(out)) return FALSE;
    out[0] = (uint8_t)((HIDP_DATA << 4) | HIDP_DT_INPUT);
    out[1] = (uint8_t)report_id;
    memcpy(out + 2, payload, len);
    if (send(intr_fd, out, len + 2, MSG_DONTWAIT) < 0) {
        stat_dropped++;
        return FALSE;
    }
    stat_sent++;
    return TRUE;
}

static int8_t clamp_i8(int v) {
    return v > 127 ? 127 : (v < -128 ? -128 : (int8_t)v);
}

/* emit the latest coalesced state at a fixed cadence; a report stays
 * pending until it actually went out so a congested link retries with
 * the freshest state rather than queueing stale packets */
static gboolean flush_tick(gpointer data) {
    (void)data;
    /* latency-sensitive first: gamepads and mouse, then keyboard
     * state (already complete bitmaps) and consumer keys */
    for (int i = 0; i < 8 && pend_gp; i++)
        if ((pend_gp & (1u << i)) && hid_send(4 + i, cur_gamepad[i], 16))
            pend_gp &= ~(1u << i);
    if (pend_mouse) {
        int ex = clamp_i8(pend_mx), ey = clamp_i8(pend_my), ew = clamp_i8(pend_mw);
        uint8_t m[4] = { cur_mouse[0], (uint8_t)ex, (uint8_t)ey, (uint8_t)ew };
        if (hid_send(3, m, 4)) {
            pend_mx -= ex; pend_my -= ey; pend_mw -= ew;
            pend_mouse = (pend_mx || pend_my || pend_mw);
        }
    }
    if (pend_kbd && hid_send(1, cur_kbd, 17)) pend_kbd = 0;
    if (pend_cons && hid_send(2, cur_consumer, 2)) pend_cons = 0;
    return G_SOURCE_CONTINUE;
}

static gboolean stats_tick(gpointer data) {
    (void)data;
    fprintf(stderr, "pkbt: stats sent=%llu dropped=%llu pend=%02x/%02x rxbuf=%zu\n",
            (unsigned long long)stat_sent, (unsigned long long)stat_dropped,
            pend_kbd | (pend_cons << 1) | (pend_mouse << 2), pend_gp, rxlen);
    return G_SOURCE_CONTINUE;
}

/* ---------- adapter ---------- */
static void adapter_set(const char *prop, gboolean val) {
    GError *err = NULL;
    g_dbus_connection_call_sync(bus, "org.bluez", "/org/bluez/hci0",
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
    g_dbus_connection_call_sync(bus, "org.bluez", "/org/bluez/hci0",
        "org.freedesktop.DBus.Properties", "Set",
        g_variant_new("(ssv)", "org.bluez.Adapter1", prop, g_variant_new_string(val)),
        NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, &err);
    if (err) {
        fprintf(stderr, "pkbt: adapter %s: %s\n", prop, err->message);
        g_error_free(err);
    }
}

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

static void adapter_connectable(void) {
    adapter_set("Connectable", TRUE);
}

static void pairing_start(void) {
    pairing_mode = TRUE;
    /* pairing implies the device must be alive — power it even when
     * the bt path is not currently solicited by a link */
    adapter_set("Powered", TRUE);
    adapter_connectable();
    adapter_set("Discoverable", TRUE);
    adapter_set("Pairable", TRUE);
    if (pair_timer) g_source_remove(pair_timer);
    pair_timer = g_timeout_add(PAIR_WINDOW_MS, pairing_expire, NULL);
    fprintf(stderr, "pkbt: fenetre d'association ouverte (%ds)\n", PAIR_WINDOW_MS / 1000);
}

static void pairing_stop(void) {
    if (pair_timer) { g_source_remove(pair_timer); pair_timer = 0; }
    pairing_mode = FALSE;
    adapter_set("Discoverable", FALSE);
    adapter_set("Pairable", FALSE);
    /* back to sleep if the window was only an exception to the
     * powered-off idle state */
    if (!solicited) adapter_set("Powered", FALSE);
}

/* ---------- solicitation (UP/DOWN) ----------
 * the daemon solicits the bt path only while a bt link is wired to
 * the selected pc and the protocol choice allows it — the adapter
 * is powered off otherwise ("pas son tour" = real off). */

/* deterministic locally-administered bdaddr from the link source id —
 * each aggregator presents as a distinct device to the host.
 * best effort: some adapters refuse a runtime bdaddr change. */
static void bdaddr_apply(const char *seed) {
    if (!strcmp(seed, applied_seed)) return;
    uint32_t h = 2166136261u;
    for (const char *p = seed; *p; p++) { h ^= (uint8_t)*p; h *= 16777619u; }
    char mac[18], cmd[160];
    snprintf(mac, sizeof(mac), "02:70:6B:%02X:%02X:%02X",
             (h >> 16) & 0xff, (h >> 8) & 0xff, h & 0xff);
    adapter_set("Powered", FALSE);
    usleep(200000);
    snprintf(cmd, sizeof(cmd), "hciconfig hci0 bdaddr %s >/dev/null 2>&1", mac);
    if (system(cmd))
        fprintf(stderr, "pkbt: bdaddr %s refused — adapter keeps its own\n", mac);
    else
        fprintf(stderr, "pkbt: bdaddr -> %s (%s)\n", mac, seed);
    snprintf(applied_seed, sizeof(applied_seed), "%s", seed);
    adapter_set("Powered", TRUE);
}

/* device-initiated reconnect — HID devices dial their bonded host on
 * both psms; the retry timer keeps it up while solicited. */
static int dial_fd = -1;
static guint dial_watch;

static gboolean dial_done(GIOChannel *ch, GIOCondition cond, gpointer data) {
    int what = GPOINTER_TO_INT(data);
    int fd = g_io_channel_unix_get_fd(ch);
    dial_fd = -1;
    dial_watch = 0;
    if (!(cond & (G_IO_ERR | G_IO_HUP | G_IO_NVAL))) {
        int err = 0; socklen_t sl = sizeof(err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &sl) == 0 && !err) {
            l2cap_harden(fd);
            if (channel_adopt(fd, what)) return G_SOURCE_REMOVE;
        }
    }
    close(fd);
    return G_SOURCE_REMOVE;
}

static void host_dial(void) {
    if (dial_fd >= 0 || !dev_target[0]) return;
    int psm = (ctrl_fd < 0) ? 17 : 19;
    int what = (ctrl_fd < 0) ? 0 : 1;
    int fd = socket(AF_BLUETOOTH, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                    BTPROTO_L2CAP);
    if (fd < 0) return;
    struct sockaddr_l2 sa = {0};
    sa.l2_family = AF_BLUETOOTH;
    sa.l2_psm = htobs(psm);
    str2ba(dev_target, &sa.l2_bdaddr);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 &&
        errno != EINPROGRESS) { close(fd); return; }
    dial_fd = fd;
    GIOChannel *ch = g_io_channel_unix_new(fd);
    dial_watch = g_io_add_watch(ch, G_IO_OUT | G_IO_ERR | G_IO_HUP | G_IO_NVAL,
                                dial_done, GINT_TO_POINTER(what));
    g_io_channel_unref(ch);
}

static gboolean reconnect_tick(gpointer data) {
    (void)data;
    if (!solicited || !dev_target[0] ||
        (ctrl_fd >= 0 && intr_fd >= 0)) {
        reconnect_timer = 0;
        return G_SOURCE_REMOVE;
    }
    if (dial_fd < 0) host_dial();
    return G_SOURCE_CONTINUE;
}

static void solicit_up(const uint8_t *pl, int len) {
    char buf[128];
    int n = len < (int)sizeof(buf) - 1 ? len : (int)sizeof(buf) - 1;
    memcpy(buf, pl, n); buf[n] = 0;
    /* payload "seed|name|target" — seed feeds the bdaddr, name the
     * advertised alias, target the host mac (or empty = any) */
    char *a = strchr(buf, '|'), *b = a ? strchr(a + 1, '|') : NULL;
    if (!a || !b) return;
    *a = *b = 0;
    if (strcmp(buf, dev_seed) || !solicited) {
        snprintf(dev_seed, sizeof(dev_seed), "%s", buf);
        bdaddr_apply(buf);
    }
    adapter_set_str("Alias", a + 1);
    snprintf(dev_target, sizeof(dev_target), "%s", b + 1);
    solicited = TRUE;
    adapter_set("Powered", TRUE);
    adapter_connectable();
    /* an armed bt path is a keyboard in pairing mode: advertised,
     * pairable, auto-accepting (our agent answers — no input) */
    adapter_set("Discoverable", TRUE);
    adapter_set("Pairable", TRUE);
    fprintf(stderr, "pkbt: sollicite (%s, %s, %s)\n", dev_seed, a + 1, dev_target);
    if (!reconnect_timer && dev_target[0] &&
        !(ctrl_fd >= 0 && intr_fd >= 0)) {
        host_dial();
        reconnect_timer = g_timeout_add(4000, reconnect_tick, NULL);
    }
}

static void solicit_down(void) {
    /* unconditional — a freshly started pkbt is powered on by
     * bluez_register, and the daemon's first DOWN must still
     * switch the adapter off when no bt link is solicited */
    solicited = FALSE;
    dev_seed[0] = dev_target[0] = 0;
    if (reconnect_timer) { g_source_remove(reconnect_timer); reconnect_timer = 0; }
    if (dial_watch) { g_source_remove(dial_watch); dial_watch = 0; }
    if (dial_fd >= 0) { close(dial_fd); dial_fd = -1; }
    pairing_stop();
    host_drop();
    adapter_set("Discoverable", FALSE);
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
        case 12: to_daemon(MSG_HOSTSTATE, host_connected ? 1 : 0); break;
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
    (void)ch;
    int what = GPOINTER_TO_INT(data);
    if (cond & (G_IO_HUP | G_IO_ERR)) {
        if (what == 2) { close(daemon_fd); daemon_fd = -1; return G_SOURCE_REMOVE; }
        channel_lost(what);
        return G_SOURCE_REMOVE;
    }
    if (what == 0) ctrl_io();
    else if (what == 1) intr_io();
    else daemon_io();
    if ((what == 0 && ctrl_fd < 0) || (what == 1 && intr_fd < 0) ||
        (what == 2 && daemon_fd < 0))
        return G_SOURCE_REMOVE;
    return G_SOURCE_CONTINUE;
}

static void watch_fd(int fd, int what) {
    GIOChannel *ch = g_io_channel_unix_new(fd);
    g_io_add_watch(ch, G_IO_IN | G_IO_HUP | G_IO_ERR, io_watch, GINT_TO_POINTER(what));
    g_io_channel_unref(ch);
}

static gboolean listen_accept(GIOChannel *ch, GIOCondition cond, gpointer data) {
    (void)ch; (void)cond; (void)data;
    int fd = accept4(listen_fd, NULL, NULL, SOCK_NONBLOCK);
    if (fd < 0) return G_SOURCE_CONTINUE;
    if (daemon_fd >= 0) close(daemon_fd);
    daemon_fd = fd;
    fprintf(stderr, "pkbt: daemon connecte\n");
    watch_fd(fd, 2);
    to_daemon(MSG_HOSTSTATE, host_connected ? 1 : 0);
    return G_SOURCE_CONTINUE;
}

/* ---------- agent1 ninonputnooutput ---------- */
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

static void agent_call(GDBusConnection *conn, const gchar *sender, const gchar *path,
                       const gchar *iface, const gchar *method, GVariant *params,
                       GDBusMethodInvocation *inv, gpointer data) {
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

/* ---------- profile1 ---------- */
static const gchar profile_xml[] =
    "<node><interface name='org.bluez.Profile1'>"
    "<method name='Release'/>"
    "<method name='NewConnection'>"
    "<arg type='o' direction='in'/><arg type='h' direction='in'/><arg type='a{sv}' direction='in'/>"
    "</method>"
    "<method name='RequestDisconnection'><arg type='o' direction='in'/></method>"
    "</interface></node>";

static void profile_call(GDBusConnection *conn, const gchar *sender, const gchar *path,
                         const gchar *iface, const gchar *method, GVariant *params,
                         GDBusMethodInvocation *inv, gpointer data) {
    (void)conn; (void)sender; (void)path; (void)iface; (void)data;
    if (!strcmp(method, "NewConnection")) {
        GVariant *v1 = g_variant_get_child_value(params, 1);
        gint32 fdidx = (gint32)g_variant_get_handle(v1);
        g_variant_unref(v1);
        GDBusMessage *msg = g_dbus_method_invocation_get_message(inv);
        GUnixFDList *fdlist = g_dbus_message_get_unix_fd_list(msg);
        int fd = -1;
        if (fdlist) {
            GError *err = NULL;
            fd = g_unix_fd_list_get(fdlist, fdidx, &err);
            if (err) g_error_free(err);
        }
        if (fd < 0) {
            g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR,
                G_DBUS_ERROR_INVALID_ARGS, "fd manquant");
            return;
        }
        int flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        /* the control channel (psm 17) arrives first, interrupt
         * (psm 19) second — order imposed by the hid profile */
        int what = (ctrl_fd < 0) ? 0 : 1;
        l2cap_harden(fd);
        if (!channel_adopt(fd, what)) close(fd);
        g_dbus_method_invocation_return_value(inv, NULL);
    } else if (!strcmp(method, "RequestDisconnection")) {
        host_drop();
        g_dbus_method_invocation_return_value(inv, NULL);
    } else {
        g_dbus_method_invocation_return_value(inv, NULL);
    }
}

/* ---------- enregistrement ---------- */
static char *build_sdp_xml(void) {
    static char hex[sizeof(report_desc) * 2 + 1];
    for (size_t i = 0; i < sizeof(report_desc); i++)
        snprintf(hex + i * 2, 3, "%02X", report_desc[i]);
    return g_strdup_printf(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<record>"
        "<attribute id=\"0x0001\"><sequence><uuid value=\"0x1124\"/></sequence></attribute>"
        "<attribute id=\"0x0004\"><sequence>"
        "<sequence><uuid value=\"0x0100\"/><uint16 value=\"0x0011\"/></sequence>"
        "<sequence><uuid value=\"0x0011\"/></sequence></sequence></attribute>"
        "<attribute id=\"0x0005\"><sequence><uuid value=\"0x1002\"/></sequence></attribute>"
        "<attribute id=\"0x0006\"><sequence>"
        "<uint16 value=\"0x656e\"/><uint16 value=\"0x006a\"/><uint16 value=\"0x0100\"/>"
        "</sequence></attribute>"
        "<attribute id=\"0x0009\"><sequence><sequence>"
        "<uuid value=\"0x1124\"/><uint16 value=\"0x0100\"/>"
        "</sequence></sequence></attribute>"
        "<attribute id=\"0x000d\"><sequence><sequence>"
        "<sequence><uuid value=\"0x0100\"/><uint16 value=\"0x0013\"/></sequence>"
        "<sequence><uuid value=\"0x0011\"/></sequence>"
        "</sequence></sequence></attribute>"
        "<attribute id=\"0x0100\"><text value=\"pi-keyboard\"/></attribute>"
        "<attribute id=\"0x0101\"><text value=\"composite keyboard mouse consumer\"/></attribute>"
        "<attribute id=\"0x0102\"><text value=\"pi-keyboard project\"/></attribute>"
        "<attribute id=\"0x0200\"><uint16 value=\"0x0100\"/></attribute>"
        "<attribute id=\"0x0201\"><uint16 value=\"0x0111\"/></attribute>"
        "<attribute id=\"0x0202\"><uint8 value=\"0xc0\"/></attribute>"
        "<attribute id=\"0x0203\"><uint8 value=\"0x00\"/></attribute>"
        "<attribute id=\"0x0204\"><boolean value=\"true\"/></attribute>"
        "<attribute id=\"0x0205\"><boolean value=\"true\"/></attribute>"
        /* 0x0206 = hid descriptor list — the full composite report */
        "<attribute id=\"0x0206\"><sequence><sequence>"
        "<uint8 value=\"0x22\"/><text encoding=\"hex\" value=\"%s\"/>"
        "</sequence></sequence></attribute>"
        "<attribute id=\"0x0207\"><sequence><sequence>"
        "<uint16 value=\"0x0409\"/><uint16 value=\"0x0100\"/>"
        "</sequence></sequence></attribute>"
        "<attribute id=\"0x020b\"><uint16 value=\"0x0100\"/></attribute>"
        "<attribute id=\"0x020c\"><uint16 value=\"0x0c80\"/></attribute>"
        "<attribute id=\"0x020d\"><boolean value=\"false\"/></attribute>"
        "<attribute id=\"0x020e\"><boolean value=\"false\"/></attribute>"
        /* SSR hints: max latency 48 slots (~30ms) — the host may not let
         * the link idle longer than that, keeping hid reports flowing at
         * gamepad pace instead of the 1s default that stacks up lag */
        "<attribute id=\"0x020f\"><uint16 value=\"0x0030\"/></attribute>"
        "<attribute id=\"0x0210\"><uint16 value=\"0x0030\"/></attribute>"
        "</record>", hex);
}

/* re-read an adapter boolean property */
static gboolean adapter_get_bool(const char *prop) {
    GError *err = NULL;
    GVariant *res = g_dbus_connection_call_sync(bus, "org.bluez", "/org/bluez/hci0",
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

/* registration with bluez — reusable after a bluetoothd restart.
 * local objects (agent/profile) stay registered on the
 * bus; only the calls towards bluez need replaying. */
static gboolean bluez_register(void) {
    GError *err = NULL;

    adapter_set("Powered", TRUE);
    adapter_set("Discoverable", FALSE);
    adapter_set("Pairable", FALSE);
    adapter_connectable();
    if (system("hciconfig hci0 class 0x002540 >/dev/null 2>&1")) { /* best effort */ }

    g_dbus_connection_call_sync(bus, "org.bluez", "/org/bluez",
        "org.bluez.AgentManager1", "RegisterAgent",
        g_variant_new("(os)", "/org/pikeyboard/agent", "NoInputNoOutput"),
        NULL, G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &err);
    if (err) {
        fprintf(stderr, "pkbt: register agent: %s\n", err->message);
        g_error_free(err);
        err = NULL;
    }
    g_dbus_connection_call_sync(bus, "org.bluez", "/org/bluez",
        "org.bluez.AgentManager1", "RequestDefaultAgent",
        g_variant_new("(o)", "/org/pikeyboard/agent"),
        NULL, G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &err);
    if (err) {
        fprintf(stderr, "pkbt: default agent: %s\n", err->message);
        g_error_free(err);
        err = NULL;
    }

    char *xml = build_sdp_xml();
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&opts, "{sv}", "ServiceRecord", g_variant_new_string(xml));
    g_variant_builder_add(&opts, "{sv}", "RequireAuthentication", g_variant_new_boolean(TRUE));
    g_variant_builder_add(&opts, "{sv}", "RequireAuthorization", g_variant_new_boolean(FALSE));
    GVariant *res = g_dbus_connection_call_sync(bus, "org.bluez", "/org/bluez",
        "org.bluez.ProfileManager1", "RegisterProfile",
        g_variant_new("(osa{sv})", "/org/pikeyboard/profile", HID_UUID, &opts),
        NULL, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &err);
    g_free(xml);
    if (err) {
        if (strstr(err->message, "AlreadyExists")) {
            /* the record is already in bluez — desired state reached */
            g_error_free(err);
        } else {
            fprintf(stderr, "pkbt: register profile: %s\n", err->message);
            g_error_free(err);
            return FALSE;
        }
    }
    if (res) g_variant_unref(res);
    fprintf(stderr, "pkbt: profil hid enregistre\n");

    /* the adapter may still be initializing when bluetoothd
     * starts — the Sets above then fail silently
     * (busy). we require the real state, else full retry. */
    if (!adapter_get_bool("Powered") || !adapter_get_bool("Connectable")) {
        fprintf(stderr, "pkbt: adapter not ready yet — retrying\n");
        return FALSE;
    }
    return TRUE;
}

static guint retry_timer;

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
 * after a bluetoothd restart the profile and agent
 * registration is lost — we replay it automatically. */
static void bluez_owner_changed(GDBusConnection *conn, const gchar *sender,
    const gchar *path, const gchar *iface, const gchar *signal,
    GVariant *params, gpointer data) {
    (void)conn; (void)sender; (void)path; (void)iface; (void)signal; (void)data;
    const gchar *name = NULL, *oldo = NULL, *newo = NULL;
    g_variant_get(params, "(&s&s&s)", &name, &oldo, &newo);
    if (strcmp(name, "org.bluez")) return;
    if (!newo[0] && oldo[0]) {
        bluez_up = FALSE;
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

    /* local dbus objects: agent + profile (persistent, independent of bluez) */
    static const GDBusInterfaceVTable agent_vtable = { agent_call, NULL, NULL };
    GDBusNodeInfo *agent_info = g_dbus_node_info_new_for_xml(agent_xml, NULL);
    guint reg = g_dbus_connection_register_object(bus, "/org/pikeyboard/agent",
        agent_info->interfaces[0], &agent_vtable, NULL, NULL, &err);
    if (!reg) {
        fprintf(stderr, "pkbt: agent object: %s\n", err->message);
        return 1;
    }
    static const GDBusInterfaceVTable profile_vtable = { profile_call, NULL, NULL };
    GDBusNodeInfo *profile_info = g_dbus_node_info_new_for_xml(profile_xml, NULL);
    reg = g_dbus_connection_register_object(bus, "/org/pikeyboard/profile",
        profile_info->interfaces[0], &profile_vtable, NULL, NULL, &err);
    if (!reg) {
        fprintf(stderr, "pkbt: profile object: %s\n", err->message);
        return 1;
    }

    g_dbus_connection_signal_subscribe(bus, "org.freedesktop.DBus",
        "org.freedesktop.DBus", "NameOwnerChanged", "/org/freedesktop/DBus",
        "org.bluez", G_DBUS_SIGNAL_FLAGS_NONE, bluez_owner_changed, NULL, NULL);

    /* initial registration — bluetoothd may not be ready at boot */
    if (bluez_register()) {
        bluez_up = TRUE;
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
    /* listeners l2cap propres */
    int l2c_ctrl = l2cap_listen(17), l2c_intr = l2cap_listen(19);
    if (l2c_ctrl < 0 || l2c_intr < 0) {
        fprintf(stderr, "pkbt: l2cap listen: %s\n", strerror(errno));
        return 1;
    }
    struct bt_security lsec = { .level = BT_SECURITY_MEDIUM };
    setsockopt(l2c_ctrl, SOL_BLUETOOTH, BT_SECURITY, &lsec, sizeof(lsec));
    setsockopt(l2c_intr, SOL_BLUETOOTH, BT_SECURITY, &lsec, sizeof(lsec));
    GIOChannel *cch = g_io_channel_unix_new(l2c_ctrl);
    g_io_add_watch(cch, G_IO_IN, l2cap_accept, GINT_TO_POINTER(0));
    g_io_channel_unref(cch);
    GIOChannel *ich = g_io_channel_unix_new(l2c_intr);
    g_io_add_watch(ich, G_IO_IN, l2cap_accept, GINT_TO_POINTER(1));
    g_io_channel_unref(ich);
    adapter_connectable();
    fprintf(stderr, "pkbt: listeners l2cap psm 17/19 prets\n");

    chmod(PKBT_SOCK, 0660);
    GIOChannel *lch = g_io_channel_unix_new(listen_fd);
    g_io_add_watch(lch, G_IO_IN, listen_accept, NULL);
    g_io_channel_unref(lch);

    g_timeout_add(4, flush_tick, NULL);
    g_timeout_add_seconds(30, stats_tick, NULL);

    loop = g_main_loop_new(NULL, FALSE);
    fprintf(stderr, "pkbt: in service\n");
    g_main_loop_run(loop);
    return 0;
}
