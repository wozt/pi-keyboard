/* pk_wifi — voir pk_wifi.h pour l'architecture.
 *
 * contraintes respectées:
 * - core0 ne touche jamais lwIP/cyw43 (bloquants) — uniquement l'anneau
 * - pas d'allocation dynamique dans le chemin de données
 * - le mot de passe wi-fi n'est jamais ressorti ni journalisé
 */
#include "pk_wifi.h"

#include <string.h>
#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"
#include "cyw43.h"
#include "pico/flash.h"
#include "pico/bootrom.h"
#include "hardware/flash.h"
#include "hardware/sync.h"
#include "pico/unique_id.h"
#include "pk_protocol.h"

/* pas de lwIP: lwip_nosys_init tuait core1 sur le matériel réel (panic).
 * le clavier n'a besoin que d'udp tx — trame ethernet/ipv4/udp construite
 * à la main, mac de destination broadcast (l'ip de destination reste celle
 * configurée: seule la pile du zero cible l'accepte, sans arp).
 * cyw43_ll_send_ethernet référence pbuf_copy_partial même sans lwip; le
 * chemin is_pbuf=true n'est jamais emprunté — stub de liaison uniquement. */
uint16_t pbuf_copy_partial(const void *b, void *d, uint16_t l, uint16_t o) {
    (void)b; (void)d; (void)l; (void)o;
    return 0;
}

/* ---------- persistance flash ----------
 * secteur dédié dans l'espace de stockage rom, sous le boot control
 * (0x3f0000). une écriture par changement de config + une par boot
 * (génération) — l'usure est négligeable. */
#define PK_WIFI_CFG_OFFSET 0x003e0000u
#define PK_WIFI_CFG_MAGIC 0x50574649u  /* 'PWFI' */
#define PK_WIFI_CFG_VERSION 1u
#define CFG_RUNTIME_ADDR (XIP_BASE + PK_WIFI_CFG_OFFSET)

/* ---------- état partagé inter-cores ----------
 * core0 écrit la config reçue par uart; core1 l'applique au réseau.
 * revision croissante + dmb pour la cohérence. */
static volatile pk_wifi_config_t cfg_shared;
static volatile uint32_t cfg_revision;      /* incrémenté par core0 */
static uint32_t applied_revision;
static volatile bool persist_requested;     /* core1 demande, core0 écrit */
static volatile bool persist_generation;    /* écriture génération boot */

static volatile uint8_t state_shared = PK_WIFI_OFF;
static volatile uint32_t st_tx, st_drop_ring, st_drop_link, st_err, st_reconnects;
static volatile int8_t st_rssi;
static volatile int8_t st_link;
static volatile uint8_t st_core1_ok;
static volatile int16_t st_init_rc = 0x7fff;  /* 0x7fff: cyw43_arch_init jamais revenu */

void pk_wifi_note_init(int rc) { st_init_rc = (int16_t)rc; }
static volatile uint8_t st_ip[4];

/* ---------- client dhcp minimal ----------
 * pas de lwip: bootp/udp construit à la main. la réception passe par le
 * hook weak cyw43_cb_process_ethernet — appelé sous cyw43_poll, sur
 * core1, verrou cyw43 déjà tenu. drapeau broadcast posé dans la requête:
 * l'offre revient en broadcast — ni arp ni mac serveur nécessaires. */
enum { DHCP_IDLE, DHCP_DISCOVERING, DHCP_REQUESTING, DHCP_BOUND };
static volatile uint8_t dhcp_state;
static uint32_t dhcp_xid;
static uint32_t dhcp_retry_at;
static uint8_t dhcp_offered_ip[4];
static uint8_t dhcp_server_ip[4];

/* remplacement des stubs « no ethernet » du driver (weak, panic()) —
 * sans ces surcharges le driver panic au premier événement de lien et
 * fige core1. l2_up est posé par set_link_up (fin d'association+wpa). */
static volatile bool l2_up;

void cyw43_cb_tcpip_init(cyw43_t *self, int itf) { (void)self; (void)itf; }
void cyw43_cb_tcpip_deinit(cyw43_t *self, int itf) { (void)self; (void)itf; }
void cyw43_cb_tcpip_set_link_up(cyw43_t *self, int itf) {
    (void)self;
    if (itf == CYW43_ITF_STA) l2_up = true;
}
void cyw43_cb_tcpip_set_link_down(cyw43_t *self, int itf) {
    (void)self;
    if (itf == CYW43_ITF_STA) l2_up = false;
}
int cyw43_tcpip_link_status(cyw43_t *self, int itf) {
    if (itf != CYW43_ITF_STA) return CYW43_LINK_DOWN;
    if (l2_up) {
        /* lien l2 établi — up seulement avec une adresse ip */
        return (st_ip[0] | st_ip[1] | st_ip[2] | st_ip[3])
               ? CYW43_LINK_UP : CYW43_LINK_NOIP;
    }
    return cyw43_wifi_link_status(self, itf);
}

/* ---------- anneau spsc core0 -> core1 ----------
 * un seul producteur, un seul consommateur: head écrit par core0,
 * tail par core1. pas de verrou — indices monotones modulo capacité
 * (puissance de deux) et barrières mémoire. */
typedef struct {
    uint8_t len;
    uint8_t dest;   /* index dans cfg_shared.dests — destinataire unique */
    uint8_t data[PK_WIFI_RING_PAYLOAD];
} ring_slot_t;

static ring_slot_t ring[PK_WIFI_RING_CAP];
static volatile uint32_t ring_head;   /* prochain slot à écrire (core0) */
static volatile uint32_t ring_tail;   /* prochain slot à lire (core1) */

/* identification d'émetteur udp v2 — dérivée de l'id unique de la carte,
 * distincte de celle du zero par construction */
static uint32_t emitter_id;
static volatile uint16_t udp_seq;

#define PKR_MAGIC_V2 0x32304b50u  /* 'PK02' LE — format partagé pkrecv */

/* ---------- api core0 ---------- */

bool pk_wifi_active(void) {
    return cfg_shared.enabled && state_shared == PK_WIFI_UP;
}

bool pk_wifi_emit(const uint8_t *datagram, size_t len) {
    /* non utilisé directement — voir pk_wifi_emit_report qui porte le slot */
    (void)datagram; (void)len;
    return false;
}

static bool ring_push(uint8_t dest, const uint8_t *datagram, size_t len) {
    if (!cfg_shared.enabled || len > PK_WIFI_RING_PAYLOAD) return false;
    if (dest >= PK_WIFI_MAX_DESTS) return false;
    uint32_t head = ring_head;
    uint32_t tail = ring_tail;
    if (head - tail >= PK_WIFI_RING_CAP) {
        st_drop_ring++;
        return false;
    }
    ring_slot_t *slot = &ring[head & (PK_WIFI_RING_CAP - 1u)];
    slot->len = (uint8_t)len;
    slot->dest = dest;
    memcpy(slot->data, datagram, len);
    __dmb();
    ring_head = head + 1u;
    return true;
}

/* paquetise un rapport hid en datagramme udp v2 et le pousse.
 * appelé par core0 dans le chemin hid — quelques dizaines de cycles. */
void pk_wifi_emit_report(uint8_t type, uint8_t dest_slot, const uint8_t *payload, size_t len) {
    if (!pk_wifi_active()) return;
    if (len + 15u > PK_WIFI_RING_PAYLOAD) return;
    uint8_t pkt[PK_WIFI_RING_PAYLOAD];
    pkt[0] = 0x50; pkt[1] = 0x4b; pkt[2] = 0x30; pkt[3] = 0x32;  /* 'PK02' */
    pkt[4] = type;
    uint16_t s = ++udp_seq;
    pkt[5] = (uint8_t)s;
    pkt[6] = (uint8_t)(s >> 8);
    pk_put_u32le(pkt + 7, emitter_id);
    pk_put_u32le(pkt + 11, cfg_shared.generation);
    memcpy(pkt + 15, payload, len);
    ring_push(dest_slot, pkt, len + 15u);
}

void pk_wifi_get_status(pk_wifi_status_t *out) {
    memset(out, 0, sizeof(*out));
    out->state = state_shared;
    out->tx_packets = st_tx;
    out->tx_dropped_ring = st_drop_ring;
    out->tx_dropped_link = st_drop_link;
    out->tx_errors = st_err;
    out->reconnects = st_reconnects;
    out->rssi = st_rssi;
    out->link = st_link;
    out->core1_ok = st_core1_ok;
    out->init_rc = st_init_rc;
    out->enabled = cfg_shared.enabled;
    out->has_ssid = cfg_shared.ssid[0] ? 1u : 0u;
    memcpy(out->ip, (const void *)st_ip, 4);
    out->generation = cfg_shared.generation;
    out->uptime_ms = to_ms_since_boot(get_absolute_time());
}

/* serialisation config — crc inclus, mot de passe jamais exposé ailleurs */
static void cfg_serialize(const pk_wifi_config_t *cfg, uint8_t out[256]) {
    memset(out, 0, 256);
    pk_put_u32le(out, PK_WIFI_CFG_MAGIC);
    pk_put_u32le(out + 4, PK_WIFI_CFG_VERSION);
    memcpy(out + 8, cfg, sizeof(pk_wifi_config_t) <= 240 ? sizeof(pk_wifi_config_t) : 240);
    uint32_t crc = pk_crc32(out, 252);
    pk_put_u32le(out + 252, crc);
}

static bool cfg_deserialize(pk_wifi_config_t *cfg) {
    uint8_t data[256];
    memcpy(data, (const void *)CFG_RUNTIME_ADDR, sizeof(data));
    if (pk_get_u32le(data) != PK_WIFI_CFG_MAGIC) return false;
    if (pk_get_u32le(data + 4) != PK_WIFI_CFG_VERSION) return false;
    if (pk_crc32(data, 252) != pk_get_u32le(data + 252)) return false;
    memcpy(cfg, data + 8, sizeof(pk_wifi_config_t) <= 240 ? sizeof(pk_wifi_config_t) : 240);
    return true;
}


/* initialisation boot sur core0 — charge la configuration et fait avancer
 * la génération monotone. appelée AVANT multicore_launch_core1: la
 * persistance utilise l'écriture directe, jamais le lockout. */
void pk_wifi_boot_init(void) {
    /* génération en ram uniquement — aucune écriture flash en dehors du
     * chemin de validation boot eprouvé. la monotonie inter-reboot est
     * perdue, mais une session redémarre de toute façon à zéro côté
     * pkrecv; ce qui compte est la monotonie pendant l'uptime. */
    memset((void *)&cfg_shared, 0, sizeof(pk_wifi_config_t));
    cfg_shared.generation = 0;   /* 0 = non attribuée: le zero resynchronise */
    __dmb();
    cfg_revision = 1;
    applied_revision = 0;
}

/* application + persistance — la génération est une propriété interne,
 * préservée quelle que soit la modification demandée. le flash n'est
 * réécrit que si la configuration change réellement: le daemon pousse
 * sa config à chacun de ses démarrages et l'usure serait inutile. */
static void cfg_apply_persist(const pk_wifi_config_t *cfg) {
    /* pas de persistance flash à chaud: le lockout multicore exigé par
     * flash_safe_execute s'est révélé structurellement incompatible avec
     * le cyw43 sur core1 — échecs déterministes et wedges core0 observés
     * sur matériel réel. le daemon repousse toute la configuration à
     * chacun de ses démarrages: la persistance n'apportait rien. */
    pk_wifi_config_t merged;
    memcpy(&merged, cfg, sizeof(merged));
    merged.generation = cfg_shared.generation;
    memcpy((void *)&cfg_shared, &merged, sizeof(pk_wifi_config_t));
    __dmb();
    cfg_revision++;
}

void pk_wifi_set_config(const pk_wifi_config_t *cfg) {
    /* le message de config ne couvre pas enabled/destinations: préservés */
    pk_wifi_config_t merged;
    memcpy(&merged, cfg, sizeof(merged));
    merged.enabled = cfg_shared.enabled;
    memcpy(merged.dests, (const void *)cfg_shared.dests, sizeof(merged.dests));
    merged.dests_enabled = cfg_shared.dests_enabled;
    cfg_apply_persist(&merged);
}

void pk_wifi_set_dests(const uint8_t *flat, size_t n) {
    pk_wifi_config_t cfg;
    memcpy(&cfg, (const void *)&cfg_shared, sizeof(cfg));
    memset(cfg.dests, 0, sizeof(cfg.dests));
    size_t count = n / 6u;
    if (count > PK_WIFI_MAX_DESTS) count = PK_WIFI_MAX_DESTS;
    for (size_t i = 0; i < count; i++) {
        memcpy(cfg.dests[i].ip, flat + i * 6u, 4);
        cfg.dests[i].port = (uint16_t)(flat[i * 6u + 4] | (flat[i * 6u + 5] << 8));
    }
    cfg.dests_enabled = count > 0 ? 1u : 0u;
    cfg_apply_persist(&cfg);
}

/* génération attribuée par le zero (compteur persistant côté daemon):
 * strictement croissante d'un reboot du pico à l'autre, sans aucune
 * écriture flash ici. appelé et lu sur core0 uniquement. */
void pk_wifi_set_generation(uint32_t generation) {
    if (!generation) return;
    cfg_shared.generation = generation;
    __dmb();
}

void pk_wifi_set_enabled(bool on) {
#if !PK_WIFI_ENABLE
    (void)on;
    return;   /* 0004-D dead end — radio coupée au compile-time */
#endif
    pk_wifi_config_t cfg;
    memcpy(&cfg, (const void *)&cfg_shared, sizeof(cfg));
    if ((bool)cfg.enabled == on) return;
    cfg.enabled = on ? 1u : 0u;
    cfg_apply_persist(&cfg);
}

/* ---------- côté core1 ---------- */

static uint8_t sta_mac[6];
static bool connect_pending;
static uint32_t link_down_since;

/* extraction de l'id de carte pour l'identité d'émetteur */
static void init_emitter_id(void) {
    pico_unique_board_id_t id;
    pico_get_unique_board_id(&id);
    /* empreinte simple et stable — collision sans importance, l'unicité
     * ne sert qu'à distinguer les émetteurs d'un même lan */
    uint32_t h = 0x50494b31u;
    for (int i = 0; i < 8; i++) h = h * 33u ^ id.id[i];
    emitter_id = h;
}

void pk_wifi_core1_init(void) {
    /* la configuration et la génération sont chargées sur core0 au boot
     * (pk_wifi_boot_init) — ici uniquement le mode station + la mac,
     * protégés par le verrou cyw43 (arch threadsafe_background) */
    init_emitter_id();
    /* mode station obligatoire avant toute connexion; économie d'énergie
     * désactivée: le mode pm2 par défaut ajoute jusqu'à ~200 ms de latence
     * en réception/émission — inacceptable pour un clavier (alimenté usb) */
    cyw43_arch_lwip_begin();
    cyw43_arch_enable_sta_mode();
    cyw43_wifi_pm(&cyw43_state, CYW43_NONE_PM);
    cyw43_wifi_get_mac(&cyw43_state, CYW43_ITF_STA, sta_mac);
    cyw43_arch_lwip_end();
    st_core1_ok = 1;
}

/* configuration réseau effective — appliquée sur core1 uniquement */
static void apply_network_config(const pk_wifi_config_t *cfg) {
    if (!cfg->enabled || !cfg->ssid[0]) {
        if (state_shared != PK_WIFI_OFF) {
            cyw43_arch_lwip_begin();
            cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
            cyw43_arch_lwip_end();
        }
        state_shared = PK_WIFI_OFF;
        return;
    }
    /* adresse ip source: 0.0.0.0 tant que le lien/dhcp n'a pas livré
     * d'adresse (statique posée sur transition up, dhcp dans dhcp_discover) */
    memset((void *)st_ip, 0, 4);
    dhcp_state = DHCP_IDLE;
    state_shared = PK_WIFI_CONNECTING;
    connect_pending = true;
    cyw43_arch_lwip_begin();
    int rc = cyw43_arch_wifi_connect_async((const char *)cfg->ssid,
                                           (const char *)cfg->pass,
                                           CYW43_AUTH_WPA2_AES_PSK);
    cyw43_arch_lwip_end();
    if (rc != 0) {
        /* échec immédiat: nouvelle tentative temporisée, jamais d'état figé */
        st_err++;
        state_shared = PK_WIFI_DOWN;
        connect_pending = false;
        link_down_since = to_ms_since_boot(get_absolute_time());
    }
}

/* trame ethernet/ipv4/udp construite à la main — mac de destination
 * broadcast (l'ip de destination reste celle configurée). checksum ip
 * logiciel; checksum udp = 0 (légal en ipv4). le verrou cyw43 doit être
 * tenu par l'appelant. */
static int tx_udp(const uint8_t src_ip4[4], const uint8_t dst_ip4[4],
                  uint16_t sport, uint16_t dport,
                  const uint8_t *payload, uint16_t plen) {
    uint8_t frame[14 + 20 + 8 + 320];
    if (plen > 320) return -1;
    memset(frame, 0xff, 6);                  /* dst mac broadcast */
    memcpy(frame + 6, sta_mac, 6);           /* src mac */
    frame[12] = 0x08; frame[13] = 0x00;      /* ipv4 */
    uint8_t *ip = frame + 14;
    ip[0] = 0x45;                            /* v4, ihl 20 */
    ip[1] = 0;
    uint16_t tot = (uint16_t)(20 + 8 + plen);
    ip[2] = tot >> 8; ip[3] = tot & 0xff;
    ip[4] = 0; ip[5] = 0;                    /* id */
    ip[6] = 0x40; ip[7] = 0;                 /* DF, frag 0 */
    ip[8] = 64; ip[9] = 17;                  /* ttl, udp */
    ip[10] = 0; ip[11] = 0;
    memcpy(ip + 12, src_ip4, 4);
    memcpy(ip + 16, dst_ip4, 4);
    uint32_t acc = 0;
    for (int w = 0; w < 10; w++) acc += (ip[w * 2] << 8) | ip[w * 2 + 1];
    while (acc >> 16) acc = (acc & 0xffffu) + (acc >> 16);
    uint16_t cks = (uint16_t)~acc;
    ip[10] = cks >> 8; ip[11] = cks & 0xff;
    uint8_t *udp = ip + 20;
    udp[0] = sport >> 8; udp[1] = sport & 0xff;
    udp[2] = dport >> 8; udp[3] = dport & 0xff;
    uint16_t ulen = (uint16_t)(8 + plen);
    udp[4] = ulen >> 8; udp[5] = ulen & 0xff;
    udp[6] = 0; udp[7] = 0;                  /* checksum udp 0 = légal v4 */
    memcpy(udp + 8, payload, plen);
    return cyw43_send_ethernet(&cyw43_state, CYW43_ITF_STA,
                               14 + tot, frame, false);
}

/* ---------- dhcp (bootp minimal) ----------
 * discover/request en broadcast ip+mac, flag broadcast posé — l'offre
 * revient en broadcast, pas d'arp nécessaire. appelé sous verrou cyw43. */
static void dhcp_send(uint8_t msg_type) {
    uint8_t b[300];
    memset(b, 0, sizeof(b));
    b[0] = 1; b[1] = 1; b[2] = 6;            /* request, ethernet, hlen 6 */
    memcpy(b + 4, &dhcp_xid, 4);
    b[10] = 0x80;                            /* flag broadcast */
    memcpy(b + 28, sta_mac, 6);              /* chaddr */
    b[236] = 0x63; b[237] = 0x82;            /* magic cookie */
    b[238] = 0x53; b[239] = 0x63;
    uint8_t *o = b + 240;
    *o++ = 53; *o++ = 1; *o++ = msg_type;
    *o++ = 55; *o++ = 4; *o++ = 1; *o++ = 3; *o++ = 6; *o++ = 51;
    if (msg_type == 3) {                     /* request: ip + serveur */
        *o++ = 50; *o++ = 4; memcpy(o, dhcp_offered_ip, 4); o += 4;
        *o++ = 54; *o++ = 4; memcpy(o, dhcp_server_ip, 4); o += 4;
    }
    *o++ = 255;
    static const uint8_t zero[4] = {0, 0, 0, 0};
    static const uint8_t bcast[4] = {255, 255, 255, 255};
    tx_udp(zero, bcast, 68, 67, b, (uint16_t)(o - b));
}

static void dhcp_discover(void) {
    dhcp_xid = emitter_id ^ to_ms_since_boot(get_absolute_time());
    dhcp_state = DHCP_DISCOVERING;
    dhcp_send(1);
    dhcp_retry_at = to_ms_since_boot(get_absolute_time());
}

/* réception ethernet — hook weak du driver, appelé sous cyw43_poll sur
 * core1 (verrou déjà tenu, les appels cyw43 internes sont permis). */
void cyw43_cb_process_ethernet(void *cb_data, int itf, size_t len,
                               const uint8_t *buf) {
    (void)cb_data;
    if (itf != CYW43_ITF_STA || dhcp_state == DHCP_IDLE) return;
    if (len < 14 + 20 + 8 + 240) return;
    if (buf[12] != 0x08 || buf[13] != 0x00) return;      /* ipv4 */
    const uint8_t *ip = buf + 14;
    uint8_t ihl = (uint8_t)((ip[0] & 0x0f) * 4);
    if (ihl < 20 || ip[9] != 17) return;
    if (len < 14 + ihl + 8 + 240) return;
    const uint8_t *udp = ip + ihl;
    if (udp[0] != 0 || udp[1] != 67 || udp[2] != 0 || udp[3] != 68) return;
    const uint8_t *bp = udp + 8;
    if (bp[0] != 2 || bp[1] != 1 || bp[2] != 6) return; /* reply, eth */
    if (memcmp(bp + 4, &dhcp_xid, 4) != 0) return;
    if (memcmp(bp + 28, sta_mac, 6) != 0) return;
    if (bp[236] != 0x63 || bp[237] != 0x82 ||
        bp[238] != 0x53 || bp[239] != 0x63) return;
    uint8_t mtype = 0;
    uint8_t srv[4] = {0, 0, 0, 0};
    size_t oend = len - (size_t)(bp - buf);
    for (size_t i = 240; i + 2 <= oend;) {
        uint8_t tag = bp[i];
        if (tag == 255) break;
        if (tag == 0) { i++; continue; }
        uint8_t olen = bp[i + 1];
        if (i + 2 + olen > oend) break;
        if (tag == 53 && olen >= 1) mtype = bp[i + 2];
        else if (tag == 54 && olen >= 4) memcpy(srv, bp + i + 2, 4);
        i += 2 + olen;
    }
    if (mtype == 2 && dhcp_state == DHCP_DISCOVERING) {       /* OFFER */
        memcpy(dhcp_offered_ip, bp + 16, 4);
        memcpy(dhcp_server_ip, srv, 4);
        dhcp_state = DHCP_REQUESTING;
        dhcp_send(3);
        dhcp_retry_at = to_ms_since_boot(get_absolute_time());
    } else if (mtype == 5 && dhcp_state == DHCP_REQUESTING) { /* ACK */
        memcpy((void *)st_ip, bp + 16, 4);
        dhcp_state = DHCP_BOUND;
    } else if (mtype == 6) {                                  /* NAK */
        dhcp_state = DHCP_DISCOVERING;
    }
}

void pk_wifi_core1_poll(void) {
    /* applique toute config nouvelle — revision croissante publiée par core0 */
    uint32_t rev = cfg_revision;
    if (rev != applied_revision) {
        __dmb();
        pk_wifi_config_t cfg;
        memcpy(&cfg, (const void *)&cfg_shared, sizeof(cfg));
        applied_revision = rev;
        apply_network_config(&cfg);
    }

    if (!cfg_shared.enabled) {
        state_shared = PK_WIFI_OFF;
        return;
    }

    /* pompage manuel des événements cyw43 — sous threadsafe_background le
     * worker irq ne tourne pas sur core1 (observé: join figé en
     * connecting); cyw43_poll traite les événements asynchrones (fin
     * d'association, trames reçues -> cyw43_cb_process_ethernet) */
    cyw43_arch_lwip_begin();
    if (cyw43_poll) cyw43_poll();
    int link = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
    cyw43_arch_lwip_end();
    st_link = (int8_t)link;
    if (link == CYW43_LINK_UP || link == CYW43_LINK_NOIP) {
        /* front montant du lien l2 → obtention d'adresse (statique ou dhcp) */
        if (l2_up && dhcp_state == DHCP_IDLE) {
            if (cfg_shared.use_static) {
                memcpy((void *)st_ip, (const void *)cfg_shared.static_ip, 4);
                dhcp_state = DHCP_BOUND;
            } else {
                cyw43_arch_lwip_begin();
                dhcp_discover();
                cyw43_arch_lwip_end();
            }
        }
        if (link == CYW43_LINK_UP) {
            if (state_shared != PK_WIFI_UP) {
                state_shared = PK_WIFI_UP;
                if (!connect_pending) st_reconnects++;
                connect_pending = false;
            }
            cyw43_arch_lwip_begin();
            int32_t rssi = 0;
            cyw43_wifi_get_rssi(&cyw43_state, &rssi);
            cyw43_arch_lwip_end();
            st_rssi = (int8_t)rssi;
        }
        /* relance dhcp — le serveur peut ignorer la première requête */
        uint32_t now = to_ms_since_boot(get_absolute_time());
        if (dhcp_state == DHCP_DISCOVERING || dhcp_state == DHCP_REQUESTING) {
            if (now - dhcp_retry_at > 3000u) {
                cyw43_arch_lwip_begin();
                if (dhcp_state == DHCP_DISCOVERING) dhcp_send(1);
                else dhcp_send(3);
                dhcp_retry_at = now;
                cyw43_arch_lwip_end();
            }
        }
    } else if (link == CYW43_LINK_FAIL || link == CYW43_LINK_NONET || link == CYW43_LINK_BADAUTH) {
        if (state_shared == PK_WIFI_UP || connect_pending) {
            /* nouvelle tentative — délai géré par le comptage de polls */
            state_shared = PK_WIFI_DOWN;
            connect_pending = false;
            link_down_since = to_ms_since_boot(get_absolute_time());
            dhcp_state = DHCP_IDLE;
            memset((void *)st_ip, 0, 4);
        }
    } else if (link == CYW43_LINK_DOWN && state_shared == PK_WIFI_UP) {
        state_shared = PK_WIFI_DOWN;
        link_down_since = to_ms_since_boot(get_absolute_time());
        dhcp_state = DHCP_IDLE;
        memset((void *)st_ip, 0, 4);
    }

    /* reconnexion temporisée — 5s après la perte */
    if (state_shared == PK_WIFI_DOWN && !connect_pending) {
        uint32_t now = to_ms_since_boot(get_absolute_time());
        if (now - link_down_since > 5000u) {
            state_shared = PK_WIFI_CONNECTING;
            connect_pending = true;
            cyw43_arch_lwip_begin();
            int cr = cyw43_arch_wifi_connect_async((const char *)cfg_shared.ssid,
                                              (const char *)cfg_shared.pass,
                                              CYW43_AUTH_WPA2_AES_PSK);
            cyw43_arch_lwip_end();
            if (cr != 0) {
                st_err++;
                state_shared = PK_WIFI_DOWN;
                connect_pending = false;
                link_down_since = now;
            }
        }
    }

    /* vidange de l'anneau — jamais plus que le contenu présent.
     * trame envoyée via tx_udp (ethernet/ipv4/udp à la main); l'anneau
     * n'est vidé qu'une fois une ip obtenue (dhcp bound ou statique) */
    if (state_shared == PK_WIFI_UP &&
        (st_ip[0] | st_ip[1] | st_ip[2] | st_ip[3])) {
        for (;;) {
            uint32_t tail = ring_tail;
            __dmb();
            if (tail == ring_head) break;
            ring_slot_t slot;
            memcpy(&slot, &ring[tail & (PK_WIFI_RING_CAP - 1u)], sizeof(ring_slot_t));
            ring_tail = tail + 1u;

            /* destinataire unique désigné par le zero — jamais de duplication */
            uint8_t d = slot.dest;
            if (d < PK_WIFI_MAX_DESTS && cfg_shared.dests[d].port) {
                cyw43_arch_lwip_begin();
                int err = tx_udp((const uint8_t *)st_ip,
                                 (const uint8_t *)cfg_shared.dests[d].ip,
                                 48255, cfg_shared.dests[d].port,
                                 slot.data, slot.len);
                cyw43_arch_lwip_end();
                if (err == 0) st_tx++;
                else st_err++;
            }
        }
    } else {
        /* lien absent: l'anneau continue d'absorber sans bloquer core0;
         * on le vide pour éviter les rafales obsolètes au retour du lien */
        uint32_t head = ring_head;
        if (ring_tail != head) {
            st_drop_link += head - ring_tail;
            ring_tail = head;
        }
    }
}
