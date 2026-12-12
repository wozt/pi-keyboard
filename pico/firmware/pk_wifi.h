/* pk_wifi — émetteur UDP Wi-Fi natif du Pico (0004-D).
 *
 * le Pico devient un émetteur udp v2 autonome: il reçoit les rapports hid
 * du Zero par uart comme avant, et les retransmet en udp v2 vers les pc
 * configurés — le wi-fi du Zero n'est pas impliqué dans ce transport.
 *
 * architecture imposée par le matériel: chaque transaction cyw43 (spi)
 * peut bloquer ~1ms — incompatible avec le chemin critique usb hid.
 * tout le réseau vit donc sur core1 (comme la led); core0 ne fait que
 * pousser des datagrammes complets dans un anneau spsc sans verrou.
 *
 * le chemin critique core0 n'alloue rien et ne bloque jamais: si
 * l'anneau est plein le paquet est compté puis abandonné.
 */
#ifndef PK_WIFI_H
#define PK_WIFI_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

/* 0004-D marqué dead end: le chemin radio natif du pico s'est révélé
 * instable sur matériel — gels profonds que le watchdog ne rattrape pas,
 * corrélés au trafic wi-fi réel (suspect principal: droop d'alimentation
 * sur les pointes tx du cyw43439). 0 = le pico est un pont usb physique
 * pur: enabled reste forcé à 0, jamais de join/dhcp/rx/tx — le cyw43 ne
 * sert qu'à la led. les transports sans-fil vivent côté zero. remettre
 * à 1 réactive le chemin complet. */
#define PK_WIFI_ENABLE 0

/* capacités — bornées explicitement, aucune allocation dynamique.
 * chaque datagramme porte l'index de son destinataire unique — le
 * routage est décidé par le zero, trame par trame. */
#define PK_WIFI_MAX_DESTS 4u
#define PK_WIFI_SSID_LEN 32u
#define PK_WIFI_PASS_LEN 64u
#define PK_WIFI_RING_CAP 64u         /* datagrammes en vol */
#define PK_WIFI_RING_PAYLOAD 40u     /* datagramme udp v2 max: 15 en-tête + 25 données */

/* états du lien — exposés au zero par uart */
enum pk_wifi_state {
    PK_WIFI_OFF = 0,        /* wi-fi désactivé */
    PK_WIFI_CONNECTING,     /* tentative en cours */
    PK_WIFI_UP,             /* associé + ip obtenue */
    PK_WIFI_DOWN,           /* activé mais déconnecté (reconnexion en cours) */
    PK_WIFI_ERROR           /* échec durable — diagnostic */
};

typedef struct {
    uint8_t ssid[PK_WIFI_SSID_LEN];      /* zéro-terminé */
    uint8_t pass[PK_WIFI_PASS_LEN];      /* zéro-terminé — jamais ressorti */
    uint8_t use_static;                  /* 0=dhcp 1=statique */
    uint8_t static_ip[4];
    uint8_t static_gw[4];
    uint8_t static_mask[4];
    uint8_t enabled;                     /* transport udp actif ou non */
    uint8_t dests_enabled;
    struct {
        uint8_t ip[4];
        uint16_t port;
    } dests[PK_WIFI_MAX_DESTS];
    uint32_t generation;                 /* session udp v2, monotone */
} pk_wifi_config_t;

/* statistiques — compteurs uniquement, jamais de données */
typedef struct {
    uint32_t tx_packets;
    uint32_t tx_dropped_ring;    /* anneau plein */
    uint32_t tx_dropped_link;    /* lien absent */
    uint32_t tx_errors;
    uint32_t reconnects;
    int8_t rssi;
    uint8_t state;               /* enum pk_wifi_state */
    uint8_t ip[4];               /* ip courante si up */
    uint32_t generation;
    uint32_t uptime_ms;
    int8_t link;                 /* cyw43_tcpip_link_status brut */
    uint8_t core1_ok;            /* cyw43 initialisé, réseau vivant sur core1 */
    uint8_t enabled;
    uint8_t has_ssid;
    int16_t init_rc;             /* retour de cyw43_arch_init, 0x7fff si bloqué */
} pk_wifi_status_t;

void pk_wifi_note_init(int rc);

/* paquetise un rapport hid (type 1/2/4) en datagramme udp v2 — core0.
 * no-op si le transport est inactif. quelques dizaines de cycles. */
void pk_wifi_emit_report(uint8_t type, uint8_t dest_slot, const uint8_t *payload, size_t len);

/* côté core0 ----------------------------------------------------------
 * pousse un datagramme udp v2 complet vers core1. ne bloque jamais.
 * retourne false si l'anneau est plein (compté en tx_dropped_ring). */
bool pk_wifi_emit(const uint8_t *datagram, size_t len);

/* true si le transport est activé et le lien up — core0 l'utilise pour
 * savoir s'il doit paquetiser. la perte d'un paquet en cas de bascule
 * est acceptable (la session se resynchronise à la trame suivante). */
bool pk_wifi_active(void);

/* interrogé par les handlers uart de core0 */
void pk_wifi_get_status(pk_wifi_status_t *out);
void pk_wifi_set_config(const pk_wifi_config_t *cfg);   /* applique + persiste */
void pk_wifi_set_dests(const uint8_t *flat, size_t n);  /* n × 6 octets ip+port */
void pk_wifi_set_enabled(bool on);

/* côté core1 — boucle réseau, jamais appelée depuis core0.
 * cyw43/lwip doivent avoir été initialisés sur core1 avant. */
void pk_wifi_core1_init(void);
void pk_wifi_boot_init(void);
void pk_wifi_set_generation(uint32_t generation);

void pk_wifi_core1_poll(void);

#endif
