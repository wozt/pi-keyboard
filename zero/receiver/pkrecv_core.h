/* pkrecv_core — pure UDP reception logic, no sockets or uinput.
 *
 * separates the decision (which packet to apply, which to drop) from
 * execution (evdev injection). testable without hardware.
 *
 * differentiated policies by report semantics:
 * - NKRO keyboard: full state. a stale state must NEVER be
 *   applied after a newer one, or it would restore already-released
 *   keys. sequence gaps are tolerated (the full state
 *   self-corrects on the next packet).
 * - mouse: non-idempotent RELATIVE movements. a duplicate applies
 *   the displacement twice — it must be detected and dropped. a
 *   reordered packet carries partly-stale deltas: dropped.
 * - consumer: full state, same policy as keyboard.
 * - release-all: idempotent command, always applied.
 *
 * incident-0001 lesson: the wrong filtering that killed 100% of
 * wireless used a GLOBAL sequence across all types while
 * the emitter numbers globally — types interleave and the
 * per-type delta becomes unpredictable. here tracking is PER TYPE
 * within a session (emitter+generation), which is exact:
 * the emitter increments a global sequence, so each type's
 * subsequence is strictly increasing at emission.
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
#define PKR_TYPE_GAMEPAD 6
#define PKR_TYPE_NAME 7            /* periodic "<agg>-<transport>" device
                                    * name — doubles as the link's
                                    * keepalive for lazy uinput lifetime */
#define PKR_TYPE_COUNT 8

#define PKRECV_MAX_EMITTERS 8

/* verdicts returned by pkrecv_process */
enum pkrecv_verdict {
    PKRECV_DROP_BAD = 0,   /* malformed packet / unknown magic */
    PKRECV_DROP_STALE,     /* stale generation */
    PKRECV_DROP_DUP,       /* duplicate or reordered: do not replay */
    PKRECV_APPLY,          /* appliquer normalement */
    PKRECV_NEW_SESSION     /* appliquer + nouvelle session reconnue */
};

struct pkrecv_emitter {
    uint32_t emitter;
    uint32_t generation;
    uint16_t last_seq[PKR_TYPE_COUNT]; /* last applied sequence per type */
    uint8_t valid;
};

struct pkrecv_core {
    struct pkrecv_emitter em[PKRECV_MAX_EMITTERS];
    int em_count;
    /* legacy v1 session (no identity): single shared tracking */
    uint16_t v1_last_seq[PKR_TYPE_COUNT];
    /* counters — never keystroke data */
    uint64_t packets, bad, gaps, reordered, stale, duplicates, sessions;
    uint32_t last_emitter, last_generation;
};

void pkrecv_core_init(struct pkrecv_core *c);

/* parses a datagram. on PKRECV_APPLY/NEW_SESSION, fills
 * *type, *payload and *payload_len to the report to apply.
 * seq_out receives the packet sequence for a possible ack. */
int pkrecv_process(struct pkrecv_core *c, const uint8_t *buf, size_t len,
                   uint8_t *type, const uint8_t **payload, size_t *payload_len,
                   uint32_t *emitter_out, uint32_t *generation_out, uint16_t *seq_out);

#endif
