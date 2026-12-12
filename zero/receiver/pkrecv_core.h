/* pkrecv_core — logique de réception UDP pure, sans sockets ni uinput.
 *
 * sépare la décision (quel paquet appliquer, lequel ignorer) de
 * l'exécution (injection evdev). testable hors matériel.
 *
 * politiques différenciées selon la sémantique des rapports :
 * - clavier NKRO : état complet. un état obsolète ne doit JAMAIS être
 *   appliqué après un état plus récent, sinon il rétablit des touches
 *   déjà relâchées. les trous de séquence sont tolérés (l'état complet
 *   se corrige tout seul au paquet suivant).
 * - souris : mouvements RELATIFS non idempotents. un duplicata applique
 *   deux fois le déplacement — il doit être détecté et ignoré. un paquet
 *   réordonné transporte des deltas déjà partiellement obsolètes : ignoré.
 * - consumer : état complet, même politique que le clavier.
 * - release-all : commande idempotente, toujours appliquée.
 *
 * leçon incident-0001 : le filtrage incorrect qui avait tué 100% du
 * sans-fil utilisait une séquence GLOBALE tous types confondus alors
 * que l'émetteur numérote globalement — les types s'intercalent et le
 * delta par type devient imprévisible. ici le suivi est PAR TYPE à
 * l'intérieur d'une session (émetteur+génération), ce qui est exact :
 * l'émetteur incrémente une séquence globale, donc la sous-séquence de
 * chaque type est strictement croissante à l'émission.
 */
#ifndef PKRECV_CORE_H
#define PKRECV_CORE_H

#include <stddef.h>
#include <stdint.h>

#define PKR_TYPE_KEYBOARD 1
#define PKR_TYPE_CONSUMER 2
#define PKR_TYPE_RELEASE_ALL 3
#define PKR_TYPE_MOUSE 4
#define PKR_TYPE_PROBE 5
#define PKR_TYPE_COUNT 5

#define PKRECV_MAX_EMITTERS 8

/* verdicts retournés par pkrecv_process */
enum pkrecv_verdict {
    PKRECV_DROP_BAD = 0,   /* paquet malformé / magic inconnu */
    PKRECV_DROP_STALE,     /* génération révolue */
    PKRECV_DROP_DUP,       /* duplicata ou réordonné : ne pas rejouer */
    PKRECV_APPLY,          /* appliquer normalement */
    PKRECV_NEW_SESSION     /* appliquer + nouvelle session reconnue */
};

struct pkrecv_emitter {
    uint32_t emitter;
    uint32_t generation;
    uint16_t last_seq[PKR_TYPE_COUNT]; /* dernière séquence appliquée par type */
    uint8_t valid;
};

struct pkrecv_core {
    struct pkrecv_emitter em[PKRECV_MAX_EMITTERS];
    int em_count;
    /* session legacy v1 (pas d'identité): un seul suivi partagé */
    uint16_t v1_last_seq[PKR_TYPE_COUNT];
    /* compteurs — jamais de données de frappe */
    uint64_t packets, bad, gaps, reordered, stale, duplicates, sessions;
    uint32_t last_emitter, last_generation;
};

void pkrecv_core_init(struct pkrecv_core *c);

/* analyse un datagramme. en retour PKRECV_APPLY/NEW_SESSION, remplit
 * *type, *payload et *payload_len vers le rapport à appliquer.
 * seq_out reçoit la séquence du paquet pour l'ack éventuel. */
int pkrecv_process(struct pkrecv_core *c, const uint8_t *buf, size_t len,
                   uint8_t *type, const uint8_t **payload, size_t *payload_len,
                   uint32_t *emitter_out, uint32_t *generation_out, uint16_t *seq_out);

#endif
