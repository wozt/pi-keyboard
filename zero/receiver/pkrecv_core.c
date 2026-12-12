#include "pkrecv_core.h"

#include <string.h>

#define PKR_MAGIC_V1 0x31304b50u /* 'PK01' LE */
#define PKR_MAGIC_V2 0x32304b50u /* 'PK02' LE */

void pkrecv_core_init(struct pkrecv_core *c) {
    memset(c, 0, sizeof(*c));
}

static uint32_t rd32le(const uint8_t *p) {
    return (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24));
}

/* séquence monotique avec wraparound 16 bits : vrai si s est strictement
 * plus récent que ref (dans la fenêtre des 32768 derniers paquets) */
static int seq_newer(uint16_t s, uint16_t ref) {
    return (int16_t)(s - ref) > 0;
}

/* applique le suivi par type. retourne vrai si le paquet doit être
 * traité (séquence strictement plus récente pour ce type) et met à
 * jour la dernière séquence du type. release-all est une commande
 * idempotente : toujours traitée, non numérotée dans ce suivi. */
static int accept_by_type(struct pkrecv_core *c, uint16_t *last_seq,
                          uint8_t type, uint16_t seq) {
    if (type == PKR_TYPE_RELEASE_ALL) return 1;
    if (type >= PKR_TYPE_COUNT) return 1; /* types futurs: best-effort */
    if (!seq_newer(seq, last_seq[type])) {
        if (seq == last_seq[type]) c->duplicates++;
        else c->reordered++;
        return 0;
    }
    int16_t delta = (int16_t)(seq - last_seq[type]);
    if (last_seq[type] && delta > 1) c->gaps++;
    last_seq[type] = seq;
    return 1;
}

int pkrecv_process(struct pkrecv_core *c, const uint8_t *buf, size_t len,
                   uint8_t *type, const uint8_t **payload, size_t *payload_len,
                   uint32_t *emitter_out, uint32_t *generation_out, uint16_t *seq_out) {
    if (len < 7) { c->bad++; return PKRECV_DROP_BAD; }
    uint32_t magic = rd32le(buf);
    size_t hdr;
    uint32_t emitter = 0, generation = 0;
    if (magic == PKR_MAGIC_V1) hdr = 7;
    else if (magic == PKR_MAGIC_V2) hdr = 15;
    else { c->bad++; return PKRECV_DROP_BAD; }
    if (len < hdr) { c->bad++; return PKRECV_DROP_BAD; }

    uint8_t t = buf[4];
    uint16_t seq = (uint16_t)(buf[5] | (buf[6] << 8));
    int verdict = PKRECV_APPLY;
    uint16_t *tracking;

    if (hdr == 7) {
        /* v1 best-effort: pas d'identité, suivi partagé. les vieux
         * récepteurs/émetteurs restent compatibles. */
        tracking = c->v1_last_seq;
    } else {
        emitter = rd32le(buf + 7);
        generation = rd32le(buf + 11);
        /* retrouver ou créer la session de cet émetteur */
        struct pkrecv_emitter *es = NULL;
        for (int i = 0; i < c->em_count; i++)
            if (c->em[i].valid && c->em[i].emitter == emitter) { es = &c->em[i]; break; }
        if (!es) {
            if (c->em_count >= PKRECV_MAX_EMITTERS) { c->bad++; return PKRECV_DROP_BAD; }
            es = &c->em[c->em_count++];
            memset(es, 0, sizeof(*es));
            es->emitter = emitter;
            es->generation = generation;
            es->valid = 1;
            c->sessions++;
            verdict = PKRECV_NEW_SESSION;
        } else if (generation != es->generation) {
            /* la génération du daemon est strictement croissante (compteur
             * persisté côté émetteur) : une génération inférieure est
             * révolue, même si elle arrive après — paquets retardés ou
             * redémarrage rapproché. supérieure = nouvelle session. */
            if ((int32_t)(generation - es->generation) < 0) {
                c->stale++;
                return PKRECV_DROP_STALE;
            }
            es->generation = generation;
            memset(es->last_seq, 0, sizeof(es->last_seq));
            c->sessions++;
            verdict = PKRECV_NEW_SESSION;
        }
        tracking = es->last_seq;
        c->last_emitter = emitter;
        c->last_generation = generation;
    }

    if (!accept_by_type(c, tracking, t, seq)) return PKRECV_DROP_DUP;

    c->packets++;
    *type = t;
    *payload = buf + hdr;
    *payload_len = len - hdr;
    if (emitter_out) *emitter_out = emitter;
    if (generation_out) *generation_out = generation;
    if (seq_out) *seq_out = seq;
    return verdict;
}
