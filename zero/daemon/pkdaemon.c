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
#include <linux/input.h>
#include <netdb.h>
#include <poll.h>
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

#include "pk_protocol.h"
#include "pk_keymap.h"
#include "pkrouter.h"
#include "pkgraph.h"
#include "../../common/patchbay/pkcap.h"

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

/* le mode legacy (wired/wireless/both) n'est conservé que pour la lecture
 * de l'ancienne configuration et sa migration en liaisons — il ne pilote
 * plus aucune décision de routage : le graphe pkmodel est la seule source. */
enum pk_mode { MODE_WIRED = 0, MODE_WIRELESS = 1, MODE_BOTH = 2 };

struct input_dev {
    int fd;
    char name[256];
    bool is_mouse;
    char busid[64];          /* "1-1.4" — résolu via sysfs à la capture */
    uint8_t fns;             /* masque de bits enum pkfn_kind (pkcap) */
    uint8_t fns_primary;     /* fonctions réellement portées par ce noeud */
    /* état tenu par ce périphérique — permet de retirer uniquement sa
     * contribution à la déconnexion, et de resemer après EVIOCGKEY */
    uint8_t held[16];        /* bitmap usages hid <0x80 pressés */
    uint8_t held_mod;        /* modificateurs pressés */
    uint16_t held_consumer;  /* usage consumer pressé (0 = aucun) */
    uint8_t held_buttons;    /* boutons souris pressés */
    bool    held_pending;    /* état EVIOCGKEY en attente de routage */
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
    /* preuves de reception: accusés PKA2 du destinataire (pkrecv v3+).
     * aucun trafic de probe permanent — on ne sonde qu'un endpoint
     * dégradé, à rythme lent, pour lui laisser une voie de retour. */
    bool ack_ever;
    uint64_t last_ack_us;
    uint64_t last_probe_us;
    uint64_t ack_count;
    uint64_t last_tx_us;    /* emission de trafic utile — sondes exclues */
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
/* pause+N (1..9) : sélection du pc destinataire — le raccourci agit sur la
 * propriété usb_owner (le point où le câble usb du pico aboutit), jamais
 * sur le contenu du graphe. */
static char sc_pc[9][64] = {
    "pause+1", "pause+2", "pause+3", "pause+4", "pause+5",
    "pause+6", "pause+7", "pause+8", "pause+9",
};
static char sc_cycle[64] = "pause+0";
static char sc_btpair[64] = "pause+b";
/* Le graphe persisté (agrégateurs, entrées, sorties) est la source de
 * vérité du routage : le moteur en compile une table à chaque mutation. */
static struct pkg_graph_config graph_cfg;

/* UART TX ring buffer, static memory only */
static uint8_t txbuf[PKD_UART_TXBUF];
static size_t tx_head, tx_tail;
static uint32_t tx_overruns;

/* wireless */
static struct udp_target udp_targets[PKD_MAX_UDP_TARGETS];
static struct pkrouter router;
/* execution layer: endpoint (pc, ep) -> slot dans udp_targets, -1 si none */
static int ep_udp_slot[PKRT_MAX_PCS][PKRT_MAX_EPS];
static int udp_target_count;

/* ---------- moteur graphe ----------
 * état HID composé par agrégateur (chaque agrégateur fabrique ses propres
 * rapports NKRO/souris/consumer à partir des fonctions qu'on lui a reliées) */
struct agg_rt {
    uint8_t  mod;
    uint8_t  bitmap[16];
    uint16_t consumer;
    uint8_t  mouse_buttons;
    /* compteurs de pression par usage : deux claviers maintenant la même
     * touche doivent la garder enfoncée tant que l'un la tient — le bit
     * est posé quand le compteur passe à 1, retiré à 0 */
    uint8_t  key_counts[128];
    uint8_t  mod_counts[8];
    uint8_t  btn_counts[8];
    int      mouse_dx, mouse_dy, mouse_wheel;
    bool     d_kbd, d_cons, d_mouse;
};
static struct agg_rt agg_st[PKM_MAX_AGGS];

/* endpoint effectif dédupliqué : (pc, transport matérialisé) alimenté par
 * un ou plusieurs agrégateurs ; les rapports y sont fusionnés avant envoi */
struct eng_out {
    int      pc;          /* index router.pc */
    int      ep;          /* -2 = usb pico, sinon index endpoint */
    uint8_t  aggs;        /* masque des indices d'agrégateurs qui l'alimentent */
    uint32_t kinds;       /* masque 1<<pkfn_kind réellement transportés */
};
#define ENG_MAX_OUT (PKRT_MAX_PCS * (PKRT_MAX_EPS + 1))
static struct eng_out eng_out[ENG_MAX_OUT];
static int    eng_out_count;
static uint8_t eng_in_agg[PKD_MAX_INPUTS][PKFN_COUNT]; /* input → aggs par kind */
static uint8_t eng_emitted[PKRT_MAX_PCS][PKRT_MAX_EPS + 1]; /* kinds émis (ep -2 → idx 0) */
static struct pkmodel eng_model;
static bool   eng_valid;

static void engine_recompile(void);
static void engine_sync(void);
static void engine_flush_kind(int kind);
static void engine_neutral(void);

/* client du service bluetooth hid (pkbt) — le backend bt-zero lui
 * transmet les rapports; pkbt gère bluez/l2cap dans son propre processus
 * pour l'isolation des pannes (le daemon clavier ne doit jamais dépendre
 * de la pile bluetooth) */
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
static void emit_mouse_report(void);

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

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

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

static void send_frame(uint8_t type, const uint8_t *payload, uint16_t len);
static bool txbuf_drain(void);

/* ---------- négociation de débit robuste ----------
 *
 * le pico démarre toujours à 115200 et le daemon négocie ensuite un débit
 * rapide; un redémarrage de l'un sans l'autre laisse les deux extrémités
 * désynchronisées (cause 3 de l'incident-0001). on sonde donc les débits
 * jusqu'à réponse, puis on aligne — jamais de SET_BAUD à l'aveugle. */

static volatile int probe_got_frame;
static void probe_on_frame(void *ctx, const pk_frame_t *f) {
    (void)ctx; (void)f;
    probe_got_frame = 1;
}
static void probe_on_err(void *ctx, uint8_t err) { (void)ctx; (void)err; }

/* retourne 1 si une trame valide revient à `baud` dans wait_ms. le 0x00
 * envoyé en premier resynchronise le parseur cobs du pico: une trame
 * partielle en cours est abandonnée au délimiteur. */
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

/* balaie les débits, aligne sur baud_cfg, vérifie; retourne le débit actif
 * ou 0 si rien ne répond (liaison maintenue à baud_cfg en dégradé). */
static uint32_t pico_baud_handshake(void) {
    static const uint32_t bauds[] = {115200, 460800, 921600, 1000000, 2000000};
    for (size_t i = 0; i < sizeof(bauds) / sizeof(bauds[0]); i++) {
        if (!pico_probe_baud(uart_fd, bauds[i], 350)) continue;
        if (bauds[i] != baud_cfg) {
            uint8_t pl[4];
            pk_put_u32le(pl, baud_cfg);
            send_frame(PK_MSG_SET_BAUD, pl, 4);
            txbuf_drain();
            usleep(40000);
        }
        for (int t = 0; t < 4; t++)
            if (pico_probe_baud(uart_fd, baud_cfg, 350)) return baud_cfg;
    }
    uart_set_baud(uart_fd, baud_cfg);
    return 0;
}

static size_t txbuf_used(void) { return (tx_head - tx_tail) % PKD_UART_TXBUF; }
static size_t txbuf_free(void) { return PKD_UART_TXBUF - 1 - txbuf_used(); }

static void txbuf_queue(const uint8_t *data, size_t len) {
    if (len > txbuf_free()) {
        tx_overruns++;
        return;
    }
    for (size_t i = 0; i < len; i++) {
        txbuf[tx_head] = data[i];
        tx_head = (tx_head + 1) % PKD_UART_TXBUF;
    }
}

static bool txbuf_drain(void) {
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

static void send_frame(uint8_t type, const uint8_t *payload, uint16_t len) {
    uint8_t encoded[PK_MAX_ENCODED_SIZE];
    size_t n = pk_encode_message(type, sequence, payload, len, encoded, sizeof(encoded));
    sequence = (uint16_t)((sequence + 1) & 0xffff);
    if (!sequence) sequence = 1;
    if (n) txbuf_queue(encoded, n);
}

/* identité de session udp v2: emetteur persistant (hash machine-id) +
 * génération (heure de démarrage du daemon) — les redémarrages sont
 * reconnus explicitement côté récepteur, les paquets d'une génération
 * révolue sont ignorés. */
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
    /* génération strictement croissante, persistée : time(NULL) seul
     * produit la même valeur lors de redémarrages rapprochés, et le
     * récepteur ne pourrait pas distinguer la nouvelle session de
     * l'ancienne. un compteur incrémenté à chaque démarrage garantit
     * la monotonie quel que soit l'horloge. */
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

/* envoi udp vers un slot unique — couche d'execution, sans decision */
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

/* réception des accusés PKA2 sur le socket d'émission du slot —
 * le récepteur répond à l'adresse source des paquets, donc les accusés
 * arrivent sur le même socket non connecté. */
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
        /* ignorer les accusés d'une ancienne génération ou d'un autre
         * émetteur — ils ne prouvent rien sur la session courante */
        if (em != udp_emitter_id || gen != udp_generation) continue;
        t->ack_ever = true;
        t->last_ack_us = now_us();
        t->ack_count++;
    }
}

/* évaluation événementielle de la santé des endpoints udp, appelée à
 * chaque itération de la boucle principale (pas de thread, pas de
 * timer dédié). alimente la preuve et la santé du routeur.
 *
 * sémantique :
 * - jamais d'accusé -> best-effort sain (compatibilité récepteurs v1/v2
 *   qui n'émettent pas d'accusés)
 * - accusés récents -> PROOF_ACKED, sain
 * - accusés interrompus depuis 4s -> PROOF_LOST, malsain : failover.
 *   une sonde PKR_TYPE_PROBE part alors toutes les 3s — paquet idempotent
 *   sans effet sur l'état HID — pour offrir une voie de retour quand le
 *   destinataire redevient joignable. aucune sonde sur un endpoint sain. */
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
                /* jamais d'accusé: best-effort sain (compat v1/v2) */
                pkrt_set_ep_proof(pc, e, PKRT_PROOF_NONE);
                pkrt_set_ep_health(pc, e, true, route_now_ms());
            } else if (now - t->last_ack_us < 4000000ull) {
                pkrt_set_ep_proof(pc, e, PKRT_PROOF_ACKED);
                pkrt_set_ep_health(pc, e, true, route_now_ms());
            } else if (t->last_tx_us && now - t->last_tx_us < 4000000ull) {
                /* trafic réellement émis récemment ET accusés interrompus:
                 * vraie panne — failover. sans émission récente l'absence
                 * d'accusés signifie juste que l'endpoint est inactif. */
                pkrt_set_ep_proof(pc, e, PKRT_PROOF_LOST);
                pkrt_set_ep_health(pc, e, false, route_now_ms());
            } else if (pc->ep_proof[e] == PKRT_PROOF_LOST) {
                /* endpoint dégradé: sonde idempotente lente pour offrir
                 * une voie de retour. les endpoints sains ne sont jamais
                 * sondés — pas de trafic de diagnostic permanent. la sonde
                 * émet, donc elle ré-évalue la panne au prochain passage. */
                pkrt_set_ep_health(pc, e, false, route_now_ms());
                if (now - t->last_probe_us > 3000000ull) {
                    t->last_probe_us = now;
                    udp_send_one(slot, PKR_TYPE_PROBE, NULL, 0);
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
    /* demander l'état de connexion de l'hôte */
    uint8_t q[2] = { 12, 0 };
    send(bt_fd, q, 2, MSG_DONTWAIT);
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
            /* led poussée par l'hôte bluetooth: même traitement que la
             * led venant de l'hôte usb — source de vérité commune */
            host_led_state = buf[off + 2];
            host_led_known = true;
            apply_leds_to_keyboards(host_led_state);
            stat_led_frames++;
        } else if (type == 21 && len == 1) {
            bt_host_connected = buf[off + 2] != 0;
        }
        off += 2 + len;
    }
}

static void bt_send_report(uint8_t type, const uint8_t *payload, size_t len) {
    if (bt_fd < 0) return;
    uint8_t msg[32];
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
}

/* ---------- abstraction des backends de transport ----------
 *
 * chaque type de transport a un backend enregistré ici. le routeur
 * décide QUEL endpoint utiliser, le backend sait COMMENT émettre.
 * les types sans implémentation (bluetooth, usbip tant que le backend
 * n'existe pas) sont explicitement indisponibles : jamais marqués sains,
 * jamais routés — on ne les fait pas passer pour de l'udp. */
struct pk_backend {
    int type;             /* enum pkrt_type, -2 pour l'usb physique */
    const char *name;
    bool implemented;
    /* émission d'un rapport. pour l'usb: trame uart uart_msg. pour udp:
     * datagramme udp_type vers le slot de l'endpoint. retourne 0 ok. */
    int (*emit)(int pc_index, int ep, uint8_t uart_msg, uint8_t udp_type,
                const uint8_t *payload, size_t len);
};

static int backend_usb_emit(int pc_index, int ep, uint8_t uart_msg, uint8_t udp_type,
                            const uint8_t *payload, size_t len) {
    (void)pc_index; (void)ep; (void)udp_type;
    send_frame(uart_msg, payload, (uint16_t)len);
    return 0;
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
    else return 0;
    bt_send_report(btype, payload, len);
    return 0;
}

static const struct pk_backend pk_backends[] = {
    { -2,             "usb",      true,  backend_usb_emit },
    { PKRT_UDP_ZERO,  "udp-zero", true,  backend_udp_emit },
    { PKRT_USBIP,     "usbip",    false, NULL },  /* 0004-F — à développer côté zero */
    { PKRT_BT_ZERO,   "bt-zero",  true,  backend_bt_emit },
};

static const struct pk_backend *backend_for(int transport_type) {
    for (size_t i = 0; i < sizeof(pk_backends) / sizeof(pk_backends[0]); i++)
        if (pk_backends[i].type == transport_type) return &pk_backends[i];
    return NULL;
}

/* émission sur un endpoint précis via son backend. transport: -2 usb,
 * sinon index endpoint dans le pc. les types non implémentés sont
 * silencieusement ignorés — ils ne doivent de toute façon jamais être
 * sélectionnés par le routeur puisque jamais sains. */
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

/* les types sans backend implémenté ne peuvent pas être sains —
 * alimente le routeur en conséquence à chaque évaluation */
static void backend_health_enforce(void) {
    for (int pi = 0; pi < router.pc_count; pi++) {
        struct pkrt_pc *pc = &router.pc[pi];
        for (int e = 0; e < pc->ep_count; e++) {
            const struct pk_backend *be = backend_for(pc->ep[e].type);
            if (!be || !be->implemented) {
                pkrt_set_ep_health(pc, e, false, route_now_ms());
                continue;
            }
            /* bluetooth: le transport n'existe que si l'hôte est réellement
             * connecté au service pkbt — jamais « connecté » sur la seule
             * base de la configuration */
            if (pc->ep[e].type == PKRT_BT_ZERO) {
                bool healthy = bt_fd >= 0 && bt_host_connected;
                pkrt_set_ep_health(pc, e, healthy, route_now_ms());
                if (healthy) pkrt_set_ep_proof(pc, e, PKRT_PROOF_ACKED);
            }
        }
    }
}

/* etat neutre pour les transitions de transport/PC (toujours zero) */
static void emit_neutral_kind(int pc_index, int transport, int kind) {
    static const uint8_t kbd_zero[PKD_KBD_REPORT_LEN] = {0};
    static const uint8_t mouse_zero[4] = {0};
    static const uint8_t consumer_zero[2] = {0};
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
 * le graphe compilé (eng_out) décide seul des émissions : tout rapport
 * suit les liaisons agrégateur→transport→pc projetées par pkm_project. */

static void flush_reports(void) {
    if (!eng_valid) return;
    engine_flush_kind(PKFN_KEYBOARD);
    engine_flush_kind(PKFN_CONSUMER);
    engine_flush_kind(PKFN_MOUSE);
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
    /* neutralise chaque endpoint effectivement alimenté — aucune touche ne
     * peut rester collée sur un chemin que le graphe vient de fermer */
    engine_neutral();
    /* libération générale explicite pour le pico : ordre volatile qui
     * survit même si une trame de rapport neutre a été perdue en vol */
    send_frame(PK_MSG_HID_RELEASE_ALL, NULL, 0);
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

/* sélection de la destination physique usb : le lien pico ne peut servir
 * qu'un pc à la fois — le raccourci déplace usb_owner, le graphe décide
 * ensuite quelles liaisons deviennent actives ou passent en repli. */
static void select_usb_owner(int pc_index, const char *reason) {
    if (pc_index < 0 || pc_index >= router.pc_count) return;
    for (int i = 0; i < router.pc_count; i++) router.pc[i].usb_owner = 0;
    router.pc[pc_index].usb_owner = 1;
    fprintf(stderr, "pkdaemon: usb_owner -> %s (%s)\n", router.pc[pc_index].id, reason);
    engine_recompile();
}

static void fire_combo_action(const char *action) {
    if (action[0] == 'p' && action[1] == 'c' && action[2] >= '1' && action[2] <= '9'
        && !action[3])
        select_usb_owner(action[2] - '1', "shortcut");
    else if (!strcmp(action, "cycle-pc")) {
        int cur = -1;
        for (int i = 0; i < router.pc_count; i++)
            if (router.pc[i].usb_owner) cur = i;
        if (router.pc_count > 0)
            select_usb_owner((cur + 1) % router.pc_count, "shortcut cycle");
    }
    else if (!strcmp(action, "bt-pair")) bt_pairing_start();
    stat_shortcuts++;
}

static struct combo c_pc[9], c_cycle, c_btpair;

static void reload_combos(void) {
    for (int i = 0; i < 9; i++)
        c_pc[i].valid = sc_pc[i][0] ? parse_combo(sc_pc[i], &c_pc[i].mods, &c_pc[i].key) : false;
    c_cycle.valid = sc_cycle[0] ? parse_combo(sc_cycle, &c_cycle.mods, &c_cycle.key) : false;
    c_btpair.valid = sc_btpair[0] ? parse_combo(sc_btpair, &c_btpair.mods, &c_btpair.key) : false;
}

/* returns true when the event must NOT be forwarded */
static bool shortcut_filter(uint16_t code, int32_t value, uint8_t hid, uint8_t modbit) {
    bool pressed = value != 0;

    /* swallow releases/presses of keys that took part in a fired combo */
    if (swallow_contains(hid, modbit)) {
        if (!pressed) swallow_remove(hid, modbit);
        return true;
    }
    if (!shortcut_enabled || !pressed || !hid) return false;
    /* auto-repeat (value 2) of a swallowed key: swallow too */
    /* combo detection only on fresh key presses */
    const char *action = NULL;
    static const char *const pc_actions[9] = {
        "pc1", "pc2", "pc3", "pc4", "pc5", "pc6", "pc7", "pc8", "pc9"
    };
    for (int i = 0; i < 9 && !action; i++)
        if (c_pc[i].valid && combo_matches(&c_pc[i], hid)) action = pc_actions[i];
    if (!action && c_cycle.valid && combo_matches(&c_cycle, hid)) action = "cycle-pc";
    else if (!action && c_btpair.valid && combo_matches(&c_btpair, hid)) action = "bt-pair";
    if (!action) return false;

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

/* applique une mutation d'état à tous les agrégateurs qui reçoivent la
 * fonction (input idx, kind) — l'état global continue d'exister pour les
 * raccourcis et les LED, la séparation par agrégateur permet le routage
 * différencié par destination. */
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

/* même dispatch pour les événements clavier : met à jour l'état composé
 * de chaque agrégateur recevant la fonction clavier ou consumer. */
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
                    /* value=2 sur un compteur nul : la répétition prouve
                     * que la touche est tenue — resynchronise l'état */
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

static void handle_key_event(int idx, uint16_t code, int32_t value) {
    /* Pause/Break is the special modifier key replacing Fn: totally
     * intercepted, never forwarded to any recipient */
    if (code == KEY_PAUSE) {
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
    /* capacités hid → masque pkfn_kind (patchbay) */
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
    /* fonction primaire = celle que le noeud remplit vraiment ; les
     * interfaces auxiliaires (contrôle RGB, récepteur unifying…) se
     * déclarent souvent en plus et ne doivent pas apparaître en ports :
     * - clavier : des lettres réelles
     * - souris : axes relatifs ET bouton gauche
     * - multimedia : touches consumer portées par un vrai clavier
     * - manette : boutons gamepad
     * les fonctions non primaires restent routables via le wildcard */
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
    /* identité stable : chemin usb physique via sysfs (jamais eventN) */
    {
        const char *ev = strrchr(path, '/');
        char sdir[128], target[512];
        if (ev) {
            snprintf(sdir, sizeof(sdir), "/sys/class/input/%s/device", ev + 1);
            /* chemin canonique : le lien relatif ".../input0" ne suffit
             * pas — realpath remonte jusqu'au composant "busid:iface" */
            if (realpath(sdir, target)) {
                /* .../usb1/1-1/1-1.1/1-1.1:1.0/0003:046D:C534.0006/input/…
                 * le busid usb est le composant "<n>-<n…>:<iface>" —
                 * le noeud hid "0003:vid:pid.x" ne doit pas gagner */
                char *comp = NULL;
                for (char *p = target; *p; p++) {
                    if (*p != '/') continue;
                    char *s = p + 1;
                    char *end = strchr(s, '/');
                    char *colon = strchr(s, ':');
                    if (!colon || (end && colon > end)) continue;
                    /* préfixe type "1-1.4" : commence par un chiffre,
                     * contient '-' */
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
    /* redémarrage du daemon : reconstitue les touches physiquement
     * maintenues (EVIOCGKEY) — injection différée dans les agrégateurs
     * une fois le moteur compilé, via held_pending */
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
        engine_recompile();   /* les entrées d'agrégateurs se résolvent par nom de noeud */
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
    /* retrait ciblé : seule la contribution de ce périphérique est
     * retirée — une touche encore maintenue sur un autre clavier reste
     * enfoncée (compteurs par usage dans chaque agrégateur). à faire
     * avant engine_recompile, tant que eng_in_agg[idx] est encore mappé */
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

/* télémétrie du pont usb pico — remplie par les trames de statut
 * périodiquement interrogées (GET_VERSION au démarrage, GET_STATUS
 * toutes les 5 s). sert à la carte « pico » de l'interface web. */
static char pico_fw_version[48];
static uint32_t pico_uptime_ms;
static uint32_t pico_baud_seen;
static uint8_t pico_usb_mounted, pico_hid_ready, pico_led_ok;
static int16_t pico_cyw_rc = -1;
static uint8_t pico_boot_validated;
static uint64_t pico_status_ms;   /* dernier GET_STATUS reçu */

static void on_frame(void *context, const pk_frame_t *frame) {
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
        pico_usb_mounted = frame->payload[0];
        pico_hid_ready = frame->payload[1];
        pico_uptime_ms = pk_get_u32le(frame->payload + 4);
        pico_baud_seen = pk_get_u32le(frame->payload + 8);
        if (frame->payload_len >= 25) pico_boot_validated = frame->payload[24];
        if (frame->payload_len >= 30) {
            pico_led_ok = frame->payload[27];
            pico_cyw_rc = (int16_t)(frame->payload[28] | (frame->payload[29] << 8));
        }
        pico_status_ms = route_now_ms();
    } else if (frame->type == PK_MSG_GET_STATS && frame->payload_len >= 32) {
        fw_hid_latency_last_us = pk_get_u32le(frame->payload + 24);
        fw_hid_latency_max_us = pk_get_u32le(frame->payload + 28);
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
    } else if (frame->type == PK_MSG_HID_SYNC_REQUEST) {
        /* le pico demande l'état complet (boot, reprise du lien uart,
         * remontée usb) : réémettre tous les rapports courants */
        engine_sync();
        txbuf_drain();
    }
}

static void on_error(void *context, uint8_t error) {
    (void)context;
    (void)error;
}

/* resynchronisation complète : réémet l'état de chaque agrégateur sur
 * tous les endpoints actifs — réponse à PK_MSG_HID_SYNC_REQUEST, après
 * une renégociation uart et après chaque recompilation du moteur (un
 * endpoint nouvellement alimenté reçoit immédiatement l'état courant) */
static void engine_sync(void) {
    for (int a = 0; a < PKM_MAX_AGGS; a++) {
        agg_st[a].d_kbd = true;
        agg_st[a].d_cons = true;
        agg_st[a].d_mouse = true;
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
    /* les accusés du récepteur arrivent sur ce socket — le surveiller
     * dans epoll si la boucle existe déjà (ajout à chaud via l'API) */
    if (epoll_fd >= 0) {
        struct epoll_event ev = { .events = EPOLLIN, .data.u32 = (uint32_t)(0x600 + slot) };
        epoll_ctl(epoll_fd, EPOLL_CTL_ADD, t->fd, &ev);
    }
    return 0;
}

/* synchronise les masques d'activation du routeur — le graphe décide des
 * liaisons ; ces flags ne restent que des capacités physiques : le pico
 * existe toujours, udp dépend du commutateur administratif udp_enabled. */
static void router_sync_mode(void) {
    router.usb_enabled = 1;
    router.udp_enabled = udp_enabled ? 1 : 0;
}

/* pc par défaut de la migration legacy: usb propriétaire, actif. */
static struct pkrt_pc *router_default_pc(void) {
    struct pkrt_pc *pc = pkrt_pc_find(&router, "default");
    if (!pc) {
        pc = pkrt_pc_add(&router, "default", "PC principal");
        if (pc) {
            pc->usb_owner = 1;
            pc->broadcast = 1;
        }
    }
    if (pc && !router.active_pc[0])
        snprintf(router.active_pc, sizeof(router.active_pc), "default");
    return pc;
}

/* attache un endpoint udp au pc et crée le slot d'execution correspondant */
static void router_attach_udp(struct pkrt_pc *pc, const char *hostport) {
    int pi = (int)(pc - router.pc);
    int ep = pkrt_ep_add(pc, PKRT_UDP_ZERO, hostport);
    if (ep < 0) return;
    /* slot udp existant avec ce host:port ? */
    int slot = -1;
    for (int i = 0; i < udp_target_count; i++)
        if (udp_targets[i].valid && !strcmp(udp_targets[i].hostport, hostport)) slot = i;
    if (slot < 0) {
        slot = udp_target_count;
        if (udp_target_add(hostport) != 0) return;
    }
    ep_udp_slot[pi][ep] = slot;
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
            !strcmp(graph_cfg.output[i].pc_id, pc)) return 0;
    if (graph_cfg.output_count >= PKM_MAX_LINKS) return -1;
    struct pkg_agg_output_def *d = &graph_cfg.output[graph_cfg.output_count++];
    snprintf(d->agg_id, sizeof(d->agg_id), "%s", agg);
    snprintf(d->transport, sizeof(d->transport), "%s", tr);
    snprintf(d->pc_id, sizeof(d->pc_id), "%s", pc);
    snprintf(d->target, sizeof(d->target), "%s", target ? target : "");
    d->backup = backup ? 1 : 0;
    return 0;
}

static void config_apply(const char *key, const char *val) {
    if (!strcmp(key, "graph_schema")) {
        /* le fichier connaît déjà le format graphe : aucune migration
         * legacy ne doit s'appliquer, même si le graphe est vide */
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
    } else if (!strcmp(key, "pcmeta")) {
        char buf[PKM_ID_LEN + PKM_ADDR_LEN + 32];
        snprintf(buf, sizeof(buf), "%s", val);
        char *a = strchr(buf, '|'), *b = a ? strchr(a + 1, '|') : NULL;
        if (a && b && graph_cfg.pc_meta_count < PKM_MAX_PCS) {
            *a = *b = 0;
            struct pkg_pc_meta *m = &graph_cfg.pc_meta[graph_cfg.pc_meta_count++];
            snprintf(m->id, sizeof(m->id), "%.*s", (int)sizeof(m->id) - 1, buf);
            snprintf(m->addr, sizeof(m->addr), "%s", a + 1);
            snprintf(m->os, sizeof(m->os), "%s", b + 1);
        }
    } else if (!strcmp(key, "mode")) {
        /* clé héritée : lue uniquement pour la migration vers le graphe,
         * sans effet direct sur le routage */
        if (!strcmp(val, "wireless")) mode = MODE_WIRELESS;
        else if (!strcmp(val, "both")) mode = MODE_BOTH;
        else mode = MODE_WIRED;
    } else if (!strcmp(key, "udp_enabled")) {
        udp_enabled = !strcmp(val, "1") || !strcmp(val, "yes");
    } else if (!strcmp(key, "udp_target")) {
        /* legacy pre-0004: rattache au pc par défaut, usb propriétaire */
        struct pkrt_pc *pc = router_default_pc();
        if (pc) router_attach_udp(pc, val);
        else udp_target_add(val);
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
    } else if (!strcmp(key, "pcbt")) {
        /* pcbt=<id>|<target> — target « any » = premier hôte appairé */
        char buf[128];
        snprintf(buf, sizeof(buf), "%s", val);
        char *sep = strchr(buf, '|');
        if (sep) {
            *sep = 0;
            struct pkrt_pc *pc = pkrt_pc_find(&router, buf);
            if (pc) pkrt_ep_add(pc, PKRT_BT_ZERO, sep + 1);
        }
    } else if (!strcmp(key, "pcusb")) {
        struct pkrt_pc *pc = pkrt_pc_find(&router, val);
        if (pc) pc->usb_owner = 1;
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
    } else if (!strncmp(key, "shortcut_pc", 11) &&
               key[11] >= '1' && key[11] <= '9' && !key[12]) {
        snprintf(sc_pc[key[11] - '1'], sizeof(sc_pc[0]), "%s", val);
    } else if (!strcmp(key, "shortcut_wired")) {
        /* anciens raccourcis de mode → sélection des pc 1/2/3 */
        snprintf(sc_pc[0], sizeof(sc_pc[0]), "%s", val);
    } else if (!strcmp(key, "shortcut_wireless")) {
        snprintf(sc_pc[1], sizeof(sc_pc[1]), "%s", val);
    } else if (!strcmp(key, "shortcut_both")) {
        snprintf(sc_pc[2], sizeof(sc_pc[2]), "%s", val);
    } else if (!strcmp(key, "shortcut_cycle")) {
        snprintf(sc_cycle, sizeof(sc_cycle), "%s", val);
    } else if (!strcmp(key, "shortcut_btpair")) {
        snprintf(sc_btpair, sizeof(sc_btpair), "%s", val);
    } else if (!strcmp(key, "shortcuts_enabled")) {
        shortcut_enabled = !strcmp(val, "1") || !strcmp(val, "yes");
    }
}

/* mode legacy équivalent aux liaisons du graphe — écrit dans le fichier
 * uniquement pour qu'un éventuel ancien binaire retrouve un comportement
 * proche après un rollback. */
static const char *legacy_mode_name(void) {
    bool has_usb = false, has_net = false;
    for (int i = 0; i < graph_cfg.output_count; i++) {
        if (!strcmp(graph_cfg.output[i].transport, "usb-pico")) has_usb = true;
        else has_net = true;
    }
    if (has_usb && has_net) return "both";
    if (has_net) return "wireless";
    return "wired";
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
    for (int i = 0; i < graph_cfg.pc_meta_count; i++)
        fprintf(f, "pcmeta=%s|%s|%s\n", graph_cfg.pc_meta[i].id,
                graph_cfg.pc_meta[i].addr, graph_cfg.pc_meta[i].os);
    fprintf(f, "mode=%s\n", legacy_mode_name());
    fprintf(f, "udp_enabled=%d\n", udp_enabled ? 1 : 0);
    for (int i = 0; i < udp_target_count; i++)
        if (udp_targets[i].valid)
            fprintf(f, "udp_target=%s\n", udp_targets[i].hostport);
    fprintf(f, "match=%s\n", match_cfg);
    fprintf(f, "uart=%s\n", uart_path_cfg);
    fprintf(f, "baud=%u\n", baud_cfg);
    /* clés historiques conservées pour un rollback éventuel — le nouveau
     * démon les lit comme alias des sélections pc1..3 */
    fprintf(f, "shortcut_wired=%s\n", sc_pc[0]);
    fprintf(f, "shortcut_wireless=%s\n", sc_pc[1]);
    fprintf(f, "shortcut_both=%s\n", sc_pc[2]);
    for (int i = 0; i < 9; i++)
        fprintf(f, "shortcut_pc%d=%s\n", i + 1, sc_pc[i]);
    fprintf(f, "shortcut_cycle=%s\n", sc_cycle);
    fprintf(f, "shortcut_btpair=%s\n", sc_btpair);
    fprintf(f, "routemode=%s\n", router.mode == PKRT_BROADCAST ? "broadcast" : "single");
    if (router.active_pc[0]) fprintf(f, "activepc=%s\n", router.active_pc);
    fprintf(f, "settle_ms=%u\n", router.settle_ms);
    for (int i = 0; i < router.pc_count; i++) {
        struct pkrt_pc *pc = &router.pc[i];
        fprintf(f, "pc=%s|%s\n", pc->id, pc->name);
        if (pc->usb_owner) fprintf(f, "pcusb=%s\n", pc->id);
        fprintf(f, "pcbroadcast=%s|%d\n", pc->id, pc->broadcast ? 1 : 0);
        for (int e = 0; e < pc->ep_count; e++) {
            if (!pc->ep[e].enabled) continue;
            if (pc->ep[e].type == PKRT_UDP_ZERO)
                fprintf(f, "pcudp=%s|%s|%d\n", pc->id, pc->ep[e].target, pc->ep[e].sub_prio);
            else if (pc->ep[e].type == PKRT_BT_ZERO)
                fprintf(f, "pcbt=%s|%s\n", pc->id, pc->ep[e].target);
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
    n += snprintf(out + n, cap - n, "led_frames=%llu\n", (unsigned long long)stat_led_frames);
    n += snprintf(out + n, cap - n, "shortcuts=%llu\n", (unsigned long long)stat_shortcuts);
    n += snprintf(out + n, cap - n, "mode_switches=%llu\n", (unsigned long long)stat_mode_switches);
    n += snprintf(out + n, cap - n, "udp_enabled=%d\n", udp_enabled ? 1 : 0);
    n += snprintf(out + n, cap - n, "active_routes=%d\n", eng_out_count);
    /* pont usb pico: télémétrie pour la carte web */
    n += snprintf(out + n, cap - n, "pico_fw=%s\n", pico_fw_version[0] ? pico_fw_version : "?");
    n += snprintf(out + n, cap - n, "pico_uptime_ms=%u\n", pico_uptime_ms);
    n += snprintf(out + n, cap - n, "pico_baud=%u\n", pico_baud_seen);
    n += snprintf(out + n, cap - n, "pico_usb=%d\n", pico_usb_mounted);
    n += snprintf(out + n, cap - n, "pico_hid_ready=%d\n", pico_hid_ready);
    n += snprintf(out + n, cap - n, "pico_led=%d\n", pico_led_ok);
    n += snprintf(out + n, cap - n, "pico_boot_validated=%d\n", pico_boot_validated);
    n += snprintf(out + n, cap - n, "pico_status_age_ms=%llu\n",
                  (unsigned long long)(pico_status_ms ? route_now_ms() - pico_status_ms : 999999));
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

/* reconstruit le modèle patchbay depuis l'état courant (inputs evdev,
 * inventaire sysfs, routeur, backends) — partagé par GRAPH/LINKVAL/LINKADD */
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
    st->bt_ok = bt_fd >= 0;
    st->udp_enabled = udp_enabled ? 1 : 0;
    st->usbip_host = access("/sys/bus/usb/drivers/usbip-host", F_OK) == 0;
    DIR *ud = opendir("/sys/class/udc");
    if (ud) {
        struct dirent *e;
        while ((e = readdir(ud)))
            if (strstr(e->d_name, "usbip-vudc")) { st->usbip_vudc = 1; break; }
        closedir(ud);
    }
    pkg_build(m, gin, n_in, &router, st, &graph_cfg);
}

/* résout src → (dev_idx, fn_idx), pc_id → pc_idx, transport → tr dans m */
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

/* ---------- moteur graphe ----------
 * le graphe persisté est la source de vérité : engine_recompile() projette
 * les liaisons (pkm_project) en endpoints réels, puis l'émission fusionne
 * les états des agrégateurs vers chaque endpoint actif. */

/* endpoint existant ou créé pour une liaison : retourne son index dans
 * pc->ep, -1 si impossible (table pleine, cible udp invalide) */
static int ep_for_link(struct pkrt_pc *pc, int rt, const char *target) {
    int pi = (int)(pc - router.pc);
    for (int e = 0; e < pc->ep_count; e++)
        if (pc->ep[e].type == rt &&
            (!target[0] || !strcmp(pc->ep[e].target, target))) {
            pc->ep[e].enabled = 1;
            return e;
        }
    if (rt == PKRT_UDP_ZERO) {
        if (!target[0]) return -1;
        int before = pc->ep_count;
        router_attach_udp(pc, target);
        return pc->ep_count > before ? pc->ep_count - 1 : -1;
    }
    if (rt == PKRT_BT_ZERO)
        return pkrt_ep_add(pc, rt, target[0] ? target : "any");
    return -1;   /* usbip logique : pas encore de backend (étape E) */
    (void)pi;
}

/* recompile la table de routage depuis le graphe : à appeler après toute
 * mutation (liaisons, agrégateurs, pc), changement de santé (usb, bt) ou
 * hotplug d'un périphérique capturé. */
static void engine_recompile(void) {
    struct pkg_state st;
    /* snapshot des sorties pour ne resynchroniser l'état hid que lorsque
     * la topologie change réellement (sinon chaque recompilation — santé,
     * hotplug — spammerait des rapports identiques) */
    struct eng_out prev_out[ENG_MAX_OUT];
    int prev_out_count = eng_out_count;
    memcpy(prev_out, eng_out, sizeof(prev_out));
    eng_valid = false;
    eng_out_count = 0;
    graph_build_current(&eng_model, &st);
    struct pkmodel *m = &eng_model;

    struct pkm_env env = {
        .usb_owner_pc = -1,
        .usb_healthy = wired_healthy ? 1 : 0,
        .udp_enabled = udp_enabled ? 1 : 0,
        .bt_connected = bt_host_connected ? 1 : 0,
        .usbip_virt_ready = 0,
        .usbip_real_ready = (uint8_t)(st.usbip_host && st.usbip_vudc),
    };
    for (int i = 0; i < router.pc_count; i++)
        if (router.pc[i].usb_owner)
            for (int j = 0; j < m->pc_count; j++)
                if (m->pc[j].active && !strcmp(m->pc[j].id, router.pc[i].id))
                    env.usb_owner_pc = j;
    pkm_project(m, &env);

    static const int pkt_to_rt[PKT_COUNT] = {
        PKRT_USB, PKRT_UDP_ZERO, PKRT_USBIP, PKRT_BT_ZERO, -1 };
    uint8_t ep_used[PKRT_MAX_PCS][PKRT_MAX_EPS];
    memset(ep_used, 0, sizeof(ep_used));
    eng_out_count = 0;

    /* passe 1 : résolution (pc, endpoint) de chaque liaison + dégradation
     * si les preuves de réception de l'endpoint sont perdues */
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
        /* endpoint qui a prouvé puis perdu ses accusés : la liaison ne
         * peut plus émettre — un éventuel repli est promu en passe 2 */
        if (ep >= 0 && pc->ep_proof[ep] == PKRT_PROOF_LOST &&
            (l->pstatus == PKLS_ACTIVE || l->pstatus == PKLS_FALLBACK))
            l->pstatus = PKLS_UNAVAILABLE;
    }
    /* passe 2 : promotion des replis — si aucune liaison primaire n'émet
     * pour un couple (agrégateur, pc), un lien de repli exécutable prend
     * le relais */
    for (int li = 0; li < m->link_count; li++) {
        struct pklink *l = &m->link[li];
        if (!l->active || l->agg < 0 || l->pstatus != PKLS_STANDBY ||
            link_ep[li] == -3) continue;
        /* endpoint de repli lui-même en panne → non promu */
        int epi = (link_ep[li] & 0xff) - 2;
        if (epi >= 0 && router.pc[link_ep[li] >> 8].ep_proof[epi] == PKRT_PROOF_LOST) {
            l->pstatus = PKLS_UNAVAILABLE; continue;
        }
        int covered = 0;
        for (int k = 0; k < m->link_count; k++) {
            const struct pklink *o = &m->link[k];
            if (o->active && o->agg == l->agg && o->pc == l->pc &&
                (o->pstatus == PKLS_ACTIVE || o->pstatus == PKLS_FALLBACK)) {
                covered = 1; break;
            }
        }
        if (!covered) l->pstatus = PKLS_FALLBACK;
    }
    /* passe 3 : eng_out dédupliqué par (pc, endpoint) */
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
            eng_out[oi].kinds |= pkm_agg_kinds(m, l->agg);
        }
    }

    /* endpoints non référencés par une liaison → désactivés : il ne doit
     * exister aucune route invisible */
    for (int pi = 0; pi < router.pc_count; pi++)
        for (int e = 0; e < router.pc[pi].ep_count; e++)
            router.pc[pi].ep[e].enabled = ep_used[pi][e] ? 1 : 0;

    /* entrées evdev → agrégateurs : un événement n'alimente que les
     * agrégateurs dont la fonction correspondante est une entrée */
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

    /* kinds précédemment émis qui ne le sont plus → neutralisation, pour
     * ne laisser aucune touche collée sur un chemin fermé */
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

    /* état tenu en attente de routage (état EVIOCGKEY semé au grab) :
     * injection différée une fois eng_in_agg rempli */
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

    /* resynchronisation uniquement si la topologie des sorties a changé :
     * un endpoint nouvellement alimenté reçoit l'état courant complet au
     * prochain flush, sans spammer les recompilations sans effet */
    bool changed = prev_out_count != eng_out_count ||
                   memcmp(prev_out, eng_out,
                          (size_t)eng_out_count * sizeof(eng_out[0])) != 0;
    if (changed) {
        for (int a = 0; a < PKM_MAX_AGGS; a++) {
            agg_st[a].d_kbd = true;
            agg_st[a].d_cons = true;
            agg_st[a].d_mouse = true;
        }
    }
}

/* fusion des états de tous les agrégateurs alimentant un endpoint, puis
 * émission — appelée par engine_flush_kind pour chaque kind sale */
static void engine_flush_kind(int kind) {
    if (!eng_valid) return;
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
        backend_emit(o->pc, o->ep, uart_msg, udp_type, payload,
                     kind == PKFN_KEYBOARD ? PKD_KBD_REPORT_LEN :
                     kind == PKFN_MOUSE ? 4 : 2);
        eng_emitted[o->pc][o->ep == -2 ? 0 : o->ep + 1] |= (uint8_t)(1u << kind);
        if (o->ep == -2) last_hid_send_us = now_us();
    }
    /* consommation des deltas et des drapeaux sales par agrégateur */
    for (int a = 0; a < PKM_MAX_AGGS; a++) {
        struct agg_rt *s = &agg_st[a];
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

/* neutralise tous les endpoints qui ont reçu des rapports — utilisée par
 * release_all() et avant les recompilations destructrices */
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

/* migration : l'ancienne configuration (mode, activepc, routemode,
 * endpoints pc*) est convertie en agrégateur + liaisons explicites,
 * puis sauvegardée — le fichier d'origine est préservé en .bak-0005. */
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
    if (graph_cfg_add_agg("compat", "Routage migré", "hid-composite") < 0) return;
    (void)graph_cfg_add_input("compat", "*");
    for (int pi = 0; pi < router.pc_count; pi++) {
        const struct pkrt_pc *pc = &router.pc[pi];
        /* même portée que l'ancien moteur : single = le pc actif,
         * broadcast = les pc marqués diffusion */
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
    fprintf(stderr, "pkdaemon: configuration legacy migree vers le graphe\n");
    config_save();
}

static void control_handle_command(int fd, char *line) {
    config_trim(line);
    if (!strncmp(line, "STATUS", 6)) {
        static char buf[2048];
        build_status(buf, sizeof(buf));
        control_reply(fd, buf);
    } else if (!strncmp(line, "SETMODE ", 8)) {
        control_reply(fd, "ERR modes supprimes — le graphe pilote le routage (liaison agregateur→transport→pc)\n");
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
        router_sync_mode();     /* udp_enabled peut avoir changé */
        engine_recompile();     /* les cles agg/aggout modifient le graphe */
        config_save();
        control_reply(fd, "OK\n");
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
        /* graphe patchbay complet en json : périphériques (inventaire
         * sysfs + captures evdev), fonctions, transports, pc, liaisons
         * dérivées de l'état effectif du routeur, matrices de cap. */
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
        /* AGGINPUTDEL <agg>|<fn|*> — retire l'entrée; si l'entrée était le
         * wildcard, il est d'abord matérialisé en liste explicite pour
         * que la suppression cible bien cette seule fonction. */
        char buf[PKM_ID_LEN * 2 + 4];
        snprintf(buf, sizeof(buf), "%s", line + 12);
        char *sep = strchr(buf, '|');
        if (!sep) { control_reply(fd, "ERR syntax\n"); return; }
        *sep = 0;
        int ai = graph_cfg_agg_index(buf);
        if (ai < 0) { control_reply(fd, "ERR unknown aggregator\n"); return; }
        /* « * » désigne le wildcard lui-même : suppression directe */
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
                                      pi, atoi(f[4]), reason, sizeof(reason)) : PKL_ERR_BADARG;
        if (rc != PKL_OK && rc != PKL_OK_EXPERIMENTAL) {
            if (!reason[0]) snprintf(reason, sizeof(reason), "aggregator, transport or pc unknown");
            char out[160]; snprintf(out, sizeof(out), "ERR %s : %s\n", pkl_rc_name(rc), reason);
            control_reply(fd, out);
        } else if (graph_cfg_add_output(f[0], f[1], f[2], f[3], atoi(f[4])) < 0) {
            control_reply(fd, "ERR unable to save output\n");
        } else { engine_recompile(); config_save(); control_reply(fd, "OK link routed\n"); }
    } else if (!strncmp(line, "AGGOUTDEL ", 10)) {
        char buf[PKM_ID_LEN * 2 + 32];
        snprintf(buf, sizeof(buf), "%s", line + 10);
        char *a = strchr(buf, '|'), *b = a ? strchr(a + 1, '|') : NULL;
        if (!a || !b) { control_reply(fd, "ERR syntax\n"); return; }
        *a = *b = 0;
        int found = -1;
        for (int i = 0; i < graph_cfg.output_count; i++)
            if (!strcmp(graph_cfg.output[i].agg_id, buf) && !strcmp(graph_cfg.output[i].transport, a + 1) &&
                !strcmp(graph_cfg.output[i].pc_id, b + 1)) { found = i; break; }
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
                                   s3 ? atoi(s3 + 1) : 0, reason, sizeof(reason));
        char out[256];
        snprintf(out, sizeof(out), "rc=%d name=%s reason=%s\n",
                 rc, pkl_rc_name(rc), reason);
        control_reply(fd, out);
    } else if (!strncmp(line, "LINKADD ", 8)) {
        /* LINKADD <src>|<transport>|<pcid>|<target>|<backup> — validation
         * obligatoire via le modèle, puis traduction dans le moteur
         * actuel : endpoint udp/bt activé ou créé, usb-pico = usb_owner. */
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
            control_reply(fd, "ERR les fonctions hid passent par un agregateur (AGGINPUTADD/AGGOUTADD)\n");
            return;
        }
        int rc = pkm_link_validate(&m, dev_idx, -1, tr, pc_idx,
                                   nf > 4 ? atoi(f[4]) : 0, reason, sizeof(reason));
        if (rc != PKL_OK && rc != PKL_OK_EXPERIMENTAL) {
            char out[300];
            snprintf(out, sizeof(out), "ERR %s : %s\n", pkl_rc_name(rc), reason);
            control_reply(fd, out);
            return;
        }
        /* usbip réel : machine à états dédiée — étape E */
        control_reply(fd, "ERR usbip-real pas encore applique (etape E)\n");
    } else if (!strncmp(line, "LINKDEL ", 8)) {
        /* les liaisons hid vivent dans le graphe — la suppression passe
         * par AGGOUTDEL ; seul un export usbip réel aurait ici un sens,
         * et son backend est l'étape E */
        control_reply(fd, "ERR suppression via le graphe (AGGOUTDEL)\n");
    } else if (!strncmp(line, "PCDEL ", 6)) {
        /* neutraliser avant suppression si ce pc recevait du trafic */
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
        /* purge des liaisons + métadonnées du graphe pour ce pc */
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
        /* translater les tables indexées par pc: slots udp et états émis —
         * mêmes décalages que dans le routeur */
        for (int i = removed; i < router.pc_count; i++) {
            memcpy(ep_udp_slot[i], ep_udp_slot[i + 1], sizeof(ep_udp_slot[0]));
            memcpy(eng_emitted[i], eng_emitted[i + 1], sizeof(eng_emitted[0]));
        }
        memset(ep_udp_slot[router.pc_count], 0xff, sizeof(ep_udp_slot[0]));
        memset(eng_emitted[router.pc_count], 0, sizeof(eng_emitted[0]));
        engine_recompile();
        config_save();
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
        /* endpoints, priorites, modes et diffusion sont des propriétés des
         * liaisons du graphe désormais — plus de moteur parallèle */
        control_reply(fd, "ERR obsolete — utilisez les liaisons du patchbay (aggregation-link)\n");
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
    } else if (!strncmp(line, "PCUSB ", 6)) {
        struct pkrt_pc *pc = pkrt_pc_find(&router, line + 6);
        if (!pc) { control_reply(fd, "ERR unknown pc\n"); return; }
        for (int i = 0; i < router.pc_count; i++) router.pc[i].usb_owner = 0;
        pc->usb_owner = 1;
        engine_recompile();
        config_save();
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
        for (int i = 0; i < 9; i++)
            n += snprintf(buf + n, sizeof(buf) - n, "shortcut_pc%d=%s\n", i + 1, sc_pc[i]);
        n += snprintf(buf + n, sizeof(buf) - n, "shortcut_cycle=%s\n", sc_cycle);
        n += snprintf(buf + n, sizeof(buf) - n, "shortcut_btpair=%s\n", sc_btpair);
        n += snprintf(buf + n, sizeof(buf) - n, "shortcuts_enabled=%d\n", shortcut_enabled ? 1 : 0);
        n += snprintf(buf + n, sizeof(buf) - n, ".\n");
        control_reply(fd, buf);
    } else if (!strncmp(line, "RELEASEALL", 10)) {
        /* récupération explicite : libère tous les états hid (touche
         * collée, désynchronisation) — action volontaire de maintenance */
        release_all();
        txbuf_drain();
        control_reply(fd, "OK released\n");
    } else if (!strncmp(line, "RESYNC", 6)) {
        /* repousse l'état hid complet sur tous les endpoints actifs */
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


/* ---------- découverte udp lan ----------
 * le compagnon GTK broadcaste 'PKDISCOVER' sur udp/7213; on répond
 * 'PKZERO|<hostname>' à l'émetteur. trafic uniquement sur sollicitation
 * — pas d'annonce périodique. */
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

/* ---------- main ---------- */

static void on_signal(int sig) {
    (void)sig;
    running = 0;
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
    for (int i = 0; i < PKRT_MAX_PCS; i++)
        for (int e = 0; e < PKRT_MAX_EPS; e++) ep_udp_slot[i][e] = -1;
    config_load(PKD_CONFIG_PATH);
    config_load(PKD_CONFIG_FALLBACK);
    /* migration legacy: sans aucune définition de PC, tout repose sur le
     * pc par défaut usb — comportement strictement identique à pré-0004 */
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

    /* le graphe devient la source de vérité : conversion des anciennes
     * routes (mode/activepc/endpoints) en liaisons explicites si le
     * fichier ne contient pas encore de schema graphe, puis compilation */
    graph_migrate_legacy();
    engine_recompile();
    fprintf(stderr, "engine: %d routes actives, %d agregats, schema=%d\n",
            eng_out_count, graph_cfg.agg_count, graph_cfg.seen_schema ? 1 : 0);

    if (!pico_baud_handshake())
        fprintf(stderr, "warning: pico uart ne repond a aucun debit\n");
    /* ask the Pico for the current host LED state (it stores every output
     * report the usb host pushes). the answer arrives as a regular
     * HID_LED frame and is applied to the physical keyboards, restoring
     * caps/num/scroll correctly after a daemon restart. */
    send_frame(PK_MSG_HID_LED_QUERY, NULL, 0);
    send_frame(PK_MSG_GET_VERSION, NULL, 0);
    send_frame(PK_MSG_GET_STATUS, NULL, 0);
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

    /* sockets des cibles udp configurées au chargement: réception des
     * accusés de réception (les ajouts à chaud s'enregistrent eux-mêmes) */
    for (int i = 0; i < udp_target_count; i++) {
        if (!udp_targets[i].valid) continue;
        ev.events = EPOLLIN;
        ev.data.u32 = (uint32_t)(0x600 + i);
        epoll_ctl(epoll_fd, EPOLL_CTL_ADD, udp_targets[i].fd, &ev);
    }

    pk_rx_parser_init(&parser, on_frame, on_error, NULL);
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
                uart_read_available();
                continue;
            }
            if (tag == 0x400) {
                control_accept();
                continue;
            }
            if (tag == 0x500) {
                hotplug_pump();
                continue;
            }
            if ((tag & 0x300) == 0x300) {
                control_client_io((int)(tag & 0xff));
                continue;
            }
            if ((tag & 0x600) == 0x600) {
                udp_recv_ack((int)(tag & 0xff));
                continue;
            }
            if (tag == 0x700) {
                discovery_pump();
                continue;
            }
            if (tag == 0x800) {
                bt_client_io();
                continue;
            }
            int idx = (int)(tag & 0xff);
            if (idx >= PKD_MAX_INPUTS || inputs[idx].fd < 0) continue;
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
                bool is_mouse = inputs[idx].is_mouse;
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
                    } else if (iev[e].type == EV_KEY) {
                        uint64_t t0 = now_us();
                        if (is_mouse) mouse_button_event(idx, (uint16_t)iev[e].code, iev[e].value);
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
        }
        /* télémétrie pico (carte web « pont usb »): statut léger toutes
         * les 5 s — l'uart est partagé avec le chemin hid, cadence basse */
        {
            static uint64_t last_pico_status_ms;
            uint64_t now_ms_q = route_now_ms();
            if (now_ms_q - last_pico_status_ms > 5000) {
                last_pico_status_ms = now_ms_q;
                send_frame(PK_MSG_GET_STATUS, NULL, 0);
            }
        }
        udp_health_evaluate();
        backend_health_enforce();
        /* une transition de santé (usb, endpoint udp/bt) change la
         * projection : recompilation pour activer les replis */
        {
            static uint8_t health_sig[PKRT_MAX_PCS * PKRT_MAX_EPS + 2];
            uint8_t sig[sizeof(health_sig)];
            int n = 0;
            sig[n++] = wired_healthy ? 1 : 0;
            sig[n++] = bt_host_connected ? 1 : 0;
            for (int pi = 0; pi < router.pc_count; pi++)
                for (int e = 0; e < router.pc[pi].ep_count; e++) {
                    sig[n++] = router.pc[pi].ep_healthy[e];
                    sig[n++] = router.pc[pi].ep_proof[e];
                }
            if (memcmp(sig, health_sig, sizeof(sig))) {
                memcpy(health_sig, sig, sizeof(sig));
                engine_recompile();
            }
        }
        bt_client_connect();   /* no-op si connecté ou tentative récente */
        /* keyboards that never emit the Pause release event would otherwise
         * leave the modifier latched forever: expire it after 2s of silence.
         * Repeat events keep it alive while genuinely held on sane hardware. */
        if (pause_held && now_us() - pause_last_event_us > 2000000ull) {
            pause_held = false;
        }
        flush_reports();
        txbuf_drain();

        /* cause 3 incident-0001: le pico redémarre à 115200 sans prévenir.
         * aucune trame reçue depuis 10s → renégociation complète du débit. */
        static uint64_t last_resync_ms;
        if (route_now_ms() - last_uart_rx_ms > 10000 &&
            route_now_ms() - last_resync_ms > 15000) {
            last_resync_ms = route_now_ms();
            fprintf(stderr, "uart silencieux depuis 10s, renégociation du débit\n");
            pico_baud_handshake();
            /* le pico a pu redémarrer ou perdre l'état hid : repousser
             * l'état complet (les rapports sont idempotents) */
            engine_sync();
            txbuf_drain();
        }
    }

    release_all();
    /* restore the link baud so diagnostic tools find the Pico at 115200
     * even though the daemon negotiated a faster rate */
    if (baud_cfg != 115200) {
        uint8_t payload[4];
        pk_put_u32le(payload, 115200u);
        send_frame(PK_MSG_SET_BAUD, payload, 4);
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
    return 0;
}
