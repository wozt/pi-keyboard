/*
 * pkdaemon - pi-keyboard phase 0002 critical-path daemon
 *
 * Reads key events from the physical keyboard through evdev (exclusive
 * grab), applies configurable shortcuts, and routes HID reports according
 * to the active mode (wired / wireless / both) to the Pico over UART
 * and/or to wireless transports. Event-driven (epoll), non-blocking I/O,
 * static memory only in the hot path.
 *
 * Privacy: this daemon never logs key values. Diagnostics expose counters
 * and timing only.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/input.h>
#include <linux/usbdevice_fs.h>
#include <net/if.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>
#include <sched.h>
#include <signal.h>
#include <ctype.h>
#include "pkuv.h"

#include "pk_protocol.h"
#include "pk_keymap.h"
#include "pkrouter.h"
#include "pkgraph.h"
#include "../../common/patchbay/pkcap.h"
#include "../../common/gamepad/pkgamepad.h"

#define PKD_MAX_INPUTS 8
#define PKD_UART_TXBUF 2048
#define PKD_MAX_EVENTS 32
#define PKD_MAX_UDP_TARGETS 4
#define PKD_MAX_CLIENTS 4
#define PKD_LAT_SAMPLES 256
#define PKD_CONFIG_PATH "/etc/pi-keyboard/pkdaemon.conf"
#define PKD_CONFIG_FALLBACK "./pkdaemon.conf"
#define PKD_CONTROL_SOCK "/run/pi-keyboard/control.sock"
#define PKD_CONTROL_SOCK_FALLBACK "/tmp/pi-keyboard-control.sock"

/* radio packet format: 'P' 'K' '0' '1' type seq16le payload */
#define PKR_MAGIC0 'P'
#define PKR_MAGIC1 'K'
#define PKR_MAGIC2 '0'
#define PKR_MAGIC3 '1'
#define PKD_KBD_REPORT_LEN 17  /* 1 modifier byte + 16 byte bitmap */

#define PKR_MAGIC0_V2 'P'
#define PKR_MAGIC1_V2 'K'
#define PKR_MAGIC2_V2 '0'
#define PKR_MAGIC3_V2 '2'

#define PKR_TYPE_KEYBOARD 1
#define PKR_TYPE_CONSUMER 2
#define PKR_TYPE_RELEASE_ALL 3
#define PKR_TYPE_MOUSE 4
#define PKR_TYPE_PROBE 5
#define PKR_TYPE_GAMEPAD 6
#define PKR_TYPE_NAME 7            /* periodic "<agg>-<transport>" device
                                    * naming frame for pkrecv */

/* the legacy mode (wired/wireless/both) is kept only to read the old
 * configuration and migrate it into links — it no longer drives any
 * routing decision: the pkmodel graph is the only source. */
enum pk_mode { MODE_WIRED = 0, MODE_WIRELESS = 1, MODE_BOTH = 2 };

struct input_dev {
    int fd;
    char name[256];
    bool is_mouse;
    char busid[64];          /* "1-1.4" — resolved via sysfs at capture time */
    uint8_t fns;             /* bitmask of enum pkfn_kind (pkcap) */
    uint8_t fns_primary;     /* functions actually carried by this node */
    /* state held by this device — allows removing only its
     * contribution on disconnect, and reseeding after EVIOCGKEY */
    uint8_t held[16];        /* bitmap of hid usages <0x80 pressed */
    uint8_t held_mod;        /* modifiers pressed */
    uint16_t held_consumer;  /* consumer usage pressed (0 = none) */
    uint8_t held_buttons;    /* mouse buttons pressed */
    bool    held_pending;    /* EVIOCGKEY state awaiting routing */
    struct pkgp_report gamepad;
    struct input_absinfo gamepad_abs[ABS_MAX + 1];
    uint8_t gamepad_abs_valid[ABS_MAX + 1];
    unsigned long ev_count;
    unsigned long rel_count;
};

struct udp_target {
    int fd;
    struct sockaddr_storage addr;
    socklen_t addrlen;
    bool valid;
    uint64_t tx_packets;
    uint64_t tx_errors;
    char hostport[128];
    /* reception proofs: PKA2 acknowledgements from the receiver (pkrecv v3+).
     * no permanent probe traffic — we only probe a degraded endpoint,
     * at a slow rate, to leave it a way back. */
    bool ack_ever;
    uint64_t last_ack_us;
    uint64_t last_probe_us;
    uint64_t ack_count;
    uint64_t last_tx_us;    /* useful traffic emission — probes excluded */
    uint64_t last_name_us;  /* last PKR_TYPE_NAME emission */
};

static struct input_dev inputs[PKD_MAX_INPUTS];
static int input_count;
static int uart_fd = -1;
static int epoll_fd = -1;
static volatile sig_atomic_t running = 1;

/* configuration */
static enum pk_mode mode = MODE_WIRED;
static bool udp_enabled;
static char config_path[256] = PKD_CONFIG_PATH;
static char uart_path_cfg[64] = "/dev/serial0";
static char match_cfg[128] = "";
static uint32_t baud_cfg = 2000000;
static bool shortcut_enabled = true;
/* pause+Fn (f1..f9): pc selection — moves the logical selection
 * (active_pc) and the usb cable binding together.
 * pause+N (1..9): protocol selection on the selected pc —
 * 1=usb 2=udp 3=usbip-virt 4=bt-zero 5=bt-pico 6=usbip-real(toggle),
 * 7..9 reserved.
 * pause+a: back to automatic priority. */
static const int8_t sc_tr_map[9] = {
    PKT_USB_PICO, PKT_UDP_ZERO, PKT_USBIP_VIRT, PKT_BT_ZERO,
    PKT_BT_PICO, PKT_USBIP_REAL, -1, -1, -1,
};
static char sc_pc[12][64] = {
    "pause+f1", "pause+f2", "pause+f3", "pause+f4", "pause+f5",
    "pause+f6", "pause+f7", "pause+f8", "pause+f9", "pause+f10",
    "pause+f11", "pause+f12",
};
static char sc_tr[9][64] = {
    "pause+1", "pause+2", "pause+3", "pause+4", "pause+5",
    "pause+6", "pause+7", "pause+8", "pause+9",
};
static char sc_trauto[64] = "pause+a";
static char sc_cycle[64] = "pause+0";
static char sc_btpair[64] = "pause+b";
/* The persisted graph (aggregators, inputs, outputs) is the routing
 * source of truth: the engine compiles a table on every mutation. */
static struct pkg_graph_config graph_cfg;

/* UART TX ring buffer, static memory only */
static uint8_t txbuf[PKD_UART_TXBUF];
static size_t tx_head, tx_tail;
static uint32_t tx_overruns;

/* wireless */
static struct udp_target udp_targets[PKD_MAX_UDP_TARGETS];
static struct pkrouter router;
/* execution layer: endpoint (pc, ep) -> slot in udp_targets, -1 if none */
static int ep_udp_slot[PKRT_MAX_PCS][PKRT_MAX_EPS];
static int udp_target_count;

/* ---------- per-pc capability state ----------
 * companion reports (PKCAP1 on udp/7214) are the authoritative source
 * for "installed" facts; the daemon derives effective states from
 * those + its own observations (ack flow, pkbt link, usb owner,
 * backends). survives graph rebuilds — keyed by pc id. */
struct pc_capinfo {
    char id[PKRT_ID_LEN];
    uint8_t in_use;
    /* companion-reported facts (raw bits, trusted after secret check) */
    uint8_t rep_installed[PKT_COUNT];
    uint8_t rep_configured[PKT_COUNT];
    uint8_t rep_active[PKT_COUNT];
    uint8_t rep_pico;                 /* pico usb detected locally */
    uint8_t has_report;               /* at least one valid report */
    char companion_ver[16];
    char machine_id[40];
    char os_ver[48];
    char arch[16];
    uint64_t report_ms;               /* last report, monotonic ms */
    /* pairing secret — authenticates PKCAP1 */
    char secret[24];
    /* remote access provisioning */
    char ssh_user[32];
    uint16_t ssh_port;
    uint8_t ssh_ok;                   /* key access verified */
    uint8_t wg_installed;
    uint8_t wg_configured;
    uint8_t wg_active;
    /* pk-agent's per-bt-transport link state (btz=/btp= fields):
     * idle/blocked/pairing/connecting/connected/error + bonded flag */
    char bt_astate[PKT_COUNT][16];
    uint8_t bt_abond[PKT_COUNT];
    /* derived — recomputed by caps_update() */
    uint8_t state[PKT_COUNT];         /* enum pkcap_state */
    uint8_t reported[PKT_COUNT];
    char reason[PKT_COUNT][64];
};
static struct pc_capinfo pc_caps[PKRT_MAX_PCS];
static struct pc_capinfo *caps_slot(const char *id);

/* A metadata entry is the authority for an overlay address.  Keeping this
 * separate from the LAN address prevents an old endpoint from becoming a
 * clear-text fallback after a secure peer has been provisioned. */
static const char *pc_wg_ip(const char *id) {
    for (int i = 0; i < graph_cfg.pc_meta_count; i++)
        if (!strcmp(graph_cfg.pc_meta[i].id, id)) return graph_cfg.pc_meta[i].wg_ip;
    return "";
}

static bool pc_wg_target_ok(const struct pkrt_pc *pc, const char *hostport) {
    const char *want = pc_wg_ip(pc->id);
    char host[64], *colon;
    struct in_addr addr;
    if (!want[0] || !hostport || strlen(hostport) >= sizeof(host)) return false;
    snprintf(host, sizeof(host), "%s", hostport);
    colon = strrchr(host, ':');
    if (colon) *colon = 0;
    return inet_pton(AF_INET, host, &addr) == 1 && !strcmp(host, want);
}

/* ---------- graph engine ----------
 * per-aggregator composed HID state (each aggregator builds its own
 * NKRO/mouse/consumer reports from the functions wired to it) */
struct agg_rt {
    uint8_t  mod;
    uint8_t  bitmap[16];
    uint16_t consumer;
    uint8_t  mouse_buttons;
    /* per-use press counters: two keyboards holding the same
     * key must keep it pressed while either one holds it — the bit
     * is set when the counter reaches 1, cleared at 0 */
    uint8_t  key_counts[128];
    uint8_t  mod_counts[8];
    uint8_t  btn_counts[8];
    int      mouse_dx, mouse_dy, mouse_wheel;
    struct pkgp_report gamepad;
    bool     d_kbd, d_cons, d_mouse, d_gamepad;
};
static struct agg_rt agg_st[PKM_MAX_AGGS];

/* deduplicated effective endpoint: (pc, materialized transport) fed by
 * one or more aggregators; reports are merged before sending */
struct eng_out {
    int      pc;          /* index router.pc */
    int      ep;          /* -2 = usb pico, sinon index endpoint */
    uint8_t  aggs;        /* mask of aggregator indices feeding it */
    uint32_t kinds;       /* mask 1<<pkfn_kind actually carried */
};
#define ENG_MAX_OUT (PKRT_MAX_PCS * (PKRT_MAX_EPS + 1))
static struct eng_out eng_out[ENG_MAX_OUT];
static int    eng_out_count;
static uint8_t eng_in_agg[PKD_MAX_INPUTS][PKFN_COUNT]; /* input → aggs par kind */
static uint8_t eng_emitted[PKRT_MAX_PCS][PKRT_MAX_EPS + 1]; /* emitted kinds (ep -2 → idx 0) */
static int8_t eng_manual_tr[PKRT_MAX_PCS]; /* per-pc protocol override, -1 = auto */
static struct pkmodel eng_model;
static bool   eng_valid;

static void engine_recompile(void);
static void engine_sync(void);
static void config_save(void);
static void graph_build_current(struct pkmodel *m, struct pkg_state *st);
static void engine_flush_kind(int kind);
static void engine_neutral(void);

/* client of the bluetooth hid service (pkbt) — the bt-zero backend
 * forwards reports to it; pkbt handles bluez/l2cap in its own process
 * for failure isolation (the keyboard daemon must never depend
 * on the bluetooth stack) */
static int bt_fd = -1;
static bool bt_host_connected;
static uint64_t bt_last_connect_try_us;
static uint16_t radio_seq_by_type[8] = {0};

/* keyboard state: NKRO bitmap, bit i of byte b = HID usage b*8+i
 * (usages 0x00-0x7f). Same model as real NKRO mechanical keyboards. */
static uint8_t mod_state;
static uint8_t key_bitmap[16];
static uint16_t consumer_state;
static bool kbd_dirty;
static bool consumer_dirty;

/* mouse state: accumulated deltas emitted as boot mouse reports.
 * buttons bit0=left bit1=right bit2=middle bit3=back bit4=forward */
static uint8_t mouse_buttons;
static int mouse_dx, mouse_dy, mouse_wheel;
static bool mouse_dirty;

/* shortcut suppression: after a combo fires, swallow releases of keys
   that were part of it */
static uint8_t swallow_keys[16];
static uint8_t swallow_modmask;
static int swallow_count;

/* protocol state */
static uint16_t sequence = 1;
static pk_rx_parser_t parser;
static uint64_t last_uart_rx_ms;
static bool wired_healthy = true;

/* statistics (no key data, timing only) */
static uint64_t stat_events;
static uint64_t stat_reports_sent;
static uint64_t stat_uart_bytes;
static uint64_t stat_write_errors;
static uint64_t stat_evdev_to_uart_us_total;
static uint64_t stat_evdev_to_uart_us_max;
/* kernel timestamp -> daemon processing, the true capture latency */
#define PKD_KLAT_SAMPLES 1024
static uint64_t klat_ring[PKD_KLAT_SAMPLES];
static size_t klat_pos;
static uint64_t klat_count;
static uint64_t stat_completions;
static uint64_t stat_roundtrip_us_total;
static uint64_t stat_roundtrip_us_max;
static uint64_t lat_ring[PKD_LAT_SAMPLES];
static size_t lat_pos;
static uint64_t stat_led_frames;
/* last LED state received from the host (HID bit order: 0=num 1=caps
 * 2=scroll). persisted so a daemon restart can restore the keyboard
 * LEDs even though the host only emits LED output reports on change. */
static uint8_t host_led_state;
static bool host_led_known;
static void led_state_restore(void);
static void apply_leds_to_keyboards(uint8_t leds);
static uint64_t stat_shortcuts;
static uint64_t stat_mode_switches;
static uint64_t started_us;
static bool usb_inv_dirty = true;   /* inventory cache (see graph_build_current) */

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

/* stall instrumentation: any loop section slower than PKD_STALL_US is
 * logged with its name — locates what freezes the evdev->uart path */
#define PKD_STALL_US 2000
#define TIMED(name, expr) do { \
    uint64_t t0_ = now_us(); \
    expr; \
    uint64_t d_ = now_us() - t0_; \
    if (d_ > PKD_STALL_US) \
        fprintf(stderr, "pkdaemon: stall %s %lluus\n", \
                name, (unsigned long long)d_); \
} while (0)

/* ---------- UART ---------- */

static speed_t baud_constant(uint32_t baud) {
    switch (baud) {
        case 115200: return B115200;
        case 460800: return B460800;
        case 921600: return B921600;
        case 1000000: return B1000000;
        case 2000000: return B2000000;
        default: return B115200;
    }
}

static int uart_open(const char *path, uint32_t baud) {
    int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) return -1;
    struct termios tio;
    if (tcgetattr(fd, &tio) != 0) { close(fd); return -1; }
    cfmakeraw(&tio);
    tio.c_cflag |= CLOCAL | CREAD;
    tio.c_cc[VMIN] = 0;
    tio.c_cc[VTIME] = 0;
    speed_t spd = baud_constant(baud);
    cfsetispeed(&tio, spd);
    cfsetospeed(&tio, spd);
    if (tcsetattr(fd, TCSANOW, &tio) != 0) { close(fd); return -1; }
    tcflush(fd, TCIOFLUSH);
    return fd;
}

static int uart_set_baud(int fd, uint32_t baud) {
    struct termios tio;
    if (tcgetattr(fd, &tio) != 0) return -1;
    speed_t spd = baud_constant(baud);
    cfsetispeed(&tio, spd);
    cfsetospeed(&tio, spd);
    return tcsetattr(fd, TCSANOW, &tio);
}

static bool send_frame(uint8_t type, const uint8_t *payload, uint16_t len);
static void send_frame_ctrl(uint8_t type, const uint8_t *payload, uint16_t len);
static void tx_defer_pump(void);
static bool txbuf_drain(void);

/* ---------- robust baud negotiation ----------
 *
 * the pico always boots at 115200 and the daemon then negotiates a
 * fast baud; restarting one without the other leaves both ends
 * desynchronized (incident-0001 cause 3). so we probe bauds
 * until we get a response, then align — never a blind SET_BAUD. */

static volatile int probe_got_frame;
static void probe_on_frame(void *ctx, const pk_frame_t *f) {
    (void)ctx; (void)f;
    probe_got_frame = 1;
}
static void probe_on_err(void *ctx, uint8_t err) { (void)ctx; (void)err; }

/* returns 1 if a valid frame comes back at `baud` within wait_ms. the
 * 0x00 sent first resynchronizes the pico's cobs parser: a partial
 * frame in progress is dropped at the delimiter. */
static int pico_probe_baud(int fd, uint32_t baud, int wait_ms) {
    if (uart_set_baud(fd, baud) < 0) return 0;
    tcflush(fd, TCIOFLUSH);
    uint8_t req[16];
    size_t n = pk_encode_message(PK_MSG_GET_VERSION, (uint16_t)(sequence + 900), NULL, 0, req + 1, sizeof(req) - 1);
    if (!n) return 0;
    req[0] = 0;
    if (write(fd, req, n + 1) < 0) return 0;
    pk_rx_parser_t p;
    pk_rx_parser_init(&p, probe_on_frame, probe_on_err, NULL);
    probe_got_frame = 0;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double end = ts.tv_sec + ts.tv_nsec / 1e9 + wait_ms / 1000.0;
    uint8_t buf[256];
    for (;;) {
        clock_gettime(CLOCK_MONOTONIC, &ts);
        if (ts.tv_sec + ts.tv_nsec / 1e9 >= end || probe_got_frame) break;
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        if (poll(&pfd, 1, 25) > 0) {
            ssize_t r = read(fd, buf, sizeof(buf));
            if (r > 0) for (ssize_t j = 0; j < r; j++) pk_rx_parser_push(&p, buf[j]);
        }
    }
    return probe_got_frame;
}

/* sweeps bauds, aligns to baud_cfg, verifies; returns the active baud.
 * if the pico answers at a baud but never reaches baud_cfg (SET_BAUD
 * lost, baud switch raced), the link MUST stay at the answering baud —
 * forcing baud_cfg there strands the link permanently (pico at
 * 115200, daemon at 2M → resync loop that never recovers). */
static uint32_t pico_baud_handshake(void) {
    static const uint32_t bauds[] = {115200, 460800, 921600, 1000000, 2000000};
    for (size_t i = 0; i < sizeof(bauds) / sizeof(bauds[0]); i++) {
        if (!pico_probe_baud(uart_fd, bauds[i], 350)) continue;
        if (bauds[i] != baud_cfg) {
            uint8_t pl[4];
            pk_put_u32le(pl, baud_cfg);
            send_frame_ctrl(PK_MSG_SET_BAUD, pl, 4);
            txbuf_drain();
            usleep(40000);
        }
        for (int t = 0; t < 4; t++)
            if (pico_probe_baud(uart_fd, baud_cfg, 350)) return baud_cfg;
        /* target baud unreachable — fall back to the answering baud so
         * the link stays usable; a later resync retries baud_cfg */
        if (pico_probe_baud(uart_fd, bauds[i], 350)) {
            uart_set_baud(uart_fd, bauds[i]);
            fprintf(stderr, "pkdaemon: pico link degraded at %u baud (target %u)\n",
                    bauds[i], baud_cfg);
            return bauds[i];
        }
        /* the pico moved on (SET_BAUD applied late): keep sweeping —
         * it will be found again at a higher baud */
    }
    uart_set_baud(uart_fd, baud_cfg);
    return 0;
}

static size_t txbuf_used(void) { return (tx_head - tx_tail) % PKD_UART_TXBUF; }
static size_t txbuf_free(void) { return PKD_UART_TXBUF - 1 - txbuf_used(); }

static bool txbuf_queue(const uint8_t *data, size_t len) {
    if (len > txbuf_free()) {
        tx_overruns++;
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        txbuf[tx_head] = data[i];
        tx_head = (tx_head + 1) % PKD_UART_TXBUF;
    }
    return true;
}

static bool txbuf_drain(void) {
    tx_defer_pump();   /* deferred control frames go first, fifo */
    while (tx_tail != tx_head) {
        uint8_t chunk[256];
        size_t n = 0;
        while (tx_tail != tx_head && n < sizeof(chunk)) {
            chunk[n++] = txbuf[tx_tail];
            tx_tail = (tx_tail + 1) % PKD_UART_TXBUF;
        }
        ssize_t wr = write(uart_fd, chunk, n);
        if (wr < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                tx_tail = (tx_tail + PKD_UART_TXBUF - n) % PKD_UART_TXBUF;
                return false;
            }
            stat_write_errors++;
            wired_healthy = false;
            return false;
        }
        stat_uart_bytes += (uint64_t)wr;
        if ((size_t)wr < n) {
            tx_tail = (tx_tail + PKD_UART_TXBUF - (n - (size_t)wr)) % PKD_UART_TXBUF;
            return false;
        }
    }
    return true;
}

/* ---------- protocol send ---------- */

static bool send_frame(uint8_t type, const uint8_t *payload, uint16_t len) {
    uint8_t encoded[PK_MAX_ENCODED_SIZE];
    size_t n = pk_encode_message(type, sequence, payload, len, encoded, sizeof(encoded));
    sequence = (uint16_t)((sequence + 1) & 0xffff);
    if (!sequence) sequence = 1;
    return n && txbuf_queue(encoded, n);
}

/* control frames (BT_UP/BT_TLV/SET_BAUD/…) must never be dropped
 * silently — when the tx ring is full they park here and are retried
 * at the head of every txbuf_drain(), in fifo order. hid state frames
 * stay droppable: a lost report is corrected by the next one, a lost
 * command is a desync. */
#define TX_DEFER_MAX 16
static struct {
    uint8_t type;
    uint16_t len;
    uint8_t payload[512];
} tx_defer[TX_DEFER_MAX];
static int tx_defer_n;

static void send_frame_ctrl(uint8_t type, const uint8_t *payload, uint16_t len) {
    if (tx_defer_n == 0 && send_frame(type, payload, len)) return;
    if (tx_defer_n >= TX_DEFER_MAX || len > sizeof(tx_defer[0].payload)) {
        tx_overruns++;
        fprintf(stderr, "pkdaemon: uart ctrl frame 0x%02x lost (defer full)\n", type);
        return;
    }
    tx_defer[tx_defer_n].type = type;
    tx_defer[tx_defer_n].len = len;
    if (len) memcpy(tx_defer[tx_defer_n].payload, payload, len);
    tx_defer_n++;
}

static void tx_defer_pump(void) {
    while (tx_defer_n) {
        if (!send_frame(tx_defer[0].type, tx_defer[0].payload, tx_defer[0].len))
            return;
        memmove(&tx_defer[0], &tx_defer[1],
                (tx_defer_n - 1) * sizeof(tx_defer[0]));
        tx_defer_n--;
    }
}

/* udp v2 session identity: persistent emitter (machine-id hash) +
 * generation (daemon start time) — restarts are explicitly
 * recognized receiver-side; packets from a stale generation
 * are ignored. */
static uint32_t udp_emitter_id;
static uint32_t udp_generation;

static void udp_session_init(void) {
    udp_emitter_id = 0x9e3779b9u;
    FILE *f = fopen("/etc/machine-id", "r");
    if (f) {
        char buf[64] = {0};
        if (fgets(buf, sizeof(buf), f)) {
            for (const char *p = buf; *p && *p != '\n'; p++)
                udp_emitter_id = udp_emitter_id * 33u ^ (uint8_t)*p;
        }
        fclose(f);
    }
    /* strictly increasing, persisted generation: time(NULL) alone
     * produces the same value on quick restarts, and the
     * receiver couldn't tell the new session from
     * the old one. a counter incremented on every start guarantees
     * monotonicity regardless of the clock. */
    const char *genpath = "/var/lib/pi-keyboard/generation";
    uint32_t gen = 0;
    f = fopen(genpath, "r");
    if (f) {
        if (fscanf(f, "%u", &gen) != 1) gen = 0;
        fclose(f);
    }
    if (!gen) gen = (uint32_t)time(NULL);
    gen++;
    mkdir("/var/lib/pi-keyboard", 0755);
    f = fopen(genpath, "w");
    if (f) {
        fprintf(f, "%u\n", gen);
        fclose(f);
    }
    udp_generation = gen;
}

/* udp send to a single slot — execution layer, no decision */
static void udp_send_one(int slot, uint8_t type, const uint8_t *payload, size_t len) {
    if (slot < 0 || slot >= udp_target_count) return;
    struct udp_target *t = &udp_targets[slot];
    if (!t->valid) return;
    uint8_t pkt[40];
    pkt[0] = PKR_MAGIC0_V2;
    pkt[1] = PKR_MAGIC1_V2;
    pkt[2] = PKR_MAGIC2_V2;
    pkt[3] = PKR_MAGIC3_V2;
    pkt[4] = type;
    uint8_t tslot = type < 8 ? type : 0;
    uint16_t seq = ++radio_seq_by_type[tslot];
    if (!seq) seq = ++radio_seq_by_type[tslot];
    pkt[5] = (uint8_t)(seq & 0xff);
    pkt[6] = (uint8_t)(seq >> 8);
    pk_put_u32le(pkt + 7, udp_emitter_id);
    pk_put_u32le(pkt + 11, udp_generation);
    if (len > sizeof(pkt) - 15) len = sizeof(pkt) - 15;
    memcpy(pkt + 15, payload, len);
    ssize_t n = sendto(t->fd, pkt, 15 + len, MSG_DONTWAIT,
                       (struct sockaddr *)&t->addr, t->addrlen);
    if (n < 0) t->tx_errors++;
    else {
        t->tx_packets++;
        if (type != PKR_TYPE_PROBE) t->last_tx_us = now_us();
    }
}

static uint64_t route_now_ms(void);
static int pc_cur_transport(int pi);

/* receive PKA2 acknowledgements on the slot's emission socket —
 * the receiver replies to the packets' source address, so acks
 * arrive on the same unconnected socket. */
static void udp_recv_ack(int slot) {
    if (slot < 0 || slot >= udp_target_count) return;
    struct udp_target *t = &udp_targets[slot];
    if (!t->valid) return;
    for (;;) {
        uint8_t buf[32];
        ssize_t n = recv(t->fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n < 0) break;
        if (n < 14) continue;
        if (buf[0] != 'P' || buf[1] != 'K' || buf[2] != 'A' || buf[3] != '2') continue;
        uint32_t em = (uint32_t)(buf[4] | (buf[5] << 8) | (buf[6] << 16) | ((uint32_t)buf[7] << 24));
        uint32_t gen = (uint32_t)(buf[8] | (buf[9] << 8) | (buf[10] << 16) | ((uint32_t)buf[11] << 24));
        /* ignore acks from an old generation or another
         * emitter — they prove nothing about the current session */
        if (em != udp_emitter_id || gen != udp_generation) continue;
        t->ack_ever = true;
        t->last_ack_us = now_us();
        t->ack_count++;
    }
}

/* event-driven udp endpoint health evaluation, called on
 * every main loop iteration (no thread, no dedicated
 * timer). feeds router proof and health.
 *
 * semantics:
 * - never acked -> healthy best-effort (v1/v2 receiver compat
 *   that emit no acks)
 * - recent acks -> PROOF_ACKED, healthy
 * - acks interrupted for 4s -> PROOF_LOST, unhealthy: failover.
 *   a PKR_TYPE_PROBE is then sent every 3s — an idempotent packet
 *   with no HID-state effect — to offer a way back when the
 *   receiver becomes reachable again. no probes on a healthy endpoint. */
static void udp_health_evaluate(void) {
    uint64_t now = now_us();
    for (int pi = 0; pi < router.pc_count; pi++) {
        struct pkrt_pc *pc = &router.pc[pi];
        for (int e = 0; e < pc->ep_count; e++) {
            if (pc->ep[e].type != PKRT_UDP_ZERO) continue;
            int slot = ep_udp_slot[pi][e];
            if (slot < 0 || slot >= udp_target_count || !udp_targets[slot].valid) continue;
            struct udp_target *t = &udp_targets[slot];
            if (!t->ack_ever) {
                /* never acked: healthy best-effort (v1/v2 compat) */
                pkrt_set_ep_proof(pc, e, PKRT_PROOF_NONE);
                pkrt_set_ep_health(pc, e, true, route_now_ms());
            } else if (now - t->last_ack_us < 4000000ull) {
                pkrt_set_ep_proof(pc, e, PKRT_PROOF_ACKED);
                pkrt_set_ep_health(pc, e, true, route_now_ms());
            } else if (t->last_tx_us && now - t->last_tx_us < 4000000ull) {
                /* real traffic recently emitted AND acks interrupted:
                 * real failure — failover. without recent emission the
                 * missing acks just mean the endpoint is idle. */
                pkrt_set_ep_proof(pc, e, PKRT_PROOF_LOST);
                pkrt_set_ep_health(pc, e, false, route_now_ms());
            } else if (pc->ep_proof[e] == PKRT_PROOF_LOST) {
                /* degraded endpoint: slow idempotent probe to offer
                 * a way back. healthy endpoints are never
                 * probed — no permanent diagnostic traffic. the probe
                 * emits, so it re-evaluates the failure next pass. */
                pkrt_set_ep_health(pc, e, false, route_now_ms());
                if (now - t->last_probe_us > 3000000ull) {
                    t->last_probe_us = now;
                    udp_send_one(slot, PKR_TYPE_PROBE, NULL, 0);
                }
            }
            /* periodic "<agg>-udp-zero" name frame while a link is
             * actively routed over this endpoint — names the
             * receiver's uinput device and keeps it materialized on
             * an idle-but-solicited link. silence >6s means teardown */
            if (now - t->last_name_us > 2000000ull) {
                struct pkmodel *m = &eng_model;
                for (int li = 0; li < m->link_count; li++) {
                    const struct pklink *l = &m->link[li];
                    if (!l->active || l->transport != PKT_UDP_ZERO) continue;
                    if (strcmp(m->pc[l->pc].id, router.pc[pi].id)) continue;
                    if (l->target[0] && strcmp(l->target, "any") &&
                        pc->ep[e].target[0] &&
                        strcmp(pc->ep[e].target, l->target)) continue;
                    const char *base = l->agg >= 0 ? m->agg[l->agg].name :
                                       l->fn >= 0 ? m->fn[l->fn].name :
                                       l->dev >= 0 ? m->dev[l->dev].name : "";
                    if (!base[0]) break;
                    char nm[25];
                    snprintf(nm, sizeof(nm), "%.16s-udp-zero", base);
                    t->last_name_us = now;
                    udp_send_one(slot, PKR_TYPE_NAME, (const uint8_t *)nm,
                                 strlen(nm));
                    break;
                }
            }
        }
    }
}

static uint64_t route_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

/* ---------- client bluetooth pkbt ---------- */
#define BT_MSG_UP   30              /* daemon → pkbt: "seed|name|target" */
#define BT_MSG_DOWN 31              /* daemon → pkbt: power off */
static char bt_solicit_key[192];
static bool bt_solicited;
static bool uvr_master = true;   /* usbip-real master switch (Pause+5) */
static void bt_solicit_sync(void);
static void usb_id_sync(void);
static void gp_count_sync(void);
static char usb_id_key[192];
static int8_t gp_count_sent = -1;
static void bt_peer_note(void);
static void btp_peer_note(void);

/* connected-peer observability — pkbt reports peer+encryption on
 * MSG_HOSTSTATE (v8), the pico on PK_MSG_BT_STATE (v9). last_pc is
 * the last pc that actually held the link; persisted, drives the
 * patchbay's per-link truth */
static char bt_peer_addr[18];
static bool bt_peer_enc;
static char btp_peer_addr[18];
static bool btp_peer_enc;
static char bt_last_pc[PKM_ID_LEN];
static char btp_last_pc[PKM_ID_LEN];
static bool btp_host_connected;
static void uvr_toggle(const char *reason) {
    uvr_master = !uvr_master;
    fprintf(stderr, "pkdaemon: usbip-real export %s (%s)\n",
            uvr_master ? "ON" : "OFF", reason);
    engine_recompile();
}

static void bt_client_connect(void) {
    if (bt_fd >= 0) return;
    uint64_t now = now_us();
    if (now - bt_last_connect_try_us < 3000000ull) return;
    bt_last_connect_try_us = now;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (fd < 0) return;
    struct sockaddr_un un = {0};
    un.sun_family = AF_UNIX;
    snprintf(un.sun_path, sizeof(un.sun_path), "%s", "/run/pi-keyboard/pkbt.sock");
    if (connect(fd, (struct sockaddr *)&un, sizeof(un)) < 0) {
        close(fd);
        return;
    }
    bt_fd = fd;
    if (epoll_fd >= 0) {
        struct epoll_event ev = { .events = EPOLLIN, .data.u32 = 0x800 };
        epoll_ctl(epoll_fd, EPOLL_CTL_ADD, bt_fd, &ev);
    }
    /* request the host connection state, then re-assert the
     * solicitation state — pkbt may have (re)started meanwhile */
    uint8_t q[2] = { 12, 0 };
    send(bt_fd, q, 2, MSG_DONTWAIT);
    bt_solicit_key[0] = 0;
    bt_solicit_sync();
}

static void bt_client_drop(void) {
    if (bt_fd < 0) return;
    if (epoll_fd >= 0) epoll_ctl(epoll_fd, EPOLL_CTL_DEL, bt_fd, NULL);
    close(bt_fd);
    bt_fd = -1;
    bt_host_connected = false;
}

static void bt_client_io(void) {
    uint8_t buf[64];
    ssize_t n = recv(bt_fd, buf, sizeof(buf), MSG_DONTWAIT);
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
        bt_client_drop();
        return;
    }
    if (n < 0) return;
    size_t off = 0;
    while (off + 2 <= (size_t)n) {
        uint8_t type = buf[off], len = buf[off + 1];
        if (off + 2 + len > (size_t)n) break;
        if (type == 20 && len == 1) {
            /* led pushed by the bluetooth host: same handling as
             * a led from the usb host — common source of truth */
            host_led_state = buf[off + 2];
            host_led_known = true;
            apply_leds_to_keyboards(host_led_state);
            stat_led_frames++;
        } else if (type == 21 && len >= 1) {
            /* v1: [connected]; v8: [connected][encrypted][peer 6] */
            bt_host_connected = buf[off + 2] != 0;
            if (len >= 8) {
                bt_peer_enc = buf[off + 3] != 0;
                if (bt_host_connected)
                    snprintf(bt_peer_addr, sizeof(bt_peer_addr),
                             "%02X:%02X:%02X:%02X:%02X:%02X",
                             buf[off + 4], buf[off + 5], buf[off + 6],
                             buf[off + 7], buf[off + 8], buf[off + 9]);
                else { bt_peer_addr[0] = 0; bt_peer_enc = false; }
                bt_peer_note();
            }
        }
        off += 2 + len;
    }
}

static void bt_send_report(uint8_t type, const uint8_t *payload, size_t len) {
    if (bt_fd < 0) return;
    /* UP payloads carry "seed|name|target" — well past a hid report */
    uint8_t msg[160];
    if (len + 2 > sizeof(msg)) return;
    msg[0] = type;
    msg[1] = (uint8_t)len;
    if (len) memcpy(msg + 2, payload, len);
    if (send(bt_fd, msg, len + 2, MSG_DONTWAIT) < 0) bt_client_drop();
}

/* commande d'association bluetooth (raccourci pause+b / api) */
static void bt_pairing_start(void) {
    bt_client_connect();
    if (bt_fd >= 0) {
        uint8_t msg[2] = { 10, 0 };
        send(bt_fd, msg, 2, MSG_DONTWAIT);
    }
    /* the same gesture opens the pico's discoverable window too */
    if (wired_healthy) {
        uint8_t sec = 60;
        send_frame_ctrl(PK_MSG_BT_PAIR, &sec, 1);
    }
}

/* ---------- bluetooth solicitation ----------
 * the adapter is powered only while the bt path is solicited: a bt
 * link wired on the selected pc AND an explicit bt protocol pick
 * (auto never arms the radio — a standby bt link is never promoted
 * automatically). drawing the cable initiates the connection;
 * Pause+1..9 on another transport powers it off.
 * UP carries "seed|name|target": the advertised device takes the
 * feeding aggregator's name and a per-source derived bdaddr. */
/* the two bluetooth transports are mutually exclusive — the user
 * selects ONE ble path, never both at once.  only a manual override
 * arms a radio: in auto a standby bt link can never be promoted
 * (pkt_auto_eligible excludes bt), so soliciting it would connect the
 * host for nothing — the radio powers up on an explicit pick only */
static int bt_pick_tr(int pi) {
    if (eng_manual_tr[pi] == PKT_BT_ZERO) return PKT_BT_ZERO;
    if (eng_manual_tr[pi] == PKT_BT_PICO) return PKT_BT_PICO;
    return -1;
}

/* highest gamepad aggregator index +1 feeding outputs on the given
 * transport type(s) to a pc — the peripheral only needs that many
 * independent gamepad slots, not a fixed bank of eight. tr2 may be
 * -1 to check a single type. */
static int gp_slots_for(int pi, int tr0, int tr2) {
    if (pi < 0) return 0;
    int need = 0;
    for (int oi = 0; oi < eng_out_count; oi++) {
        struct eng_out *o = &eng_out[oi];
        if (o->pc != pi || !(o->kinds & (1u << PKFN_GAMEPAD))) continue;
        int et;
        if (o->ep == -2) et = PKRT_USB;
        else if (o->ep >= 0 && o->ep < router.pc[pi].ep_count)
            et = router.pc[pi].ep[o->ep].type;
        else continue;
        if (et != tr0 && et != tr2) continue;
        for (int a = 0; a < 8; a++)
            if (o->aggs & (1u << a) && a + 1 > need) need = a + 1;
    }
    return need;
}

static void bt_solicit_sync(void) {
    int pi = -1;
    for (int i = 0; i < router.pc_count; i++)
        if (!strcmp(router.pc[i].id, router.active_pc)) { pi = i; break; }
    char seed[PKM_ID_LEN] = "", name[PKM_NAME_LEN] = "", target[18] = "";
    if (pi >= 0 && bt_pick_tr(pi) == PKT_BT_ZERO) {
        struct pkmodel *m = &eng_model;
        for (int li = 0; li < m->link_count && !seed[0]; li++) {
            const struct pklink *l = &m->link[li];
            if (!l->active || l->transport != PKT_BT_ZERO) continue;
            if (strcmp(m->pc[l->pc].id, router.pc[pi].id)) continue;
            /* the pc's single bt ep carries the host target */
            for (int e = 0; e < router.pc[pi].ep_count; e++)
                if (router.pc[pi].ep[e].type == PKRT_BT_ZERO &&
                    strcmp(router.pc[pi].ep[e].target, "any")) {
                    snprintf(target, sizeof(target), "%s",
                             router.pc[pi].ep[e].target);
                    break;
                }
            if (!target[0] && strcmp(l->target, "any"))
                snprintf(target, sizeof(target), "%s", l->target);
            if (!target[0]) continue;    /* no pinned mac, no solicit */
            if (l->agg >= 0) {
                snprintf(seed, sizeof(seed), "%s", m->agg[l->agg].id);
                snprintf(name, sizeof(name), "%s", m->agg[l->agg].name);
            } else if (l->fn >= 0) {
                snprintf(seed, sizeof(seed), "%s", m->fn[l->fn].id);
                snprintf(name, sizeof(name), "%s", m->fn[l->fn].name);
            } else if (l->dev >= 0) {
                snprintf(seed, sizeof(seed), "%s", m->dev[l->dev].id);
                snprintf(name, sizeof(name), "%s", m->dev[l->dev].name);
            }
        }
    }
    int gp = gp_slots_for(pi, PKRT_BT_ZERO, -1);
    char key[192];
    snprintf(key, sizeof(key), "%s|%s|%s|%s|%d",
             pi >= 0 ? router.pc[pi].id : "", seed, name, target, gp);
    if (!strcmp(key, bt_solicit_key)) return;
    snprintf(bt_solicit_key, sizeof(bt_solicit_key), "%s", key);
    bt_solicited = seed[0] != 0;
    if (bt_fd < 0) return;         /* pkbt down — resent on (re)connect */
    if (seed[0]) {
        char pl[192];
        int n = snprintf(pl, sizeof(pl), "%s|%s|%s|%d",
                         seed, name, target, gp);
        bt_send_report(BT_MSG_UP, (const uint8_t *)pl, (size_t)n);
    } else {
        bt_send_report(BT_MSG_DOWN, NULL, 0);
    }
}

/* the pc whose adapter mac currently holds the link becomes its
 * "last associated" — persisted so the patchbay restores it after a
 * daemon restart */
static void bt_last_pc_note(int ep_type, const char *peer, char *slot,
                            size_t cap) {
    if (!peer[0]) return;
    for (int i = 0; i < router.pc_count; i++)
        for (int e = 0; e < router.pc[i].ep_count; e++)
            if (router.pc[i].ep[e].type == ep_type &&
                !strcasecmp(router.pc[i].ep[e].target, peer)) {
                if (strcmp(slot, router.pc[i].id)) {
                    snprintf(slot, cap, "%s", router.pc[i].id);
                    config_save();
                }
                return;
            }
}

static void bt_peer_note(void) {
    if (bt_host_connected)
        bt_last_pc_note(PKRT_BT_ZERO, bt_peer_addr, bt_last_pc,
                        sizeof(bt_last_pc));
}

static void btp_peer_note(void) {
    if (btp_host_connected)
        bt_last_pc_note(PKRT_BT_PICO, btp_peer_addr, btp_last_pc,
                        sizeof(btp_last_pc));
}

/* ---------- bt-pico solicitation ----------
 * same rule as bt-zero, but the bt service runs on the pico w's
 * cyw43439: the daemon pushes UP/DOWN as uart frames, the firmware
 * radioes the composite hid device. host state flows back in
 * PK_MSG_BT_STATE. */
static char btp_solicit_key[192];
static char btp_solicit_target[18];
static char btp_solicit_payload[192];   /* "seed|name|target" for re-assert */
static bool btp_solicited;

/* ---------- bt-pico link key persistence ----------
 * the pico keeps bonds in ram (no writable flash for tlv) and reports
 * each learned key over uart — we persist them keyed by host mac and
 * push the key back right after BT_UP so a pico reboot does not cost
 * a re-pair on the host. */
#define BTP_LKEY_PATH "/var/lib/pi-keyboard/btkeys"
#define BTP_LKEY_MAX 8
static struct { char mac[18]; uint8_t key[16]; uint8_t type; } btp_lkeys[BTP_LKEY_MAX];
static int btp_lkey_count;

static int btp_lkey_find(const char *mac) {
    for (int i = 0; i < btp_lkey_count; i++)
        if (!strcasecmp(btp_lkeys[i].mac, mac)) return i;
    return -1;
}

static void btp_lkey_save(void) {
    mkdir("/var/lib/pi-keyboard", 0700);
    FILE *f = fopen(BTP_LKEY_PATH ".tmp", "w");
    if (!f) return;
    /* sm link keys — never world/group readable */
    fchmod(fileno(f), 0600);
    for (int i = 0; i < btp_lkey_count; i++) {
        fprintf(f, "%s\t", btp_lkeys[i].mac);
        for (int b = 0; b < 16; b++) fprintf(f, "%02x", btp_lkeys[i].key[b]);
        fprintf(f, "\t%u\n", btp_lkeys[i].type);
    }
    fclose(f);
    rename(BTP_LKEY_PATH ".tmp", BTP_LKEY_PATH);
}

static void btp_lkey_load(void) {
    FILE *f = fopen(BTP_LKEY_PATH, "r");
    if (!f) return;
    char mac[18], hex[40];
    unsigned type;
    while (btp_lkey_count < BTP_LKEY_MAX &&
           fscanf(f, "%17s %32s %u", mac, hex, &type) == 3) {
        int i = btp_lkey_count, ok = strlen(hex) == 32;
        for (int b = 0; b < 16 && ok; b++)
            ok = sscanf(hex + 2 * b, "%2hhx", &btp_lkeys[i].key[b]) == 1;
        if (!ok) continue;
        snprintf(btp_lkeys[i].mac, sizeof(btp_lkeys[0].mac), "%s", mac);
        btp_lkeys[i].type = (uint8_t)type;
        btp_lkey_count++;
    }
    fclose(f);
}

/* report from the pico: [bd_addr msb-first(6)][key(16)][type(1)] */
static void btp_lkey_store(const uint8_t *addr, const uint8_t *key,
                           uint8_t type) {
    char mac[18];
    snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
             addr[0], addr[1], addr[2], addr[3], addr[4], addr[5]);
    int i = btp_lkey_find(mac);
    if (i < 0) {
        if (btp_lkey_count >= BTP_LKEY_MAX) i = btp_lkey_count - 1;
        else i = btp_lkey_count++;
    }
    snprintf(btp_lkeys[i].mac, sizeof(btp_lkeys[0].mac), "%s", mac);
    memcpy(btp_lkeys[i].key, key, 16);
    btp_lkeys[i].type = type;
    btp_lkey_save();
    fprintf(stderr, "pkdaemon: bt-pico link key stored for %s\n", mac);
}

/* ---------- bt-pico LE bond persistence ----------
 * the pico's le_device_db lives in ram — it reports every tlv record
 * mutation (PK_MSG_BT_TLV_RPT, [tag u32][data], tag-only = deleted)
 * and we push the snapshot back after BT_UP (PK_MSG_BT_TLV). records
 * are opaque index-tagged blobs; a pico reboot no longer costs a
 * re-pair on the host. */
#define BTP_TLV_PATH "/var/lib/pi-keyboard/btle"
#define BTP_TLV_MAX 32
#define BTP_TLV_DMAX 200
static struct {
    uint32_t tag;
    uint16_t len;
    uint8_t data[BTP_TLV_DMAX];
} btp_tlv[BTP_TLV_MAX];
static int btp_tlv_count;
static bool btp_tlv_pushed = true;    /* snapshot applied — confirmed by
                                       * the pico, not just queued */
static int btl_tlv_expect;            /* records sent in the pending push */
static int btl_tlv_pushes;            /* unconfirmed push attempts */
static uint64_t btl_tlv_push_ms;
static int pico_tlv_applied = -1;     /* fw counter (status byte 51);
                                       * -1 = firmware does not report */
static bool btl_tlv_warned;

static int btp_tlv_find(uint32_t tag) {
    for (int i = 0; i < btp_tlv_count; i++)
        if (btp_tlv[i].tag == tag) return i;
    return -1;
}

static void btp_tlv_save(void) {
    mkdir("/var/lib/pi-keyboard", 0700);
    FILE *f = fopen(BTP_TLV_PATH ".tmp", "w");
    if (!f) return;
    /* le bond key material — never world/group readable */
    fchmod(fileno(f), 0600);
    for (int i = 0; i < btp_tlv_count; i++) {
        fprintf(f, "%08x\t", btp_tlv[i].tag);
        for (int b = 0; b < btp_tlv[i].len; b++)
            fprintf(f, "%02x", btp_tlv[i].data[b]);
        fprintf(f, "\n");
    }
    fclose(f);
    rename(BTP_TLV_PATH ".tmp", BTP_TLV_PATH);
}

static void btp_tlv_load(void) {
    FILE *f = fopen(BTP_TLV_PATH, "r");
    if (!f) return;
    unsigned tag;
    char hex[2 * BTP_TLV_DMAX + 1];
    /* the scan field width must stay < sizeof(hex) — a wider one
     * overflows the buffer before the length check ever runs */
    while (btp_tlv_count < BTP_TLV_MAX &&
           fscanf(f, "%8x\t%400s", &tag, hex) == 2) {
        size_t n = strlen(hex);
        if (n % 2 || n / 2 > BTP_TLV_DMAX) continue;
        bool ok = true;
        for (size_t i = 0; i < n; i++)
            if (!isxdigit((unsigned char)hex[i])) { ok = false; break; }
        if (!ok) continue;
        int i = btp_tlv_count++;
        btp_tlv[i].tag = tag;
        btp_tlv[i].len = (uint16_t)(n / 2);
        for (size_t b = 0; b < n; b += 2)
            sscanf(hex + b, "%2hhx", &btp_tlv[i].data[b / 2]);
    }
    fclose(f);
}

static void btp_tlv_report(const uint8_t *payload, int len) {
    if (len < 4) return;
    uint32_t tag = pk_get_u32le(payload);
    if (len == 4) {                     /* tombstone */
        int i = btp_tlv_find(tag);
        if (i >= 0) {
            memmove(&btp_tlv[i], &btp_tlv[i + 1],
                    (btp_tlv_count - i - 1) * sizeof(*btp_tlv));
            btp_tlv_count--;
            btp_tlv_save();
        }
        return;
    }
    int dlen = len - 4;
    if (dlen > BTP_TLV_DMAX) return;
    int i = btp_tlv_find(tag);
    if (i < 0) {
        if (btp_tlv_count >= BTP_TLV_MAX) return;
        i = btp_tlv_count++;
        btp_tlv[i].tag = tag;
        btp_tlv[i].len = 0;
    }
    if (btp_tlv[i].len == dlen &&
        !memcmp(btp_tlv[i].data, payload + 4, dlen)) return;  /* echo */
    memcpy(btp_tlv[i].data, payload + 4, dlen);
    btp_tlv[i].len = (uint16_t)dlen;
    btp_tlv_pushed = false;
    btl_tlv_pushes = 0;
    btl_tlv_warned = false;
    pico_tlv_applied = pico_tlv_applied < 0 ? -1 : 0;
    btp_tlv_save();
}

static void btp_push_up(void);
static void btp_solicit_sync(void) {
    int pi = -1;
    for (int i = 0; i < router.pc_count; i++)
        if (!strcmp(router.pc[i].id, router.active_pc)) { pi = i; break; }
    char seed[PKM_ID_LEN] = "", name[PKM_NAME_LEN] = "", target[18] = "";
    if (pi >= 0 && bt_pick_tr(pi) == PKT_BT_PICO) {
        struct pkmodel *m = &eng_model;
        for (int li = 0; li < m->link_count && !seed[0]; li++) {
            const struct pklink *l = &m->link[li];
            if (!l->active || l->transport != PKT_BT_PICO) continue;
            if (strcmp(m->pc[l->pc].id, router.pc[pi].id)) continue;
            for (int e = 0; e < router.pc[pi].ep_count; e++)
                if (router.pc[pi].ep[e].type == PKRT_BT_PICO &&
                    strcmp(router.pc[pi].ep[e].target, "any")) {
                    snprintf(target, sizeof(target), "%s",
                             router.pc[pi].ep[e].target);
                    break;
                }
            if (!target[0] && strcmp(l->target, "any"))
                snprintf(target, sizeof(target), "%s", l->target);
            if (!target[0]) continue;    /* no pinned mac, no solicit */
            if (l->agg >= 0) {
                snprintf(seed, sizeof(seed), "%s", m->agg[l->agg].id);
                snprintf(name, sizeof(name), "%s", m->agg[l->agg].name);
            } else if (l->fn >= 0) {
                snprintf(seed, sizeof(seed), "%s", m->fn[l->fn].id);
                snprintf(name, sizeof(name), "%s", m->fn[l->fn].name);
            } else if (l->dev >= 0) {
                snprintf(seed, sizeof(seed), "%s", m->dev[l->dev].id);
                snprintf(name, sizeof(name), "%s", m->dev[l->dev].name);
            }
        }
    }
    char key[192];
    snprintf(key, sizeof(key), "%s|%s|%s|%s",
             pi >= 0 ? router.pc[pi].id : "", seed, name, target);
    if (!strcmp(key, btp_solicit_key)) return;
    snprintf(btp_solicit_key, sizeof(btp_solicit_key), "%s", key);
    snprintf(btp_solicit_target, sizeof(btp_solicit_target), "%s", target);
    btp_solicited = seed[0] != 0;
    snprintf(btp_solicit_payload, sizeof(btp_solicit_payload),
             "%s|%s|%s", seed, name, target);
    if (!wired_healthy) return;      /* resent when the uart comes back */
    btp_push_up();
}

/* pushes BT_UP + the host's bond (or a pairing window when never
 * bonded). idempotent on the pico — safe to re-assert. */
static void btp_push_up(void) {
    if (!btp_solicited) {
        send_frame_ctrl(PK_MSG_BT_DOWN, NULL, 0);
        return;
    }
    fprintf(stderr, "pkdaemon: bt-pico push_up (%s)\n", btp_solicit_payload);
    send_frame_ctrl(PK_MSG_BT_UP, (const uint8_t *)btp_solicit_payload,
               (uint16_t)strlen(btp_solicit_payload));
    /* push the persisted LE bond snapshot when it changed or the pico
     * rebooted — the pico applies records only for absent tags. stays
     * unconfirmed until the pico reports it applied them (status byte
     * 51, or its le db count on older firmwares); the status handler
     * re-pushes while unconfirmed. */
    if (!btp_tlv_pushed) {
        for (int i = 0; i < btp_tlv_count; i++) {
            uint8_t pl[4 + BTP_TLV_DMAX];
            pk_put_u32le(pl, btp_tlv[i].tag);
            memcpy(pl + 4, btp_tlv[i].data, btp_tlv[i].len);
            send_frame_ctrl(PK_MSG_BT_TLV, pl, 4 + btp_tlv[i].len);
        }
        btl_tlv_expect = btp_tlv_count;
        btl_tlv_pushes++;
        btl_tlv_push_ms = route_now_ms();
        if (btp_tlv_count)
            fprintf(stderr, "pkdaemon: bt-pico pushed %d LE bond records "
                    "(awaiting apply confirmation)\n", btp_tlv_count);
        if (btp_tlv_count == 0)
            btp_tlv_pushed = true;      /* nothing to apply — trivially done */
    }
    int li = btp_solicit_target[0] && strcmp(btp_solicit_target, "any")
                 ? btp_lkey_find(btp_solicit_target) : -1;
    if (li >= 0) {
        /* known host → hand back its bond before the first dial.
         * wire + lk_db addresses are msb-first (bd_addr_t order) */
        uint8_t kl[23];
        int ok = sscanf(btp_solicit_target,
                        "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx",
                        &kl[0], &kl[1], &kl[2], &kl[3], &kl[4], &kl[5]) == 6;
        if (ok) {
            memcpy(kl + 6, btp_lkeys[li].key, 16);
            kl[22] = btp_lkeys[li].type;
            send_frame_ctrl(PK_MSG_BT_LKEY, kl, 23);
        }
    } else {
        /* never bonded → open the pairing window so the host
         * agent can claim us on first sight */
        send_frame_ctrl(PK_MSG_BT_PAIR, &(uint8_t){60}, 1);
    }
}

/* ---------- usbip-virt solicitation ----------
 * same power rule as bt: the gadget is materialized (configfs →
 * vudc → usbipd -e export) only while a usbip-virt link is wired on
 * the selected pc and the protocol choice allows it. the pc's client
 * attaches the exported device — "auto-accepted". one vudc for now:
 * the armed pc owns it (uv_owner_pi). */
static char uv_solicit_key[160];
static int  uv_owner_pi = -1;
static void uv_solicit_sync(void) {
    int pi = -1;
    for (int i = 0; i < router.pc_count; i++)
        if (!strcmp(router.pc[i].id, router.active_pc)) { pi = i; break; }
    char seed[PKM_ID_LEN] = "", name[PKM_NAME_LEN] = "";
    int arm_ep = -1;
    if (pi >= 0 &&
        (eng_manual_tr[pi] == -1 || eng_manual_tr[pi] == PKT_USBIP_VIRT)) {
        struct pkmodel *m = &eng_model;
        for (int li = 0; li < m->link_count && !seed[0]; li++) {
            const struct pklink *l = &m->link[li];
            if (!l->active || l->transport != PKT_USBIP_VIRT) continue;
            if (strcmp(m->pc[l->pc].id, router.pc[pi].id)) continue;
            for (int e = 0; e < router.pc[pi].ep_count; e++)
                if (router.pc[pi].ep[e].type == PKRT_USBIP &&
                    !router.pc[pi].ep[e].usbip_real &&
                    (!l->target[0] || !strcmp(l->target, "any") ||
                     !strcmp(router.pc[pi].ep[e].target, l->target))) {
                    arm_ep = e; break;
                }
            if (l->agg >= 0) {
                snprintf(seed, sizeof(seed), "%s", m->agg[l->agg].id);
                snprintf(name, sizeof(name), "%s", m->agg[l->agg].name);
            } else if (l->fn >= 0) {
                snprintf(seed, sizeof(seed), "%s", m->fn[l->fn].id);
                snprintf(name, sizeof(name), "%s", m->fn[l->fn].name);
            } else if (l->dev >= 0) {
                snprintf(seed, sizeof(seed), "%s", m->dev[l->dev].id);
                snprintf(name, sizeof(name), "%s", m->dev[l->dev].name);
            }
        }
    }
    char key[160];
    snprintf(key, sizeof(key), "%s|%s|%s",
             pi >= 0 ? router.pc[pi].id : "", seed, name);
    bool changed = strcmp(key, uv_solicit_key) != 0;
    if (changed) snprintf(uv_solicit_key, sizeof(uv_solicit_key), "%s", key);
    /* re-assert every sync: an interrupted bind/udc loss must heal,
     * uv_wanted is idempotent and only touches configfs on drift.
     * the gadget's product carries the transport tag — the host sees
     * one device per path: "<agg>-usbip-virt" */
    char uname[PKM_NAME_LEN + 16];
    snprintf(uname, sizeof(uname), "%s%s", name,
             name[0] ? "-usbip-virt" : "");
    uv_wanted(seed[0] != 0, uname);
    uv_owner_pi = seed[0] ? pi : -1;
    if (seed[0] && arm_ep >= 0 &&
        (!router.pc[pi].ep[arm_ep].target[0] ||
         !strcmp(router.pc[pi].ep[arm_ep].target, "any")))
        snprintf(router.pc[pi].ep[arm_ep].target,
                 sizeof(router.pc[pi].ep[arm_ep].target), "%s", uv_device());
}

/* ---------- transport backend abstraction ----------
 *
 * each transport type has a backend registered here. the router
 * decides WHICH endpoint to use, the backend knows HOW to emit.
 * types without an implementation (bluetooth, usbip until the backend
 * exists) are explicitly unavailable: never marked healthy,
 * never routed — we don't pass them off as udp. */
struct pk_backend {
    int type;             /* enum pkrt_type, -2 for physical usb */
    const char *name;
    bool implemented;
    /* emit a report. for usb: uart uart_msg frame. for udp:
     * udp_type datagram to the endpoint's slot. returns 0 ok. */
    int (*emit)(int pc_index, int ep, uint8_t uart_msg, uint8_t udp_type,
                const uint8_t *payload, size_t len);
};

static int backend_usb_emit(int pc_index, int ep, uint8_t uart_msg, uint8_t udp_type,
                            const uint8_t *payload, size_t len) {
    (void)pc_index; (void)ep;
    /* The Pico owns eight HID gamepad interfaces, indexed by the logical
     * aggregator id carried as the first byte. */
    if (udp_type == PKR_TYPE_GAMEPAD) {
        if (len != PKGP_REPORT_LEN + 1) return -1;
        uint8_t hid[PKGP_REPORT_LEN + 1];
        struct pkgp_report report;
        hid[0] = payload[0];
        pkgp_decode(&report, payload + 1);
        pkgp_hid_encode(hid + 1, &report);
        send_frame(PK_MSG_HID_GAMEPAD, hid, sizeof(hid));
        return 0;
    }
    return send_frame(uart_msg, payload, (uint16_t)len) ? 0 : -1;
}

static int backend_udp_emit(int pc_index, int ep, uint8_t uart_msg, uint8_t udp_type,
                            const uint8_t *payload, size_t len) {
    (void)uart_msg;
    udp_send_one(ep_udp_slot[pc_index][ep], udp_type, payload, len);
    return 0;
}

static int backend_bt_emit(int pc_index, int ep, uint8_t uart_msg, uint8_t udp_type,
                            const uint8_t *payload, size_t len) {
    (void)pc_index; (void)ep; (void)uart_msg;
    /* mapping type udp -> type pkbt: kbd 1->1, consumer 2->2, mouse 4->3 */
    uint8_t btype = 0;
    if (udp_type == PKR_TYPE_KEYBOARD) btype = 1;
    else if (udp_type == PKR_TYPE_CONSUMER) btype = 2;
    else if (udp_type == PKR_TYPE_MOUSE) btype = 3;
    /* [aggregate id][16B report]; pkbt turns the id into HID report-id 4..11. */
    else if (udp_type == PKR_TYPE_GAMEPAD) {
        if (len != PKGP_REPORT_LEN + 1) return -1;
        btype = 4;
    }
    else return 0;
    if (udp_type == PKR_TYPE_GAMEPAD) {
        uint8_t hid[PKGP_REPORT_LEN + 1];
        struct pkgp_report report;
        hid[0] = payload[0];
        pkgp_decode(&report, payload + 1);
        pkgp_hid_encode(hid + 1, &report);
        bt_send_report(btype, hid, sizeof(hid));
    } else {
        bt_send_report(btype, payload, len);
    }
    return 0;
}

static int backend_usbip_emit(int pc_index, int ep, uint8_t uart_msg, uint8_t udp_type,
                              const uint8_t *payload, size_t len) {
    (void)uart_msg;
    struct pkrt_pc *pc = &router.pc[pc_index];
    if (ep < 0 || ep >= pc->ep_count) return -1;
    if (pc->ep[ep].usbip_real) return -1;     /* usbip-real: step E */
    /* The Zero's f_hid kernel has four function slots, so the virtual
     * composite exposes one gamepad function.  The aggregate id remains in
     * the daemon/UDP protocol but is not part of the HID report. */
    int kind;
    if (udp_type == PKR_TYPE_KEYBOARD)       kind = 0;
    else if (udp_type == PKR_TYPE_CONSUMER)  kind = 1;
    else if (udp_type == PKR_TYPE_MOUSE)     kind = 2;
    else if (udp_type == PKR_TYPE_GAMEPAD) {
        if (len != PKGP_REPORT_LEN + 1) return -1;
        uint8_t hid[PKGP_REPORT_LEN];
        struct pkgp_report report;
        pkgp_decode(&report, payload + 1);
        pkgp_hid_encode(hid, &report);
        return uv_emit(3, hid, sizeof(hid));
    }
    else return 0;
    return uv_emit(kind, payload, len);
}

/* bt-pico: same composite report ids as bt-zero (kbd 1, consumer 2,
 * mouse 3, gamepads 4+aggid), but framed over the uart — the pico's
 * firmware forwards them on the bt interrupt channel. */
static int backend_btp_emit(int pc_index, int ep, uint8_t uart_msg, uint8_t udp_type,
                            const uint8_t *payload, size_t len) {
    (void)pc_index; (void)ep; (void)uart_msg;
    uint8_t id = 0;
    if (udp_type == PKR_TYPE_KEYBOARD) id = 1;
    else if (udp_type == PKR_TYPE_CONSUMER) id = 2;
    else if (udp_type == PKR_TYPE_MOUSE) id = 3;
    else if (udp_type == PKR_TYPE_GAMEPAD) {
        if (len != PKGP_REPORT_LEN + 1) return -1;
        uint8_t hid[PKGP_REPORT_LEN + 2];
        struct pkgp_report report;
        hid[0] = 4 + payload[0];
        pkgp_decode(&report, payload + 1);
        pkgp_hid_encode(hid + 1, &report);
        send_frame(PK_MSG_BT_HID, hid, PKGP_REPORT_LEN + 1);
        return 0;
    }
    else return 0;
    uint8_t msg[32];
    if (len > sizeof(msg) - 1) return -1;
    msg[0] = id;
    memcpy(msg + 1, payload, len);
    send_frame(PK_MSG_BT_HID, msg, (uint16_t)(len + 1));
    return 0;
}

static const struct pk_backend pk_backends[] = {
    { -2,             "usb",      true,  backend_usb_emit },
    { PKRT_UDP_ZERO,  "udp-zero", true,  backend_udp_emit },
    { PKRT_USBIP,     "usbip",    true,  backend_usbip_emit },
    { PKRT_BT_ZERO,   "bt-zero",  true,  backend_bt_emit },
    { PKRT_BT_PICO,   "bt-pico",  true,  backend_btp_emit },
};

static const struct pk_backend *backend_for(int transport_type) {
    for (size_t i = 0; i < sizeof(pk_backends) / sizeof(pk_backends[0]); i++)
        if (pk_backends[i].type == transport_type) return &pk_backends[i];
    return NULL;
}

/* emit on a specific endpoint via its backend. transport: -2 usb,
 * else endpoint index in the pc. unimplemented types are
 * silently ignored — they can never be selected by the
 * router anyway since they're never healthy. */
static int backend_emit(int pc_index, int transport, uint8_t uart_msg, uint8_t udp_type,
                        const uint8_t *payload, size_t len) {
    int type = -2;
    if (transport >= 0) {
        struct pkrt_pc *pc = &router.pc[pc_index];
        if (transport >= pc->ep_count) return -1;
        type = pc->ep[transport].type;
    }
    const struct pk_backend *be = backend_for(type);
    if (!be || !be->implemented || !be->emit) return -1;
    return be->emit(pc_index, transport, uart_msg, udp_type, payload, len);
}

/* types without an implemented backend can never be healthy —
 * feed the router accordingly at each evaluation */
static void backend_health_enforce(void) {
    for (int pi = 0; pi < router.pc_count; pi++) {
        struct pkrt_pc *pc = &router.pc[pi];
        for (int e = 0; e < pc->ep_count; e++) {
            const struct pk_backend *be = backend_for(pc->ep[e].type);
            if (!be || !be->implemented) {
                pkrt_set_ep_health(pc, e, false, route_now_ms());
                continue;
            }
            /* bluetooth: the transport only exists when the host is actually
             * connected to the pkbt service — never "connected" on
             * configuration alone */
            if (pc->ep[e].type == PKRT_BT_ZERO) {
                bool healthy = bt_fd >= 0 && bt_host_connected;
                pkrt_set_ep_health(pc, e, healthy, route_now_ms());
                if (healthy) pkrt_set_ep_proof(pc, e, PKRT_PROOF_ACKED);
            }
            /* bt-pico: the uart is the carrier, the firmware reports
             * host attachment in PK_MSG_BT_STATE */
            if (pc->ep[e].type == PKRT_BT_PICO) {
                bool healthy = wired_healthy && btp_host_connected;
                pkrt_set_ep_health(pc, e, healthy, route_now_ms());
                if (healthy) pkrt_set_ep_proof(pc, e, PKRT_PROOF_ACKED);
            }
            /* usbip-virt: healthy when the gadget is armed for THIS
             * pc (single vudc — only the solicited pc owns it).
             * usbip-real stays unimplemented — never healthy. */
            if (pc->ep[e].type == PKRT_USBIP && !pc->ep[e].usbip_real) {
                bool healthy = uv_ready() && uv_owner_pi == pi;
                pkrt_set_ep_health(pc, e, healthy, route_now_ms());
                if (healthy) pkrt_set_ep_proof(pc, e, PKRT_PROOF_ACKED);
            }
        }
    }
}

/* neutral state for transport/PC transitions (always zero) */
static void emit_neutral_kind(int pc_index, int transport, int kind) {
    static const uint8_t kbd_zero[PKD_KBD_REPORT_LEN] = {0};
    static const uint8_t mouse_zero[4] = {0};
    static const uint8_t consumer_zero[2] = {0};
    uint8_t gamepad_zero[PKGP_REPORT_LEN + 1] = {0};
    switch (kind) {
    case PKFN_KEYBOARD:
        backend_emit(pc_index, transport, PK_MSG_HID_REPORT, PKR_TYPE_KEYBOARD,
                     kbd_zero, sizeof(kbd_zero));
        break;
    case PKFN_MOUSE:
        backend_emit(pc_index, transport, PK_MSG_HID_MOUSE, PKR_TYPE_MOUSE,
                     mouse_zero, sizeof(mouse_zero));
        break;
    case PKFN_CONSUMER:
        backend_emit(pc_index, transport, PK_MSG_HID_CONSUMER, PKR_TYPE_CONSUMER,
                     consumer_zero, sizeof(consumer_zero));
        break;
    case PKFN_GAMEPAD:
        for (int a = 0; a < PKM_MAX_AGGS; a++) {
            gamepad_zero[0] = (uint8_t)a;
            backend_emit(pc_index, transport, 0, PKR_TYPE_GAMEPAD,
                         gamepad_zero, sizeof(gamepad_zero));
        }
        break;
    }
}

/* ---------- keyboard state -> HID reports ---------- */

/* key repeat (value 2) and presses of an already-held key are idempotent
 * with a bitmap; usages >= 0x80 cannot be represented and are dropped */
static uint64_t stat_bitmap_drops;

static void push_key(uint8_t hid) {
    if (!hid || hid >= 0x80) {
        stat_bitmap_drops++;
        return;
    }
    key_bitmap[hid >> 3] |= (uint8_t)(1u << (hid & 7));
}

static void release_key(uint8_t hid) {
    if (!hid || hid >= 0x80) return;
    key_bitmap[hid >> 3] &= (uint8_t)~(1u << (hid & 7));
}

/* ---------- outputs ----------
 * the compiled graph (eng_out) alone decides emissions: every report
 * follows the aggregator→transport→pc links projected by pkm_project. */

static void flush_reports(void) {
    if (!eng_valid) return;
    engine_flush_kind(PKFN_KEYBOARD);
    engine_flush_kind(PKFN_CONSUMER);
    engine_flush_kind(PKFN_MOUSE);
    engine_flush_kind(PKFN_GAMEPAD);
    kbd_dirty = false;
    consumer_dirty = false;
}

/* release everything on all outputs; used on exit, UART loss, route change */
static void release_all(void) {
    mod_state = 0;
    memset(key_bitmap, 0, sizeof(key_bitmap));
    consumer_state = 0;
    mouse_buttons = 0;
    mouse_dx = mouse_dy = mouse_wheel = 0;
    memset(agg_st, 0, sizeof(agg_st));
    for (int i = 0; i < PKD_MAX_INPUTS; i++) {
        memset(inputs[i].held, 0, sizeof(inputs[i].held));
        inputs[i].held_mod = 0;
        inputs[i].held_consumer = 0;
        inputs[i].held_buttons = 0;
    }
    /* neutralize every effectively-fed endpoint — no key can
     * stay stuck on a path the graph just closed */
    engine_neutral();
    /* explicit release-all for the pico: a volatile command that
     * survives even if a neutral report frame was lost in flight */
    send_frame_ctrl(PK_MSG_HID_RELEASE_ALL, NULL, 0);
    kbd_dirty = false;
    consumer_dirty = false;
}

/* ---------- shortcuts ---------- */

/* parse "ctrl+alt+shift+1" into modmask + hid key */
static bool pause_held;
static uint64_t pause_last_event_us;

#define PKD_MOD_PAUSE 0x100u

static bool parse_combo(const char *spec, uint16_t *mods, uint8_t *key) {
    *mods = 0;
    *key = 0;
    char buf[64];
    snprintf(buf, sizeof(buf), "%s", spec);
    char *save = NULL;
    for (char *tok = strtok_r(buf, "+", &save); tok; tok = strtok_r(NULL, "+", &save)) {
        if (!strcmp(tok, "ctrl")) *mods |= 0x01 | 0x10;
        else if (!strcmp(tok, "lctrl")) *mods |= 0x01;
        else if (!strcmp(tok, "rctrl")) *mods |= 0x10;
        else if (!strcmp(tok, "shift")) *mods |= 0x02 | 0x20;
        else if (!strcmp(tok, "lshift")) *mods |= 0x02;
        else if (!strcmp(tok, "rshift")) *mods |= 0x20;
        else if (!strcmp(tok, "alt")) *mods |= 0x04 | 0x40;
        else if (!strcmp(tok, "lalt")) *mods |= 0x04;
        else if (!strcmp(tok, "ralt")) *mods |= 0x40;
        else if (!strcmp(tok, "meta") || !strcmp(tok, "gui")) *mods |= 0x08 | 0x80;
        else if (!strcmp(tok, "pause")) *mods |= PKD_MOD_PAUSE;
        else if (strlen(tok) == 1 && tok[0] >= 'a' && tok[0] <= 'z') *key = 0x04 + (uint8_t)(tok[0] - 'a');
        else if (strlen(tok) == 1 && tok[0] >= '1' && tok[0] <= '9') *key = 0x1e + (uint8_t)(tok[0] - '1');
        else if (!strcmp(tok, "0")) *key = 0x27;
        else if (tok[0] == 'f' && atoi(tok + 1) >= 1 && atoi(tok + 1) <= 12) *key = 0x39 + (uint8_t)atoi(tok + 1);
        else return false;
    }
    return *key != 0;
}

struct combo {
    uint16_t mods;
    uint8_t key;
    bool valid;
};

static void swallow_add(uint8_t hid, uint8_t modbit) {
    if (modbit) {
        swallow_modmask |= modbit;
        return;
    }
    if (swallow_count < 16) {
        swallow_keys[swallow_count++] = hid;
    }
}

static bool swallow_contains(uint8_t hid, uint8_t modbit) {
    if (modbit) return (swallow_modmask & modbit) != 0;
    for (int i = 0; i < swallow_count; i++) {
        if (swallow_keys[i] == hid) return true;
    }
    return false;
}

static void swallow_remove(uint8_t hid, uint8_t modbit) {
    if (modbit) {
        swallow_modmask &= (uint8_t)~modbit;
        return;
    }
    for (int i = 0; i < swallow_count; i++) {
        if (swallow_keys[i] == hid) {
            swallow_keys[i] = swallow_keys[--swallow_count];
            return;
        }
    }
}

/* digits are matched on both the top row and the keypad: users naturally
 * use either, the intent is unambiguous */
static bool combo_key_matches(uint8_t combo_key, uint8_t hid) {
    if (combo_key == hid) return true;
    if (combo_key >= 0x1e && combo_key <= 0x27) {
        static const uint8_t kp[10] = {0x59, 0x5a, 0x5b, 0x5c, 0x5d, 0x5e, 0x5f, 0x60, 0x61, 0x62};
        if (hid == kp[combo_key - 0x1e]) return true;
    }
    return false;
}

static bool combo_matches(const struct combo *c, uint8_t hid_key) {
    if (!c->valid || !combo_key_matches(c->key, hid_key)) return false;
    if ((c->mods & PKD_MOD_PAUSE) && !pause_held) return false;
    /* required modifier bits (treating left/right either) must all be down */
    uint8_t need = (uint8_t)(c->mods & 0xff);
    if ((need & 0x01) || (need & 0x10)) {
        if (!(mod_state & 0x11)) return false;
        need &= (uint8_t)~0x11;
    }
    if ((need & 0x02) || (need & 0x20)) {
        if (!(mod_state & 0x22)) return false;
        need &= (uint8_t)~0x22;
    }
    if ((need & 0x04) || (need & 0x40)) {
        if (!(mod_state & 0x44)) return false;
        need &= (uint8_t)~0x44;
    }
    if ((need & 0x08) || (need & 0x80)) {
        if (!(mod_state & 0x88)) return false;
        need &= (uint8_t)~0x88;
    }
    if ((mod_state & need) != need) return false;
    /* no extra modifiers allowed */
    uint8_t allowed = 0;
    if (c->mods & 0x11) allowed |= 0x11;
    if (c->mods & 0x22) allowed |= 0x22;
    if (c->mods & 0x44) allowed |= 0x44;
    if (c->mods & 0x88) allowed |= 0x88;
    if ((mod_state & (uint8_t)~allowed) != 0) return false;
    return true;
}

/* pc selection (Pause+Fn): the user controls one pc at a time — a
 * purely logical choice (active_pc). It NEVER moves usb_owner: the
 * pico usb cable is a physical fact, it stays on the machine it is
 * plugged into — if that isn't the selected pc, usb-pico is simply
 * unusable and the failover group picks the next transport.
 * Held keys on the old destination are neutralized before switching,
 * then the new transport gets a full state sync so held keys survive
 * the hop. */
static void select_pc(int pc_index, const char *reason) {
    if (pc_index < 0 || pc_index >= router.pc_count) return;
    int old = -1;
    for (int i = 0; i < router.pc_count; i++)
        if (!strcmp(router.pc[i].id, router.active_pc)) old = i;
    /* switching flag + new selection visible to the ui BEFORE the
     * heavy work — the graph reports the target pc pending */
    router.pc_switching = 1;
    snprintf(router.active_pc, sizeof(router.active_pc), "%s",
             router.pc[pc_index].id);
    if (old >= 0 && old != pc_index) {
        struct pkrt_pc *opc = &router.pc[old];
        if (opc->cur >= -2) {
            uint8_t m = eng_emitted[old][opc->cur + 1];
            for (int k = 0; m && k < PKFN_COUNT; k++)
                if (m & (1u << k)) emit_neutral_kind(old, opc->cur, k);
        }
    }
    fprintf(stderr, "pkdaemon: selected pc -> %s (%s)\n",
            router.pc[pc_index].id, reason);
    engine_recompile();
    engine_sync();
    router.pc_switching = 0;
    router.tr_pending = pc_cur_transport(pc_index);
    config_save();
}

/* physical claim: the pico usb cable lives on exactly one pc —
 * asserted by the companion's pico detection or manually (PCUSB).
 * Logical selection is unaffected. */
static void claim_usb_owner(int pc_index, const char *reason) {
    if (pc_index < 0 || pc_index >= router.pc_count) return;
    int dirty = !router.pc[pc_index].usb_owner;
    for (int i = 0; i < router.pc_count; i++)
        if (i != pc_index && router.pc[i].usb_owner) {
            router.pc[i].usb_owner = 0;
            dirty = 1;
        }
    router.pc[pc_index].usb_owner = 1;
    if (!dirty) return;
    fprintf(stderr, "pkdaemon: usb pico -> %s (%s)\n",
            router.pc[pc_index].id, reason);
    /* the cable landing here is a connection event: return this pc to
     * auto priority so usb takes over — one-shot, like the mount edge
     * in pico_usb_mounted_set (covers claim arriving after the edge) */
    eng_manual_tr[pc_index] = -1;
    engine_recompile();
    config_save();
}

/* resolved emitting transport of a pc → PKT_* or -1 (cur: -2 usb
 * cable, -1 nothing, else ep index) */
static int pc_cur_transport(int pi) {
    int cur = router.pc[pi].cur;
    if (cur == -2) return PKT_USB_PICO;
    if (cur < 0 || cur >= router.pc[pi].ep_count) return -1;
    const struct pkrt_endpoint *e = &router.pc[pi].ep[cur];
    if (e->type == PKRT_UDP_ZERO) return PKT_UDP_ZERO;
    if (e->type == PKRT_USBIP)
        return e->usbip_real ? PKT_USBIP_REAL : PKT_USBIP_VIRT;
    if (e->type == PKRT_BT_ZERO) return PKT_BT_ZERO;
    if (e->type == PKRT_BT_PICO) return PKT_BT_PICO;
    return -1;
}

/* protocol selection (Pause+1..9): manual transport override of the
 * selected pc only — remembered per machine, restored when the pc is
 * selected again; tr<0 returns that pc to auto priority. */
static void select_transport(int transport, const char *reason) {
    if (transport >= PKT_COUNT) return;   /* tr7..tr9: reserved slots */
    int pi = -1;
    for (int i = 0; i < router.pc_count; i++)
        if (!strcmp(router.pc[i].id, router.active_pc)) { pi = i; break; }
    if (pi < 0) {
        fprintf(stderr, "pkdaemon: protocol ignored — no selected pc (%s)\n",
                reason);
        return;
    }
    eng_manual_tr[pi] = (int8_t)transport;
    /* pending flag + target visible to the ui BEFORE the recompile —
     * the transport's box/cable highlight orange until it emits */
    router.tr_switching = 1;
    router.tr_pending = transport;
    fprintf(stderr, "pkdaemon: %s protocol -> %s (%s)\n",
            router.pc[pi].id,
            transport < 0 ? "auto" : pkt_name(transport), reason);
    engine_recompile();
    engine_sync();
    router.tr_pending = pc_cur_transport(pi);   /* auto resolves here */
    router.tr_switching = 0;
}

static void fire_combo_action(const char *action) {
    if (action[0] == 'p' && action[1] == 'c') {
        int n = atoi(action + 2);
        if (n >= 1 && n <= 12) select_pc(n - 1, "shortcut");
    }
    else if (action[0] == 't' && action[1] == 'r' && action[2] >= '0' && action[2] <= '9'
        && !action[3]) {
        int n = action[2] - '1';
        if (n < 0) { select_transport(-1, "shortcut"); return; }
        int t = sc_tr_map[n];
        if (t == PKT_USBIP_REAL) uvr_toggle("shortcut");
        else if (t >= 0) select_transport(t, "shortcut");
    }
    else if (!strcmp(action, "tr-auto"))
        select_transport(-1, "shortcut");
    else if (!strcmp(action, "cycle-pc")) {
        int cur = -1;
        for (int i = 0; i < router.pc_count; i++)
            if (!strcmp(router.pc[i].id, router.active_pc)) cur = i;
        if (router.pc_count > 0)
            select_pc((cur + 1) % router.pc_count, "shortcut cycle");
    }
    else if (!strcmp(action, "bt-pair")) bt_pairing_start();
    stat_shortcuts++;
}

static struct combo c_pc[12], c_tr[9], c_trauto, c_cycle, c_btpair;

static void reload_combos(void) {
    for (int i = 0; i < 12; i++)
        c_pc[i].valid = sc_pc[i][0] ? parse_combo(sc_pc[i], &c_pc[i].mods, &c_pc[i].key) : false;
    for (int i = 0; i < 9; i++)
        c_tr[i].valid = sc_tr[i][0] ? parse_combo(sc_tr[i], &c_tr[i].mods, &c_tr[i].key) : false;
    c_trauto.valid = sc_trauto[0] ? parse_combo(sc_trauto, &c_trauto.mods, &c_trauto.key) : false;
    c_cycle.valid = sc_cycle[0] ? parse_combo(sc_cycle, &c_cycle.mods, &c_cycle.key) : false;
    c_btpair.valid = sc_btpair[0] ? parse_combo(sc_btpair, &c_btpair.mods, &c_btpair.key) : false;
}

/* returns true when the event must NOT be forwarded */
/* is this hid usage the trigger key of any defined shortcut? while
 * Pause is held such keys are chord candidates — they must never leak
 * to a machine, whether the full combo matches or not */
static bool shortcut_bound_key(uint8_t hid) {
    if (!hid) return false;
    for (int i = 0; i < 12; i++)
        if (c_pc[i].valid && combo_key_matches(c_pc[i].key, hid)) return true;
    for (int i = 0; i < 9; i++)
        if (c_tr[i].valid && combo_key_matches(c_tr[i].key, hid)) return true;
    if (c_trauto.valid && combo_key_matches(c_trauto.key, hid)) return true;
    if (c_cycle.valid && combo_key_matches(c_cycle.key, hid)) return true;
    if (c_btpair.valid && combo_key_matches(c_btpair.key, hid)) return true;
    return false;
}

static bool shortcut_filter(uint16_t code, int32_t value, uint8_t hid, uint8_t modbit) {
    bool pressed = value != 0;

    /* swallow releases/presses of keys that took part in a fired combo */
    if (swallow_contains(hid, modbit)) {
        if (!pressed) swallow_remove(hid, modbit);
        return true;
    }
    /* chord mode: while Pause is held, a key bound to a shortcut is a
     * shortcut candidate — intercept at the highest level, it is never
     * forwarded even if the full combo doesn't match. Activity on a
     * bound key also proves the chord is still in progress: refresh
     * the latch so a keyboard that emits neither Pause repeats nor a
     * release keeps the shortcut window open. */
    if (pause_held && hid && shortcut_bound_key(hid)) {
        pause_last_event_us = now_us();
        if (!shortcut_enabled || !pressed) return true;
    } else {
        if (!shortcut_enabled || !pressed || !hid) return false;
    }
    /* auto-repeat (value 2) of a swallowed key: swallow too */
    /* combo detection only on fresh key presses */
    const char *action = NULL;
    static const char *const pc_actions[12] = {
        "pc1", "pc2", "pc3", "pc4", "pc5", "pc6",
        "pc7", "pc8", "pc9", "pc10", "pc11", "pc12"
    };
    static const char *const tr_actions[9] = {
        "tr1", "tr2", "tr3", "tr4", "tr5", "tr6", "tr7", "tr8", "tr9"
    };
    for (int i = 0; i < 12 && !action; i++)
        if (c_pc[i].valid && combo_matches(&c_pc[i], hid)) action = pc_actions[i];
    for (int i = 0; i < 9 && !action; i++)
        if (c_tr[i].valid && combo_matches(&c_tr[i], hid)) action = tr_actions[i];
    if (!action && c_trauto.valid && combo_matches(&c_trauto, hid)) action = "tr-auto";
    if (!action && c_cycle.valid && combo_matches(&c_cycle, hid)) action = "cycle-pc";
    else if (!action && c_btpair.valid && combo_matches(&c_btpair, hid)) action = "bt-pair";
    /* a bound key pressed while Pause is held is swallowed even when
     * no combo fires (extra modifiers, unmapped slot…) — it must never
     * reach the machine; its release is swallowed too */
    if (!action) {
        if (pause_held && hid && shortcut_bound_key(hid)) {
            swallow_add(hid, 0);
            return true;
        }
        return false;
    }

    /* a fired pause combo proves Pause is still physically held, even on
     * keyboards that emit neither repeats nor release: refresh the timeout */
    if (pause_held) pause_last_event_us = now_us();
    /* combo fired: suppress this key and the currently held modifiers */
    swallow_add(hid, 0);
    uint8_t mods = mod_state;
    for (int b = 0; b < 8; b++) {
        if (mods & (1u << b)) swallow_add(0, (uint8_t)(1u << b));
    }
    /* clean slate everywhere, then act */
    release_all();
    fire_combo_action(action);
    return true;
}

/* applies a state mutation to every aggregator receiving the
 * function (input idx, kind) — the global state still exists for
 * shortcuts and LEDs; per-aggregator separation enables
 * per-destination routing. */
static void agg_feed_mouse_move(int idx, int dx, int dy, int wheel) {
    if (!eng_valid) return;
    uint8_t am = eng_in_agg[idx][PKFN_MOUSE];
    for (int a = 0; a < PKM_MAX_AGGS && am; a++, am >>= 1) {
        if (!(am & 1)) continue;
        struct agg_rt *s = &agg_st[a];
        s->mouse_dx += dx; s->mouse_dy += dy; s->mouse_wheel += wheel;
        s->d_mouse = true;
    }
}

static void agg_feed_mouse_button(int idx, uint8_t bit, bool pressed) {
    if (!eng_valid) return;
    int b = __builtin_ctz(bit);
    uint8_t am = eng_in_agg[idx][PKFN_MOUSE];
    for (int a = 0; a < PKM_MAX_AGGS && am; a++, am >>= 1) {
        if (!(am & 1)) continue;
        struct agg_rt *s = &agg_st[a];
        if (pressed) {
            if (s->btn_counts[b] < 255 && ++s->btn_counts[b] == 1) {
                s->mouse_buttons |= bit;
                s->d_mouse = true;
            }
        } else if (s->btn_counts[b] > 0 && --s->btn_counts[b] == 0) {
            s->mouse_buttons &= (uint8_t)~bit;
            s->d_mouse = true;
        }
    }
}

static uint8_t mouse_button_bit(uint16_t code) {
    switch (code) {
        case BTN_LEFT: return 0x01;
        case BTN_RIGHT: return 0x02;
        case BTN_MIDDLE: return 0x04;
        case BTN_SIDE: return 0x08;
        case BTN_EXTRA: return 0x10;
        default: return 0;
    }
}

static void mouse_button_event(int idx, uint16_t code, int32_t value) {
    uint8_t bit = mouse_button_bit(code);
    if (!bit) return;
    if (value) {
        mouse_buttons |= bit;
        inputs[idx].held_buttons |= bit;
    } else {
        mouse_buttons &= (uint8_t)~bit;
        inputs[idx].held_buttons &= (uint8_t)~bit;
    }
    mouse_dirty = true;
    agg_feed_mouse_button(idx, bit, value != 0);
}

static void mouse_rel_event(int idx, uint16_t code, int32_t value) {
    int dx = 0, dy = 0, wheel = 0;
    if (code == REL_X) { mouse_dx += value; dx = value; }
    else if (code == REL_Y) { mouse_dy += value; dy = value; }
    else if (code == REL_WHEEL) { mouse_wheel += value; wheel = value; }
    else if (code == REL_HWHEEL) { mouse_wheel -= value; wheel = -value; } /* rough fallback */
    else return;
    mouse_dirty = true;
    agg_feed_mouse_move(idx, dx, dy, wheel);
}

static int8_t clamp8(int v) {
    if (v > 127) return 127;
    if (v < -127) return -127;
    return (int8_t)v;
}

/* same dispatch for keyboard events: updates the composed
 * state of each aggregator receiving the keyboard or consumer
 * function. */
static void agg_feed_key(int idx, uint8_t hid, uint8_t modbit, uint16_t consumer,
                         bool pressed, int32_t value) {
    if (!eng_valid) return;
    if (modbit || hid) {
        uint8_t am = eng_in_agg[idx][PKFN_KEYBOARD];
        for (int a = 0; a < PKM_MAX_AGGS && am; a++, am >>= 1) {
            if (!(am & 1)) continue;
            struct agg_rt *s = &agg_st[a];
            if (modbit) {
                int m = __builtin_ctz(modbit);
                if (pressed) {
                    /* value=2 with a null counter: the repeat proves
                     * the key is held — resynchronize the state */
                    if (value == 2) {
                        if (s->mod_counts[m] == 0) {
                            s->mod_counts[m] = 1;
                            s->mod |= modbit;
                            s->d_kbd = true;
                        }
                    } else if (s->mod_counts[m] < 255 && ++s->mod_counts[m] == 1) {
                        s->mod |= modbit;
                        s->d_kbd = true;
                    }
                } else if (s->mod_counts[m] > 0 && --s->mod_counts[m] == 0) {
                    s->mod &= (uint8_t)~modbit;
                    s->d_kbd = true;
                }
            } else if (hid < 0x80) {
                if (pressed) {
                    if (value == 2) {
                        if (s->key_counts[hid] == 0) {
                            s->key_counts[hid] = 1;
                            s->bitmap[hid >> 3] |= (uint8_t)(1u << (hid & 7));
                            s->d_kbd = true;
                        }
                    } else if (s->key_counts[hid] < 255 && ++s->key_counts[hid] == 1) {
                        s->bitmap[hid >> 3] |= (uint8_t)(1u << (hid & 7));
                        s->d_kbd = true;
                    }
                } else if (s->key_counts[hid] > 0 && --s->key_counts[hid] == 0) {
                    s->bitmap[hid >> 3] &= (uint8_t)~(1u << (hid & 7));
                    s->d_kbd = true;
                }
            }
        }
    }
    if (consumer) {
        uint8_t am = eng_in_agg[idx][PKFN_CONSUMER];
        for (int a = 0; a < PKM_MAX_AGGS && am; a++, am >>= 1) {
            if (!(am & 1)) continue;
            struct agg_rt *s = &agg_st[a];
            uint16_t before = s->consumer;
            if (pressed) s->consumer = consumer;
            else if (s->consumer == consumer) s->consumer = 0;
            if (before != s->consumer) s->d_cons = true;
        }
    }
}

static uint32_t gamepad_button_bit(uint16_t code) {
    switch (code) {
    case BTN_SOUTH: return 1u << PKGP_SOUTH; case BTN_EAST: return 1u << PKGP_EAST;
    case BTN_NORTH: return 1u << PKGP_NORTH; case BTN_WEST: return 1u << PKGP_WEST;
    case BTN_TL: return 1u << PKGP_TL; case BTN_TR: return 1u << PKGP_TR;
    case BTN_TL2: return 1u << PKGP_TL2; case BTN_TR2: return 1u << PKGP_TR2;
    case BTN_SELECT: return 1u << PKGP_SELECT; case BTN_START: return 1u << PKGP_START;
    case BTN_MODE: return 1u << PKGP_MODE; case BTN_THUMBL: return 1u << PKGP_THUMBL;
    case BTN_THUMBR: return 1u << PKGP_THUMBR;
    case BTN_DPAD_UP: return 1u << PKGP_DPAD_UP; case BTN_DPAD_DOWN: return 1u << PKGP_DPAD_DOWN;
    case BTN_DPAD_LEFT: return 1u << PKGP_DPAD_LEFT; case BTN_DPAD_RIGHT: return 1u << PKGP_DPAD_RIGHT;
    default: return 0;
    }
}

static int16_t gamepad_axis(struct input_dev *d, uint16_t code, int value) {
    if (code > ABS_MAX || !d->gamepad_abs_valid[code]) return 0;
    struct input_absinfo *a = &d->gamepad_abs[code];
    return pkgp_normalize_signed(value, a->minimum, a->maximum, a->flat);
}

static uint16_t gamepad_trigger(struct input_dev *d, uint16_t code, int value) {
    if (code > ABS_MAX || !d->gamepad_abs_valid[code]) return 0;
    struct input_absinfo *a = &d->gamepad_abs[code];
    return pkgp_normalize_trigger(value, a->minimum, a->maximum, a->flat);
}

/* Deterministic fusion: buttons OR; triggers maximum; the stick with the
 * greatest absolute amplitude wins (ties keep the earlier input slot). */
static void gamepad_rebuild_agg(int a) {
    struct pkgp_report r = {0};
    for (int i = 0; i < PKD_MAX_INPUTS; i++) {
        if (inputs[i].fd < 0 || !(eng_in_agg[i][PKFN_GAMEPAD] & (1u << a))) continue;
        const struct pkgp_report *s = &inputs[i].gamepad;
        r.buttons |= s->buttons;
        if (abs(s->lx) > abs(r.lx)) r.lx = s->lx;
        if (abs(s->ly) > abs(r.ly)) r.ly = s->ly;
        if (abs(s->rx) > abs(r.rx)) r.rx = s->rx;
        if (abs(s->ry) > abs(r.ry)) r.ry = s->ry;
        if (s->lt > r.lt) r.lt = s->lt;
        if (s->rt > r.rt) r.rt = s->rt;
    }
    if (memcmp(&r, &agg_st[a].gamepad, sizeof(r))) {
        agg_st[a].gamepad = r;
        agg_st[a].d_gamepad = true;
    }
}

static void gamepad_changed(int idx) {
    if (!eng_valid) return;
    uint8_t am = eng_in_agg[idx][PKFN_GAMEPAD];
    for (int a = 0; a < PKM_MAX_AGGS; a++) if (am & (1u << a)) gamepad_rebuild_agg(a);
}

static void gamepad_key_event(int idx, uint16_t code, int32_t value) {
    uint32_t bit = gamepad_button_bit(code);
    if (!bit || value == 2) return;
    if (value) inputs[idx].gamepad.buttons |= bit;
    else inputs[idx].gamepad.buttons &= ~bit;
    gamepad_changed(idx);
}

static void gamepad_abs_event(int idx, uint16_t code, int32_t value) {
    struct pkgp_report *r = &inputs[idx].gamepad;
    switch (code) {
    case ABS_X: r->lx = gamepad_axis(&inputs[idx], code, value); break;
    case ABS_Y: r->ly = gamepad_axis(&inputs[idx], code, value); break;
    case ABS_RX: r->rx = gamepad_axis(&inputs[idx], code, value); break;
    case ABS_RY: r->ry = gamepad_axis(&inputs[idx], code, value); break;
    case ABS_Z: r->lt = gamepad_trigger(&inputs[idx], code, value); break;
    case ABS_RZ: r->rt = gamepad_trigger(&inputs[idx], code, value); break;
    case ABS_HAT0X:
        if (value < 0) r->buttons |= 1u << PKGP_DPAD_LEFT; else r->buttons &= ~(1u << PKGP_DPAD_LEFT);
        if (value > 0) r->buttons |= 1u << PKGP_DPAD_RIGHT; else r->buttons &= ~(1u << PKGP_DPAD_RIGHT);
        break;
    case ABS_HAT0Y:
        if (value < 0) r->buttons |= 1u << PKGP_DPAD_UP; else r->buttons &= ~(1u << PKGP_DPAD_UP);
        if (value > 0) r->buttons |= 1u << PKGP_DPAD_DOWN; else r->buttons &= ~(1u << PKGP_DPAD_DOWN);
        break;
    default: return;
    }
    gamepad_changed(idx);
}

static void handle_key_event(int idx, uint16_t code, int32_t value) {
    /* Pause/Break is the special modifier key replacing Fn: totally
     * intercepted, never forwarded to any recipient */
    if (code == KEY_PAUSE) {
        if (value != 2)
            fprintf(stderr, "pkdaemon: pause event idx=%d value=%d held=%d\n",
                    idx, value, pause_held ? 1 : 0);
        pause_held = value != 0;
        pause_last_event_us = now_us();
        return;
    }
    uint8_t hid = pk_linux_to_hid(code);
    uint8_t modbit = pk_linux_to_hid_modifier(code);
    uint16_t consumer = pk_linux_to_consumer(code);
    bool pressed = value != 0;

    if (shortcut_filter(code, value, hid, modbit)) return;

    /* key repeats (value 2): the HID boot protocol handles repeat host-side,
       so repeats only matter to keep state consistent; state unchanged */
    if (modbit) {
        uint8_t before = mod_state;
        if (pressed) {
            mod_state |= modbit;
            inputs[idx].held_mod |= modbit;
        } else {
            mod_state &= (uint8_t)~modbit;
            inputs[idx].held_mod &= (uint8_t)~modbit;
        }
        if (before != mod_state) kbd_dirty = true;
    } else if (hid) {
        if (pressed) push_key(hid);
        else release_key(hid);
        if (hid < 0x80) {
            if (pressed) inputs[idx].held[hid >> 3] |= (uint8_t)(1u << (hid & 7));
            else inputs[idx].held[hid >> 3] &= (uint8_t)~(1u << (hid & 7));
        }
        if (value != 2) kbd_dirty = true;
    } else if (consumer) {
        uint16_t before = consumer_state;
        if (pressed) {
            consumer_state = consumer;
            inputs[idx].held_consumer = consumer;
        } else if (consumer_state == consumer) {
            consumer_state = 0;
            inputs[idx].held_consumer = 0;
        }
        if (before != consumer_state) consumer_dirty = true;
    }
    agg_feed_key(idx, hid, modbit, consumer, pressed, value);
}

/* ---------- evdev ---------- */

static bool keyboard_name_excluded(const char *name) {
    return strstr(name, "pico-keyboard") != NULL || strstr(name, "pkrecv") != NULL || strstr(name, "vc4") != NULL;
}

/* try to open+grab one input device; returns index in inputs[] or -1 */
static int try_grab_device(const char *path, const char *match_substring) {
    /* O_RDWR: LED feedback events are written back to the device */
    int fd = open(path, O_RDWR | O_NONBLOCK);
    if (fd < 0) return -1;
    char name[256] = {0};
    if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) < 0) { close(fd); return -1; }
    if (keyboard_name_excluded(name)) { close(fd); return -1; }
    if (match_substring && match_substring[0] && !strstr(name, match_substring)) { close(fd); return -1; }
    unsigned long evbits[(EV_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {0};
    if (ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0 ||
        !(evbits[EV_KEY / (8 * sizeof(long))] & (1ul << (EV_KEY % (8 * sizeof(long)))))) {
        close(fd);
        return -1;
    }
    /* real keyboards expose letter keys; this filters out HDMI-CEC, power
     * buttons and IR receivers which only carry a handful of key codes */
    unsigned long keybits[(KEY_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) < 0) {
        close(fd);
        return -1;
    }
    #define PKD_HAS_KEY(k) (keybits[(k) / (8 * sizeof(long))] & (1ul << ((k) % (8 * sizeof(long)))))
    /* real keyboards expose letter keys; companion interfaces expose media
     * or system keys. Filter out HDMI-CEC, power buttons, IR receivers. */
    bool looks_like_keyboard = (PKD_HAS_KEY(KEY_A) && PKD_HAS_KEY(KEY_Z)) ||
                               PKD_HAS_KEY(KEY_VOLUMEUP) ||
                               PKD_HAS_KEY(KEY_PLAYPAUSE) ||
                               PKD_HAS_KEY(KEY_SLEEP) ||
                               PKD_HAS_KEY(KEY_WAKEUP);
    bool has_buttons = PKD_HAS_KEY(BTN_LEFT) ||
                       PKD_HAS_KEY(BTN_GAMEPAD) ||
                       PKD_HAS_KEY(BTN_JOYSTICK);
    #undef PKD_HAS_KEY
    if (!looks_like_keyboard && !has_buttons) {
        close(fd);
        return -1;
    }
    /* classify: mice are devices with relative axes, everything else keys */
    unsigned long relbits[(REL_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {0};
    bool is_mouse = false;
    /* EVIOCGBIT returns the byte count on success, not zero */
    if (ioctl(fd, EVIOCGBIT(EV_REL, sizeof(relbits)), relbits) > 0 &&
        (relbits[REL_X / (8 * sizeof(long))] & (1ul << (REL_X % (8 * sizeof(long)))))) {
        is_mouse = true;
    }
    /* skip devices we already grabbed */
    for (int i = 0; i < PKD_MAX_INPUTS; i++) {
        if (inputs[i].fd >= 0 && !strcmp(inputs[i].name, name)) {
            /* same name is not proof of same device; compare paths is not
             * tracked, so accept duplicates of multi-interface keyboards
             * only when fd count below cap. fall through */
        }
    }
    /* kernel event timestamps in CLOCK_MONOTONIC so they can be compared
     * with now_us() directly: measures the true input chain latency */
    unsigned int clockid = CLOCK_MONOTONIC;
    ioctl(fd, EVIOCSCLOCKID, &clockid);
    if (ioctl(fd, EVIOCGRAB, 1) < 0) { close(fd); return -1; }
    int slot = -1;
    for (int i = 0; i < PKD_MAX_INPUTS; i++) {
        if (inputs[i].fd < 0) { slot = i; break; }
    }
    if (slot < 0) {
        ioctl(fd, EVIOCGRAB, 0);
        close(fd);
        return -1;
    }
    inputs[slot].fd = fd;
    inputs[slot].is_mouse = is_mouse;
    strncpy(inputs[slot].name, name, sizeof(inputs[slot].name) - 1);
    /* hid capabilities → pkfn_kind mask (patchbay) */
    #define PKD_HAS_KEY(k) (keybits[(k) / (8 * sizeof(long))] & (1ul << ((k) % (8 * sizeof(long)))))
    uint8_t fns = 0;
    const bool has_letters  = PKD_HAS_KEY(KEY_A) && PKD_HAS_KEY(KEY_Z);
    const bool has_consumer = PKD_HAS_KEY(KEY_VOLUMEUP) || PKD_HAS_KEY(KEY_PLAYPAUSE) ||
                              PKD_HAS_KEY(KEY_MUTE) || PKD_HAS_KEY(KEY_NEXTSONG);
    if (looks_like_keyboard) fns |= (1u << PKFN_KEYBOARD);
    if (has_consumer) fns |= (1u << PKFN_CONSUMER);
    if (is_mouse) fns |= (1u << PKFN_MOUSE);
    {
        unsigned long absbits[(ABS_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {0};
        if ((ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits) > 0 &&
             (absbits[ABS_X / (8 * sizeof(long))] & (1ul << (ABS_X % (8 * sizeof(long)))))) ||
            PKD_HAS_KEY(BTN_GAMEPAD) || PKD_HAS_KEY(BTN_JOYSTICK))
            fns |= (1u << PKFN_GAMEPAD);
    }
    /* primary function = what the node actually delivers; auxiliary
     * interfaces (RGB control, unifying receiver…) often
     * declare extra functions and must not appear as ports:
     * - keyboard: real letters
     * - mouse: relative axes AND left button
     * - multimedia: consumer keys on a real keyboard
     * - gamepad: gamepad buttons
     * non-primary functions stay routable via the wildcard */
    uint8_t fns_primary = 0;
    if (has_letters) {
        fns_primary |= (1u << PKFN_KEYBOARD);
        if (has_consumer) fns_primary |= (1u << PKFN_CONSUMER);
    }
    if (is_mouse && PKD_HAS_KEY(BTN_LEFT)) fns_primary |= (1u << PKFN_MOUSE);
    if (fns & (1u << PKFN_GAMEPAD)) fns_primary |= (1u << PKFN_GAMEPAD);
    #undef PKD_HAS_KEY
    inputs[slot].fns = fns;
    inputs[slot].fns_primary = fns_primary;
    if (fns_primary & (1u << PKFN_GAMEPAD)) {
        static const uint16_t axes[] = { ABS_X, ABS_Y, ABS_RX, ABS_RY, ABS_Z, ABS_RZ,
                                         ABS_HAT0X, ABS_HAT0Y };
        for (size_t ai = 0; ai < sizeof(axes) / sizeof(axes[0]); ai++)
            if (ioctl(fd, EVIOCGABS(axes[ai]), &inputs[slot].gamepad_abs[axes[ai]]) == 0)
                inputs[slot].gamepad_abs_valid[axes[ai]] = 1;
        inputs[slot].gamepad.lx = gamepad_axis(&inputs[slot], ABS_X, inputs[slot].gamepad_abs[ABS_X].value);
        inputs[slot].gamepad.ly = gamepad_axis(&inputs[slot], ABS_Y, inputs[slot].gamepad_abs[ABS_Y].value);
        inputs[slot].gamepad.rx = gamepad_axis(&inputs[slot], ABS_RX, inputs[slot].gamepad_abs[ABS_RX].value);
        inputs[slot].gamepad.ry = gamepad_axis(&inputs[slot], ABS_RY, inputs[slot].gamepad_abs[ABS_RY].value);
        inputs[slot].gamepad.lt = gamepad_trigger(&inputs[slot], ABS_Z, inputs[slot].gamepad_abs[ABS_Z].value);
        inputs[slot].gamepad.rt = gamepad_trigger(&inputs[slot], ABS_RZ, inputs[slot].gamepad_abs[ABS_RZ].value);
    }
    /* stable identity: physical usb path via sysfs (never eventN) */
    {
        const char *ev = strrchr(path, '/');
        char sdir[128], target[512];
        if (ev) {
            snprintf(sdir, sizeof(sdir), "/sys/class/input/%s/device", ev + 1);
            /* canonical path: the relative link ".../input0" is not
             * enough — realpath walks up to the "busid:iface" component */
            if (realpath(sdir, target)) {
                /* .../usb1/1-1/1-1.1/1-1.1:1.0/0003:046D:C534.0006/input/…
                 * the usb busid is the "<n>-<n…>:<iface>" component —
                 * the "0003:vid:pid.x" hid node must not win */
                char *comp = NULL;
                for (char *p = target; *p; p++) {
                    if (*p != '/') continue;
                    char *s = p + 1;
                    char *end = strchr(s, '/');
                    char *colon = strchr(s, ':');
                    if (!colon || (end && colon > end)) continue;
                    /* "1-1.4"-style prefix: starts with a digit,
                     * contains '-' */
                    if (s[0] < '0' || s[0] > '9') continue;
                    int has_dash = 0;
                    for (char *q = s; q < colon; q++)
                        if (*q == '-') { has_dash = 1; break; }
                    if (has_dash) { comp = s; break; }
                }
                if (comp) {
                    *strchr(comp, ':') = 0;
                    snprintf(inputs[slot].busid, sizeof(inputs[slot].busid),
                             "%s", comp);
                }
            }
        }
        if (!inputs[slot].busid[0] && ev)
            snprintf(inputs[slot].busid, sizeof(inputs[slot].busid), "%s", ev + 1);
    }
    /* daemon restart: reconstitutes physically-held
     * keys (EVIOCGKEY) — deferred injection into aggregators
     * once the engine is compiled, via held_pending */
    {
        uint8_t keys[(KEY_MAX + 8) / 8];
        if (ioctl(fd, EVIOCGKEY(sizeof(keys)), keys) == 0) {
            bool any = false;
            for (int c = 0; c <= KEY_MAX; c++) {
                if (!(keys[c >> 3] & (1u << (c & 7)))) continue;
                uint8_t mb = pk_linux_to_hid_modifier((uint16_t)c);
                uint8_t h = pk_linux_to_hid((uint16_t)c);
                uint16_t cons = pk_linux_to_consumer((uint16_t)c);
                if (mb) {
                    inputs[slot].held_mod |= mb;
                    any = true;
                } else if (h && h < 0x80) {
                    inputs[slot].held[h >> 3] |= (uint8_t)(1u << (h & 7));
                    any = true;
                } else if (cons) {
                    inputs[slot].held_consumer = cons;
                    any = true;
                }
                uint8_t bbit = mouse_button_bit((uint16_t)c);
                if (bbit) {
                    inputs[slot].held_buttons |= bbit;
                    any = true;
                }
                uint32_t gbit = gamepad_button_bit((uint16_t)c);
                if (gbit) {
                    inputs[slot].gamepad.buttons |= gbit;
                    any = true;
                }
            }
            inputs[slot].held_pending = any;
        }
    }
    return slot;
}

static int open_keyboard_devices(const char *match_substring) {
    DIR *dir = opendir("/dev/input");
    if (!dir) return -1;
    struct dirent *ent;
    int count = 0;
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "event", 5) != 0) continue;
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);
        if (try_grab_device(path, match_substring) >= 0) count++;
    }
    closedir(dir);
    return count;
}

/* ---- hotplug via inotify on /dev/input ---- */

static int inotify_fd = -1;

static int hotplug_open(void) {
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0) return -1;
    if (inotify_add_watch(fd, "/dev/input", IN_CREATE | IN_DELETE) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static uint64_t stat_hotplug_adds;
static uint64_t stat_hotplug_removes;

static void hotplug_add_device(int epfd, const char *devname) {
    if (strncmp(devname, "event", 5) != 0) return;
    char path[64];
    snprintf(path, sizeof(path), "/dev/input/%s", devname);
    /* skip if the exact path is already grabbed (multi-interface keyboards
     * create several nodes; each node is a separate device) */
    int slot = try_grab_device(path, match_cfg);
    if (slot < 0) return;
    struct epoll_event ev = { .events = EPOLLIN, .data.u32 = (uint32_t)(0x100 + slot) };
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, inputs[slot].fd, &ev) == 0) {
        stat_hotplug_adds++;
        fprintf(stderr, "pkdaemon: hotplug grabbed %s (%s)\n", path, inputs[slot].name);
        led_state_restore();
        engine_recompile();   /* aggregator inputs resolve by node name */
    } else {
        ioctl(inputs[slot].fd, EVIOCGRAB, 0);
        close(inputs[slot].fd);
        inputs[slot].fd = -1;
    }
}

static void input_forget(int epfd, int idx) {
    if (inputs[idx].fd < 0) return;
    epoll_ctl(epfd, EPOLL_CTL_DEL, inputs[idx].fd, NULL);
    ioctl(inputs[idx].fd, EVIOCGRAB, 0);
    close(inputs[idx].fd);
    inputs[idx].fd = -1;
    stat_hotplug_removes++;
    /* targeted removal: only this device's contribution is
     * removed — a key still held on another keyboard stays
     * pressed (per-use counters in each aggregator). must run
     * before engine_recompile, while eng_in_agg[idx] is still mapped */
    for (int u = 0; u < 128; u++)
        if (inputs[idx].held[u >> 3] & (1u << (u & 7)))
            agg_feed_key(idx, (uint8_t)u, 0, 0, false, 0);
    for (int m = 0; m < 8; m++)
        if (inputs[idx].held_mod & (1u << m))
            agg_feed_key(idx, 0, (uint8_t)(1u << m), 0, false, 0);
    if (inputs[idx].held_consumer)
        agg_feed_key(idx, 0, 0, inputs[idx].held_consumer, false, 0);
    for (int b = 0; b < 8; b++)
        if (inputs[idx].held_buttons & (1u << b))
            agg_feed_mouse_button(idx, (uint8_t)(1u << b), false);
    memset(&inputs[idx].gamepad, 0, sizeof(inputs[idx].gamepad));
    gamepad_changed(idx);
    memset(inputs[idx].held, 0, sizeof(inputs[idx].held));
    inputs[idx].held_mod = 0;
    inputs[idx].held_consumer = 0;
    inputs[idx].held_buttons = 0;
    inputs[idx].held_pending = false;
    input_count = 0;
    for (int i = 0; i < PKD_MAX_INPUTS; i++) {
        if (inputs[i].fd >= 0) input_count++;
    }
    engine_recompile();
    flush_reports();
    fprintf(stderr, "pkdaemon: input device removed, held keys released\n");
}

static void hotplug_pump(void) {
    if (inotify_fd < 0) return;
    char buf[1024] __attribute__((aligned(__alignof__(struct inotify_event))));
    for (;;) {
        ssize_t n = read(inotify_fd, buf, sizeof(buf));
        if (n <= 0) break;
        usb_inv_dirty = true;   /* /dev/input changed — rescan sysfs */
        ssize_t off = 0;
        while (off < n) {
            struct inotify_event *iev = (struct inotify_event *)(buf + off);
            if (iev->len && (iev->mask & IN_CREATE)) {
                hotplug_add_device(epoll_fd, iev->name);
            }
            off += (ssize_t)(sizeof(struct inotify_event) + iev->len);
        }
    }
}

/* ---------- UART RX ---------- */

static uint64_t last_hid_send_us;
static uint32_t fw_hid_latency_last_us;
static uint32_t fw_hid_latency_max_us;
static uint32_t pico_rx_frames;
static uint32_t pico_rx_errors;
static uint32_t pico_hid_reports;
static uint32_t pico_hid_dropped;
static uint32_t pico_hid_timeouts;
static uint32_t pico_loop_usb_max_us;
static bool fw_stats_fresh;

/* write the host LED state to every grabbed keyboard.
 * HID bit order: 0=num 1=caps 2=scroll */
static void apply_leds_to_keyboards(uint8_t leds) {
    /* slots are sparse: input_count is a count of live devices, not an
     * upper bound on slot indexes */
    for (int i = 0; i < PKD_MAX_INPUTS; i++) {
        if (inputs[i].fd < 0) continue;
        struct input_event ev = {0};
        ev.type = EV_LED;
        ev.code = LED_NUML;
        ev.value = (leds >> 0) & 1;
        if (write(inputs[i].fd, &ev, sizeof(ev)) < 0) { /* best effort */ }
        ev.code = LED_CAPSL;
        ev.value = (leds >> 1) & 1;
        if (write(inputs[i].fd, &ev, sizeof(ev)) < 0) { }
        ev.code = LED_SCROLLL;
        ev.value = (leds >> 2) & 1;
        if (write(inputs[i].fd, &ev, sizeof(ev)) < 0) { }
        ev.type = EV_SYN;
        ev.code = SYN_REPORT;
        ev.value = 0;
        if (write(inputs[i].fd, &ev, sizeof(ev)) < 0) { }
    }
}

/* reapply the last persisted host LED state; used at startup and when a
 * keyboard is hotplugged, because the host does not re-emit LED output
 * reports unless the lock state changes. */
static void led_state_restore(void) {
    /* hotplug only: reapply the live host state known from LED frames.
     * startup restoration is explicit: the daemon queries the Pico for
     * the real host state (PK_MSG_HID_LED_QUERY) after baud negotiation */
    if (host_led_known) apply_leds_to_keyboards(host_led_state);
}

/* pico usb bridge telemetry — filled by status frames
 * polled periodically (GET_VERSION at startup, GET_STATUS
 * every 5 s). feeds the "pico" card of the web ui. */
static char pico_fw_version[48];
static uint32_t pico_uptime_ms;
static uint32_t pico_baud_seen;
static uint8_t pico_usb_mounted, pico_hid_ready, pico_led_ok, pico_bt_diag;
static uint8_t pico_gp_count = 0xff, pico_vbus_seen = 0xff;

/* usb cable presence (pico → host), fed by GET_STATUS polls and
 * PK_MSG_USB_LINK pushes. edges drive the link lifecycle: unplug makes
 * the usb link unusable (projected unavailable → dashed, the failover
 * group falls back to udp); plug is a ONE-SHOT trigger that returns the
 * owning pc to auto priority so usb — the preferred transport — takes
 * over immediately. While the cable stays connected a user-chosen
 * transport is never re-forced. */
static void pico_usb_mounted_set(uint8_t mounted) {
    mounted = mounted ? 1 : 0;
    if (pico_usb_mounted == mounted) return;
    pico_usb_mounted = mounted;
    fprintf(stderr, "pkdaemon: usb cable %s\n",
            mounted ? "connected" : "disconnected");
    if (mounted)
        for (int i = 0; i < router.pc_count; i++)
            if (router.pc[i].usb_owner) eng_manual_tr[i] = -1;
    engine_recompile();
    engine_sync();
}
static uint8_t pico_bt_ring;
static uint8_t pico_bt_conn[21];
static int16_t pico_cyw_rc = -1;
static uint8_t pico_boot_validated;
static uint32_t pico_prev_boot_stage, pico_prev_panic_stage;
static uint64_t pico_status_ms;   /* last GET_STATUS received */

static void on_frame(void *context, const pk_frame_t *frame) {
    if (!wired_healthy) {
        /* uart recovery: the pico rebooted fresh — re-assert
         * everything: wired_healthy first so the syncs below
         * actually emit (they no-op while the uart is down), then
         * key resets force the re-push */
        wired_healthy = true;
        btp_solicit_key[0] = 0;
        usb_id_key[0] = 0;
        gp_count_sent = -1;
        gp_count_sync();
        btp_solicit_sync();
        usb_id_sync();
    }
    wired_healthy = true;
    last_uart_rx_ms = route_now_ms();
    (void)context;
    if (frame->type == PK_MSG_GET_VERSION && frame->payload_len >= 16) {
        memset(pico_fw_version, 0, sizeof(pico_fw_version));
        size_t vl = frame->payload_len - 12;
        if (vl >= sizeof(pico_fw_version)) vl = sizeof(pico_fw_version) - 1;
        memcpy(pico_fw_version, frame->payload + 12, vl);
        pico_uptime_ms = pk_get_u32le(frame->payload + 4);
        pico_baud_seen = pk_get_u32le(frame->payload + 8);
    } else if (frame->type == PK_MSG_GET_STATUS && frame->payload_len >= 12) {
        pico_usb_mounted_set(frame->payload[0]);
        if (frame->payload_len >= 55) pico_gp_count = frame->payload[54];
        if (frame->payload_len >= 56) pico_vbus_seen = frame->payload[55];
        pico_hid_ready = frame->payload[1];
        uint32_t up = pk_get_u32le(frame->payload + 4);
        if (up < pico_uptime_ms) {
            /* pico rebooted: bt state and its le bond db are gone —
             * force a fresh BT_UP before re-pushing the tlv snapshot */
            btp_host_connected = false;
            btp_tlv_pushed = false;
            btl_tlv_pushes = 0;
            btl_tlv_warned = false;
            pico_tlv_applied = pico_tlv_applied < 0 ? -1 : 0;
            btp_solicit_key[0] = 0;
            usb_id_key[0] = 0;
            gp_count_sent = -1;
            gp_count_sync();
            btp_solicit_sync();
            usb_id_sync();
        }
        pico_uptime_ms = up;
        pico_baud_seen = pk_get_u32le(frame->payload + 8);
        if (frame->payload_len >= 25) pico_boot_validated = frame->payload[24];
        if (frame->payload_len >= 30) {
            pico_led_ok = frame->payload[27];
            pico_cyw_rc = (int16_t)(frame->payload[28] | (frame->payload[29] << 8));
        }
        if (frame->payload_len >= 31) pico_bt_diag = frame->payload[30];
        if (frame->payload_len >= 32) pico_bt_ring = frame->payload[31];
        if (frame->payload_len >= 38) memcpy(pico_bt_conn, frame->payload + 32, 6);
        if (frame->payload_len >= 42) memcpy(pico_bt_conn + 6, frame->payload + 38, 4);
        if (frame->payload_len >= 44) memcpy(pico_bt_conn + 10, frame->payload + 42, 2);
        if (frame->payload_len >= 45) pico_bt_conn[12] = frame->payload[44];
        if (frame->payload_len >= 47) {
            pico_bt_conn[13] = frame->payload[45];
            pico_bt_conn[14] = frame->payload[46];
        }
        if (frame->payload_len >= 51)
            memcpy(pico_bt_conn + 15, frame->payload + 47, 4);
        if (frame->payload_len >= 52)
            pico_tlv_applied = frame->payload[51];
        if (frame->payload_len >= 54)
            memcpy(pico_bt_conn + 19, frame->payload + 52, 2); /* hid tx/fail */
        pico_status_ms = route_now_ms();
        /* tlv snapshot restore: a push only counts once the pico
         * confirms it applied the records — the fw applied counter
         * (byte 51) when reported, else the le bond db count rising
         * above zero on firmwares too old to report. while
         * unconfirmed, re-push on a slow cadence. */
        if (btp_solicited && !btp_tlv_pushed) {
            bool confirmed;
            if (pico_tlv_applied >= 0)
                confirmed = pico_tlv_applied >= btl_tlv_expect;
            else
                confirmed = pico_bt_conn[15] > 0;   /* le_device_db_count */
            if (confirmed) {
                btp_tlv_pushed = true;
                btl_tlv_pushes = 0;
                fprintf(stderr, "pkdaemon: bt-pico tlv restore confirmed "
                        "(%d records applied)\n", btl_tlv_expect);
            } else if (route_now_ms() - btl_tlv_push_ms > 800) {
                if (btl_tlv_pushes < 8)
                    btp_push_up();              /* re-send the snapshot */
                else {
                    /* never confirmed — stop spamming but keep it
                     * false: any later status flag change re-arms it */
                    if (!btl_tlv_warned) {
                        btl_tlv_warned = true;
                        fprintf(stderr, "pkdaemon: bt-pico tlv restore "
                                "UNCONFIRMED after %d pushes\n",
                                btl_tlv_pushes);
                    }
                }
            }
        }
    } else if (frame->type == PK_MSG_GET_STATS && frame->payload_len >= 32) {
        pico_rx_frames = pk_get_u32le(frame->payload);
        pico_rx_errors = pk_get_u32le(frame->payload + 8);
        pico_hid_reports = pk_get_u32le(frame->payload + 12);
        pico_hid_dropped = pk_get_u32le(frame->payload + 16);
        pico_hid_timeouts = pk_get_u32le(frame->payload + 20);
        fw_hid_latency_last_us = pk_get_u32le(frame->payload + 24);
        fw_hid_latency_max_us = pk_get_u32le(frame->payload + 28);
        pico_loop_usb_max_us = pk_get_u32le(frame->payload + 32);
        if (frame->payload_len >= 48) {
            pico_prev_boot_stage = pk_get_u32le(frame->payload + 40);
            pico_prev_panic_stage = pk_get_u32le(frame->payload + 44);
        }
        fw_stats_fresh = true;
    } else if (frame->type == PK_MSG_HID_COMPLETE) {
        stat_completions++;
        uint64_t delta = now_us() - last_hid_send_us;
        stat_roundtrip_us_total += delta;
        if (delta > stat_roundtrip_us_max) stat_roundtrip_us_max = delta;
        lat_ring[lat_pos++ % PKD_LAT_SAMPLES] = delta;
    } else if (frame->type == PK_MSG_HID_LED && frame->payload_len >= 1) {
        stat_led_frames++;
        uint8_t leds = frame->payload[0];
        host_led_state = leds;
        host_led_known = true;
        apply_leds_to_keyboards(leds);
    } else if (frame->type == PK_MSG_USB_LINK && frame->payload_len >= 1) {
        pico_usb_mounted_set(frame->payload[0]);
    } else if (frame->type == PK_MSG_BT_STATE && frame->payload_len >= 1) {
        /* v1: [connected]; v9: [connected][encrypted][addr_type][peer 6] */
        btp_host_connected = frame->payload[0] != 0;
        if (frame->payload_len >= 9) {
            btp_peer_enc = frame->payload[1] != 0;
            if (btp_host_connected)
                snprintf(btp_peer_addr, sizeof(btp_peer_addr),
                         "%02X:%02X:%02X:%02X:%02X:%02X",
                         frame->payload[3], frame->payload[4],
                         frame->payload[5], frame->payload[6],
                         frame->payload[7], frame->payload[8]);
            else { btp_peer_addr[0] = 0; btp_peer_enc = false; }
            btp_peer_note();
        }
    } else if (frame->type == PK_MSG_BT_LKEY_RPT && frame->payload_len >= 23) {
        btp_lkey_store(frame->payload, frame->payload + 6, frame->payload[22]);
    } else if (frame->type == PK_MSG_BT_TLV_RPT && frame->payload_len >= 4) {
        btp_tlv_report(frame->payload, frame->payload_len);
    } else if (frame->type == PK_MSG_HID_SYNC_REQUEST) {
        /* the pico requests the full state (boot, uart link
         * recovery, usb remount): re-emit all current reports */
        engine_sync();
        txbuf_drain();
    }
}

static void on_error(void *context, uint8_t error) {
    (void)context;
    (void)error;
}

/* full resynchronization: re-emits each aggregator's state on
 * every active endpoint — response to PK_MSG_HID_SYNC_REQUEST, after
 * a uart renegotiation and after each engine recompile (a
 * newly fed endpoint immediately receives the current state) */
static void engine_sync(void) {
    for (int a = 0; a < PKM_MAX_AGGS; a++) {
        agg_st[a].d_kbd = true;
        agg_st[a].d_cons = true;
        agg_st[a].d_mouse = true;
        agg_st[a].d_gamepad = true;
    }
    flush_reports();
}

static void uart_read_available(void) {
    uint8_t buf[512];
    for (;;) {
        ssize_t n = read(uart_fd, buf, sizeof(buf));
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; i++) {
            pk_rx_parser_push(&parser, buf[i]);
        }
        if (n < (ssize_t)sizeof(buf)) break;
    }
}

/* ---------- config file ---------- */

static void config_trim(char *s) {
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n' || e[-1] == '\r')) *--e = 0;
    char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
}

static void config_apply(const char *key, const char *val);

static void config_load(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        config_trim(line);
        config_trim(eq + 1);
        config_apply(line, eq + 1);
    }
    fclose(f);
}

static int udp_target_add(const char *hostport) {
    if (udp_target_count >= PKD_MAX_UDP_TARGETS) return -1;
    char buf[128];
    snprintf(buf, sizeof(buf), "%s", hostport);
    char *colon = strrchr(buf, ':');
    const char *port = "7210";
    if (colon) {
        *colon = 0;
        port = colon + 1;
    }
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(buf, port, &hints, &res) != 0 || !res) return -1;
    struct udp_target *t = &udp_targets[udp_target_count];
    memcpy(&t->addr, res->ai_addr, res->ai_addrlen);
    t->addrlen = (socklen_t)res->ai_addrlen;
    freeaddrinfo(res);
    t->fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    if (t->fd < 0) return -1;
    t->valid = true;
    snprintf(t->hostport, sizeof(t->hostport), "%s", hostport);
    int slot = udp_target_count;
    udp_target_count++;
    /* receiver acks arrive on this socket — watch it
     * in epoll if the loop already exists (hot add via the API) */
    if (epoll_fd >= 0) {
        struct epoll_event ev = { .events = EPOLLIN, .data.u32 = (uint32_t)(0x600 + slot) };
        epoll_ctl(epoll_fd, EPOLL_CTL_ADD, t->fd, &ev);
    }
    return 0;
}

/* synchronize the router's enable masks — the graph decides
 * links; these flags remain mere physical capabilities: the pico
 * always exists, udp depends on the udp_enabled admin switch. */
static void router_sync_mode(void) {
    router.usb_enabled = 1;
    router.udp_enabled = udp_enabled ? 1 : 0;
}

/* default pc for legacy migration: it only claims the usb cable
 * when no other pc was explicitly configured as owner. */
static struct pkrt_pc *router_default_pc(void) {
    struct pkrt_pc *pc = pkrt_pc_find(&router, "default");
    if (!pc) {
        pc = pkrt_pc_add(&router, "default", "PC principal");
        if (pc) {
            int owned = 0;
            for (int i = 0; i < router.pc_count; i++)
                if (router.pc[i].usb_owner && router.pc + i != pc) owned = 1;
            if (!owned) pc->usb_owner = 1;
            pc->broadcast = 1;
        }
    }
    if (pc && !router.active_pc[0])
        snprintf(router.active_pc, sizeof(router.active_pc), "default");
    return pc;
}

/* attach a udp endpoint to the pc and create its execution slot */
static int router_attach_udp(struct pkrt_pc *pc, const char *hostport) {
    if (!pc_wg_target_ok(pc, hostport)) {
        fprintf(stderr, "pkdaemon: refusing non-WireGuard UDP endpoint for '%s'\n", pc->id);
        return -1;
    }
    int pi = (int)(pc - router.pc);
    int ep = pkrt_ep_add(pc, PKRT_UDP_ZERO, hostport);
    if (ep < 0) return -1;
    /* existing udp slot with this host:port? */
    int slot = -1;
    for (int i = 0; i < udp_target_count; i++)
        if (udp_targets[i].valid && !strcmp(udp_targets[i].hostport, hostport)) slot = i;
    if (slot < 0) {
        slot = udp_target_count;
        if (udp_target_add(hostport) != 0) return -1;
    }
    ep_udp_slot[pi][ep] = slot;
    return ep;
}

static int graph_cfg_agg_index(const char *id) {
    for (int i = 0; i < graph_cfg.agg_count; i++)
        if (!strcmp(graph_cfg.agg[i].id, id)) return i;
    return -1;
}

static int graph_cfg_profile(const char *name) {
    for (int i = 0; i < PKAGG_PROFILE_COUNT; i++)
        if (!strcmp(name, pkagg_profile_name(i))) return i;
    return -1;
}

static int graph_cfg_add_agg(const char *id, const char *name, const char *profile) {
    int p = graph_cfg_profile(profile);
    if (!id[0] || !name[0] || p < 0) return -1;
    int i = graph_cfg_agg_index(id);
    if (i < 0) {
        if (graph_cfg.agg_count >= PKM_MAX_AGGS - 1) return -1;
        i = graph_cfg.agg_count++;
    }
    snprintf(graph_cfg.agg[i].id, sizeof(graph_cfg.agg[i].id), "%s", id);
    snprintf(graph_cfg.agg[i].name, sizeof(graph_cfg.agg[i].name), "%s", name);
    graph_cfg.agg[i].profile = (uint8_t)p;
    graph_cfg.agg[i].enabled = 1;
    return 0;
}

static int graph_cfg_del_agg(const char *id) {
    int ai = graph_cfg_agg_index(id);
    if (ai < 0) return -1;
    memmove(&graph_cfg.agg[ai], &graph_cfg.agg[ai + 1],
            (size_t)(graph_cfg.agg_count - ai - 1) * sizeof(graph_cfg.agg[0]));
    graph_cfg.agg_count--;
    for (int i = graph_cfg.input_count - 1; i >= 0; i--)
        if (!strcmp(graph_cfg.input[i].agg_id, id)) {
            memmove(&graph_cfg.input[i], &graph_cfg.input[i + 1],
                    (size_t)(graph_cfg.input_count - i - 1) * sizeof(graph_cfg.input[0]));
            graph_cfg.input_count--;
        }
    for (int i = graph_cfg.output_count - 1; i >= 0; i--)
        if (!strcmp(graph_cfg.output[i].agg_id, id)) {
            memmove(&graph_cfg.output[i], &graph_cfg.output[i + 1],
                    (size_t)(graph_cfg.output_count - i - 1) * sizeof(graph_cfg.output[0]));
            graph_cfg.output_count--;
        }
    return 0;
}

static int graph_cfg_add_input(const char *agg, const char *fn) {
    if (graph_cfg_agg_index(agg) < 0 || !fn[0]) return -1;
    for (int i = 0; i < graph_cfg.input_count; i++)
        if (!strcmp(graph_cfg.input[i].agg_id, agg) && !strcmp(graph_cfg.input[i].fn_id, fn))
            return 0;
    if (graph_cfg.input_count >= PKM_MAX_AGG_INPUTS) return -1;
    struct pkg_agg_input_def *d = &graph_cfg.input[graph_cfg.input_count++];
    snprintf(d->agg_id, sizeof(d->agg_id), "%s", agg);
    snprintf(d->fn_id, sizeof(d->fn_id), "%s", fn);
    return 0;
}

static int graph_cfg_add_output(const char *agg, const char *tr, const char *pc,
                                const char *target, int backup) {
    if (graph_cfg_agg_index(agg) < 0 || !tr[0] || !pc[0]) return -1;
    for (int i = 0; i < graph_cfg.output_count; i++)
        if (!strcmp(graph_cfg.output[i].agg_id, agg) &&
            !strcmp(graph_cfg.output[i].transport, tr) &&
            !strcmp(graph_cfg.output[i].pc_id, pc) &&
            !strcmp(graph_cfg.output[i].target, target ? target : "")) return 0;
    if (graph_cfg.output_count >= PKM_MAX_LINKS) return -1;
    struct pkg_agg_output_def *d = &graph_cfg.output[graph_cfg.output_count++];
    snprintf(d->agg_id, sizeof(d->agg_id), "%s", agg);
    snprintf(d->transport, sizeof(d->transport), "%s", tr);
    snprintf(d->pc_id, sizeof(d->pc_id), "%s", pc);
    snprintf(d->target, sizeof(d->target), "%s", target ? target : "");
    d->backup = backup ? 1 : 0;
    return 0;
}

/* whole-device output (usbip-real) — dev_id keyed, raw passthrough */
static int graph_cfg_add_devout(const char *dev, const char *tr, const char *pc,
                                const char *target, int backup) {
    if (!dev[0] || !tr[0] || !pc[0]) return -1;
    for (int i = 0; i < graph_cfg.devout_count; i++)
        if (!strcmp(graph_cfg.devout[i].dev_id, dev) &&
            !strcmp(graph_cfg.devout[i].transport, tr) &&
            !strcmp(graph_cfg.devout[i].pc_id, pc) &&
            !strcmp(graph_cfg.devout[i].target, target ? target : "")) return 0;
    if (graph_cfg.devout_count >= PKM_MAX_LINKS) return -1;
    struct pkg_dev_output_def *d = &graph_cfg.devout[graph_cfg.devout_count++];
    snprintf(d->dev_id, sizeof(d->dev_id), "%s", dev);
    snprintf(d->transport, sizeof(d->transport), "%s", tr);
    snprintf(d->pc_id, sizeof(d->pc_id), "%s", pc);
    snprintf(d->target, sizeof(d->target), "%s", target ? target : "");
    d->backup = backup ? 1 : 0;
    return 0;
}

static void config_apply(const char *key, const char *val) {
    if (!strcmp(key, "btlastz")) {
        snprintf(bt_last_pc, sizeof(bt_last_pc), "%s", val);
    } else if (!strcmp(key, "btlastp")) {
        snprintf(btp_last_pc, sizeof(btp_last_pc), "%s", val);
    } else if (!strcmp(key, "graph_schema")) {
        /* the file already uses the graph format: no legacy
         * migration may apply, even if the graph is empty */
        graph_cfg.seen_schema = 1;
    } else if (!strcmp(key, "agg")) {
        char buf[PKM_ID_LEN + PKM_NAME_LEN + 32];
        snprintf(buf, sizeof(buf), "%s", val);
        char *a = strchr(buf, '|'), *b = a ? strchr(a + 1, '|') : NULL;
        if (a && b) { *a = *b = 0; graph_cfg_add_agg(buf, a + 1, b + 1); }
    } else if (!strcmp(key, "agginput")) {
        char buf[PKM_ID_LEN * 2 + 2];
        snprintf(buf, sizeof(buf), "%s", val);
        char *p = strchr(buf, '|');
        if (p) { *p = 0; graph_cfg_add_input(buf, p + 1); }
    } else if (!strcmp(key, "aggout")) {
        char buf[PKM_ID_LEN * 2 + PKM_ADDR_LEN + 40];
        char *f[5] = {0}; int nf = 0;
        snprintf(buf, sizeof(buf), "%s", val);
        char *p = buf;
        while (p && nf < 5) {
            f[nf++] = p;
            p = strchr(p, '|');
            if (p) *p++ = 0;
        }
        if (nf == 5) graph_cfg_add_output(f[0], f[1], f[2], f[3], atoi(f[4]));
    } else if (!strcmp(key, "devout")) {
        char buf[PKM_ID_LEN * 2 + PKM_ADDR_LEN + 40];
        char *f[5] = {0}; int nf = 0;
        snprintf(buf, sizeof(buf), "%s", val);
        char *p = buf;
        while (p && nf < 5) {
            f[nf++] = p;
            p = strchr(p, '|');
            if (p) *p++ = 0;
        }
        if (nf == 5) graph_cfg_add_devout(f[0], f[1], f[2], f[3], atoi(f[4]));
    } else if (!strcmp(key, "pcmeta")) {
        /* pcmeta=<id>|<addr>|<os>[|<ssh_user>[|<ssh_port>[|<secret>]]] */
        char buf[PKM_ID_LEN + PKM_ADDR_LEN + 128];
        char *f[7] = {0}; int nf = 0;
        snprintf(buf, sizeof(buf), "%s", val);
        char *p = buf;
        while (p && nf < 7) {
            f[nf++] = p;
            p = strchr(p, '|');
            if (p) *p++ = 0;
        }
        if (nf >= 3 && graph_cfg.pc_meta_count < PKM_MAX_PCS) {
            struct pkg_pc_meta *m = &graph_cfg.pc_meta[graph_cfg.pc_meta_count++];
            snprintf(m->id, sizeof(m->id), "%.*s", (int)sizeof(m->id) - 1, f[0]);
            snprintf(m->addr, sizeof(m->addr), "%s", f[1]);
            snprintf(m->os, sizeof(m->os), "%s", f[2]);
            if (nf >= 4) snprintf(m->ssh_user, sizeof(m->ssh_user), "%s", f[3]);
            if (nf >= 5) m->ssh_port = (uint16_t)atoi(f[4]);
            if (nf >= 6) snprintf(m->secret, sizeof(m->secret), "%s", f[5]);
            if (nf >= 7) snprintf(m->wg_ip, sizeof(m->wg_ip), "%s", f[6]);
            /* provision the runtime cap slot with persisted fields */
            struct pc_capinfo *c = caps_slot(m->id);
            if (c) {
                snprintf(c->ssh_user, sizeof(c->ssh_user), "%s", m->ssh_user);
                if (m->ssh_port) c->ssh_port = m->ssh_port;
                snprintf(c->secret, sizeof(c->secret), "%s", m->secret);
            }
        }
    } else if (!strcmp(key, "mode")) {
        /* legacy key: read only for migration to the graph,
         * with no direct effect on routing */
        if (!strcmp(val, "wireless")) mode = MODE_WIRELESS;
        else if (!strcmp(val, "both")) mode = MODE_BOTH;
        else mode = MODE_WIRED;
    } else if (!strcmp(key, "udp_enabled")) {
        udp_enabled = !strcmp(val, "1") || !strcmp(val, "yes");
    } else if (!strcmp(key, "udp_target")) {
        /* legacy pre-0004: collect only — pcs are declared later in the
         * file, so the choice can't be made here. after the full load,
         * the !router.pc_count migration attaches these to "default" if
         * (and only if) no real pc was configured at all */
        udp_target_add(val);
    } else if (!strcmp(key, "pc")) {
        /* pc=<id>|<nom> */
        char buf[96];
        snprintf(buf, sizeof(buf), "%s", val);
        char *sep = strchr(buf, '|');
        const char *name = buf;
        if (sep) { *sep = 0; name = sep + 1; }
        pkrt_pc_add(&router, buf, name);
    } else if (!strcmp(key, "pcudp")) {
        /* pcudp=<id>|<host:port>[|<subprio>] */
        char buf[128];
        snprintf(buf, sizeof(buf), "%s", val);
        char *sep = strchr(buf, '|');
        if (sep) {
            *sep = 0;
            struct pkrt_pc *pc = pkrt_pc_find(&router, buf);
            if (pc) {
                char *s2 = strchr(sep + 1, '|');
                int subprio = -1;
                if (s2) { *s2 = 0; subprio = atoi(s2 + 1); }
                router_attach_udp(pc, sep + 1);
                if (subprio >= 0) {
                    int ep = pkrt_ep_add(pc, PKRT_UDP_ZERO, sep + 1);
                    if (ep >= 0) pc->ep[ep].sub_prio = (uint8_t)subprio;
                }
            }
        }
    } else if (!strcmp(key, "pcep")) {
        /* pcep=<id>|<transport>|<target> — one transport instance on a
         * pc; udp/usbip-virt/usbip-real may exist several times,
         * usb-pico/bt stay unique by construction */
        char buf[160];
        snprintf(buf, sizeof(buf), "%s", val);
        char *a = strchr(buf, '|'), *b = a ? strchr(a + 1, '|') : NULL;
        if (a && b) {
            *a = *b = 0;
            int tr = -1;
            for (int t = 0; t < PKT_COUNT; t++)
                if (!strcmp(pkt_name(t), a + 1)) { tr = t; break; }
            struct pkrt_pc *pc = pkrt_pc_find(&router, buf);
            int rt = (tr == PKT_UDP_ZERO) ? PKRT_UDP_ZERO :
                     (tr == PKT_BT_ZERO) ? PKRT_BT_ZERO :
                     (tr == PKT_BT_PICO) ? PKRT_BT_PICO :
                     (tr == PKT_USBIP_VIRT || tr == PKT_USBIP_REAL)
                         ? PKRT_USBIP : -1;
            if (pc && rt >= 0) {
                int e;
                if (rt == PKRT_UDP_ZERO)
                    /* udp needs its target registered to actually emit */
                    e = router_attach_udp(pc, b + 1);
                else if (rt == PKRT_BT_ZERO || rt == PKRT_BT_PICO) {
                    /* one bt endpoint per pc and per chip — replace the
                     * target on a second declaration */
                    e = -1;
                    for (int i = 0; i < pc->ep_count; i++)
                        if (pc->ep[i].type == rt) { e = i; break; }
                    if (e >= 0)
                        snprintf(pc->ep[e].target,
                                 sizeof(pc->ep[e].target), "%s", b + 1);
                    else
                        e = pkrt_ep_add(pc, rt, b + 1);
                } else
                    e = pkrt_ep_add(pc, rt, b + 1);
                if (e >= 0 && tr == PKT_USBIP_REAL)
                    pc->ep[e].usbip_real = 1;
            }
        }
    } else if (!strcmp(key, "pcbt")) {
        /* pcbt=<id>|<target> — "any" target = first paired host;
         * bt is a single host link: one endpoint per pc, a second
         * declaration replaces the target */
        char buf[128];
        snprintf(buf, sizeof(buf), "%s", val);
        char *sep = strchr(buf, '|');
        if (sep) {
            *sep = 0;
            struct pkrt_pc *pc = pkrt_pc_find(&router, buf);
            if (pc) {
                int e = -1;
                for (int i = 0; i < pc->ep_count; i++)
                    if (pc->ep[i].type == PKRT_BT_ZERO) { e = i; break; }
                if (e >= 0)
                    snprintf(pc->ep[e].target, sizeof(pc->ep[e].target),
                             "%s", sep + 1);
                else
                    pkrt_ep_add(pc, PKRT_BT_ZERO, sep + 1);
            }
        }
    } else if (!strcmp(key, "pcusb")) {
        /* exactly one physical cable — clear any stale claim first */
        struct pkrt_pc *pc = pkrt_pc_find(&router, val);
        if (pc) {
            for (int i = 0; i < router.pc_count; i++)
                router.pc[i].usb_owner = 0;
            pc->usb_owner = 1;
        }
    } else if (!strcmp(key, "pcbroadcast")) {
        /* pcbroadcast=<id>|0|1 */
        char buf[64];
        snprintf(buf, sizeof(buf), "%s", val);
        char *sep = strchr(buf, '|');
        if (sep) {
            *sep = 0;
            struct pkrt_pc *pc = pkrt_pc_find(&router, buf);
            if (pc) pc->broadcast = sep[1] == '1' ? 1 : 0;
        }
    } else if (!strcmp(key, "devname")) {
        /* devname=<vid>:<pid>|<display name> — learned labels */
        char buf[128];
        snprintf(buf, sizeof(buf), "%s", val);
        char *sep = strchr(buf, '|');
        if (sep) {
            *sep = 0;
            char *colon = strchr(buf, ':');
            if (colon) {
                *colon = 0;
                pkg_cfg_learn_devname(&graph_cfg,
                    (uint16_t)strtol(buf, NULL, 16),
                    (uint16_t)strtol(colon + 1, NULL, 16), sep + 1);
            }
        }
    } else if (!strcmp(key, "routemode")) {
        router.mode = !strcmp(val, "broadcast") ? PKRT_BROADCAST : PKRT_SINGLE;
    } else if (!strcmp(key, "activepc")) {
        snprintf(router.active_pc, sizeof(router.active_pc), "%s", val);
    } else if (!strcmp(key, "settle_ms")) {
        router.settle_ms = (uint32_t)atoi(val);
    } else if (!strcmp(key, "match")) {
        snprintf(match_cfg, sizeof(match_cfg), "%s", val);
    } else if (!strcmp(key, "uart")) {
        snprintf(uart_path_cfg, sizeof(uart_path_cfg), "%s", val);
    } else if (!strcmp(key, "baud")) {
        baud_cfg = (uint32_t)atoi(val);
    } else if (!strncmp(key, "shortcut_pc", 11)) {
        int n = atoi(key + 11);
        if (n >= 1 && n <= 12)
            snprintf(sc_pc[n - 1], sizeof(sc_pc[0]), "%s", val);
    } else if (!strcmp(key, "shortcut_wired")) {
        /* old mode shortcuts → pc 1/2/3 selection */
        snprintf(sc_pc[0], sizeof(sc_pc[0]), "%s", val);
    } else if (!strcmp(key, "shortcut_wireless")) {
        snprintf(sc_pc[1], sizeof(sc_pc[1]), "%s", val);
    } else if (!strcmp(key, "shortcut_both")) {
        snprintf(sc_pc[2], sizeof(sc_pc[2]), "%s", val);
    } else if (!strncmp(key, "shortcut_tr", 11) &&
               key[11] >= '1' && key[11] <= '9' && !key[12]) {
        snprintf(sc_tr[key[11] - '1'], sizeof(sc_tr[0]), "%s", val);
    } else if (!strcmp(key, "shortcut_trauto")) {
        snprintf(sc_trauto, sizeof(sc_trauto), "%s", val);
    } else if (!strcmp(key, "shortcut_cycle")) {
        snprintf(sc_cycle, sizeof(sc_cycle), "%s", val);
    } else if (!strcmp(key, "shortcut_btpair")) {
        snprintf(sc_btpair, sizeof(sc_btpair), "%s", val);
    } else if (!strcmp(key, "shortcuts_enabled")) {
        shortcut_enabled = !strcmp(val, "1") || !strcmp(val, "yes");
    }
}

static void config_save(void) {
    /* write through the control socket only; preserve simplicity with a
       fixed layout */
    mkdir("/etc/pi-keyboard", 0755);
    char tmp[300];
    snprintf(tmp, sizeof(tmp), "%s.tmp", config_path);
    FILE *f = fopen(tmp, "w");
    if (!f) {
        /* fallback path when /etc is not writable */
        snprintf(config_path, sizeof(config_path), "%s", PKD_CONFIG_FALLBACK);
        snprintf(tmp, sizeof(tmp), "%s.tmp", config_path);
        f = fopen(tmp, "w");
        if (!f) return;
    }
    fprintf(f, "graph_schema=1\n");
    for (int i = 0; i < graph_cfg.agg_count; i++)
        fprintf(f, "agg=%s|%s|%s\n", graph_cfg.agg[i].id, graph_cfg.agg[i].name,
                pkagg_profile_name(graph_cfg.agg[i].profile));
    for (int i = 0; i < graph_cfg.input_count; i++)
        fprintf(f, "agginput=%s|%s\n", graph_cfg.input[i].agg_id,
                graph_cfg.input[i].fn_id);
    for (int i = 0; i < graph_cfg.output_count; i++)
        fprintf(f, "aggout=%s|%s|%s|%s|%d\n", graph_cfg.output[i].agg_id,
                graph_cfg.output[i].transport, graph_cfg.output[i].pc_id,
                graph_cfg.output[i].target, graph_cfg.output[i].backup);
    for (int i = 0; i < graph_cfg.devout_count; i++)
        fprintf(f, "devout=%s|%s|%s|%s|%d\n", graph_cfg.devout[i].dev_id,
                graph_cfg.devout[i].transport, graph_cfg.devout[i].pc_id,
                graph_cfg.devout[i].target, graph_cfg.devout[i].backup);
    for (int i = 0; i < graph_cfg.devname_count; i++)
        fprintf(f, "devname=%s:%s|%s\n", graph_cfg.devname[i].vid,
                graph_cfg.devname[i].pid, graph_cfg.devname[i].name);
    for (int i = 0; i < graph_cfg.pc_meta_count; i++)
        fprintf(f, "pcmeta=%s|%s|%s|%s|%d|%s|%s\n", graph_cfg.pc_meta[i].id,
                graph_cfg.pc_meta[i].addr, graph_cfg.pc_meta[i].os,
                graph_cfg.pc_meta[i].ssh_user,
                graph_cfg.pc_meta[i].ssh_port,
                graph_cfg.pc_meta[i].secret, graph_cfg.pc_meta[i].wg_ip);
    fprintf(f, "udp_enabled=%d\n", udp_enabled ? 1 : 0);
    if (bt_last_pc[0]) fprintf(f, "btlastz=%s\n", bt_last_pc);
    if (btp_last_pc[0]) fprintf(f, "btlastp=%s\n", btp_last_pc);
    fprintf(f, "match=%s\n", match_cfg);
    fprintf(f, "uart=%s\n", uart_path_cfg);
    fprintf(f, "baud=%u\n", baud_cfg);
    for (int i = 0; i < 12; i++)
        fprintf(f, "shortcut_pc%d=%s\n", i + 1, sc_pc[i]);
    for (int i = 0; i < 9; i++)
        fprintf(f, "shortcut_tr%d=%s\n", i + 1, sc_tr[i]);
    fprintf(f, "shortcut_trauto=%s\n", sc_trauto);
    fprintf(f, "shortcut_cycle=%s\n", sc_cycle);
    fprintf(f, "shortcut_btpair=%s\n", sc_btpair);
    if (router.active_pc[0]) fprintf(f, "activepc=%s\n", router.active_pc);
    fprintf(f, "settle_ms=%u\n", router.settle_ms);
    for (int i = 0; i < router.pc_count; i++) {
        struct pkrt_pc *pc = &router.pc[i];
        fprintf(f, "pc=%s|%s\n", pc->id, pc->name);
        if (pc->usb_owner) fprintf(f, "pcusb=%s\n", pc->id);
        fprintf(f, "pcbroadcast=%s|%d\n", pc->id, pc->broadcast ? 1 : 0);
        for (int e = 0; e < pc->ep_count; e++) {
            /* a usbip-real ep is a passive export point — the engine
             * never emits on it, so it shows disabled; persist it
             * anyway, it carries the pc's real capability bit */
            if (!pc->ep[e].enabled &&
                !(pc->ep[e].type == PKRT_USBIP && pc->ep[e].usbip_real))
                continue;
            int tr = pc->ep[e].type == PKRT_UDP_ZERO ? PKT_UDP_ZERO :
                     pc->ep[e].type == PKRT_BT_ZERO ? PKT_BT_ZERO :
                     pc->ep[e].type == PKRT_BT_PICO ? PKT_BT_PICO :
                     pc->ep[e].type == PKRT_USBIP
                         ? (pc->ep[e].usbip_real ? PKT_USBIP_REAL
                                                 : PKT_USBIP_VIRT) : -1;
            if (tr >= 0)
                fprintf(f, "pcep=%s|%s|%s\n", pc->id, pkt_name(tr),
                        pc->ep[e].target);
        }
    }
    fprintf(f, "shortcuts_enabled=%d\n", shortcut_enabled ? 1 : 0);
    fchmod(fileno(f), 0600);
    fclose(f);
    rename(tmp, config_path);
}

/* ---------- control socket ---------- */

static int control_fd = -1;
static int clients[PKD_MAX_CLIENTS];

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static size_t build_status(char *out, size_t cap) {
    size_t n = 0;
    uint64_t sorted[PKD_LAT_SAMPLES];
    size_t cnt = stat_completions < PKD_LAT_SAMPLES ? (size_t)stat_completions : PKD_LAT_SAMPLES;
    for (size_t i = 0; i < cnt; i++) sorted[i] = lat_ring[i];
    qsort(sorted, cnt, sizeof(uint64_t), cmp_u64);
    uint64_t p50 = cnt ? sorted[cnt / 2] : 0;
    uint64_t p95 = cnt ? sorted[(cnt * 95) / 100] : 0;
    uint64_t p99 = cnt ? sorted[(cnt * 99) / 100] : 0;
    uint64_t min = cnt ? sorted[0] : 0;
    n += snprintf(out + n, cap - n, "mode=graph\n");
    n += snprintf(out + n, cap - n, "uptime_s=%llu\n", (unsigned long long)((now_us() - started_us) / 1000000ull));
    n += snprintf(out + n, cap - n, "inputs=%d\n", input_count);
    n += snprintf(out + n, cap - n, "events=%llu\n", (unsigned long long)stat_events);
    n += snprintf(out + n, cap - n, "reports=%llu\n", (unsigned long long)stat_reports_sent);
    n += snprintf(out + n, cap - n, "uart_bytes=%llu\n", (unsigned long long)stat_uart_bytes);
    n += snprintf(out + n, cap - n, "uart_overruns=%u\n", tx_overruns);
    n += snprintf(out + n, cap - n, "uart_write_errors=%llu\n", (unsigned long long)stat_write_errors);
    n += snprintf(out + n, cap - n, "hid_completions=%llu\n", (unsigned long long)stat_completions);
    n += snprintf(out + n, cap - n, "roundtrip_min_us=%llu\n", (unsigned long long)min);
    n += snprintf(out + n, cap - n, "roundtrip_avg_us=%llu\n",
                  stat_completions ? (unsigned long long)(stat_roundtrip_us_total / stat_completions) : 0ull);
    n += snprintf(out + n, cap - n, "roundtrip_p50_us=%llu\n", (unsigned long long)p50);
    n += snprintf(out + n, cap - n, "roundtrip_p95_us=%llu\n", (unsigned long long)p95);
    n += snprintf(out + n, cap - n, "roundtrip_p99_us=%llu\n", (unsigned long long)p99);
    n += snprintf(out + n, cap - n, "roundtrip_max_us=%llu\n", (unsigned long long)stat_roundtrip_us_max);
    {
        uint64_t ksorted[PKD_KLAT_SAMPLES];
        size_t kcnt = klat_count < PKD_KLAT_SAMPLES ? (size_t)klat_count : PKD_KLAT_SAMPLES;
        for (size_t i = 0; i < kcnt; i++) ksorted[i] = klat_ring[i];
        qsort(ksorted, kcnt, sizeof(uint64_t), cmp_u64);
        if (kcnt) {
            n += snprintf(out + n, cap - n, "kernel_evdev_min_us=%llu\n", (unsigned long long)ksorted[0]);
            n += snprintf(out + n, cap - n, "kernel_evdev_p50_us=%llu\n", (unsigned long long)ksorted[kcnt / 2]);
            n += snprintf(out + n, cap - n, "kernel_evdev_p95_us=%llu\n", (unsigned long long)ksorted[(kcnt * 95) / 100]);
            n += snprintf(out + n, cap - n, "kernel_evdev_p99_us=%llu\n", (unsigned long long)ksorted[(kcnt * 99) / 100]);
            n += snprintf(out + n, cap - n, "kernel_evdev_max_us=%llu\n", (unsigned long long)ksorted[kcnt - 1]);
            n += snprintf(out + n, cap - n, "kernel_evdev_n=%llu\n", (unsigned long long)klat_count);
        }
    }
    n += snprintf(out + n, cap - n, "fw_hid_latency_last_us=%u\n", fw_hid_latency_last_us);
    n += snprintf(out + n, cap - n, "fw_hid_latency_max_us=%u\n", fw_hid_latency_max_us);
    n += snprintf(out + n, cap - n, "pico_rx_frames=%u\n", pico_rx_frames);
    n += snprintf(out + n, cap - n, "pico_rx_errors=%u\n", pico_rx_errors);
    n += snprintf(out + n, cap - n, "pico_hid_reports=%u\n", pico_hid_reports);
    n += snprintf(out + n, cap - n, "pico_hid_dropped=%u\n", pico_hid_dropped);
    n += snprintf(out + n, cap - n, "pico_hid_timeouts=%u\n", pico_hid_timeouts);
    n += snprintf(out + n, cap - n, "pico_loop_usb_max_us=%u\n", pico_loop_usb_max_us);
    n += snprintf(out + n, cap - n, "led_frames=%llu\n", (unsigned long long)stat_led_frames);
    n += snprintf(out + n, cap - n, "shortcuts=%llu\n", (unsigned long long)stat_shortcuts);
    n += snprintf(out + n, cap - n, "mode_switches=%llu\n", (unsigned long long)stat_mode_switches);
    n += snprintf(out + n, cap - n, "udp_enabled=%d\n", udp_enabled ? 1 : 0);
    n += snprintf(out + n, cap - n, "active_routes=%d\n", eng_out_count);
    /* pico usb bridge: telemetry for the web card */
    n += snprintf(out + n, cap - n, "pico_fw=%s\n", pico_fw_version[0] ? pico_fw_version : "?");
    n += snprintf(out + n, cap - n, "pico_uptime_ms=%u\n", pico_uptime_ms);
    n += snprintf(out + n, cap - n, "pico_baud=%u\n", pico_baud_seen);
    n += snprintf(out + n, cap - n, "pico_usb=%d\n", pico_usb_mounted);
    n += snprintf(out + n, cap - n, "pico_vbus=%d pico_gpcount=%d gp_sent=%d\n",
                  pico_vbus_seen == 0xff ? -1 : pico_vbus_seen,
                  pico_gp_count == 0xff ? -1 : pico_gp_count,
                  gp_count_sent);
    n += snprintf(out + n, cap - n, "pico_hid_ready=%d\n", pico_hid_ready);
    n += snprintf(out + n, cap - n, "pico_led=%d\n", pico_led_ok);
    n += snprintf(out + n, cap - n, "pico_boot_validated=%d\n", pico_boot_validated);
    n += snprintf(out + n, cap - n, "pico_prev=0x%08x/0x%08x\n",
                  pico_prev_boot_stage, pico_prev_panic_stage);
    n += snprintf(out + n, cap - n, "pico_status_age_ms=%llu\n",
                  (unsigned long long)(pico_status_ms ? route_now_ms() - pico_status_ms : 999999));
    n += snprintf(out + n, cap - n,
                  "pico_bt_diag=0x%02x ring=0x%02x ev=0x%02x sub=0x%02x st=0x%02x disc=0x%02x lkey=%u/%u hwerr=0x%02x vendor=0x%02x reset=0x%02x recover=0x%02x smst=0x%02x irk=0x%02x smctx=0x%02x adv=0x%02x/%u tlv=%u/%u/%u/%u hidtx=%u/%u btp_host=%d btp_solicit=%d\n",
                  pico_bt_diag, pico_bt_ring, pico_bt_conn[0], pico_bt_conn[1],
                  pico_bt_conn[2], pico_bt_conn[3], pico_bt_conn[4],
                  pico_bt_conn[5], pico_bt_conn[6], pico_bt_conn[7],
                  pico_bt_conn[8], pico_bt_conn[9], pico_bt_conn[10],
                  pico_bt_conn[11], pico_bt_conn[12], pico_bt_conn[13],
                  pico_bt_conn[14], pico_bt_conn[15], pico_bt_conn[16],
                  pico_bt_conn[17], pico_bt_conn[18],
                  pico_bt_conn[19], pico_bt_conn[20],
                  btp_host_connected ? 1 : 0, btp_solicited ? 1 : 0);
    n += snprintf(out + n, cap - n, "mouse_dirty=%d\n", mouse_dirty ? 1 : 0);
    n += snprintf(out + n, cap - n, "mouse_dx=%d\n", mouse_dx);
    for (int di = 0; di < PKD_MAX_INPUTS; di++) {
        if (inputs[di].fd >= 0) {
            n += snprintf(out + n, cap - n, "input%d=%.40s mouse=%d ev=%lu rel=%lu\n",
                          di, inputs[di].name, inputs[di].is_mouse ? 1 : 0,
                          inputs[di].ev_count, inputs[di].rel_count);
        }
    }
    for (int i = 0; i < udp_target_count; i++) {
        n += snprintf(out + n, cap - n, "udp_target%d_tx=%llu\n", i, (unsigned long long)udp_targets[i].tx_packets);
        n += snprintf(out + n, cap - n, "udp_target%d_err=%llu\n", i, (unsigned long long)udp_targets[i].tx_errors);
    }
    n += snprintf(out + n, cap - n, ".\n");
    return n;
}

static void control_reply(int fd, const char *msg) {
    size_t len = strlen(msg);
    const char *p = msg;
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n <= 0) break;
        p += n;
        len -= (size_t)n;
    }
}

/* ---------- pc capabilities: reports + derivation ---------- */

static struct pc_capinfo *caps_find(const char *id) {
    for (int i = 0; i < PKRT_MAX_PCS; i++)
        if (pc_caps[i].in_use && !strcmp(pc_caps[i].id, id)) return &pc_caps[i];
    return NULL;
}

static struct pc_capinfo *caps_slot(const char *id) {
    struct pc_capinfo *c = caps_find(id);
    if (c) return c;
    for (int i = 0; i < PKRT_MAX_PCS; i++)
        if (!pc_caps[i].in_use) {
            memset(&pc_caps[i], 0, sizeof(pc_caps[i]));
            pc_caps[i].in_use = 1;
            pc_caps[i].ssh_port = 22;
            snprintf(pc_caps[i].id, sizeof(pc_caps[i].id), "%s", id);
            return &pc_caps[i];
        }
    return NULL;
}

static void caps_drop(const char *id) {
    struct pc_capinfo *c = caps_find(id);
    if (c) memset(c, 0, sizeof(*c));
}

/* pairing secret — proves a PKCAP1 sender is the pc it claims.
 * generated once at pc registration, shown in the Machines UI for
 * entry in the companion settings. */
static void caps_gen_secret(char *out, size_t cap) {
    uint8_t b[12];
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0 && read(fd, b, sizeof(b)) == (ssize_t)sizeof(b)) {
        static const char h[] = "0123456789abcdef";
        size_t n = 0;
        for (int i = 0; i < 12 && n + 3 < cap; i++) {
            out[n++] = h[b[i] >> 4]; out[n++] = h[b[i] & 15];
        }
        out[n] = 0;
    } else snprintf(out, cap, "pk%08lx", (unsigned long)now_us());
    if (fd >= 0) close(fd);
}

static void caps_set(struct pc_capinfo *c, int t, int state, const char *why) {
    c->state[t] = (uint8_t)state;
    if (why) snprintf(c->reason[t], sizeof(c->reason[t]), "%s", why);
}

/* derives each pc's per-transport states. runs before every model
 * build: uses router facts (usb_owner, endpoints, proofs, cur),
 * backend state and companion reports. */
static void caps_update(void) {
    uint64_t now_ms = now_us() / 1000;

    /* presence facts expire: a companion that stopped reporting can no
     * longer vouch for "the pico is plugged HERE" or "service active" —
     * install/config facts stay durable */
    for (int i = 0; i < PKRT_MAX_PCS; i++) {
        struct pc_capinfo *c = &pc_caps[i];
        if (!c->in_use || !c->has_report) continue;
        if (now_ms - c->report_ms > 30000) {
            c->rep_pico = 0;
            for (int t = 0; t < PKT_COUNT; t++) c->rep_active[t] = 0;
        }
    }

    /* usb-pico binding — where the physical cable lands. precedence:
     *  1. explicit usb_owner (pcusb= config / PCUSB / shortcut)
     *  2. exactly one fresh companion claiming the pico → auto-bind
     *  3. several claimants → conflict: bind nothing, flag all
     *  4. nothing → no port anywhere. never guess from names/ips */
    {
        int owner_idx = -1, claimant = -1, n_claim = 0;
        for (int i = 0; i < router.pc_count; i++) {
            if (router.pc[i].usb_owner) owner_idx = i;
            struct pc_capinfo *c = caps_find(router.pc[i].id);
            if (c && c->rep_pico) { claimant = i; n_claim++; }
        }
        if (owner_idx < 0 && n_claim == 1) {
            claim_usb_owner(claimant, "companion pico detection");
            config_save();
        }
    }

    for (int i = 0; i < router.pc_count; i++) {
        struct pkrt_pc *pc = &router.pc[i];
        struct pc_capinfo *c = caps_slot(pc->id);
        if (!c) continue;
        int emitting_ep = pc->cur;      /* -2 usb, -1 none, else ep idx */

        /* --- usb-pico: exists only where the cable lands --- */
        if (pc->usb_owner) {
            if (!wired_healthy)
                caps_set(c, PKT_USB_PICO, PKCS_DISCONNECTED, "uart link down");
            else if (!pico_usb_mounted)
                caps_set(c, PKT_USB_PICO, PKCS_DISCONNECTED,
                         "usb cable unplugged");
            else if (emitting_ep == -2)
                caps_set(c, PKT_USB_PICO, PKCS_ACTIVE,
                         c->rep_pico ? "verified by companion" : "usb bridge in use");
            else
                caps_set(c, PKT_USB_PICO, PKCS_AVAILABLE,
                         c->rep_pico ? "verified by companion" : "");
        } else if (c->rep_pico) {
            caps_set(c, PKT_USB_PICO, PKCS_ERROR,
                     "pico detected here but usb routed to another pc");
        } else {
            caps_set(c, PKT_USB_PICO, PKCS_UNSUPPORTED,
                     "usb bridge not attached to this pc");
        }

        /* --- udp-zero: endpoint proofs (PKA2) + companion report --- */
        {
            int ep = -1;
            for (int e = 0; e < pc->ep_count; e++)
                if (pc->ep[e].type == PKRT_UDP_ZERO) { ep = e; break; }
            if (ep >= 0) {
                int slot = ep_udp_slot[i][ep];
                const struct udp_target *t =
                    (slot >= 0 && slot < udp_target_count) ? &udp_targets[slot] : NULL;
                uint8_t proof = pc->ep_proof[ep];
                if (!udp_enabled)
                    caps_set(c, PKT_UDP_ZERO, PKCS_UNCONFIGURED, "udp disabled globally");
                else if (!t)
                    caps_set(c, PKT_UDP_ZERO, PKCS_UNCONFIGURED, "endpoint without target");
                else if (emitting_ep == ep) {
                    /* actually emitting — acks are expected */
                    if (proof == PKRT_PROOF_LOST)
                        caps_set(c, PKT_UDP_ZERO, PKCS_DISCONNECTED,
                                 "emitting but receiver stopped acking");
                    else
                        caps_set(c, PKT_UDP_ZERO, PKCS_ACTIVE, "stream flowing");
                } else {
                    /* standby: absence of acks is expected — a standby
                     * endpoint is healthy, never "disconnected" */
                    if (proof == PKRT_PROOF_LOST)
                        caps_set(c, PKT_UDP_ZERO, PKCS_DISCONNECTED,
                                 "receiver lost while streaming");
                    else if (proof == PKRT_PROOF_ACKED)
                        caps_set(c, PKT_UDP_ZERO, PKCS_AVAILABLE,
                                 "standby — receiver alive");
                    else
                        caps_set(c, PKT_UDP_ZERO, PKCS_AVAILABLE,
                                 "standby — waiting for traffic");
                }
            } else if (c->rep_installed[PKT_UDP_ZERO]) {
                caps_set(c, PKT_UDP_ZERO, PKCS_UNCONFIGURED,
                         c->rep_configured[PKT_UDP_ZERO]
                             ? "pkrecv installed — wire a link"
                             : "pkrecv installed, service not configured");
            } else {
                caps_set(c, PKT_UDP_ZERO,
                         c->has_report ? PKCS_NOT_INSTALLED : PKCS_UNKNOWN,
                         c->has_report ? "pkrecv not installed" : "not probed");
            }
            c->reported[PKT_UDP_ZERO] = c->rep_installed[PKT_UDP_ZERO];
        }

        /* --- bluetooth: pkbt link + host state --- */
        {
            int ep = -1;
            for (int e = 0; e < pc->ep_count; e++)
                if (pc->ep[e].type == PKRT_BT_ZERO) { ep = e; break; }
            if (ep >= 0) {
                if (bt_fd < 0)
                    caps_set(c, PKT_BT_ZERO, PKCS_ERROR, "pkbt service unreachable");
                else if (!bt_host_connected)
                    caps_set(c, PKT_BT_ZERO, PKCS_DISCONNECTED,
                             bt_solicited ? "bt connecting…"
                                          : "no bt host connected");
                else if (emitting_ep == ep)
                    caps_set(c, PKT_BT_ZERO, PKCS_ACTIVE, "stream flowing");
                else
                    caps_set(c, PKT_BT_ZERO, PKCS_AVAILABLE, "bt host connected");
            } else if (c->rep_installed[PKT_BT_ZERO]) {
                caps_set(c, PKT_BT_ZERO, PKCS_UNCONFIGURED,
                         "bt adapter present — pair and wire a link");
            } else {
                caps_set(c, PKT_BT_ZERO,
                         c->has_report ? PKCS_NOT_INSTALLED : PKCS_UNKNOWN,
                         c->has_report ? "no bt adapter/companion info" : "not probed");
            }
            c->reported[PKT_BT_ZERO] = c->rep_installed[PKT_BT_ZERO];
        }

        /* --- bt-pico: daemon-side facts only — the radio lives on the
         * pico, the companion on the pc has nothing to report --- */
        {
            int ep = -1;
            for (int e = 0; e < pc->ep_count; e++)
                if (pc->ep[e].type == PKRT_BT_PICO) { ep = e; break; }
            if (ep >= 0) {
                if (!wired_healthy)
                    caps_set(c, PKT_BT_PICO, PKCS_DISCONNECTED, "uart link down");
                else if (!btp_host_connected)
                    caps_set(c, PKT_BT_PICO, PKCS_DISCONNECTED,
                             btp_solicited ? "bt-pico connecting…"
                                           : "no bt host on the pico");
                else if (emitting_ep == ep)
                    caps_set(c, PKT_BT_PICO, PKCS_ACTIVE, "stream flowing");
                else
                    caps_set(c, PKT_BT_PICO, PKCS_AVAILABLE,
                             "bt-pico host connected");
            } else {
                caps_set(c, PKT_BT_PICO, PKCS_UNCONFIGURED,
                         "wire a link to arm the pico's bt");
            }
            c->reported[PKT_BT_PICO] = 0;
        }

        /* --- usbip virtual + real: pc-side facts from the companion ---
         * (PKT_BT_ZERO sits between the two enum values — no range loop) */
        for (int k = 0; k < 2; k++) {
            int t = k ? PKT_USBIP_REAL : PKT_USBIP_VIRT;
            int want_real = (t == PKT_USBIP_REAL);
            int ep = -1;
            for (int e = 0; e < pc->ep_count; e++)
                if (pc->ep[e].type == PKRT_USBIP &&
                    !!pc->ep[e].usbip_real == want_real) { ep = e; break; }
            if (c->rep_installed[t]) {
                if (!c->rep_configured[t])
                    caps_set(c, t, PKCS_UNCONFIGURED,
                             "usbip client installed, not configured");
                else
                    caps_set(c, t, PKCS_AVAILABLE, "usbip client ready");
            } else if (ep >= 0) {
                /* a declared endpoint IS the capability — the companion
                 * report only refines it. without this floor the row
                 * flickered out whenever reports were rejected/lost */
                caps_set(c, t, PKCS_UNCONFIGURED,
                         "endpoint configured — client state unprobed");
            } else {
                caps_set(c, t,
                         c->has_report ? PKCS_NOT_INSTALLED : PKCS_UNKNOWN,
                         c->has_report ? "usbip client not installed" : "not probed");
            }
            c->reported[t] = c->rep_installed[t];
        }
    }
}

/* ---------- PKCAP1 capability reports (udp/7214) ----------
 * 'PKCAP1|<pc_id>|<secret>|<k=v;k=v;…>' — fields:
 *   comp=<version> mid=<machine-id> os=<...> arch=<...> pico=<0|1>
 *   udp=<i,c,a> usbipv=<i,c,a> usbipr=<i,c,a> bt=<i,c,a> wg=<i,c,a>
 * the secret is the pc's pairing token — a wrong secret rejects the
 * whole report. no report → facts stay unprobed, never invented. */
static int caps_fd = -1;

static int caps_open(void) {
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sin = {0};
    sin.sin_family = AF_INET;
    sin.sin_port = htons(7214);
    sin.sin_addr.s_addr = INADDR_ANY;
    if (bind(fd, (struct sockaddr *)&sin, sizeof(sin)) < 0) {
        close(fd); return -1;
    }
    return fd;
}

static void caps_parse_flags(struct pc_capinfo *c, int t, const char *v) {
    /* "i,c,a" — installed, configured, active */
    c->rep_installed[t]  = v[0] == '1';
    c->rep_configured[t] = v[2] == '1';
    c->rep_active[t]     = v[4] == '1';
    if (c->rep_active[t]) c->rep_installed[t] = c->rep_configured[t] = 1;
    if (c->rep_configured[t]) c->rep_installed[t] = 1;
}

static void caps_parse_fields(struct pc_capinfo *c, char *fields) {
    char *save;
    for (char *kv = strtok_r(fields, ";", &save); kv;
         kv = strtok_r(NULL, ";", &save)) {
        char *eq = strchr(kv, '=');
        if (!eq) continue;
        *eq = 0;
        const char *v = eq + 1;
        if (!strcmp(kv, "comp")) snprintf(c->companion_ver, sizeof(c->companion_ver), "%.15s", v);
        else if (!strcmp(kv, "mid")) snprintf(c->machine_id, sizeof(c->machine_id), "%.39s", v);
        else if (!strcmp(kv, "os")) snprintf(c->os_ver, sizeof(c->os_ver), "%.47s", v);
        else if (!strcmp(kv, "arch")) snprintf(c->arch, sizeof(c->arch), "%.15s", v);
        else if (!strcmp(kv, "pico")) c->rep_pico = v[0] == '1';
        else if (!strcmp(kv, "udp")) caps_parse_flags(c, PKT_UDP_ZERO, v);
        else if (!strcmp(kv, "usbipv")) caps_parse_flags(c, PKT_USBIP_VIRT, v);
        else if (!strcmp(kv, "usbipr")) caps_parse_flags(c, PKT_USBIP_REAL, v);
        else if (!strcmp(kv, "bt")) caps_parse_flags(c, PKT_BT_ZERO, v);
        else if (!strcmp(kv, "btz") || !strcmp(kv, "btp")) {
            /* "<state>[,<bonded>]" — pk-agent's live link state for
             * the bt-zero (btz) / bt-pico (btp) transport */
            int t = kv[2] == 'z' ? PKT_BT_ZERO : PKT_BT_PICO;
            const char *comma = strchr(v, ',');
            int sl = comma ? (int)(comma - v) : (int)strlen(v);
            if (sl >= (int)sizeof(c->bt_astate[t]))
                sl = (int)sizeof(c->bt_astate[t]) - 1;
            memcpy(c->bt_astate[t], v, (size_t)sl);
            c->bt_astate[t][sl] = 0;
            c->bt_abond[t] = comma && comma[1] == '1';
        }
        else if (!strcmp(kv, "wg")) {
            c->wg_installed = v[0] == '1';
            c->wg_configured = v[2] == '1';
            c->wg_active = v[4] == '1';
        }
    }
}

static void caps_pump(void) {
    for (;;) {
        char buf[768];
        struct sockaddr_in src = {0};
        socklen_t sl = sizeof(src);
        ssize_t n = recvfrom(caps_fd, buf, sizeof(buf) - 1, MSG_DONTWAIT,
                             (struct sockaddr *)&src, &sl);
        if (n <= 0) break;
        buf[n] = 0;
        if (n < 12 || memcmp(buf, "PKCAP1|", 7)) continue;
        char *save;
        char *id = strtok_r(buf + 7, "|", &save);
        char *secret = strtok_r(NULL, "|", &save);
        char *fields = save;
        if (!id || !secret || !fields) continue;
        struct pc_capinfo *c = caps_find(id);
        if (!c) {
            fprintf(stderr, "pkdaemon: PKCAP1 from unknown pc '%s' (%s)\n",
                    id, inet_ntoa(src.sin_addr));
            continue;
        }
        if (c->secret[0] && strcmp(c->secret, secret)) {
            fprintf(stderr, "pkdaemon: PKCAP1 bad secret for '%s' — rejected\n", id);
            continue;
        }
        /* PKCAP carries identity/capability metadata.  It is accepted only
         * from the peer's configured overlay address, never from its LAN
         * address even if a valid legacy secret is known. */
        const char *wgip = pc_wg_ip(id);
        char srcip[INET_ADDRSTRLEN] = {0};
        inet_ntop(AF_INET, &src.sin_addr, srcip, sizeof(srcip));
        if (!wgip[0] || strcmp(srcip, wgip)) {
            fprintf(stderr, "pkdaemon: PKCAP1 outside WireGuard for '%s' — rejected\n", id);
            continue;
        }
        c->has_report = 1;
        c->report_ms = now_us() / 1000;
        caps_parse_fields(c, fields);
    }
}

/* usb sysfs inventory cache: usb_scan is ~2ms — the inventory only
 * changes on hotplug/usbip ops, so it's rebuilt on demand instead of
 * on every recompile/GRAPH (which froze the input loop for ~2.5ms) */
static struct pkmodel usb_inv;
static uint64_t usb_inv_built_us;
#define USB_INV_STALE_US 30000000ull /* safety rescan */

static void usb_inventory_refresh(void) {
    if (!usb_inv_dirty && now_us() - usb_inv_built_us < USB_INV_STALE_US)
        return;
    pkm_init(&usb_inv);
    pkg_scan_usb(&usb_inv);
    usb_inv_built_us = now_us();
    usb_inv_dirty = false;
}

/* rebuilds the patchbay model from current state (evdev inputs,
 * sysfs inventory, router, backends) — shared by GRAPH/LINKVAL/LINKADD */
static void graph_build_current(struct pkmodel *m, struct pkg_state *st) {
    struct pkg_input gin[PKD_MAX_INPUTS];
    int n_in = 0;
    for (int i = 0; i < PKD_MAX_INPUTS; i++) {
        if (inputs[i].fd < 0) continue;
        snprintf(gin[n_in].name, sizeof(gin[n_in].name), "%s", inputs[i].name);
        snprintf(gin[n_in].busid, sizeof(gin[n_in].busid), "%s", inputs[i].busid);
        gin[n_in].fns = inputs[i].fns;
        gin[n_in].fns_primary = inputs[i].fns_primary;
        n_in++;
    }
    memset(st, 0, sizeof(*st));
    st->uart_ok = uart_fd >= 0 && wired_healthy;
    st->usb_mounted = pico_usb_mounted;
    st->bt_ok = bt_fd >= 0;
    st->bt_solicit = bt_solicited ? 1 : 0;
    st->bt_host = bt_host_connected ? 1 : 0;
    st->btp_solicit = btp_solicited ? 1 : 0;
    st->btp_host = btp_host_connected ? 1 : 0;
    st->uv_solicit = uv_owner_pi >= 0 ? 1 : 0;
    st->uv_ready = uv_ready() ? 1 : 0;
    st->uvr_exported = uvr_exported() ? 1 : 0;
    st->uvr_attached = uvr_attached() ? 1 : 0;
    st->uvr_on = uvr_master ? 1 : 0;
    st->udp_enabled = udp_enabled ? 1 : 0;
    snprintf(st->bt_peer, sizeof(st->bt_peer), "%s", bt_peer_addr);
    st->bt_peer_enc = bt_peer_enc ? 1 : 0;
    snprintf(st->btp_peer, sizeof(st->btp_peer), "%s", btp_peer_addr);
    st->btp_peer_enc = btp_peer_enc ? 1 : 0;
    snprintf(st->bt_last_pc, sizeof(st->bt_last_pc), "%s", bt_last_pc);
    snprintf(st->btp_last_pc, sizeof(st->btp_last_pc), "%s", btp_last_pc);
    st->usbip_host = access("/sys/bus/usb/drivers/usbip-host", F_OK) == 0;
    DIR *ud = opendir("/sys/class/udc");
    if (ud) {
        struct dirent *e;
        while ((e = readdir(ud)))
            if (strstr(e->d_name, "usbip-vudc")) { st->usbip_vudc = 1; break; }
        closedir(ud);
    }
    /* per-pc capabilities: fresh derivation, then expose to the model */
    caps_update();
    static struct pkg_caps gc[PKRT_MAX_PCS];
    int n_caps = 0;
    uint64_t now_ms = now_us() / 1000;
    for (int i = 0; i < router.pc_count; i++) {
        struct pc_capinfo *c = caps_find(router.pc[i].id);
        if (!c || n_caps >= PKRT_MAX_PCS) continue;
        memset(&gc[n_caps], 0, sizeof(gc[n_caps]));
        snprintf(gc[n_caps].pc_id, sizeof(gc[n_caps].pc_id), "%s", c->id);
        for (int t = 0; t < PKT_COUNT; t++) {
            gc[n_caps].state[t] = c->state[t];
            gc[n_caps].reported[t] = c->reported[t];
            snprintf(gc[n_caps].reason[t], sizeof(gc[n_caps].reason[t]),
                     "%s", c->reason[t]);
        }
        snprintf(gc[n_caps].machine_id, sizeof(gc[n_caps].machine_id), "%s", c->machine_id);
        snprintf(gc[n_caps].os_ver, sizeof(gc[n_caps].os_ver), "%s", c->os_ver);
        snprintf(gc[n_caps].arch, sizeof(gc[n_caps].arch), "%s", c->arch);
        snprintf(gc[n_caps].companion_ver, sizeof(gc[n_caps].companion_ver), "%s", c->companion_ver);
        gc[n_caps].companion_online =
            c->has_report && now_ms - c->report_ms < 30000;
        gc[n_caps].last_seen_ms = c->report_ms;
        gc[n_caps].pico_local = c->rep_pico;
        gc[n_caps].wg_installed = c->wg_installed;
        gc[n_caps].wg_configured = c->wg_configured;
        gc[n_caps].wg_active = c->wg_active;
        memcpy(gc[n_caps].bt_astate, c->bt_astate,
               sizeof(gc[n_caps].bt_astate));
        memcpy(gc[n_caps].bt_abond, c->bt_abond,
               sizeof(gc[n_caps].bt_abond));
        gc[n_caps].usb_owner = router.pc[i].usb_owner;
        gc[n_caps].uart_ok = st->uart_ok ? 1 : 0;
        gc[n_caps].ssh_ok = c->ssh_ok;
        n_caps++;
    }
    st->caps = gc;
    st->caps_count = n_caps;
    snprintf(st->active_pc, sizeof(st->active_pc), "%s", router.active_pc);
    memset(st->agg_manual_tr, -1, sizeof(st->agg_manual_tr));
    for (int a = 0; a < eng_model.agg_count && a < PKM_MAX_AGGS; a++)
        for (int li = 0; li < eng_model.link_count; li++) {
            const struct pklink *l = &eng_model.link[li];
            if (!l->active || l->agg != a) continue;
            for (int pi = 0; pi < router.pc_count; pi++)
                if (!strcmp(router.pc[pi].id, eng_model.pc[l->pc].id)) {
                    st->agg_manual_tr[a] = eng_manual_tr[pi];
                    break;
                }
            break;
        }
    usb_inventory_refresh();
    pkg_build(m, gin, n_in, &router, st, &graph_cfg, &usb_inv);
    /* usbip-real export state → the device's own badge (fresh reads) */
    const char *rb = uvr_busid();
    if (rb[0])
        for (int d = 0; d < m->dev_count; d++)
            if (m->dev[d].active && !strcmp(m->dev[d].busid, rb)) {
                m->dev[d].usbip_state =
                    uvr_attached() ? PKU_ATTACHED :
                    uvr_exported() ? PKU_EXPORTED :
                    uvr_failed()   ? PKU_ERROR : PKU_PREPARING;
                break;
            }
    /* learned-name table: a device enumerated without its product
     * string falls back on the last good name seen for its vid:pid
     * (the busid fallback is only a last resort); good names get
     * learned for future flaky enumerations */
    int dirty = 0;
    for (int d = 0; d < m->dev_count; d++) {
        struct pkdevice *dv = &m->dev[d];
        if (!dv->active || !dv->vid || !dv->pid) continue;
        if (!strcmp(dv->name, dv->busid)) {
            const char *kn = pkg_cfg_devname(&graph_cfg, dv->vid, dv->pid);
            if (kn) snprintf(dv->name, sizeof(dv->name), "%s", kn);
        } else {
            if (pkg_cfg_learn_devname(&graph_cfg, dv->vid, dv->pid,
                                      dv->name))
                dirty = 1;
            /* display the richest known label — a generic sysfs
             * 'Controller' must not shadow the learned evdev name */
            const char *kn = pkg_cfg_devname(&graph_cfg, dv->vid,
                                             dv->pid);
            if (kn && strlen(kn) > strlen(dv->name))
                snprintf(dv->name, sizeof(dv->name), "%s", kn);
        }
    }
    if (dirty) config_save();
}

/* resolves src → (dev_idx, fn_idx), pc_id → pc_idx, transport → tr in m */
static int graph_resolve(const struct pkmodel *m, const char *src,
                         int *dev_idx, int *fn_idx,
                         const char *pc_id, int *pc_idx,
                         const char *trname, int *tr) {
    *dev_idx = *fn_idx = *pc_idx = *tr = -1;
    for (int i = 0; i < m->dev_count; i++)
        if (m->dev[i].active &&
            (!strcmp(m->dev[i].id, src) || !strcmp(m->dev[i].busid, src))) {
            *dev_idx = i; break;
        }
    for (int i = 0; i < m->fn_count; i++)
        if (m->fn[i].active && !strcmp(m->fn[i].id, src)) { *fn_idx = i; break; }
    for (int i = 0; i < m->pc_count; i++)
        if (m->pc[i].active && !strcmp(m->pc[i].id, pc_id)) { *pc_idx = i; break; }
    for (int t = 0; t < PKT_COUNT; t++)
        if (!strcmp(pkt_name(t), trname)) *tr = t;
    return (*dev_idx >= 0 || *fn_idx >= 0) && *pc_idx >= 0 && *tr >= 0 ? 0 : -1;
}

/* ---------- graph engine ----------
 * the persisted graph is the source of truth: engine_recompile() projects
 * the links (pkm_project) into real endpoints, then emission merges
 * aggregator states toward each active endpoint. */

/* existing endpoint or one created for a link: returns its index in
 * pc->ep, -1 on failure (table full, invalid udp target) */
static int ep_for_link(struct pkrt_pc *pc, int rt, const char *target) {
    int pi = (int)(pc - router.pc);
    for (int e = 0; e < pc->ep_count; e++)
        if (pc->ep[e].type == rt &&
            (!target[0] || !strcmp(pc->ep[e].target, target))) {
            pc->ep[e].enabled = 1;
            /* a pre-declared udp endpoint may miss its send slot */
            if (rt == PKRT_UDP_ZERO && ep_udp_slot[pi][e] < 0 &&
                pc->ep[e].target[0])
                router_attach_udp(pc, pc->ep[e].target);
            return e;
        }
    if (rt == PKRT_UDP_ZERO) {
        if (!target[0]) return -1;
        int before = pc->ep_count;
        router_attach_udp(pc, target);
        return pc->ep_count > before ? pc->ep_count - 1 : -1;
    }
    if (rt == PKRT_BT_ZERO || rt == PKRT_BT_PICO)
        return pkrt_ep_add(pc, rt, target[0] ? target : "any");
    if (rt == PKRT_USBIP)
        return pkrt_ep_add(pc, rt, target[0] ? target : "any");
    return -1;
}

/* recompiles the routing table from the graph: call after any
 * mutation (links, aggregators, pcs), health change (usb, bt) or
 * hotplug of a captured device. */
static void engine_recompile(void) {
    struct pkg_state st;
    /* snapshot of outputs so hid state is resynced only when
     * the topology actually changes (otherwise every recompile — health,
     * hotplug — would spam identical reports) */
    struct eng_out prev_out[ENG_MAX_OUT];
    int prev_out_count = eng_out_count;
    memcpy(prev_out, eng_out, sizeof(prev_out));
    uint64_t r0_ = now_us();
    eng_valid = false;
    eng_out_count = 0;
    TIMED("recompile:graph", graph_build_current(&eng_model, &st));
    struct pkmodel *m = &eng_model;

    struct pkm_env env = {
        .usb_owner_pc = -1,
        .usb_healthy = wired_healthy ? 1 : 0,
        .usb_mounted = pico_usb_mounted,
        .udp_enabled = udp_enabled ? 1 : 0,
        .bt_connected = bt_host_connected ? 1 : 0,
        .btp_connected = (wired_healthy && btp_host_connected) ? 1 : 0,
        .usbip_virt_ready = uv_ready() ? 1 : 0,
        .usbip_real_ready = (uint8_t)(st.usbip_host && st.usbip_vudc),
        .selected_pc = -1,
    };
    memset(env.agg_manual_tr, -1, sizeof(env.agg_manual_tr));
    /* an aggregator's override = the override stored on the pc it
     * targets (one pc per agg — the failover group shares the pc) */
    for (int a = 0; a < m->agg_count && a < PKM_MAX_AGGS; a++)
        for (int li = 0; li < m->link_count; li++) {
            const struct pklink *l = &m->link[li];
            if (!l->active || l->agg != a) continue;
            for (int pi = 0; pi < router.pc_count; pi++)
                if (!strcmp(router.pc[pi].id, m->pc[l->pc].id)) {
                    env.agg_manual_tr[a] = eng_manual_tr[pi];
                    break;
                }
            break;
        }
    /* selected pc = the pc the user currently controls (active_pc;
     * falls back to the usb owner, then to "everything may emit") */
    for (int j = 0; j < m->pc_count; j++)
        if (m->pc[j].active &&
            ((router.active_pc[0] && !strcmp(m->pc[j].id, router.active_pc)) ||
             (!router.active_pc[0] && router.pc_count &&
              !strcmp(m->pc[j].id, router.pc[0].id))))
            env.selected_pc = j;
    for (int i = 0; i < router.pc_count; i++)
        if (router.pc[i].usb_owner)
            for (int j = 0; j < m->pc_count; j++)
                if (m->pc[j].active && !strcmp(m->pc[j].id, router.pc[i].id))
                    env.usb_owner_pc = j;
    /* A virtual gadget is a local resource: arm it from the persisted link
     * before projecting health, otherwise a cold boot deadlocks with
     * "not ready" preventing the very link that would create it. */
    uv_solicit_sync();
    env.usbip_virt_ready = uv_ready() ? 1 : 0;
    pkm_project(m, &env);

    static const int pkt_to_rt[PKT_COUNT] = {
        PKRT_USB, PKRT_UDP_ZERO, PKRT_USBIP, PKRT_BT_ZERO, -1,
        PKRT_BT_PICO };
    uint8_t ep_used[PKRT_MAX_PCS][PKRT_MAX_EPS];
    memset(ep_used, 0, sizeof(ep_used));
    eng_out_count = 0;

    /* pass 1: resolve (pc, endpoint) for each link + degrade
     * if the endpoint's reception proofs are lost */
    int link_ep[PKM_MAX_LINKS];
    for (int li = 0; li < m->link_count; li++) {
        struct pklink *l = &m->link[li];
        link_ep[li] = -3;
        if (!l->active || l->agg < 0) continue;
        int pi = -1;
        for (int i = 0; i < router.pc_count; i++)
            if (!strcmp(router.pc[i].id, m->pc[l->pc].id)) { pi = i; break; }
        if (pi < 0) { l->pstatus = PKLS_UNAVAILABLE; continue; }
        struct pkrt_pc *pc = &router.pc[pi];
        int rt = pkt_to_rt[l->transport];
        int ep;
        if (rt == PKRT_USB) ep = -2;
        else if (rt >= 0) {
            ep = ep_for_link(pc, rt, l->target);
            if (ep < 0) { l->pstatus = PKLS_UNAVAILABLE; continue; }
        } else { l->pstatus = PKLS_UNAVAILABLE; continue; }
        if (ep >= 0) ep_used[pi][ep] = 1;
        link_ep[li] = (pi << 8) | (ep + 2);      /* encode pc + ep */
        /* endpoint that proved then lost its acks: the link can
         * no longer emit — a possible fallback is promoted in pass 2 */
        if (ep >= 0 && pc->ep_proof[ep] == PKRT_PROOF_LOST &&
            (l->pstatus == PKLS_ACTIVE || l->pstatus == PKLS_FALLBACK))
            l->pstatus = PKLS_UNAVAILABLE;
    }
    /* pass 2: when pass 1 degraded the chosen link (endpoint proofs
     * lost), the best-priority usable standby of the same (agg, pc)
     * takes over — standby ≠ disconnected */
    for (int li = 0; li < m->link_count; li++) {
        struct pklink *l = &m->link[li];
        if (!l->active || l->agg < 0 || l->pstatus != PKLS_STANDBY ||
            link_ep[li] == -3) continue;
        int pi = link_ep[li] >> 8;
        int epi = (link_ep[li] & 0xff) - 2;
        /* a link to a non-selected pc waits — it is never promoted:
         * an aggregator controls exactly one pc at a time */
        if (router.active_pc[0] && strcmp(router.pc[pi].id, router.active_pc))
            continue;
        if (epi >= 0 && router.pc[pi].ep_proof[epi] == PKRT_PROOF_LOST) {
            l->pstatus = PKLS_UNAVAILABLE; continue;
        }
        int covered = 0, best = -1, best_prio = 99;
        for (int k = 0; k < m->link_count; k++) {
            const struct pklink *o = &m->link[k];
            if (!o->active || o->agg != l->agg || o->pc != l->pc) continue;
            if (o->pstatus == PKLS_ACTIVE || o->pstatus == PKLS_FALLBACK)
                covered = 1;
            else if (o->pstatus == PKLS_STANDBY && link_ep[k] != -3 &&
                     pkt_auto_eligible(o->transport) &&
                     pkt_priority(o->transport) < best_prio) {
                best_prio = pkt_priority(o->transport);
                best = k;
            }
        }
        if (!covered) l->pstatus = (li == best) ? PKLS_FALLBACK : PKLS_STANDBY;
    }
    /* pass 3: eng_out deduplicated by (pc, endpoint) */
    for (int li = 0; li < m->link_count; li++) {
        struct pklink *l = &m->link[li];
        if (!l->active || l->agg < 0) continue;
        if (l->pstatus != PKLS_ACTIVE && l->pstatus != PKLS_FALLBACK) continue;
        int pi = link_ep[li] >> 8, ep = (link_ep[li] & 0xff) - 2;
        int oi = -1;
        for (int i = 0; i < eng_out_count; i++)
            if (eng_out[i].pc == pi && eng_out[i].ep == ep) { oi = i; break; }
        if (oi < 0 && eng_out_count < ENG_MAX_OUT) {
            oi = eng_out_count++;
            eng_out[oi].pc = pi; eng_out[oi].ep = ep;
            eng_out[oi].aggs = 0; eng_out[oi].kinds = 0;
        }
        if (oi >= 0) {
            eng_out[oi].aggs |= (uint8_t)(1u << l->agg);
            eng_out[oi].kinds |= l->route_kinds;
        }
    }

    /* Endpoints not referenced by a link are disabled.  usbip-real is a
     * deliberate exception: it is a persistent, passive export socket, not
     * a HID stream, so hiding it on every routing recompute made its graph
     * point flicker/disappear. */
    for (int pi = 0; pi < router.pc_count; pi++)
        for (int e = 0; e < router.pc[pi].ep_count; e++)
            router.pc[pi].ep[e].enabled =
                (ep_used[pi][e] ||
                 (router.pc[pi].ep[e].type == PKRT_USBIP &&
                  router.pc[pi].ep[e].usbip_real)) ? 1 : 0;

    /* evdev inputs → aggregators: an event only feeds
     * aggregators whose corresponding function is an input */
    memset(eng_in_agg, 0, sizeof(eng_in_agg));
    for (int i = 0; i < PKD_MAX_INPUTS; i++) {
        if (inputs[i].fd < 0 || !inputs[i].busid[0]) continue;
        int di = -1;
        for (int d = 0; d < m->dev_count; d++)
            if (m->dev[d].active && !strcmp(m->dev[d].busid, inputs[i].busid)) {
                di = d; break;
            }
        if (di < 0) continue;
        for (int k = 0; k < PKFN_COUNT; k++) {
            if (!(inputs[i].fns & (1u << k))) continue;
            int fi = -1;
            for (int f = 0; f < m->fn_count; f++)
                if (m->fn[f].active && m->fn[f].dev == di &&
                    m->fn[f].kind == k) { fi = f; break; }
            if (fi < 0) continue;
            for (int a = 0; a < m->agg_count; a++)
                if (pkm_agg_has_fn(m, a, fi))
                    eng_in_agg[i][k] |= (uint8_t)(1u << a);
        }
    }

    /* previously emitted kinds that no longer are → neutralization, so
     * no key stays stuck on a closed path */
    for (int pi = 0; pi < router.pc_count; pi++) {
        for (int e = -1; e < router.pc[pi].ep_count; e++) {
            int tr = (e < 0) ? -2 : e;
            uint8_t before = eng_emitted[pi][e + 1];
            if (!before) continue;
            uint8_t now = 0;
            for (int i = 0; i < eng_out_count; i++)
                if (eng_out[i].pc == pi && eng_out[i].ep == tr)
                    now = (uint8_t)eng_out[i].kinds;
            uint8_t stale = before & (uint8_t)~now;
            for (int k = 0; k < PKFN_COUNT; k++)
                if (stale & (1u << k)) emit_neutral_kind(pi, tr, k);
            eng_emitted[pi][e + 1] = 0;
        }
    }

    /* indication d'affichage : transport courant par pc */
    for (int pi = 0; pi < router.pc_count; pi++) {
        router.pc[pi].cur = -1;
        for (int i = 0; i < eng_out_count; i++)
            if (eng_out[i].pc == pi) { router.pc[pi].cur = eng_out[i].ep; break; }
    }
    eng_valid = true;

    /* held state awaiting routing (EVIOCGKEY state seeded at grab):
     * deferred injection once eng_in_agg is filled */
    for (int i = 0; i < PKD_MAX_INPUTS; i++) {
        if (inputs[i].fd < 0 || !inputs[i].held_pending) continue;
        inputs[i].held_pending = false;
        for (int u = 0; u < 128; u++)
            if (inputs[i].held[u >> 3] & (1u << (u & 7)))
                agg_feed_key(i, (uint8_t)u, 0, 0, true, 1);
        for (int m = 0; m < 8; m++)
            if (inputs[i].held_mod & (1u << m))
                agg_feed_key(i, 0, (uint8_t)(1u << m), 0, true, 1);
        if (inputs[i].held_consumer)
            agg_feed_key(i, 0, 0, inputs[i].held_consumer, true, 1);
        for (int b = 0; b < 8; b++)
            if (inputs[i].held_buttons & (1u << b))
                agg_feed_mouse_button(i, (uint8_t)(1u << b), true);
    }
    for (int a = 0; a < PKM_MAX_AGGS; a++) gamepad_rebuild_agg(a);

    /* resync only if the output topology changed:
     * a newly fed endpoint gets the full current state on
     * the next flush, without spamming no-op recompiles */
    bool changed = prev_out_count != eng_out_count ||
                   memcmp(prev_out, eng_out,
                          (size_t)eng_out_count * sizeof(eng_out[0])) != 0;
    if (changed) {
        for (int a = 0; a < PKM_MAX_AGGS; a++) {
            agg_st[a].d_kbd = true;
            agg_st[a].d_cons = true;
            agg_st[a].d_mouse = true;
            agg_st[a].d_gamepad = true;
        }
    }

    /* the decisions are settled — assert the bt adapter's power:
     * up when a bt link is solicited on the selected pc, off else */
    gp_count_sync();
    TIMED("recompile:solicit", {
        bt_solicit_sync();
        btp_solicit_sync();
        uv_solicit_sync();
        usb_id_sync();
    });
    /* usbip-real: a wired dev link exports the whole device — the
     * armed busid is bound to usbip-host (reset-surviving retries
     * inside pkuv). NEVER a captured input: the model already
     * refuses it, this is a second wall. */
    {
        const char *want = NULL;
        for (int li = 0; li < eng_model.link_count && !want; li++) {
            const struct pklink *l = &eng_model.link[li];
            if (!l->active || l->transport != PKT_USBIP_REAL || l->dev < 0)
                continue;
            const char *busid = eng_model.dev[l->dev].busid;
            if (!busid[0]) continue;
            /* refuse only a device feeding hid control functions —
             * a captured gamepad is fine: the export takes it whole */
            bool captive = false;
            for (int i = 0; i < PKD_MAX_INPUTS; i++)
                if (inputs[i].fd >= 0 && inputs[i].busid[0] &&
                    !strcmp(inputs[i].busid, busid) &&
                    (inputs[i].fns_primary &
                     ((1u << PKFN_KEYBOARD) | (1u << PKFN_MOUSE) |
                      (1u << PKFN_CONSUMER)))) { captive = true; break; }
            if (!captive) want = busid;
        }
        uvr_wanted(uvr_master ? want : NULL);
    }
    uint64_t rd_ = now_us() - r0_;
    if (rd_ > PKD_STALL_US)
        fprintf(stderr, "pkdaemon: stall recompile %lluus\n",
                (unsigned long long)rd_);
}

/* ---------- usb-pico identity + presence ----------
 * same power rule as bt/uv: the pico's usb gadget enumerates only
 * while a usb-pico link is wired on the selected pc — otherwise it
 * stays detached, leaving no phantom device on the host. the push
 * carries the "<agg>-usb-pico" product string so the path is
 * identifiable in the pc's device list */
static void usb_id_sync(void) {
    int pi = -1;
    for (int i = 0; i < router.pc_count; i++)
        if (!strcmp(router.pc[i].id, router.active_pc)) { pi = i; break; }
    char name[PKM_NAME_LEN + 16] = "";
    if (pi >= 0 &&
        (eng_manual_tr[pi] == -1 || eng_manual_tr[pi] == PKT_USB_PICO)) {
        struct pkmodel *m = &eng_model;
        for (int li = 0; li < m->link_count && !name[0]; li++) {
            const struct pklink *l = &m->link[li];
            if (!l->active || l->transport != PKT_USB_PICO) continue;
            if (strcmp(m->pc[l->pc].id, router.pc[pi].id)) continue;
            const char *base = l->agg >= 0 ? m->agg[l->agg].name :
                               l->fn >= 0 ? m->fn[l->fn].name :
                               l->dev >= 0 ? m->dev[l->dev].name : "";
            if (base[0])
                snprintf(name, sizeof(name), "%s-usb-pico", base);
        }
    }
    char key[192];
    snprintf(key, sizeof(key), "%s|%s",
             pi >= 0 ? router.pc[pi].id : "", name);
    if (!strcmp(key, usb_id_key)) return;
    if (!wired_healthy) return;      /* key stays stale — resent when
                                      * the uart comes back */
    snprintf(usb_id_key, sizeof(usb_id_key), "%s", key);
    send_frame_ctrl(PK_MSG_USB_ID, (const uint8_t *)name, strlen(name));
}

/* pushes the live gamepad-slot count to the pico (usb interfaces +
 * ble report map). sent BEFORE the identity/arm frames below so the
 * first enumeration already carries the right shape */
static void gp_count_sync(void) {
    int pi = -1;
    for (int i = 0; i < router.pc_count; i++)
        if (!strcmp(router.pc[i].id, router.active_pc)) { pi = i; break; }
    uint8_t n = (uint8_t)gp_slots_for(pi, PKRT_USB, PKRT_BT_PICO);
    if (gp_count_sent == (int8_t)n) return;
    if (!wired_healthy) return;      /* stale — resent when uart is back */
    gp_count_sent = (int8_t)n;
    send_frame_ctrl(PK_MSG_GP_COUNT, &n, 1);
}

/* merges the states of all aggregators feeding an endpoint, then
 * emits — called by engine_flush_kind for each dirty kind */
static void engine_flush_kind(int kind) {
    if (!eng_valid) return;
    if (kind == PKFN_GAMEPAD) {
        for (int oi = 0; oi < eng_out_count; oi++) {
            struct eng_out *o = &eng_out[oi];
            if (!(o->kinds & (1u << kind))) continue;
            for (int a = 0; a < PKM_MAX_AGGS; a++) {
                if (!(o->aggs & (1u << a)) || !agg_st[a].d_gamepad) continue;
                uint8_t payload[PKGP_REPORT_LEN + 1];
                payload[0] = (uint8_t)a;
                pkgp_encode(payload + 1, &agg_st[a].gamepad);
                backend_emit(o->pc, o->ep, 0, PKR_TYPE_GAMEPAD, payload, sizeof(payload));
                eng_emitted[o->pc][o->ep == -2 ? 0 : o->ep + 1] |= (uint8_t)(1u << kind);
            }
        }
        for (int a = 0; a < PKM_MAX_AGGS; a++) agg_st[a].d_gamepad = false;
        return;
    }
    bool emitted = false;
    for (int oi = 0; oi < eng_out_count; oi++) {
        struct eng_out *o = &eng_out[oi];
        if (!(o->kinds & (1u << kind))) continue;
        bool need = false;
        for (int a = 0; a < PKM_MAX_AGGS; a++)
            if ((o->aggs & (1u << a)) &&
                (kind == PKFN_KEYBOARD ? agg_st[a].d_kbd :
                 kind == PKFN_MOUSE ? agg_st[a].d_mouse : agg_st[a].d_cons))
                need = true;
        if (!need) continue;
        uint8_t payload[PKD_KBD_REPORT_LEN];
        uint8_t uart_msg, udp_type;
        if (kind == PKFN_KEYBOARD) {
            memset(payload, 0, PKD_KBD_REPORT_LEN);
            for (int a = 0; a < PKM_MAX_AGGS; a++) {
                if (!(o->aggs & (1u << a))) continue;
                payload[0] |= agg_st[a].mod;
                for (int b = 0; b < 16; b++)
                    payload[1 + b] |= agg_st[a].bitmap[b];
            }
            uart_msg = PK_MSG_HID_REPORT; udp_type = PKR_TYPE_KEYBOARD;
        } else if (kind == PKFN_CONSUMER) {
            uint16_t c = 0;
            for (int a = 0; a < PKM_MAX_AGGS; a++)
                if ((o->aggs & (1u << a)) && agg_st[a].consumer)
                    c = agg_st[a].consumer;
            pk_put_u16le(payload, c);
            uart_msg = PK_MSG_HID_CONSUMER; udp_type = PKR_TYPE_CONSUMER;
        } else {
            int dx = 0, dy = 0, w = 0;
            payload[0] = 0;
            for (int a = 0; a < PKM_MAX_AGGS; a++) {
                if (!(o->aggs & (1u << a))) continue;
                payload[0] |= agg_st[a].mouse_buttons;
                dx += clamp8(agg_st[a].mouse_dx);
                dy += clamp8(agg_st[a].mouse_dy);
                w += clamp8(agg_st[a].mouse_wheel);
            }
            payload[1] = (uint8_t)clamp8(dx);
            payload[2] = (uint8_t)clamp8(dy);
            payload[3] = (uint8_t)clamp8(w);
            uart_msg = PK_MSG_HID_MOUSE; udp_type = PKR_TYPE_MOUSE;
        }
        if (backend_emit(o->pc, o->ep, uart_msg, udp_type, payload,
                     kind == PKFN_KEYBOARD ? PKD_KBD_REPORT_LEN :
                     kind == PKFN_MOUSE ? 4 : 2) >= 0)
            emitted = true;
        eng_emitted[o->pc][o->ep == -2 ? 0 : o->ep + 1] |= (uint8_t)(1u << kind);
        if (o->ep == -2) last_hid_send_us = now_us();
    }
    /* consume per-aggregator deltas and dirty flags — but only when a
     * report actually left the box: a dead/full uart must not eat
     * pending mouse motion or a key state change */
    for (int a = 0; a < PKM_MAX_AGGS; a++) {
        struct agg_rt *s = &agg_st[a];
        if (!emitted) continue;
        if (kind == PKFN_KEYBOARD) s->d_kbd = false;
        else if (kind == PKFN_CONSUMER) s->d_cons = false;
        else {
            s->d_mouse = false;
            s->mouse_dx -= (int)(int8_t)clamp8(s->mouse_dx);
            s->mouse_dy -= (int)(int8_t)clamp8(s->mouse_dy);
            s->mouse_wheel -= (int)(int8_t)clamp8(s->mouse_wheel);
            if (s->mouse_dx || s->mouse_dy || s->mouse_wheel) s->d_mouse = true;
        }
    }
}

/* neutralizes every endpoint that received reports — used by
 * release_all() and before destructive recompiles */
static void engine_neutral(void) {
    for (int pi = 0; pi < router.pc_count; pi++)
        for (int e = -1; e < router.pc[pi].ep_count; e++) {
            uint8_t m = eng_emitted[pi][e + 1];
            if (!m) continue;
            int tr = (e < 0) ? -2 : e;
            for (int k = 0; k < PKFN_COUNT; k++)
                if (m & (1u << k)) emit_neutral_kind(pi, tr, k);
            eng_emitted[pi][e + 1] = 0;
        }
}

/* migration: the old configuration (mode, activepc, routemode,
 * pc* endpoints) is converted to an aggregator + explicit links,
 * then saved — the original file is preserved as .bak-0005. */
static void graph_migrate_legacy(void) {
    if (graph_cfg.seen_schema) return;
    graph_cfg.seen_schema = 1;
    if (!router.pc_count) return;

    for (const char *p = config_path; ; p = NULL) {
        if (!p) break;
        char bak[300];
        snprintf(bak, sizeof(bak), "%s.bak-0005", p);
        FILE *in = fopen(p, "r"), *outf = in ? fopen(bak, "w") : NULL;
        if (outf) {
            int c;
            while ((c = fgetc(in)) != EOF) fputc(c, outf);
            fclose(outf);
        }
        if (in) fclose(in);
        break;
    }

    static const char *const rt_names[PKRT_TYPE_COUNT] = {
        "usb-pico", "udp-zero", "usbip-virt", "bt-zero" };
    if (graph_cfg_add_agg("compat", "Routing migrated", "hid-composite") < 0) return;
    (void)graph_cfg_add_input("compat", "*");
    for (int pi = 0; pi < router.pc_count; pi++) {
        const struct pkrt_pc *pc = &router.pc[pi];
        /* same scope as the old engine: single = the active pc,
         * broadcast = pcs flagged for broadcast */
        int targeted = (router.mode == PKRT_BROADCAST)
            ? pc->broadcast
            : (!strcmp(pc->id, router.active_pc) ||
               (!router.active_pc[0] && pi == 0));
        if (!targeted) continue;
        int has_primary = 0;
        if (pc->usb_owner && mode != MODE_WIRELESS) {
            graph_cfg_add_output("compat", "usb-pico", pc->id, "", 0);
            has_primary = 1;
        }
        if (mode == MODE_WIRED) continue;
        for (int e = 0; e < pc->ep_count; e++) {
            if (!pc->ep[e].enabled) continue;
            const char *tn = (pc->ep[e].type >= 0 && pc->ep[e].type < PKRT_TYPE_COUNT)
                             ? rt_names[pc->ep[e].type] : NULL;
            if (!tn) continue;
            graph_cfg_add_output("compat", tn, pc->id, pc->ep[e].target,
                                 has_primary ? 1 : 0);
            has_primary = 1;
        }
    }
    fprintf(stderr, "pkdaemon: legacy configuration migrated to the graph\n");
    config_save();
}

static void control_handle_command(int fd, char *line) {
    config_trim(line);
    /* any verb that can mutate the topology invalidates the usb
     * inventory cache — pure reads skip it */
    static const char *const readonly_verbs[] = {
        "STATUS", "GETMODE", "GRAPH", "PCLIST", "GETCONF",
        "LINKVAL", "PCSTATE", "PING",
    };
    bool ro = false;
    for (size_t i = 0; i < sizeof(readonly_verbs) / sizeof(readonly_verbs[0]); i++)
        if (!strncmp(line, readonly_verbs[i], strlen(readonly_verbs[i]))) { ro = true; break; }
    if (!ro) usb_inv_dirty = true;
    if (!strncmp(line, "STATUS", 6)) {
        static char buf[2048];
        build_status(buf, sizeof(buf));
        control_reply(fd, buf);
    } else if (!strncmp(line, "SETMODE ", 8)) {
        control_reply(fd, "ERR modes removed — the graph drives routing (aggregator→transport→pc link)\n");
    } else if (!strncmp(line, "GETMODE", 7)) {
        control_reply(fd, "mode=graph\n");
    } else if (!strncmp(line, "SET ", 4)) {
        char *eq = strchr(line + 4, '=');
        if (!eq) { control_reply(fd, "ERR syntax\n"); return; }
        *eq = 0;
        config_trim(line + 4);
        config_trim(eq + 1);
        config_apply(line + 4, eq + 1);
        reload_combos();
        router_sync_mode();     /* udp_enabled may have changed */
        engine_recompile();     /* the agg/aggout keys modify the graph */
        config_save();
        control_reply(fd, "OK\n");
    } else if (!strncmp(line, "PCSTATE", 7)) {
        /* PCSTATE — tiny selection snapshot for fast ui polling:
         * {"active_pc","pc_switching","tr_switching","tr_pending",
         *  "cur_tr","tr_override"} — tr_pending is the requested
         * transport while tr_switching, tr_override the manual pick
         * held on this pc (Pause+1..9, "" = auto), cur_tr what
         * actually emits. the override is what the ui flashes: it
         * stays visible the whole time a link takes to come up */
        char out[320], esc[PKRT_ID_LEN * 2];
        const char *ap = router.active_pc;
        int n = 0;
        for (const char *c = ap; *c && n < (int)sizeof(esc) - 2; c++)
            if (*c >= 32 && *c != '"' && *c != '\\') esc[n++] = *c;
        esc[n] = 0;
        int pi = -1;
        for (int i = 0; i < router.pc_count; i++)
            if (!strcmp(router.pc[i].id, router.active_pc)) { pi = i; break; }
        int cur = pi >= 0 ? pc_cur_transport(pi) : -1;
        int ovr = pi >= 0 ? eng_manual_tr[pi] : -1;
        snprintf(out, sizeof(out),
                 "{\"active_pc\":\"%s\",\"pc_switching\":%d,"
                 "\"tr_switching\":%d,\"tr_pending\":\"%s\","
                 "\"tr_override\":\"%s\",\"cur_tr\":\"%s\"}\n",
                 esc, router.pc_switching ? 1 : 0,
                 router.tr_switching ? 1 : 0,
                 router.tr_pending >= 0 ? pkt_name(router.tr_pending) : "",
                 ovr >= 0 ? pkt_name(ovr) : "",
                 cur >= 0 ? pkt_name(cur) : "");
        control_reply(fd, out);
    } else if (!strncmp(line, "PCLIST", 6)) {
        static char buf[3072];
        static const char *const type_names[] = {
            "usb", "udp-zero", "usbip", "bt-zero"
        };
        static const char *const state_names[] = {
            "disabled", "available", "proven", "active", "fallback", "degraded", "error"
        };
        int n = 0;
        n += snprintf(buf + n, sizeof(buf) - n, "routemode=%s\nactivepc=%s\nusb_healthy=%d\n",
                      router.mode == PKRT_BROADCAST ? "broadcast" : "single", router.active_pc,
                      wired_healthy ? 1 : 0);
        for (int i = 0; i < router.pc_count; i++) {
            struct pkrt_pc *pc = &router.pc[i];
            n += snprintf(buf + n, sizeof(buf) - n, "pc=%s|name=%s|usb=%d|broadcast=%d|cur=%d\n",
                          pc->id, pc->name, pc->usb_owner, pc->broadcast, pc->cur);
            for (int e = 0; e < pc->ep_count; e++) {
                int st = pkrt_transport_state(&router, pc, e);
                int type = pc->ep[e].type;
                const char *tn = (type >= 0 && type < PKRT_TYPE_COUNT) ? type_names[type] : "?";
                const char *sn = (st >= 0 && st <= 6) ? state_names[st] : "?";
                n += snprintf(buf + n, sizeof(buf) - n,
                              "  ep%d=%s:%s|enabled=%d|subprio=%d|state=%s\n",
                              e, tn, pc->ep[e].target, pc->ep[e].enabled,
                              pc->ep[e].sub_prio, sn);
            }
        }
        control_reply(fd, buf);
    } else if (!strncmp(line, "GRAPH", 5)) {
        /* full patchbay graph as json: devices (sysfs inventory
         * + evdev captures), functions, transports, pcs, links
         * derived from the router's effective state, cap matrices. */
        static char buf[24576];
        struct pkmodel m;
        struct pkg_state st;
        graph_build_current(&m, &st);
        if (pkg_json(&m, &router, &st, buf, sizeof(buf)) > 0)
            control_reply(fd, buf);
        else
            control_reply(fd, "{\"error\":\"graph too large\"}");
        control_reply(fd, "\n");
    } else if (!strncmp(line, "AGGADD ", 7)) {
        char buf[192];
        snprintf(buf, sizeof(buf), "%s", line + 7);
        char *a = strchr(buf, '|'), *b = a ? strchr(a + 1, '|') : NULL;
        if (!a || !b) { control_reply(fd, "ERR syntax\n"); return; }
        *a = *b = 0;
        if (graph_cfg_add_agg(buf, a + 1, b + 1) < 0)
            control_reply(fd, "ERR invalid or full\n");
        else { engine_recompile(); config_save(); control_reply(fd, "OK aggregator saved\n"); }
    } else if (!strncmp(line, "AGGDEL ", 7)) {
        if (graph_cfg_del_agg(line + 7) < 0) control_reply(fd, "ERR unknown aggregator\n");
        else { engine_recompile(); config_save(); control_reply(fd, "OK aggregator removed\n"); }
    } else if (!strncmp(line, "AGGRENAME ", 10)) {
        /* AGGRENAME <id>|<name> — display name only, links keep the id */
        char buf[192];
        snprintf(buf, sizeof(buf), "%s", line + 10);
        char *a = strchr(buf, '|');
        if (!a) { control_reply(fd, "ERR syntax\n"); return; }
        *a = 0;
        int ai = graph_cfg_agg_index(buf);
        if (ai < 0) { control_reply(fd, "ERR unknown aggregator\n"); return; }
        snprintf(graph_cfg.agg[ai].name, sizeof(graph_cfg.agg[ai].name),
                 "%s", a + 1);
        engine_recompile(); config_save();
        control_reply(fd, "OK\n");
    } else if (!strncmp(line, "AGGINPUTADD ", 12)) {
        char buf[PKM_ID_LEN * 2 + 4], reason[PKM_REASON_LEN];
        snprintf(buf, sizeof(buf), "%s", line + 12);
        char *sep = strchr(buf, '|');
        if (!sep) { control_reply(fd, "ERR syntax\n"); return; }
        *sep = 0;
        struct pkmodel m; struct pkg_state st;
        graph_build_current(&m, &st);
        struct pkagg *a = pkm_agg_find(&m, buf);
        int fi = -1;
        if (!strcmp(sep + 1, "*")) fi = PKM_FN_WILDCARD;
        else for (int i = 0; i < m.fn_count; i++)
            if (!strcmp(m.fn[i].id, sep + 1)) fi = i;
        int rc = a && fi != -1 ? pkm_agg_input_validate(&m, (int)(a - m.agg), fi,
                                                        reason, sizeof(reason)) : PKL_ERR_BADARG;
        if (rc != PKL_OK) {
            if (!reason[0]) snprintf(reason, sizeof(reason), "source or aggregator unknown");
            char out[160]; snprintf(out, sizeof(out), "ERR %s : %s\n", pkl_rc_name(rc), reason);
            control_reply(fd, out);
        } else if (graph_cfg_add_input(buf, sep + 1) < 0) {
            control_reply(fd, "ERR unable to save input\n");
        } else { engine_recompile(); config_save(); control_reply(fd, "OK input routed\n"); }
    } else if (!strncmp(line, "AGGINPUTDEL ", 12)) {
        /* AGGINPUTDEL <agg>|<fn|*> — removes the input; if the input was
         * the wildcard, it is first materialized into an explicit list
         * so the removal targets only that function. */
        char buf[PKM_ID_LEN * 2 + 4];
        snprintf(buf, sizeof(buf), "%s", line + 12);
        char *sep = strchr(buf, '|');
        if (!sep) { control_reply(fd, "ERR syntax\n"); return; }
        *sep = 0;
        int ai = graph_cfg_agg_index(buf);
        if (ai < 0) { control_reply(fd, "ERR unknown aggregator\n"); return; }
        /* "*" denotes the wildcard itself: direct removal */
        if (!strcmp(sep + 1, "*")) {
            int removed = 0;
            for (int i = graph_cfg.input_count - 1; i >= 0; i--)
                if (!strcmp(graph_cfg.input[i].agg_id, buf) &&
                    !strcmp(graph_cfg.input[i].fn_id, "*")) {
                    memmove(&graph_cfg.input[i], &graph_cfg.input[i + 1],
                            (size_t)(graph_cfg.input_count - i - 1) * sizeof(graph_cfg.input[0]));
                    graph_cfg.input_count--; removed = 1;
                }
            if (!removed) { control_reply(fd, "ERR no such input\n"); return; }
            engine_recompile(); config_save(); control_reply(fd, "OK input removed\n");
            return;
        }
        /* wildcard → expansion explicite */
        for (int i = graph_cfg.input_count - 1; i >= 0; i--)
            if (!strcmp(graph_cfg.input[i].agg_id, buf) &&
                !strcmp(graph_cfg.input[i].fn_id, "*")) {
                struct pkmodel m; struct pkg_state st;
                graph_build_current(&m, &st);
                struct pkagg *am = pkm_agg_find(&m, buf);
                memmove(&graph_cfg.input[i], &graph_cfg.input[i + 1],
                        (size_t)(graph_cfg.input_count - i - 1) * sizeof(graph_cfg.input[0]));
                graph_cfg.input_count--;
                if (am)
                    for (int f = 0; f < m.fn_count; f++)
                        if (m.fn[f].active && strcmp(m.fn[f].id, sep + 1) &&
                            pkm_agg_has_fn(&m, (int)(am - m.agg), f))
                            graph_cfg_add_input(buf, m.fn[f].id);
            }
        int removed = 0;
        for (int i = graph_cfg.input_count - 1; i >= 0; i--)
            if (!strcmp(graph_cfg.input[i].agg_id, buf) &&
                !strcmp(graph_cfg.input[i].fn_id, sep + 1)) {
                memmove(&graph_cfg.input[i], &graph_cfg.input[i + 1],
                        (size_t)(graph_cfg.input_count - i - 1) * sizeof(graph_cfg.input[0]));
                graph_cfg.input_count--; removed = 1;
            }
        if (!removed) { control_reply(fd, "ERR no such input\n"); return; }
        engine_recompile(); config_save(); control_reply(fd, "OK input removed\n");
    } else if (!strncmp(line, "AGGOUTADD ", 10)) {
        char buf[360], *f[5] = {0}; int nf = 0;
        snprintf(buf, sizeof(buf), "%s", line + 10);
        char *p = buf;
        while (p && nf < 5) { f[nf++] = p; p = strchr(p, '|'); if (p) *p++ = 0; }
        if (nf != 5) { control_reply(fd, "ERR syntax\n"); return; }
        struct pkmodel m; struct pkg_state st;
        graph_build_current(&m, &st);
        struct pkagg *a = pkm_agg_find(&m, f[0]);
        int pi = -1, tr = -1;
        for (int i = 0; i < m.pc_count; i++) if (!strcmp(m.pc[i].id, f[2])) pi = i;
        for (int i = 0; i < PKT_COUNT; i++) if (!strcmp(pkt_name(i), f[1])) tr = i;
        char reason[PKM_REASON_LEN];
        int rc = a && pi >= 0 && tr >= 0 ? pkm_agg_link_validate(&m, (int)(a - m.agg), tr,
                                      pi, atoi(f[4]), f[3], reason, sizeof(reason)) : PKL_ERR_BADARG;
        if (rc != PKL_OK && rc != PKL_OK_EXPERIMENTAL) {
            if (!reason[0]) snprintf(reason, sizeof(reason), "aggregator, transport or pc unknown");
            char out[160]; snprintf(out, sizeof(out), "ERR %s : %s\n", pkl_rc_name(rc), reason);
            control_reply(fd, out);
        } else if (graph_cfg_add_output(f[0], f[1], f[2], f[3], atoi(f[4])) < 0) {
            control_reply(fd, "ERR unable to save output\n");
        } else { engine_recompile(); config_save(); control_reply(fd, "OK link routed\n"); }
    } else if (!strncmp(line, "AGGOUTDEL ", 10)) {
        /* AGGOUTDEL <agg>|<transport>|<pc>[|<target>] — the target
         * disambiguates several instances of the same transport on
         * one pc; omitted = first match (back-compat) */
        char buf[PKM_ID_LEN * 2 + PKRT_TARGET_LEN + 32];
        snprintf(buf, sizeof(buf), "%s", line + 10);
        char *f[4] = {0}; int nf = 0;
        char *p = buf;
        while (nf < 4 && p) { f[nf++] = p; p = strchr(p, '|'); if (p) *p++ = 0; }
        if (nf < 3) { control_reply(fd, "ERR syntax\n"); return; }
        int found = -1;
        for (int i = 0; i < graph_cfg.output_count; i++)
            if (!strcmp(graph_cfg.output[i].agg_id, f[0]) &&
                !strcmp(graph_cfg.output[i].transport, f[1]) &&
                !strcmp(graph_cfg.output[i].pc_id, f[2]) &&
                (nf < 4 || !strcmp(graph_cfg.output[i].target, f[3])))
                { found = i; break; }
        if (found < 0) control_reply(fd, "ERR unknown link\n");
        else {
            memmove(&graph_cfg.output[found], &graph_cfg.output[found + 1],
                    (size_t)(graph_cfg.output_count - found - 1) * sizeof(graph_cfg.output[0]));
            graph_cfg.output_count--;
            engine_recompile(); config_save(); control_reply(fd, "OK\n");
        }
    } else if (!strncmp(line, "PCNEW ", 6)) {
        char buf[PKM_NAME_LEN + PKM_ADDR_LEN + 32];
        snprintf(buf, sizeof(buf), "%s", line + 6);
        char *a = strchr(buf, '|'), *b = a ? strchr(a + 1, '|') : NULL;
        if (!a || !b) { control_reply(fd, "ERR syntax\n"); return; }
        *a = *b = 0;
        char id[PKRT_ID_LEN]; int n = 1;
        do { snprintf(id, sizeof(id), "pc-%d", n++); } while (pkrt_pc_find(&router, id) && n < 1000);
        if (!pkrt_pc_add(&router, id, buf) || graph_cfg.pc_meta_count >= PKM_MAX_PCS) {
            control_reply(fd, "ERR pc full\n"); return;
        }
        struct pkg_pc_meta *meta = &graph_cfg.pc_meta[graph_cfg.pc_meta_count++];
        snprintf(meta->id, sizeof(meta->id), "%s", id);
        snprintf(meta->addr, sizeof(meta->addr), "%s", a + 1);
        snprintf(meta->os, sizeof(meta->os), "%s", b + 1);
        caps_gen_secret(meta->secret, sizeof(meta->secret));
        meta->ssh_port = 22;
        /* runtime cap slot: provisioned with the persisted identity */
        struct pc_capinfo *c = caps_slot(id);
        if (c) snprintf(c->secret, sizeof(c->secret), "%s", meta->secret);
        config_save(); engine_recompile();
        char out[96]; snprintf(out, sizeof(out), "OK id=%s\n", id); control_reply(fd, out);
    } else if (!strncmp(line, "LINKVAL ", 8)) {
        /* LINKVAL <srcid>|<transport>|<pcid>[|backup] — validation pure */
        char buf[256], reason[PKM_REASON_LEN] = {0};
        snprintf(buf, sizeof(buf), "%s", line + 8);
        char *s1 = strchr(buf, '|');
        char *s2 = s1 ? strchr(s1 + 1, '|') : NULL;
        char *s3 = s2 ? strchr(s2 + 1, '|') : NULL;
        if (!s2) { control_reply(fd, "ERR syntax\n"); return; }
        *s1 = 0; *s2 = 0; if (s3) *s3 = 0;
        struct pkmodel m;
        struct pkg_state st;
        graph_build_current(&m, &st);
        int dev_idx, fn_idx, pc_idx, tr;
        if (graph_resolve(&m, buf, &dev_idx, &fn_idx, s2 + 1, &pc_idx,
                          s1 + 1, &tr) < 0) {
            control_reply(fd, "ERR unknown src|transport|pc\n");
            return;
        }
        int rc = pkm_link_validate(&m, dev_idx, fn_idx, tr, pc_idx,
                                   s3 ? atoi(s3 + 1) : 0, NULL,
                                   reason, sizeof(reason));
        char out[256];
        snprintf(out, sizeof(out), "rc=%d name=%s reason=%s\n",
                 rc, pkl_rc_name(rc), reason);
        control_reply(fd, out);
    } else if (!strncmp(line, "LINKADD ", 8)) {
        /* LINKADD <src>|<transport>|<pcid>|<target>|<backup> — mandatory
         * validation through the model, then translation into the
         * current engine: udp/bt endpoint enabled or created,
         * usb-pico = usb_owner. */
        char buf[400], reason[PKM_REASON_LEN] = {0};
        snprintf(buf, sizeof(buf), "%s", line + 8);
        char *f[5] = {0}; int nf = 0;
        char *p = buf;
        while (nf < 5 && p) { f[nf++] = p; p = strchr(p, '|'); if (p) *p++ = 0; }
        if (nf < 3) { control_reply(fd, "ERR syntax\n"); return; }
        struct pkmodel m;
        struct pkg_state st;
        graph_build_current(&m, &st);
        int dev_idx, fn_idx, pc_idx, tr;
        if (graph_resolve(&m, f[0], &dev_idx, &fn_idx, f[2], &pc_idx,
                          f[1], &tr) < 0) {
            control_reply(fd, "ERR unknown src|transport|pc\n");
            return;
        }
        if (fn_idx >= 0) {
            control_reply(fd, "ERR hid functions go through an aggregator (AGGINPUTADD/AGGOUTADD)\n");
            return;
        }
        if (tr != PKT_USBIP_REAL) {
            control_reply(fd, "ERR only usbip-real carries a whole device\n");
            return;
        }
        /* the export target = the device busid — materialize the export
         * point first: one usbip-real endpoint per (pc, busid), which is
         * also what earns the pc its usbip-real capability bit */
        const char *tgt = m.dev[dev_idx].busid;
        struct pkrt_pc *rpc = pkrt_pc_find(&router, f[2]);
        int new_ep = -1;
        if (rpc) {
            for (int e = 0; e < rpc->ep_count; e++)
                if (rpc->ep[e].type == PKRT_USBIP &&
                    rpc->ep[e].usbip_real &&
                    !strcmp(rpc->ep[e].target, tgt)) { new_ep = -2; break; }
            if (new_ep != -2) {
                new_ep = pkrt_ep_add(rpc, PKRT_USBIP, tgt);
                if (new_ep >= 0) rpc->ep[new_ep].usbip_real = 1;
            }
            m.pc[pc_idx].transports_mask |= (1u << PKT_USBIP_REAL);
        }
        int rc = pkm_link_validate(&m, dev_idx, -1, tr, pc_idx,
                                   nf > 4 ? atoi(f[4]) : 0, f[3],
                                   reason, sizeof(reason));
        if (rc != PKL_OK && rc != PKL_OK_EXPERIMENTAL) {
            if (new_ep >= 0) pkrt_ep_del(rpc, new_ep);   /* rollback the box */
            char out[300];
            snprintf(out, sizeof(out), "ERR %s : %s\n", pkl_rc_name(rc), reason);
            control_reply(fd, out);
            return;
        }
        if (graph_cfg_add_devout(m.dev[dev_idx].id, f[1], f[2],
                               tgt, nf > 4 ? atoi(f[4]) : 0) < 0) {
            control_reply(fd, "ERR unable to save link\n");
        } else {
            engine_recompile(); config_save();
            control_reply(fd, "OK device exported\n");
        }
    } else if (!strncmp(line, "LINKDEL ", 8)) {
        /* LINKDEL <dev>|<transport>|<pc> — drop a whole-device export */
        char buf[360];
        snprintf(buf, sizeof(buf), "%s", line + 8);
        char *f[4] = {0}; int nf = 0;
        char *p = buf;
        while (nf < 4 && p) { f[nf++] = p; p = strchr(p, '|'); if (p) *p++ = 0; }
        if (nf < 3) { control_reply(fd, "ERR syntax\n"); return; }
        int found = -1;
        for (int i = 0; i < graph_cfg.devout_count; i++)
            if (!strcmp(graph_cfg.devout[i].dev_id, f[0]) &&
                !strcmp(graph_cfg.devout[i].transport, f[1]) &&
                !strcmp(graph_cfg.devout[i].pc_id, f[2]))
                { found = i; break; }
        if (found < 0) {
            /* dev_id is unstable (serial may fail to enumerate and the id
             * flips s:/v:); the devout target holds the stable busid, and
             * the 'v:<vid>:<pid>@<busid>' id embeds it too */
            const char *at = strrchr(f[0], '@');
            for (int i = 0; i < graph_cfg.devout_count; i++)
                if (!strcmp(graph_cfg.devout[i].transport, f[1]) &&
                    !strcmp(graph_cfg.devout[i].pc_id, f[2]) &&
                    (!strcmp(graph_cfg.devout[i].target, f[0]) ||
                     (at && !strcmp(graph_cfg.devout[i].target, at + 1))))
                    { found = i; break; }
        }
        if (found < 0) {
            /* the caller may name the device by busid too, or by an id
             * form the stored devout predates */
            struct pkmodel m; struct pkg_state st;
            graph_build_current(&m, &st);
            for (int i = 0; i < graph_cfg.devout_count; i++) {
                int di = -1;
                for (int d = 0; d < m.dev_count; d++)
                    if (m.dev[d].active &&
                        (!strcmp(m.dev[d].id, graph_cfg.devout[i].dev_id) ||
                         !strcmp(m.dev[d].id, f[0]) ||
                         !strcmp(m.dev[d].busid, f[0])))
                        { di = d; break; }
                if (di >= 0 && !strcmp(graph_cfg.devout[i].transport, f[1]) &&
                    !strcmp(graph_cfg.devout[i].pc_id, f[2]) &&
                    (!strcmp(m.dev[di].busid, f[0]) ||
                     !strcmp(graph_cfg.devout[i].target, m.dev[di].busid)))
                    { found = i; break; }
            }
        }
        if (found < 0) control_reply(fd, "ERR unknown link\n");
        else {
            memmove(&graph_cfg.devout[found], &graph_cfg.devout[found + 1],
                    (size_t)(graph_cfg.devout_count - found - 1) *
                    sizeof(graph_cfg.devout[0]));
            graph_cfg.devout_count--;
            engine_recompile(); config_save(); control_reply(fd, "OK\n");
        }
    } else if (!strncmp(line, "PCDEL ", 6)) {
        /* neutralize before removal if this pc was receiving traffic */
        struct pkrt_pc *pc = pkrt_pc_find(&router, line + 6);
        if (!pc) { control_reply(fd, "ERR unknown pc\n"); return; }
        int pi = (int)(pc - router.pc);
        for (int e = -1; e < pc->ep_count; e++) {
            uint8_t m = eng_emitted[pi][e + 1];
            if (!m) continue;
            int tr = (e < 0) ? -2 : e;
            for (int k = 0; k < PKFN_COUNT; k++)
                if (m & (1u << k)) emit_neutral_kind(pi, tr, k);
        }
        /* purge links + graph metadata for this pc */
        for (int i = graph_cfg.output_count - 1; i >= 0; i--)
            if (!strcmp(graph_cfg.output[i].pc_id, pc->id)) {
                memmove(&graph_cfg.output[i], &graph_cfg.output[i + 1],
                        (size_t)(graph_cfg.output_count - i - 1) * sizeof(graph_cfg.output[0]));
                graph_cfg.output_count--;
            }
        for (int i = graph_cfg.pc_meta_count - 1; i >= 0; i--)
            if (!strcmp(graph_cfg.pc_meta[i].id, pc->id)) {
                memmove(&graph_cfg.pc_meta[i], &graph_cfg.pc_meta[i + 1],
                        (size_t)(graph_cfg.pc_meta_count - i - 1) * sizeof(graph_cfg.pc_meta[0]));
                graph_cfg.pc_meta_count--;
            }
        int removed = pkrt_pc_del(&router, line + 6);
        /* shift the pc-indexed tables: udp slots and emitted states —
         * same shifts as in the router */
        for (int i = removed; i < router.pc_count; i++) {
            memcpy(ep_udp_slot[i], ep_udp_slot[i + 1], sizeof(ep_udp_slot[0]));
            memcpy(eng_emitted[i], eng_emitted[i + 1], sizeof(eng_emitted[0]));
            eng_manual_tr[i] = eng_manual_tr[i + 1];
        }
        memset(ep_udp_slot[router.pc_count], 0xff, sizeof(ep_udp_slot[0]));
        memset(eng_emitted[router.pc_count], 0, sizeof(eng_emitted[0]));
        caps_drop(pc->id);
        engine_recompile();
        config_save();
        control_reply(fd, "OK\n");
    } else if (!strncmp(line, "PCMETA ", 7)) {
        /* PCMETA <id>|<addr>|<os>|<ssh_user>|<ssh_port> — updates the
         * pc's declarative metadata + ssh provisioning fields */
        char buf[PKM_ID_LEN + PKM_ADDR_LEN + 96];
        char *f[5] = {0}; int nf = 0;
        snprintf(buf, sizeof(buf), "%s", line + 7);
        char *p = buf;
        while (p && nf < 5) { f[nf++] = p; p = strchr(p, '|'); if (p) *p++ = 0; }
        if (nf < 5) { control_reply(fd, "ERR syntax\n"); return; }
        struct pkrt_pc *pc = pkrt_pc_find(&router, f[0]);
        if (!pc) { control_reply(fd, "ERR unknown pc\n"); return; }
        struct pkg_pc_meta *meta = NULL;
        for (int i = 0; i < graph_cfg.pc_meta_count; i++)
            if (!strcmp(graph_cfg.pc_meta[i].id, f[0])) { meta = &graph_cfg.pc_meta[i]; break; }
        if (!meta && graph_cfg.pc_meta_count < PKM_MAX_PCS) {
            meta = &graph_cfg.pc_meta[graph_cfg.pc_meta_count++];
            snprintf(meta->id, sizeof(meta->id), "%s", f[0]);
            caps_gen_secret(meta->secret, sizeof(meta->secret));
        }
        if (!meta) { control_reply(fd, "ERR full\n"); return; }
        snprintf(meta->addr, sizeof(meta->addr), "%s", f[1]);
        snprintf(meta->os, sizeof(meta->os), "%s", f[2]);
        snprintf(meta->ssh_user, sizeof(meta->ssh_user), "%s", f[3]);
        meta->ssh_port = (uint16_t)atoi(f[4]);
        struct pc_capinfo *c = caps_slot(f[0]);
        if (c) {
            snprintf(c->ssh_user, sizeof(c->ssh_user), "%s", meta->ssh_user);
            c->ssh_port = meta->ssh_port;
            if (!c->secret[0])
                snprintf(c->secret, sizeof(c->secret), "%s", meta->secret);
        }
        engine_recompile(); config_save();
        control_reply(fd, "OK\n");
    } else if (!strncmp(line, "PCWG ", 5)) {
        /* PCWG <id>|<overlay-ip> marks this peer secure and moves its
         * persisted UDP links to that address. No key material enters the
         * daemon or this control socket. */
        char buf[PKM_ID_LEN + 24], *sep;
        struct in_addr a;
        snprintf(buf, sizeof(buf), "%s", line + 5);
        sep = strchr(buf, '|');
        if (!sep) { control_reply(fd, "ERR syntax\n"); return; }
        *sep++ = 0;
        struct pkrt_pc *pc = pkrt_pc_find(&router, buf);
        if (!pc || inet_pton(AF_INET, sep, &a) != 1) {
            control_reply(fd, "ERR invalid peer or address\n"); return;
        }
        for (int i = 0; i < graph_cfg.pc_meta_count; i++)
            if (strcmp(graph_cfg.pc_meta[i].id, buf) &&
                !strcmp(graph_cfg.pc_meta[i].wg_ip, sep)) {
                control_reply(fd, "ERR overlay address already assigned\n"); return;
            }
        for (int i = 0; i < graph_cfg.pc_meta_count; i++)
            if (strcmp(graph_cfg.pc_meta[i].id, buf) == 0) {
                snprintf(graph_cfg.pc_meta[i].wg_ip,
                         sizeof(graph_cfg.pc_meta[i].wg_ip), "%s", sep);
                for (int j = 0; j < graph_cfg.output_count; j++) {
                    struct pkg_agg_output_def *o = &graph_cfg.output[j];
                    if (strcmp(o->pc_id, buf) || strcmp(o->transport, "udp-zero")) continue;
                    const char *port = strrchr(o->target, ':');
                    snprintf(o->target, sizeof(o->target), "%s%s", sep,
                             port && port[1] ? port : ":7210");
                }
                engine_recompile(); config_save(); control_reply(fd, "OK\n"); return;
            }
        control_reply(fd, "ERR missing metadata\n");
    } else if (!strncmp(line, "PCSECRET ", 9)) {
        /* returns the PC pairing secret only on the local Unix control
         * socket, used by the SSH provisioning helper.  pkweb deliberately
         * does not expose this command through its HTTP API. */
        struct pc_capinfo *c = caps_find(line + 9);
        const char *s = NULL;
        if (c && c->secret[0]) s = c->secret;
        if (!s)
            for (int i = 0; i < graph_cfg.pc_meta_count; i++)
                if (!strcmp(graph_cfg.pc_meta[i].id, line + 9) &&
                    graph_cfg.pc_meta[i].secret[0]) {
                    s = graph_cfg.pc_meta[i].secret; break;
                }
        char out[80];
        snprintf(out, sizeof(out), "%s\n", s ? s : "ERR no secret");
        control_reply(fd, out);
    } else if (!strncmp(line, "PCAUTH ", 7)) {
        /* PCAUTH <token> → OK when the token is a known pc pairing
         * secret.  Lets pkweb authorize agent API reads without
         * shipping the web password to every provisioned peer. */
        char *tok = line + 7;
        tok[strcspn(tok, "\r\n ")] = 0;
        int ok = 0;
        for (int i = 0; i < graph_cfg.pc_meta_count && !ok; i++)
            if (graph_cfg.pc_meta[i].secret[0] &&
                !strcmp(graph_cfg.pc_meta[i].secret, tok)) ok = 1;
        for (int i = 0; i < PKRT_MAX_PCS && !ok; i++)
            if (pc_caps[i].in_use && pc_caps[i].secret[0] &&
                !strcmp(pc_caps[i].secret, tok)) ok = 1;
        control_reply(fd, ok ? "OK\n" : "ERR\n");
    } else if (!strncmp(line, "PCCAP ", 6)) {
        /* PCCAP <id>|<k=v;k=v;…> — capability facts discovered by the
         * provisioning flow (ssh probe), same field parser as PKCAP1;
         * the control socket is already the trusted channel, so no
         * secret is needed here */
        char buf[768];
        snprintf(buf, sizeof(buf), "%s", line + 6);
        char *sep = strchr(buf, '|');
        if (!sep) { control_reply(fd, "ERR syntax\n"); return; }
        *sep++ = 0;
        struct pc_capinfo *c = caps_slot(buf);
        if (!c) { control_reply(fd, "ERR unknown pc\n"); return; }
        c->has_report = 1;
        c->report_ms = now_us() / 1000;
        caps_parse_fields(c, sep);
        engine_recompile();
        control_reply(fd, "OK\n");
    } else if (!strncmp(line, "PCSSHOK ", 8)) {
        /* PCSSHOK <id> <0|1> — ssh key access verified (or cleared)
         * by the provisioning flow */
        char buf[PKM_ID_LEN + 8];
        snprintf(buf, sizeof(buf), "%s", line + 8);
        char *sp = strrchr(buf, ' ');
        if (!sp) { control_reply(fd, "ERR syntax\n"); return; }
        *sp = 0;
        struct pc_capinfo *c = caps_slot(buf);
        if (!c) { control_reply(fd, "ERR unknown pc\n"); return; }
        c->ssh_ok = sp[1] == '1';
        engine_recompile();
        control_reply(fd, "OK\n");
    } else if (!strncmp(line, "PCRENAME ", 9)) {
        char buf[128];
        snprintf(buf, sizeof(buf), "%s", line + 9);
        char *sep = strchr(buf, '|');
        if (!sep) { control_reply(fd, "ERR syntax\n"); return; }
        *sep = 0;
        struct pkrt_pc *pc = pkrt_pc_find(&router, buf);
        if (!pc) { control_reply(fd, "ERR unknown pc\n"); return; }
        snprintf(pc->name, sizeof(pc->name), "%s", sep + 1);
        config_save();
        control_reply(fd, "OK\n");
    } else if (!strncmp(line, "PCSUBPRIO ", 10) ||
               !strncmp(line, "PCENABLE ", 9) ||
               !strncmp(line, "PCACTIVE ", 9) ||
               !strncmp(line, "ROUTEMODE ", 10) ||
               !strncmp(line, "PCUDPADD ", 9) ||
               !strncmp(line, "PCBTADD ", 8) ||
               !strncmp(line, "PCBROADCAST ", 12)) {
        /* endpoints, priorities, modes and broadcast are now properties
         * of the graph links — no more parallel engine */
        control_reply(fd, "ERR obsolete — use patchbay links (aggregation-link)\n");
    } else if (!strncmp(line, "PCADD ", 6)) {
        char buf[96];
        snprintf(buf, sizeof(buf), "%s", line + 6);
        char *sep = strchr(buf, '|');
        const char *name = buf;
        if (sep) { *sep = 0; name = sep + 1; }
        control_reply(fd, pkrt_pc_add(&router, buf, name) ? "OK\n" : "ERR full\n");
        engine_recompile();
        config_save();
    } else if (!strncmp(line, "BTPAIR", 6)) {
        bt_pairing_start();
        control_reply(fd, bt_fd >= 0 ? "OK\n" : "ERR pkbt offline\n");
    } else if (!strncmp(line, "BTRECOVER", 9)) {
        /* BTRECOVER [hci|full] — diagnostic recovery for the Pico W
         * controller.  hci sends only HCI_Reset; full performs the SDK's
         * CYW43 deinit/init sequence, including WL_REG_ON power cycling.
         * The latter briefly interrupts the pico-side Bluetooth link but
         * leaves USB HID and the UART daemon running. */
        if (!wired_healthy) {
            control_reply(fd, "ERR pico uart offline\n");
            return;
        }
        uint8_t kind = !strcmp(line + 9, " full") ? 1u : 0u;
        send_frame_ctrl(PK_MSG_BT_RECOVER, &kind, 1);
        control_reply(fd, kind ? "OK full recovery queued\n" : "OK HCI reset queued\n");
    } else if (!strncmp(line, "PICORESET", 9)) {
        /* full pico reboot over the uart — the ble controller has no
         * softer fix once wedged */
        if (!wired_healthy) {
            control_reply(fd, "ERR pico uart offline\n");
            return;
        }
        send_frame_ctrl(PK_MSG_REBOOT, NULL, 0);
        control_reply(fd, "OK pico rebooting\n");
    } else if (!strncmp(line, "PCUSB ", 6)) {
        struct pkrt_pc *pc = pkrt_pc_find(&router, line + 6);
        if (!pc) { control_reply(fd, "ERR unknown pc\n"); return; }
        for (int i = 0; i < router.pc_count; i++) router.pc[i].usb_owner = 0;
        pc->usb_owner = 1;
        engine_recompile();
        config_save();
        control_reply(fd, "OK\n");
    } else if (!strncmp(line, "PCSELECT ", 9)) {
        /* moves the logical selection (what Pause+F1..F9 does):
         * neutralizes held keys on the old pc, picks the best
         * transport for the new one, syncs the hid state. */
        struct pkrt_pc *pc = pkrt_pc_find(&router, line + 9);
        if (!pc) { control_reply(fd, "ERR unknown pc\n"); return; }
        select_pc((int)(pc - router.pc), "api");
        control_reply(fd, "OK\n");
    } else if (!strncmp(line, "PCTR ", 5)) {
        /* PCTR <auto|usb-pico|udp-zero|usbip-virt|bt-zero> —
         * same override as Pause+1..9 / Pause+a */
        int tr = -1;
        for (int t = 0; t < PKT_COUNT; t++)
            if (!strcmp(line + 5, pkt_name(t))) { tr = t; break; }
        if (tr < 0 && strcmp(line + 5, "auto")) {
            control_reply(fd, "ERR unknown transport\n"); return;
        }
        /* usbip-real is a parallel path, not a hid transport — its
         * "choice" toggles the export on/off */
        if (tr == PKT_USBIP_REAL) uvr_toggle("api");
        else select_transport(tr, "api");
        control_reply(fd, "OK\n");
    } else if (!strncmp(line, "DEVRESET ", 9)) {
        /* DEVRESET <busid> — a real port reset: the same observable
         * effect as a hardware mode change. the device disconnects
         * and re-enumerates; an armed devout link re-claims it
         * automatically afterwards */
        char b[32];
        snprintf(b, sizeof(b), "%s", line + 9);
        b[strcspn(b, " \r\n")] = 0;
        char dn[16] = {0}, bus[16] = {0}, p[128];
        snprintf(p, sizeof(p), "/sys/bus/usb/devices/%s/devnum", b);
        FILE *f = fopen(p, "r");
        if (f) { if (!fgets(dn, sizeof(dn), f)) dn[0] = 0; fclose(f); }
        snprintf(p, sizeof(p), "/sys/bus/usb/devices/%s/busnum", b);
        f = fopen(p, "r");
        if (f) { if (!fgets(bus, sizeof(bus), f)) bus[0] = 0; fclose(f); }
        if (!dn[0] || !bus[0]) {
            control_reply(fd, "ERR no such device\n"); return;
        }
        char devp[64];
        snprintf(devp, sizeof(devp), "/dev/bus/usb/%03d/%03d",
                 atoi(bus), atoi(dn));
        int ufd = open(devp, O_WRONLY);
        if (ufd < 0) {
            control_reply(fd, "ERR cannot open device\n"); return;
        }
        int rc = ioctl(ufd, USBDEVFS_RESET, 0);
        close(ufd);
        fprintf(stderr, "pkdaemon: devreset %s rc=%d\n", b, rc);
        control_reply(fd, rc ? "ERR reset failed\n" : "OK\n");
    } else if (!strncmp(line, "PCEPADD ", 8)) {
        /* PCEPADD <pc>|<transport>|<target> — spawn a transport
         * instance on a pc (udp, usbip-virt, usbip-real, bt). it
         * becomes a connectable patchbay box; a link must still wire
         * it to emit */
        char buf[160];
        snprintf(buf, sizeof(buf), "%s", line + 8);
        char *a = strchr(buf, '|'), *b = a ? strchr(a + 1, '|') : NULL;
        if (!a || !b) { control_reply(fd, "ERR syntax\n"); return; }
        *a = *b = 0;
        int tr = -1;
        for (int t = 0; t < PKT_COUNT; t++)
            if (!strcmp(pkt_name(t), a + 1)) { tr = t; break; }
        struct pkrt_pc *pc = pkrt_pc_find(&router, buf);
        int rt = (tr == PKT_UDP_ZERO) ? PKRT_UDP_ZERO :
                 (tr == PKT_BT_ZERO) ? PKRT_BT_ZERO :
                 (tr == PKT_BT_PICO) ? PKRT_BT_PICO :
                 (tr == PKT_USBIP_VIRT || tr == PKT_USBIP_REAL)
                     ? PKRT_USBIP : -1;
        if (rt < 0) { control_reply(fd, "ERR transport must be udp-zero/bt-*/usbip-*\n"); return; }
        if (!pc) { control_reply(fd, "ERR unknown pc\n"); return; }
        if (rt == PKRT_BT_ZERO || rt == PKRT_BT_PICO) {
            /* bt is a single host link: one endpoint per pc per chip —
             * the active connection follows the selected pc */
            for (int e = 0; e < pc->ep_count; e++)
                if (pc->ep[e].type == rt) {
                    control_reply(fd, "ERR bt is unique per pc\n"); return;
                }
        }
        /* udp needs its target registered to actually emit */
        int e = (rt == PKRT_UDP_ZERO) ? router_attach_udp(pc, b + 1)
                                    : pkrt_ep_add(pc, rt, b + 1);
        if (e < 0) {
            control_reply(fd, "ERR endpoint full\n"); return;
        }
        if (tr == PKT_USBIP_REAL) pc->ep[e].usbip_real = 1;
        engine_recompile(); config_save();
        control_reply(fd, "OK\n");
    } else if (!strncmp(line, "PCEPDEL ", 8)) {
        /* PCEPDEL <pc>|<transport>|<target> — remove a transport
         * instance; cables that referenced it stay but become
         * unavailable (suspended, not deleted) */
        char buf[160];
        snprintf(buf, sizeof(buf), "%s", line + 8);
        char *a = strchr(buf, '|'), *b = a ? strchr(a + 1, '|') : NULL;
        if (!a || !b) { control_reply(fd, "ERR syntax\n"); return; }
        *a = *b = 0;
        int tr = -1;
        for (int t = 0; t < PKT_COUNT; t++)
            if (!strcmp(pkt_name(t), a + 1)) { tr = t; break; }
        struct pkrt_pc *pc = pkrt_pc_find(&router, buf);
        if (!pc || tr < 0) { control_reply(fd, "ERR unknown pc or transport\n"); return; }
        if (tr == PKT_USB_PICO) {
            /* the usb cable is physical, not an endpoint — removing
             * its box means deleting the link instead */
            control_reply(fd, "ERR usb-pico is not an endpoint\n"); return;
        }
        int rt = (tr == PKT_UDP_ZERO) ? PKRT_UDP_ZERO :
                 (tr == PKT_BT_ZERO) ? PKRT_BT_ZERO :
                 (tr == PKT_BT_PICO) ? PKRT_BT_PICO : PKRT_USBIP;
        int pi = (int)(pc - router.pc), ep = -1;
        for (int e = 0; e < pc->ep_count; e++)
            if (pc->ep[e].type == rt && !strcmp(pc->ep[e].target, b + 1) &&
                pc->ep[e].usbip_real == (tr == PKT_USBIP_REAL)) {
                ep = e; break;
            }
        if (ep < 0) { control_reply(fd, "ERR unknown endpoint\n"); return; }
        /* neutralize whatever was emitted on it before removal */
        uint8_t m = eng_emitted[pi][ep + 1];
        for (int k = 0; m && k < PKFN_COUNT; k++)
            if (m & (1u << k)) emit_neutral_kind(pi, ep, k);
        pkrt_ep_del(pc, ep);
        /* shift ep-indexed runtime tables */
        for (int e = ep; e < pc->ep_count; e++) {
            ep_udp_slot[pi][e] = ep_udp_slot[pi][e + 1];
            memcpy(&eng_emitted[pi][e + 1], &eng_emitted[pi][e + 2],
                   sizeof(eng_emitted[pi][0]));
        }
        ep_udp_slot[pi][pc->ep_count] = -1;
        memset(&eng_emitted[pi][pc->ep_count + 1], 0,
               sizeof(eng_emitted[pi][0]));
        /* links referencing this instance die with it — otherwise
         * ep_for_link would silently resurrect the endpoint at the
         * next recompile */
        for (int i = graph_cfg.output_count - 1; i >= 0; i--) {
            struct pkg_agg_output_def *o = &graph_cfg.output[i];
            if (!strcmp(o->pc_id, pc->id) &&
                !strcmp(o->transport, pkt_name(tr)) &&
                !strcmp(o->target, b + 1)) {
                memmove(o, o + 1,
                        (size_t)(graph_cfg.output_count - i - 1) * sizeof(*o));
                graph_cfg.output_count--;
            }
        }
        engine_recompile(); config_save();
        control_reply(fd, "OK\n");
    } else if (!strncmp(line, "GETCONF", 7)) {
        char buf[1536];
        int n = 0;
        n += snprintf(buf + n, sizeof(buf) - n, "mode=graph\n");
        n += snprintf(buf + n, sizeof(buf) - n, "udp_enabled=%d\n", udp_enabled ? 1 : 0);
        for (int i = 0; i < udp_target_count; i++)
            if (udp_targets[i].valid)
                n += snprintf(buf + n, sizeof(buf) - n, "udp_target=%s\n", udp_targets[i].hostport);
        n += snprintf(buf + n, sizeof(buf) - n, "match=%s\n", match_cfg);
        n += snprintf(buf + n, sizeof(buf) - n, "baud=%u\n", baud_cfg);
        for (int i = 0; i < 12; i++)
            n += snprintf(buf + n, sizeof(buf) - n, "shortcut_pc%d=%s\n", i + 1, sc_pc[i]);
        for (int i = 0; i < 9; i++)
            n += snprintf(buf + n, sizeof(buf) - n, "shortcut_tr%d=%s\n", i + 1, sc_tr[i]);
        n += snprintf(buf + n, sizeof(buf) - n, "shortcut_trauto=%s\n", sc_trauto);
        n += snprintf(buf + n, sizeof(buf) - n, "shortcut_cycle=%s\n", sc_cycle);
        n += snprintf(buf + n, sizeof(buf) - n, "shortcut_btpair=%s\n", sc_btpair);
        n += snprintf(buf + n, sizeof(buf) - n, "shortcuts_enabled=%d\n", shortcut_enabled ? 1 : 0);
        n += snprintf(buf + n, sizeof(buf) - n, ".\n");
        control_reply(fd, buf);
    } else if (!strncmp(line, "RELEASEALL", 10)) {
        /* explicit recovery: releases all hid states (stuck
         * key, desynchronization) — voluntary maintenance action */
        release_all();
        txbuf_drain();
        control_reply(fd, "OK released\n");
    } else if (!strncmp(line, "RESYNC", 6)) {
        /* pushes the full hid state to every active endpoint */
        engine_sync();
        txbuf_drain();
        control_reply(fd, "OK resynced\n");
    } else if (!strncmp(line, "PING", 4)) {
        control_reply(fd, "PONG\n");
    } else {
        control_reply(fd, "ERR unknown\n");
    }
}

static void control_accept(void) {
    for (;;) {
        int fd = accept4(control_fd, NULL, NULL, SOCK_NONBLOCK);
        if (fd < 0) break;
        int slot = -1;
        for (int i = 0; i < PKD_MAX_CLIENTS; i++) {
            if (clients[i] < 0) { slot = i; break; }
        }
        if (slot < 0) { close(fd); break; }
        clients[slot] = fd;
        struct epoll_event ev = { .events = EPOLLIN, .data.u32 = (uint32_t)(0x300 + slot) };
        epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, &ev);
    }
}

static void control_client_io(int slot) {
    int fd = clients[slot];
    char buf[512];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    if (n <= 0) {
        epoll_ctl(epoll_fd, EPOLL_CTL_DEL, fd, NULL);
        close(fd);
        clients[slot] = -1;
        return;
    }
    buf[n] = 0;
    /* one command per line; process the first line only per read burst
       (commands are short and infrequent) */
    char *nl = strchr(buf, '\n');
    if (nl) *nl = 0;
    control_handle_command(fd, buf);
    epoll_ctl(epoll_fd, EPOLL_CTL_DEL, fd, NULL);
    close(fd);
    clients[slot] = -1;
}


/* ---------- lan udp discovery ----------
 * the GTK companion broadcasts 'PKDISCOVER' on udp/7213; we reply
 * 'PKZERO|<hostname>' to the sender. traffic only on solicitation
 * — no periodic announcement. */
static int discovery_fd = -1;

static int discovery_open(void) {
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sin = {0};
    sin.sin_family = AF_INET;
    sin.sin_port = htons(7213);
    sin.sin_addr.s_addr = INADDR_ANY;
    if (bind(fd, (struct sockaddr *)&sin, sizeof(sin)) < 0) { close(fd); return -1; }
    return fd;
}

static void discovery_pump(void) {
    for (;;) {
        uint8_t buf[128];
        struct sockaddr_in src = {0};
        socklen_t sl = sizeof(src);
        ssize_t n = recvfrom(discovery_fd, buf, sizeof(buf) - 1, MSG_DONTWAIT,
                             (struct sockaddr *)&src, &sl);
        if (n <= 0) break;
        buf[n] = 0;
        if (n < 10 || memcmp(buf, "PKDISCOVER", 10)) continue;
        char host[64] = "zero";
        gethostname(host, sizeof(host) - 1);
        char reply[160];
        int rl = snprintf(reply, sizeof(reply), "PKZERO|%s", host);
        sendto(discovery_fd, reply, (size_t)rl, MSG_DONTWAIT,
               (struct sockaddr *)&src, sl);
    }
}

static int control_open(void) {
    const char *path = PKD_CONTROL_SOCK;
    mkdir("/run/pi-keyboard", 0755);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    struct sockaddr_un un = {0};
    un.sun_family = AF_UNIX;
    snprintf(un.sun_path, sizeof(un.sun_path), "%s", path);
    unlink(path);
    if (bind(fd, (struct sockaddr *)&un, sizeof(un)) < 0) {
        snprintf(un.sun_path, sizeof(un.sun_path), "%s", PKD_CONTROL_SOCK_FALLBACK);
        unlink(PKD_CONTROL_SOCK_FALLBACK);
        if (bind(fd, (struct sockaddr *)&un, sizeof(un)) < 0) {
            close(fd);
            return -1;
        }
    }
    chmod(un.sun_path, 0666);
    if (listen(fd, 4) < 0) { close(fd); return -1; }
    return fd;
}

/* ---------- board act led: activity (software pwm) ----------
 * the act led is a binary gpio — we own it (trigger parked to 'none',
 * restored on exit) and a ~250hz pwm thread fakes brightness.
 * user-validated levels (duty/255 over the 4ms period):
 *   0=off  1=low  75=mid  255=high
 * states, strongest first:
 *   input  = high flash (~120ms, retriggerable)
 *   mmc    = off blink whenever diskstat sectors move
 *   wifi   = mid flicker whenever wlan0 packet counters move
 *   idle   = low solid */
#define PKD_ACTLED_SYSFS "/sys/class/leds/ACT"
#define PKD_ACTLED_PWM_US   4000
#define PKD_ACTLED_LOW_US   150           /* ~ the python-calibrated "1" */
#define PKD_ACTLED_MID_US   1569          /* duty 100/255 */
#define PKD_ACTLED_FLASH_US 120000ull
#define PKD_ACTLED_FLASH_PERIOD_US 50000ull /* input active blinks high/low ~20hz */
#define PKD_ACTLED_MMC_US   60000ull
#define PKD_ACTLED_WIFI_US  450000ull
#define PKD_ACTLED_WIFI_PERIOD_US 50000ull /* ~20hz, mid 1/3 + low 2/3 */
#define PKD_MMCSTAT "/sys/block/mmcblk0/stat"
static int actled_fd = -1;
static volatile uint8_t actled_level;    /* pwm thread reads: 0 off, 1 low, 2 mid, 3 high */
static uint64_t actled_flash_us, actled_mmc_us, actled_wifi_us;
static uint64_t actled_ios = UINT64_MAX;
static char actled_trigger[64];
static pthread_t actled_tid;
static volatile int actled_run;

static void actled_write(int on) {
    if (actled_fd >= 0) write(actled_fd, on ? "1" : "0", 1);
}

static void *actled_pwm(void *arg) {
    (void)arg;
    while (actled_run) {
        unsigned on_us;
        switch (actled_level) {
        case 3:  on_us = PKD_ACTLED_PWM_US; break;   /* high: solid */
        case 2:  on_us = PKD_ACTLED_MID_US; break;   /* wifi flicker */
        case 1:  on_us = PKD_ACTLED_LOW_US; break;   /* idle low */
        default: on_us = 0; break;                    /* mmc off blink */
        }
        if (on_us >= PKD_ACTLED_PWM_US) {
            actled_write(1); usleep(PKD_ACTLED_PWM_US);
        } else if (on_us == 0) {
            actled_write(0); usleep(PKD_ACTLED_PWM_US);
        } else {
            actled_write(1); usleep(on_us);
            actled_write(0); usleep(PKD_ACTLED_PWM_US - on_us);
        }
    }
    return NULL;
}

/* sectors read+written from /sys/block/mmcblk0/stat (fields 2 and 6) —
 * a change means sd activity happened since the last poll */
static uint64_t mmcstat_ios(void) {
    char buf[256];
    int fd = open(PKD_MMCSTAT, O_RDONLY);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    unsigned long long f[8] = {0}, v;
    char *p = buf;
    int cnt = 0;
    while (cnt < 8 && sscanf(p, "%llu", &v) == 1) {
        f[cnt++] = v;
        while (*p && *p != ' ') p++;
        while (*p == ' ') p++;
    }
    return cnt > 6 ? f[2] + f[6] : 0;
}

static void actled_pulse(void) {
    if (actled_fd < 0) return;
    actled_flash_us = now_us() + PKD_ACTLED_FLASH_US;
    actled_level = 3;                       /* instant, pump maintains it */
}

static void actled_pump(void) {
    if (actled_fd < 0) return;
    uint64_t now = now_us();
    static uint64_t last_poll_us;
    if (now - last_poll_us > 100000) {      /* stat polls ~100ms */
        last_poll_us = now;
        uint64_t ios = mmcstat_ios();
        if (actled_ios != UINT64_MAX && ios != actled_ios)
            actled_mmc_us = now + PKD_ACTLED_MMC_US;
        actled_ios = ios;
    }
    if (now < actled_flash_us)                         /* input high/low blink */
        actled_level = now % PKD_ACTLED_FLASH_PERIOD_US < PKD_ACTLED_FLASH_PERIOD_US / 2 ? 3 : 1;
    else if (now < actled_mmc_us) actled_level = 0;    /* mmc off blink */
    else if (now < actled_wifi_us)                     /* wifi mid/low blink */
        actled_level = now % PKD_ACTLED_WIFI_PERIOD_US < PKD_ACTLED_WIFI_PERIOD_US / 3 ? 2 : 1;
    else actled_level = 1;                             /* idle low */
}

static void actled_restore(void) {
    if (actled_trigger[0]) {
        int fd = open(PKD_ACTLED_SYSFS "/trigger", O_WRONLY);
        if (fd >= 0) {
            write(fd, actled_trigger, strlen(actled_trigger));
            close(fd);
        }
        actled_trigger[0] = 0;
    }
}

static void actled_init(void) {
    char trig[256] = "";
    int fd = open(PKD_ACTLED_SYSFS "/trigger", O_RDWR);
    if (fd < 0) return;
    ssize_t rn = read(fd, trig, sizeof(trig) - 1);
    if (rn > 0) {
        trig[rn] = 0;
        char *lb = strchr(trig, '['), *rb = strchr(trig, ']');
        if (lb && rb && rb > lb + 1 && (size_t)(rb - lb - 1) < sizeof(actled_trigger)) {
            memcpy(actled_trigger, lb + 1, (size_t)(rb - lb - 1));
            actled_trigger[rb - lb - 1] = 0;
        }
    }
    if (write(fd, "none", 4) != 4) { close(fd); actled_trigger[0] = 0; return; }
    close(fd);
    actled_fd = open(PKD_ACTLED_SYSFS "/brightness", O_WRONLY);
    if (actled_fd < 0) { actled_restore(); return; }
    actled_level = 1;
    actled_run = 1;
    if (pthread_create(&actled_tid, NULL, actled_pwm, NULL) != 0) {
        actled_run = 0;
        close(actled_fd); actled_fd = -1;
        actled_restore();
    }
}

static void actled_close(void) {
    if (actled_run) {
        actled_run = 0;
        pthread_join(actled_tid, NULL);
    }
    if (actled_fd >= 0) { close(actled_fd); actled_fd = -1; }
    actled_restore();
}

/* ---------- wifi activity: af_packet filter ----------
 * a raw socket on wlan0 feeds the mid flicker — real ip traffic only:
 * lan noise (broadcast/multicast mac, arp, mdns, dhcp, netbios...) and
 * our own keyboard path (wireguard pk0 outer udp:51820, pk udp
 * 7210/7213/7214, usbip 3240) are dropped; ssh, http and the rest blink */
static int wifi_fd = -1;
static const uint16_t wifi_drop_udp[] = {
    51820,            /* wireguard pk0 — tunneled hid udp + keepalives */
    7210, 7213, 7214, /* our udp keyboard protocol */
    3240,             /* usbip */
    5353, 5355,       /* mdns / llmnr */
    67, 68, 546, 547, /* dhcp v4/v6 */
    137, 138, 139,    /* netbios */
    1900,             /* ssdp */
};

static bool wifi_pkt_interesting(const uint8_t *p, ssize_t n) {
    if (n < 14 || (p[0] & 1)) return false;          /* bcast/mcast dst */
    uint16_t et = ((uint16_t)p[12] << 8) | p[13];
    size_t off;
    uint8_t proto;
    if (et == ETH_P_IP) {                            /* ipv4 */
        if (n < 34 || (p[14] & 0x0f) < 5) return false;
        proto = p[23];
        off = 14 + (size_t)(p[14] & 0x0f) * 4;
    } else if (et == ETH_P_IPV6) {                   /* ipv6, no ext hdrs */
        if (n < 54) return false;
        proto = p[20];
        off = 54;
    } else {
        return false;                                /* arp, lldp, ... */
    }
    if (proto != 6 && proto != 17) return true;      /* icmp & co: keep */
    if ((size_t)n < off + 4) return false;
    uint16_t sp = ((uint16_t)p[off] << 8) | p[off + 1];
    uint16_t dp = ((uint16_t)p[off + 2] << 8) | p[off + 3];
    if (proto == 17) {
        for (size_t i = 0; i < sizeof(wifi_drop_udp) / sizeof(wifi_drop_udp[0]); i++)
            if (sp == wifi_drop_udp[i] || dp == wifi_drop_udp[i]) return false;
    } else if (sp == 3240 || dp == 3240) {
        return false;                                /* usbip tcp */
    }
    return true;
}

static void wifi_led_io(void) {
    uint8_t buf[2048];
    bool found = false;
    for (;;) {
        ssize_t n = recv(wifi_fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n <= 0) break;
        if (wifi_pkt_interesting(buf, n)) found = true;
    }
    if (found) actled_wifi_us = now_us() + PKD_ACTLED_WIFI_US;
}

static void wifi_led_init(int epfd) {
    wifi_fd = socket(AF_PACKET, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, htons(ETH_P_ALL));
    if (wifi_fd < 0) return;
    struct sockaddr_ll sll = {0};
    sll.sll_family = AF_PACKET;
    sll.sll_protocol = htons(ETH_P_ALL);
    sll.sll_ifindex = if_nametoindex("wlan0");
    if (!sll.sll_ifindex || bind(wifi_fd, (struct sockaddr *)&sll, sizeof(sll)) < 0) {
        close(wifi_fd);
        wifi_fd = -1;
        return;
    }
    struct epoll_event wev;
    wev.events = EPOLLIN;
    wev.data.u32 = 0xA00;
    epoll_ctl(epfd, EPOLL_CTL_ADD, wifi_fd, &wev);
}

/* ---------- main ---------- */

static void on_signal(int sig) {
    (void)sig;
    running = 0;
}

/* incident-0001 cause 3: the pico reboots at 115200 without
 * warning. no frame received for 10s → full baud renegotiation.
 * after 4 failed handshakes the port itself may be wedged
 * (termios/driver state): close+reopen gives a clean tty. */
static void uart_resync_check(int epoll_fd) {
    static uint64_t last_resync_ms;
    static unsigned resync_failures;
    if (route_now_ms() - last_uart_rx_ms > 10000 &&
        route_now_ms() - last_resync_ms > 15000) {
        last_resync_ms = route_now_ms();
        fprintf(stderr, "uart silent for 10s, renegotiating baud\n");
        if (resync_failures >= 4 && uart_fd >= 0) {
            fprintf(stderr, "pkdaemon: reopening uart after %u failed resyncs\n",
                    resync_failures);
            close(uart_fd);
            uart_fd = uart_open(uart_path_cfg, 115200);
            if (uart_fd < 0) {
                perror("pkdaemon: uart reopen failed");
            } else {
                struct epoll_event uev = {.events = EPOLLIN, .data.u32 = 0x200};
                epoll_ctl(epoll_fd, EPOLL_CTL_ADD, uart_fd, &uev);
            }
        }
        if (uart_fd >= 0 && pico_baud_handshake()) {
            resync_failures = 0;
        } else {
            resync_failures++;
        }
        /* the pico may have rebooted or lost the hid state: push
         * the full state back (reports are idempotent) */
        engine_sync();
        txbuf_drain();
    }
}

static void print_stats(void) {
    fprintf(stderr,
            "pkdaemon stats: events=%llu reports=%llu uart_bytes=%llu overruns=%u write_errors=%llu\n"
            "  hid_roundtrip_us: n=%llu avg=%llu max=%llu mode_switches=%llu shortcuts=%llu\n",
            (unsigned long long)stat_events,
            (unsigned long long)stat_reports_sent,
            (unsigned long long)stat_uart_bytes,
            tx_overruns,
            (unsigned long long)stat_write_errors,
            (unsigned long long)stat_completions,
            stat_completions ? (unsigned long long)(stat_roundtrip_us_total / stat_completions) : 0ull,
            (unsigned long long)stat_roundtrip_us_max,
            (unsigned long long)stat_mode_switches,
            (unsigned long long)stat_shortcuts);
}

int main(int argc, char **argv) {
    bool realtime = false;
    started_us = now_us();

    udp_session_init();
    pkrt_init(&router);
    for (int i = 0; i < PKRT_MAX_PCS; i++) eng_manual_tr[i] = -1;
    for (int i = 0; i < PKRT_MAX_PCS; i++)
        for (int e = 0; e < PKRT_MAX_EPS; e++) ep_udp_slot[i][e] = -1;
    config_load(PKD_CONFIG_PATH);
    config_load(PKD_CONFIG_FALLBACK);
    btp_lkey_load();
    btp_tlv_load();
    btp_tlv_pushed = btp_tlv_count == 0;
    /* legacy migration: with no PC definition at all, everything relies on
     * the default usb pc — behavior strictly identical to pre-0004 */
    if (!router.pc_count) {
        struct pkrt_pc *pc = router_default_pc();
        if (pc) {
            for (int i = 0; i < udp_target_count; i++)
                if (udp_targets[i].valid) router_attach_udp(pc, udp_targets[i].hostport);
        }
    }
    if (!router.active_pc[0] && router.pc_count)
        snprintf(router.active_pc, sizeof(router.active_pc), "%s", router.pc[0].id);
    router_sync_mode();
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--uart") && i + 1 < argc) snprintf(uart_path_cfg, sizeof(uart_path_cfg), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--match") && i + 1 < argc) snprintf(match_cfg, sizeof(match_cfg), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--baud") && i + 1 < argc) baud_cfg = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--rt")) realtime = true;
        else if (!strcmp(argv[i], "--help")) {
            printf("usage: pkdaemon [--uart /dev/serial0] [--match Evision] [--baud 2000000] [--rt]\n");
            return 0;
        }
    }
    reload_combos();

    mlockall(MCL_CURRENT | MCL_FUTURE);
    if (realtime) {
        struct sched_param sp = { .sched_priority = 80 };
        if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0) {
            fprintf(stderr, "warning: SCHED_FIFO unavailable: %s\n", strerror(errno));
        }
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    for (int i = 0; i < PKD_MAX_CLIENTS; i++) clients[i] = -1;
    for (int i = 0; i < PKD_MAX_INPUTS; i++) inputs[i].fd = -1;

    uart_fd = uart_open(uart_path_cfg, 115200);
    if (uart_fd < 0) {
        fprintf(stderr, "cannot open %s: %s\n", uart_path_cfg, strerror(errno));
        return 1;
    }

    input_count = open_keyboard_devices(match_cfg);
    for (int i = 0; i < PKD_MAX_INPUTS; i++) {
        if (inputs[i].fd >= 0) fprintf(stderr, "grabbed: %s\n", inputs[i].name);
    }
    led_state_restore();
    if (input_count <= 0) {
        fprintf(stderr, "no keyboard yet; waiting for hotplug\n");
    }

    /* the graph becomes the source of truth: convert old
     * routes (mode/activepc/endpoints) into explicit links if the
     * file has no graph schema yet, then compile */
    graph_migrate_legacy();
    engine_recompile();
    fprintf(stderr, "engine: %d routes actives, %d agregats, schema=%d\n",
            eng_out_count, graph_cfg.agg_count, graph_cfg.seen_schema ? 1 : 0);

    if (!pico_baud_handshake())
        fprintf(stderr, "warning: pico uart answers at no baud\n");
    /* ask the Pico for the current host LED state (it stores every output
     * report the usb host pushes). the answer arrives as a regular
     * HID_LED frame and is applied to the physical keyboards, restoring
     * caps/num/scroll correctly after a daemon restart. */
    send_frame(PK_MSG_HID_LED_QUERY, NULL, 0);
    send_frame(PK_MSG_GET_VERSION, NULL, 0);
    send_frame(PK_MSG_GET_STATUS, NULL, 0);
    send_frame(PK_MSG_GET_STATS, NULL, 0);
    txbuf_drain();

    epoll_fd = epoll_create1(0);
    if (epoll_fd < 0) {
        fprintf(stderr, "epoll_create1: %s\n", strerror(errno));
        return 1;
    }
    struct epoll_event ev;
    for (int i = 0; i < PKD_MAX_INPUTS; i++) {
        if (inputs[i].fd < 0) continue;
        ev.events = EPOLLIN;
        ev.data.u32 = (uint32_t)(0x100 + i);
        epoll_ctl(epoll_fd, EPOLL_CTL_ADD, inputs[i].fd, &ev);
    }
    ev.events = EPOLLIN;
    ev.data.u32 = 0x200;
    epoll_ctl(epoll_fd, EPOLL_CTL_ADD, uart_fd, &ev);

    inotify_fd = hotplug_open();
    if (inotify_fd >= 0) {
        ev.events = EPOLLIN;
        ev.data.u32 = 0x500;
        epoll_ctl(epoll_fd, EPOLL_CTL_ADD, inotify_fd, &ev);
    }

    control_fd = control_open();
    if (control_fd >= 0) {
        ev.events = EPOLLIN;
        ev.data.u32 = 0x400;
        epoll_ctl(epoll_fd, EPOLL_CTL_ADD, control_fd, &ev);
    }

    discovery_fd = discovery_open();
    if (discovery_fd >= 0) {
        ev.events = EPOLLIN;
        ev.data.u32 = 0x700;
        epoll_ctl(epoll_fd, EPOLL_CTL_ADD, discovery_fd, &ev);
    }

    wifi_led_init(epoll_fd);

    /* capability reports from companions (PKCAP1, udp/7214) */
    caps_fd = caps_open();
    if (caps_fd >= 0) {
        ev.events = EPOLLIN;
        ev.data.u32 = 0x900;
        epoll_ctl(epoll_fd, EPOLL_CTL_ADD, caps_fd, &ev);
    }

    /* sockets for udp targets configured at load: receive
     * acks (hot adds register themselves) */
    for (int i = 0; i < udp_target_count; i++) {
        if (!udp_targets[i].valid) continue;
        ev.events = EPOLLIN;
        ev.data.u32 = (uint32_t)(0x600 + i);
        epoll_ctl(epoll_fd, EPOLL_CTL_ADD, udp_targets[i].fd, &ev);
    }

    pk_rx_parser_init(&parser, on_frame, on_error, NULL);
    actled_init();
    fprintf(stderr, "pkdaemon running mode=graph baud=%u inputs=%d udp_targets=%d\n",
            baud_cfg, input_count, udp_target_count);

    struct epoll_event events[PKD_MAX_EVENTS];
    while (running) {
        int n = epoll_wait(epoll_fd, events, PKD_MAX_EVENTS, 100);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        for (int i = 0; i < n; i++) {
            uint32_t tag = events[i].data.u32;
            if (tag == 0x200) {
                TIMED("uart-rx", uart_read_available());
                continue;
            }
            if (tag == 0x400) {
                TIMED("ctl-accept", control_accept());
                continue;
            }
            if (tag == 0x500) {
                TIMED("hotplug", hotplug_pump());
                continue;
            }
            if ((tag & 0x300) == 0x300) {
                TIMED("ctl-io", control_client_io((int)(tag & 0xff)));
                continue;
            }
            if ((tag & 0x600) == 0x600) {
                TIMED("udp-ack", udp_recv_ack((int)(tag & 0xff)));
                continue;
            }
            if (tag == 0x700) {
                TIMED("discovery", discovery_pump());
                continue;
            }
            if (tag == 0x800) {
                TIMED("bt-client", bt_client_io());
                continue;
            }
            if (tag == 0x900) {
                TIMED("caps", caps_pump());
                continue;
            }
            if (tag == 0xA00) {
                TIMED("wifi", wifi_led_io());
                continue;
            }
            int idx = (int)(tag & 0xff);
            if (idx >= PKD_MAX_INPUTS || inputs[idx].fd < 0) continue;
            uint64_t in0_ = now_us();
            struct input_event iev[32];
            bool dead = false;
            for (;;) {
                ssize_t rn = read(inputs[idx].fd, iev, sizeof(iev));
                if (rn < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                    dead = true;
                    break;
                }
                if (rn < (ssize_t)sizeof(struct input_event)) break;
                int count = (int)(rn / (ssize_t)sizeof(struct input_event));
                actled_pulse();
                bool is_mouse = inputs[idx].is_mouse;
                bool is_gamepad = (inputs[idx].fns_primary & (1u << PKFN_GAMEPAD)) != 0;
                uint64_t read_now = now_us();
                for (int e = 0; e < count; e++) {
                    uint64_t ev_us = (uint64_t)iev[e].time.tv_sec * 1000000ull + (uint64_t)iev[e].time.tv_usec;
                    if (ev_us && read_now >= ev_us && iev[e].type != EV_SYN) {
                        klat_ring[klat_pos++ % PKD_KLAT_SAMPLES] = read_now - ev_us;
                        klat_count++;
                    }
                    inputs[idx].ev_count++;
                    if (is_mouse && iev[e].type == EV_REL) {
                        inputs[idx].rel_count++;
                        mouse_rel_event(idx, (uint16_t)iev[e].code, iev[e].value);
                        stat_events++;
                    } else if (is_gamepad && iev[e].type == EV_ABS) {
                        gamepad_abs_event(idx, (uint16_t)iev[e].code, iev[e].value);
                        stat_events++;
                    } else if (iev[e].type == EV_KEY) {
                        uint64_t t0 = now_us();
                        if (is_gamepad) gamepad_key_event(idx, (uint16_t)iev[e].code, iev[e].value);
                        else if (is_mouse) mouse_button_event(idx, (uint16_t)iev[e].code, iev[e].value);
                        else handle_key_event(idx, (uint16_t)iev[e].code, iev[e].value);
                        stat_events++;
                        uint64_t t1 = now_us();
                        stat_evdev_to_uart_us_total += t1 - t0;
                        if (t1 - t0 > stat_evdev_to_uart_us_max) stat_evdev_to_uart_us_max = t1 - t0;
                    } else if (iev[e].type == EV_SYN && iev[e].code == SYN_REPORT) {
                        flush_reports();
                    }
                }
            }
            if (dead) input_forget(epoll_fd, idx);
            uint64_t ind_ = now_us() - in0_;
            if (ind_ > PKD_STALL_US)
                fprintf(stderr, "pkdaemon: stall input:%s %lluus\n",
                        inputs[idx].name, (unsigned long long)ind_);
        }
        TIMED("actled", actled_pump());
        /* pico telemetry (web "usb bridge" card): light status every
         * 5 s — the uart is shared with the hid path, low cadence */
        TIMED("telemetry", {
            static uint64_t last_pico_status_ms;
            uint64_t now_ms_q = route_now_ms();
            if (now_ms_q - last_pico_status_ms > 5000) {
                last_pico_status_ms = now_ms_q;
                send_frame(PK_MSG_GET_STATUS, NULL, 0);
                send_frame(PK_MSG_GET_STATS, NULL, 0);
            }
            /* the pico answers GET_STATUS — a silent uart means it
             * rebooted or wedged: drop the flag so the first frame
             * back re-asserts solicitations (bt-pico rearm + lkey) */
            if (wired_healthy && last_uart_rx_ms &&
                now_ms_q - last_uart_rx_ms > 15000) {
                fprintf(stderr, "pkdaemon: pico uart silent — marked dead\n");
                wired_healthy = false;
                btp_host_connected = false;
            }
            /* a solicited-but-unconnected bt-pico link re-asserts
             * BT_UP + bond/pairing every 15 s — covers frames lost
             * during baud negotiation, pico reboots and host drops */
            {
                static uint64_t last_btp_up_ms;
                if (btp_solicited && wired_healthy && !btp_host_connected &&
                    now_ms_q - last_btp_up_ms > 15000) {
                    last_btp_up_ms = now_ms_q;
                    btp_push_up();
                }
            }
        });
        TIMED("udp-health", udp_health_evaluate());
        TIMED("be-health", backend_health_enforce());
        /* a health transition (usb, udp/bt endpoint) changes the
         * projection: recompile to activate fallbacks */
        TIMED("health-sig", {
            static uint8_t health_sig[PKRT_MAX_PCS * PKRT_MAX_EPS + 3];
            uint8_t sig[sizeof(health_sig)];
            int n = 0;
            sig[n++] = wired_healthy ? 1 : 0;
            sig[n++] = bt_host_connected ? 1 : 0;
            sig[n++] = btp_host_connected ? 1 : 0;
            for (int pi = 0; pi < router.pc_count; pi++)
                for (int e = 0; e < router.pc[pi].ep_count; e++) {
                    sig[n++] = router.pc[pi].ep_healthy[e];
                    sig[n++] = router.pc[pi].ep_proof[e];
                }
            if (memcmp(sig, health_sig, sizeof(sig))) {
                memcpy(health_sig, sig, sizeof(sig));
                engine_recompile();
            }
        });
        TIMED("bt-connect", bt_client_connect());   /* no-op if connected or recently attempted */
        /* keyboards that never emit the Pause release event would otherwise
         * leave the modifier latched forever: expire it after 2s of silence.
         * Repeat events keep it alive while genuinely held on sane hardware. */
        if (pause_held && now_us() - pause_last_event_us > 2000000ull) {
            pause_held = false;
        }
        TIMED("flush", flush_reports());
        TIMED("txbuf", txbuf_drain());

        /* incident-0001 cause 3: the pico reboots at 115200 without
         * warning. no frame received for 10s → full baud renegotiation.
         * after 4 failed handshakes the port itself may be wedged
         * (termios/driver state): close+reopen gives a clean tty. */
        TIMED("uart-resync", uart_resync_check(epoll_fd));
    }

    release_all();
    /* restore the link baud so diagnostic tools find the Pico at 115200
     * even though the daemon negotiated a faster rate */
    if (baud_cfg != 115200) {
        uint8_t payload[4];
        pk_put_u32le(payload, 115200u);
        send_frame_ctrl(PK_MSG_SET_BAUD, payload, 4);
    }
    txbuf_drain();
    usleep(30000);
    print_stats();
    for (int i = 0; i < PKD_MAX_INPUTS; i++) {
        if (inputs[i].fd >= 0) {
            ioctl(inputs[i].fd, EVIOCGRAB, 0);
            close(inputs[i].fd);
        }
    }
    if (control_fd >= 0) close(control_fd);
    close(uart_fd);
    actled_close();
    if (wifi_fd >= 0) close(wifi_fd);
    return 0;
}
