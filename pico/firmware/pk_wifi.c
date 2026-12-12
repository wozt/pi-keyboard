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
#include "pico/flash.h"
#include "pico/bootrom.h"
#include "hardware/flash.h"
#include "hardware/sync.h"
#include "pico/unique_id.h"
#include "lwip/udp.h"
#include "lwip/ip_addr.h"
#include "lwip/netif.h"
#include "lwip/dhcp.h"
#include "pk_protocol.h"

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
static volatile bool persist_requested;     /* core1 demande, core0 écrit */
static volatile bool persist_generation;    /* écriture génération boot */

static volatile uint8_t state_shared = PK_WIFI_OFF;
static volatile uint32_t st_tx, st_drop_ring, st_drop_link, st_err, st_reconnects;
static volatile int8_t st_rssi;
static volatile uint8_t st_ip[4];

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

/* écriture flash — toujours via flash_safe_execute depuis core0
 * (les deux cœurs sont suspendus pendant l'effacement/écriture) */
static volatile bool flash_write_ok;
static uint8_t flash_buf[256];

static int cfg_flash_op(uint32_t op, uintptr_t addr, uint32_t size, uint8_t *buf) {
    /* calqué sur pk_boot_control — api rom éprouvée du projet */
    cflash_flags_t flags = {
        .flags = (op << CFLASH_OP_LSB) |
                 (CFLASH_SECLEVEL_VALUE_SECURE << CFLASH_SECLEVEL_LSB) |
                 (CFLASH_ASPACE_VALUE_STORAGE << CFLASH_ASPACE_LSB)
    };
    return rom_flash_op(flags, addr, size, buf);
}

static void flash_write_trampoline(void *param) {
    (void)param;
    uintptr_t addr = CFG_RUNTIME_ADDR;
    flash_write_ok = cfg_flash_op(CFLASH_OP_VALUE_ERASE, addr, 4096, NULL) == 0 &&
                     cfg_flash_op(CFLASH_OP_VALUE_PROGRAM, addr, 256, flash_buf) == 0;
}

static bool cfg_persist(const pk_wifi_config_t *cfg) {
    cfg_serialize(cfg, flash_buf);
    flash_write_ok = false;
    int rc = flash_safe_execute(flash_write_trampoline, NULL, 1000);
    return rc == 0 && flash_write_ok;
}

/* application + persistance — la génération est une propriété interne,
 * préservée quelle que soit la modification demandée. le flash n'est
 * réécrit que si la configuration change réellement: le daemon pousse
 * sa config à chacun de ses démarrages et l'usure serait inutile. */
static void cfg_apply_persist(const pk_wifi_config_t *cfg) {
    pk_wifi_config_t merged;
    memcpy(&merged, cfg, sizeof(merged));
    merged.generation = cfg_shared.generation;
    bool changed = memcmp(&merged, (const void *)&cfg_shared, sizeof(merged)) != 0;
    memcpy((void *)&cfg_shared, &merged, sizeof(pk_wifi_config_t));
    __dmb();
    cfg_revision++;
    if (changed) cfg_persist(&merged);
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

void pk_wifi_set_enabled(bool on) {
    pk_wifi_config_t cfg;
    memcpy(&cfg, (const void *)&cfg_shared, sizeof(cfg));
    if ((bool)cfg.enabled == on) return;
    cfg.enabled = on ? 1u : 0u;
    cfg_apply_persist(&cfg);
}

/* ---------- côté core1 ---------- */

static struct udp_pcb *pcb;
static uint32_t applied_revision;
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
    init_emitter_id();

    pk_wifi_config_t stored;
    if (cfg_deserialize(&stored)) {
        /* génération strictement monotone — persistée à chaque boot */
        stored.generation++;
        memcpy((void *)&cfg_shared, &stored, sizeof(stored));
        cfg_persist(&stored);   /* core1 au boot: flash safe execute ok ici */
    } else {
        memset((void *)&cfg_shared, 0, sizeof(pk_wifi_config_t));
        cfg_shared.generation = 1;
    }
    __dmb();
    cfg_revision = 1;
    applied_revision = 0;

    pcb = udp_new();
    if (!pcb) {
        state_shared = PK_WIFI_ERROR;
    }
}

/* configuration réseau effective — appliquée sur core1 uniquement */
static void apply_network_config(const pk_wifi_config_t *cfg) {
    if (!cfg->enabled || !cfg->ssid[0]) {
        if (state_shared != PK_WIFI_OFF) {
            cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
        }
        state_shared = PK_WIFI_OFF;
        return;
    }
    if (cfg->use_static) {
        ip4_addr_t ip, gw, mask;
        memcpy(&ip.addr, cfg->static_ip, 4);
        memcpy(&gw.addr, cfg->static_gw, 4);
        memcpy(&mask.addr, cfg->static_mask, 4);
        dhcp_stop(netif_default);
        netif_set_addr(netif_default, &ip, &mask, &gw);
    } else {
        dhcp_start(netif_default);
    }
    state_shared = PK_WIFI_CONNECTING;
    connect_pending = true;
    int rc = cyw43_arch_wifi_connect_async((const char *)cfg->ssid,
                                           (const char *)cfg->pass,
                                           CYW43_AUTH_WPA2_AES_PSK);
    if (rc != 0) {
        state_shared = PK_WIFI_ERROR;
        connect_pending = false;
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

    /* suivi du lien */
    int link = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
    if (link == CYW43_LINK_UP) {
        if (state_shared != PK_WIFI_UP) {
            state_shared = PK_WIFI_UP;
            if (!connect_pending) st_reconnects++;
            connect_pending = false;
        }
        const ip4_addr_t *ip = netif_ip4_addr(netif_default);
        if (ip) memcpy((void *)st_ip, &ip->addr, 4);
        int32_t rssi = 0;
        cyw43_wifi_get_rssi(&cyw43_state, &rssi);
        st_rssi = (int8_t)rssi;
    } else if (link == CYW43_LINK_FAIL || link == CYW43_LINK_NONET) {
        if (state_shared == PK_WIFI_UP || connect_pending) {
            /* nouvelle tentative — délai géré par le comptage de polls */
            state_shared = PK_WIFI_DOWN;
            connect_pending = false;
            link_down_since = to_ms_since_boot(get_absolute_time());
        }
    } else if (link == CYW43_LINK_DOWN && state_shared == PK_WIFI_UP) {
        state_shared = PK_WIFI_DOWN;
        link_down_since = to_ms_since_boot(get_absolute_time());
    }

    /* reconnexion temporisée — 5s après la perte */
    if (state_shared == PK_WIFI_DOWN && !connect_pending) {
        uint32_t now = to_ms_since_boot(get_absolute_time());
        if (now - link_down_since > 5000u) {
            state_shared = PK_WIFI_CONNECTING;
            connect_pending = true;
            cyw43_arch_wifi_connect_async((const char *)cfg_shared.ssid,
                                          (const char *)cfg_shared.pass,
                                          CYW43_AUTH_WPA2_AES_PSK);
        }
    }

    /* vidange de l'anneau — jamais plus que le contenu présent */
    if (state_shared == PK_WIFI_UP && pcb) {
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
                ip4_addr_t dst4;
                memcpy(&dst4.addr, (const void *)cfg_shared.dests[d].ip, 4);
                ip_addr_t dst;
                ip_addr_copy_from_ip4(dst, dst4);
                struct pbuf *pb = pbuf_alloc(PBUF_TRANSPORT, slot.len, PBUF_RAM);
                if (!pb) { st_err++; continue; }
                memcpy(pb->payload, slot.data, slot.len);
                err_t err = udp_sendto(pcb, pb, &dst, cfg_shared.dests[d].port);
                pbuf_free(pb);
                if (err == ERR_OK) st_tx++;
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
