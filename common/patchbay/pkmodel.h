/* pkmodel — graphe de routage patchbay : périphériques, fonctions hid,
 * transports, pc et liaisons.
 *
 * logique pure (comme pkrouter) : pas d'I/O, pas d'allocation — le daemon
 * alimente l'état observé, le moteur valide les liaisons demandées.
 * sérialisable pour l'API web et la persistance de configuration. */
#ifndef PKMODEL_H
#define PKMODEL_H

#include <stdbool.h>
#include <stdint.h>
#include "pkcap.h"

#define PKM_MAX_DEVS   16
#define PKM_MAX_FNS    48
#define PKM_MAX_AGGS   8
#define PKM_MAX_AGG_INPUTS 64
#define PKM_MAX_PCS    8
#define PKM_MAX_LINKS  64
#define PKM_ID_LEN     64
#define PKM_NAME_LEN   64
#define PKM_ADDR_LEN   96
#define PKM_REASON_LEN 96

/* une fonction hid décodable — identifiée de façon stable
 * (<busid>:<kind> ex "1-1.4:mouse"), jamais par eventX */
struct pkfn {
    char    id[PKM_ID_LEN];
    uint8_t kind;                 /* enum pkfn_kind */
    uint8_t active;               /* slot utilisé */
    uint8_t primary;              /* fonction réellement portée par le noeud */
    int     dev;                  /* index du périphérique parent */
    char    name[PKM_NAME_LEN];
};

/* Un agrégateur n'est pas un périphérique USB.  Il représente la
 * composition logique des rapports HID avant qu'un transport les expose.
 * Le moteur de production ne consomme pour l'instant que l'agrégateur de
 * compatibilité créé depuis la configuration historique. */
enum pkagg_profile {
    PKAGG_HID_COMPOSITE = 0,  /* clavier + souris + consumer */
    PKAGG_KEYBOARD,
    PKAGG_MOUSE,
    PKAGG_GAMEPAD,            /* prévu, pas encore routable */
    PKAGG_PROFILE_COUNT
};

struct pkagg {
    char    id[PKM_ID_LEN];
    char    name[PKM_NAME_LEN];
    uint8_t active;
    uint8_t enabled;
    uint8_t profile;           /* enum pkagg_profile */
    uint8_t runtime;           /* 1 = appliqué par le routeur actuel */
};

/* fn == PKM_FN_WILDCARD : toutes les fonctions dont le type est accepté
 * par le profil de l'agrégateur (expansion au moment de la projection). */
#define PKM_FN_WILDCARD (-2)

struct pkagg_input {
    uint8_t active;
    int     agg;
    int     fn;
};

struct pkdevice {
    char    id[PKM_ID_LEN];       /* identité stable (serial ou vid:pid+chemin) */
    char    busid[PKM_ID_LEN];    /* chemin usb courant (ex "1-1.2") — volatile */
    uint8_t active;
    uint8_t cls;                  /* enum pkdev_class */
    char    name[PKM_NAME_LEN];
    uint16_t vid, pid;
    uint8_t connected;

    /* runtime observé par le daemon */
    uint8_t captured;             /* capture evdev locale en cours */
    uint8_t usbip_state;          /* enum pkusbip_state */
    uint8_t mounted;              /* volumes montés localement (storage) */
};

/* machine à états de l'export usb/ip réel */
enum pkusbip_state {
    PKU_NONE = 0,
    PKU_AVAILABLE,
    PKU_PREPARING,
    PKU_EXPORTED,
    PKU_ATTACHED,
    PKU_RELEASING,
    PKU_DISCONNECTED,
    PKU_ERROR,
    PKU_RECOVERING
};

struct pkpc {
    char    id[PKM_ID_LEN];
    char    name[PKM_NAME_LEN];
    char    addr[PKM_ADDR_LEN];   /* dns/ip */
    char    os[24];               /* métadonnée déclarative */
    uint8_t active;
    uint8_t online;
    uint32_t transports_mask;     /* bit PKT_* : transports utilisables par ce pc */
};

#define PKM_LINK_ID_LEN 160         /* "<src>.<transport>><pc>" */

/* une liaison du graphe : fonction → transport logique → pc,
 * ou périphérique entier → USBIP_REAL → pc */
struct pklink {
    char    id[PKM_LINK_ID_LEN];
    uint8_t active;
    uint8_t transport;            /* enum pkt_transport */
    uint8_t backup;               /* 1 = repli (pas d'injection simultanée) */
    int     fn;                   /* >=0 : source = fonction (logique) */
    int     dev;                  /* >=0 : source = périphérique (brut) ;
                                       toujours renseigné (dev de la fn) */
    int     agg;                  /* >=0 : source = agrégateur HID */
    int     pc;                   /* pc destinataire */
    char    target[PKM_ADDR_LEN]; /* udp host:port, bt addr, usbip vudc… */
    uint8_t proven;               /* retour de santé observé */
    uint8_t runtime;              /* 1 = appliqué par le routeur actuel */
    uint8_t pstatus;              /* enum pklink_status — décision projetée */
};

/* état projeté d'une liaison : la projection graphe→moteur distingue le
 * chemin effectivement emprunté (active/fallback) du chemin configuré en
 * attente (standby) ou inexécutable faute de backend (unavailable). */
enum pklink_status {
    PKLS_STANDBY = 0,
    PKLS_ACTIVE,
    PKLS_FALLBACK,
    PKLS_UNAVAILABLE
};

struct pkmodel {
    struct pkdevice dev[PKM_MAX_DEVS];
    struct pkfn     fn[PKM_MAX_FNS];
    struct pkagg    agg[PKM_MAX_AGGS];
    struct pkagg_input agg_input[PKM_MAX_AGG_INPUTS];
    struct pkpc     pc[PKM_MAX_PCS];
    struct pklink   link[PKM_MAX_LINKS];
    int dev_count, fn_count, agg_count, agg_input_count, pc_count, link_count;
};

/* codes de retour de la validation — chacun a un message expliqué */
enum pkl_rc {
    PKL_OK = 0,
    PKL_OK_EXPERIMENTAL,        /* autorisé, transport expérimental */
    PKL_ERR_UNSUPPORTED,        /* matrice : combinaison impossible */
    PKL_ERR_PLANNED,            /* prévu mais non implémenté */
    PKL_ERR_EXCLUSIVE,          /* export réel déjà attaché ailleurs */
    PKL_ERR_CAPTURE_CONFLICT,   /* export réel pendant capture locale */
    PKL_ERR_DUP,                /* même (fonction,transport,pc) existe */
    PKL_ERR_DUP_INJECT,         /* deux liaisons primaires fn→même pc */
    PKL_ERR_STORAGE_BUSY,       /* volumes montés — démontage requis */
    PKL_ERR_HUB,                /* hub non exportable */
    PKL_ERR_PROFILE,            /* port incompatible avec le profil HID */
    PKL_ERR_FULL,
    PKL_ERR_BADARG
};

void pkm_init(struct pkmodel *m);

struct pkdevice *pkm_dev_add(struct pkmodel *m, const char *id,
                           const char *busid, int cls,
                           uint16_t vid, uint16_t pid, const char *name);
struct pkdevice *pkm_dev_find(struct pkmodel *m, const char *id);
struct pkfn     *pkm_fn_add(struct pkmodel *m, const char *id, int kind,
                          int dev, const char *name);
struct pkagg    *pkm_agg_add(struct pkmodel *m, const char *id,
                           const char *name, int profile, int enabled,
                           int runtime);
struct pkagg    *pkm_agg_find(struct pkmodel *m, const char *id);
int pkm_agg_del(struct pkmodel *m, const char *id);
int pkm_agg_input_validate(const struct pkmodel *m, int agg_idx, int fn_idx,
                           char *reason, int reason_len);
int pkm_agg_input_add(struct pkmodel *m, int agg_idx, int fn_idx,
                      char *reason, int reason_len);
struct pkpc     *pkm_pc_add(struct pkmodel *m, const char *id,
                          const char *name, const char *addr);

/* validation d'une liaison avant création. dev_idx>=0 pour un export
 * réel, fn_idx>=0 pour une liaison logique (dev résolu via la fonction).
 * remplit reason (verbeux, pour l'inspecteur web) si non NULL. */
int pkm_link_validate(const struct pkmodel *m, int dev_idx, int fn_idx,
                      int transport, int pc_idx, int backup,
                      char *reason, int reason_len);

/* crée la liaison si validée (PKL_OK / PKL_OK_EXPERIMENTAL). */
int pkm_link_add(struct pkmodel *m, int dev_idx, int fn_idx,
                 int transport, int pc_idx, int backup,
                 const char *target, char *reason, int reason_len);
int pkm_link_del(struct pkmodel *m, const char *link_id);

/* Liaison agrégateur → transport HID logique → PC. */
int pkm_agg_link_validate(const struct pkmodel *m, int agg_idx, int transport,
                          int pc_idx, int backup, char *reason, int reason_len);
int pkm_agg_link_add(struct pkmodel *m, int agg_idx, int transport, int pc_idx,
                     int backup, const char *target, int runtime,
                     char *reason, int reason_len);

const char *pkl_rc_name(int rc);
const char *pku_state_name(int state);
const char *pkagg_profile_name(int profile);
const char *pkls_name(int status);

/* 1 si la fonction fn_idx entre dans l'agrégateur (entrée explicite ou
 * wildcard compatible avec le profil). */
int pkm_agg_has_fn(const struct pkmodel *m, int agg_idx, int fn_idx);

/* masque des types de fonctions que l'agrégateur reçoit réellement
 * (bit 1<<kind ; le wildcard est résolu sur le profil ET l'inventaire). */
uint32_t pkm_agg_kinds(const struct pkmodel *m, int agg_idx);

/* projection graphe → routes effectives. env décrit la réalité physique
 * observée par le daemon ; chaque liaison agrégateur reçoit un pstatus :
 * - ACTIVE   : chemin primaire utilisable, les rapports passent
 * - FALLBACK : primaire indisponible, ce lien de repli émet à sa place
 * - STANDBY  : configuré, en attente (primaire sain ou pas de repli)
 * - UNAVAILABLE : transport inexécutable (backend absent, cible vide,
 *   usb branché ailleurs) — aucun repli ne le remplace
 * Les liaisons périphérique→usbip réel suivent la même règle (usbip_real
 * disponible ou non). */
struct pkm_env {
    int  usb_owner_pc;       /* index pc propriétaire du lien usb, -1 aucun */
    uint8_t usb_healthy;     /* le pico répond / uart sain */
    uint8_t udp_enabled;     /* sortie udp autorisée administrativement */
    uint8_t bt_connected;    /* hôte bluetooth effectivement connecté */
    uint8_t usbip_virt_ready;/* backend hidg/usbip-vudc opérationnel */
    uint8_t usbip_real_ready;/* usbipd -D + module host chargés */
};

void pkm_project(struct pkmodel *m, const struct pkm_env *env);

#endif
