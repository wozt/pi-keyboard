/* pkrouter — moteur de routage multi-PC / multi-transport.
 *
 * logique pure, sans I/O ni allocation dynamique : le daemon alimente la
 * configuration et la santé observée des transports, le moteur décide
 * pour chaque émission la liste des cibles (au plus une par PC).
 * testable hors matériel (tests/unit/test_pkrouter.c). */
#ifndef PKROUTER_H
#define PKROUTER_H

#include <stdbool.h>
#include <stdint.h>

#define PKRT_MAX_PCS 8
#define PKRT_MAX_EPS 4
#define PKRT_ID_LEN 24
#define PKRT_NAME_LEN 48
#define PKRT_TARGET_LEN 96

/* catégories ordonnées par priorité globale décroissante */
enum pkrt_type {
    PKRT_USB = 0,      /* périphérique HID du Pico, physique et singulier */
    PKRT_UDP_ZERO = 1,
    PKRT_UDP_PICO = 2,
    PKRT_USBIP = 3,
    PKRT_BT_ZERO = 4,
    PKRT_BT_PICO = 5,
    PKRT_TYPE_COUNT
};

/* états affichables — jamais « connecté » sur la seule base d'une
 * écriture locale : PKRTS_AVAILABLE signifie best-effort sans retour */
enum pkrt_state {
    PKRTS_DISABLED = 0,
    PKRTS_AVAILABLE,    /* configuré, aucune preuve de réception */
    PKRTS_ACTIVE,       /* transport choisi pour les émissions */
    PKRTS_FALLBACK,     /* choisi par repli (meilleur transport en panne) */
    PKRTS_ERROR
};

struct pkrt_endpoint {
    uint8_t type;                     /* enum pkrt_type */
    uint8_t enabled;
    uint8_t sub_prio;                 /* ordre dans la catégorie, 0 = d'abord */
    char target[PKRT_TARGET_LEN];     /* host:port udp, adresse bt… */
};

struct pkrt_pc {
    char id[PKRT_ID_LEN];
    char name[PKRT_NAME_LEN];
    uint8_t usb_owner;                /* le chemin USB physique mène à ce PC */
    uint8_t broadcast;                /* reçoit la diffusion en mode multi-PC */
    struct pkrt_endpoint ep[PKRT_MAX_EPS];
    int ep_count;

    /* runtime — santé observée, alimentée par le daemon */
    uint8_t ep_healthy[PKRT_MAX_EPS];
    uint64_t ep_healthy_since[PKRT_MAX_EPS];   /* ms monotonique */
    /* décision courante : -1 aucune, -2 usb, sinon index endpoint */
    int cur;
    uint64_t cur_since;
};

enum pkrt_mode {
    PKRT_SINGLE = 0,     /* un seul PC actif */
    PKRT_BROADCAST = 1   /* diffusion vers tous les PC marqués */
};

struct pkrouter {
    struct pkrt_pc pc[PKRT_MAX_PCS];
    int pc_count;
    uint8_t mode;
    char active_pc[PKRT_ID_LEN];
    uint32_t settle_ms;               /* hystérésis de promotion, défaut 3000 */
    /* santé du chemin USB singulier + activation globale des catégories */
    uint8_t usb_healthy;
    uint64_t usb_healthy_since;
    uint8_t usb_enabled;
    uint8_t udp_enabled;
};

struct pkrt_target {
    int pc_index;          /* index dans router->pc */
    int transport;         /* -2 = usb, sinon index endpoint */
};

void pkrt_init(struct pkrouter *r);
struct pkrt_pc *pkrt_pc_add(struct pkrouter *r, const char *id, const char *name);
struct pkrt_pc *pkrt_pc_find(struct pkrouter *r, const char *id);
int pkrt_ep_add(struct pkrt_pc *pc, int type, const char *target);
void pkrt_set_usb_health(struct pkrouter *r, bool healthy, uint64_t now_ms);
void pkrt_set_ep_health(struct pkrt_pc *pc, int ep, bool healthy, uint64_t now_ms);

/* décision de routage : remplit out[] des cibles à émettre, au plus une
 * par PC. retourne le nombre de cibles. effet de bord : met à jour la
 * décision courante de chaque PC (transitions détectables en comparant
 * les appels successifs). */
int pkrt_route(struct pkrouter *r, uint64_t now_ms,
               struct pkrt_target *out, int max);

/* état affichable d'un transport pour l'UI */
int pkrt_transport_state(const struct pkrouter *r, const struct pkrt_pc *pc,
                         int transport);

#endif
