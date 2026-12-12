/* tests unitaires pkrecv_core — politiques clavier/souris, sessions v2 */
#include "../../zero/receiver/pkrecv_core.h"

#include <stdio.h>
#include <string.h>

static int failures, checks;

#define CHECK(cond) do { \
    checks++; \
    if (!(cond)) { failures++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

/* fabrique un datagramme v2 */
static size_t mkpkt(uint8_t *out, uint8_t type, uint16_t seq,
                    uint32_t emitter, uint32_t gen) {
    out[0] = 'P'; out[1] = 'K'; out[2] = '0'; out[3] = '2';
    out[4] = type;
    out[5] = (uint8_t)(seq & 0xff);
    out[6] = (uint8_t)(seq >> 8);
    for (int i = 0; i < 4; i++) out[7 + i] = (uint8_t)(emitter >> (8 * i));
    for (int i = 0; i < 4; i++) out[11 + i] = (uint8_t)(gen >> (8 * i));
    memset(out + 15, 0x11, 17); /* rapport factice */
    return 15 + 17;
}

static size_t mkpkt_v1(uint8_t *out, uint8_t type, uint16_t seq) {
    out[0] = 'P'; out[1] = 'K'; out[2] = '0'; out[3] = '1';
    out[4] = type;
    out[5] = (uint8_t)(seq & 0xff);
    out[6] = (uint8_t)(seq >> 8);
    memset(out + 7, 0x11, 17);
    return 7 + 17;
}

int main(void) {
    struct pkrecv_core c;
    uint8_t pkt[64], type;
    const uint8_t *pl;
    size_t pll;
    uint32_t em, gen;
    uint16_t sq;

    /* --- session de base --- */
    pkrecv_core_init(&c);
    size_t n = mkpkt(pkt, PKR_TYPE_MOUSE, 10, 0xaa, 100);
    CHECK(pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_NEW_SESSION);
    CHECK(em == 0xaa && gen == 100 && sq == 10);

    /* duplicata exact: ne JAMAIS rejouer un mouvement relatif */
    CHECK(pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_DROP_DUP);
    CHECK(c.duplicates == 1);

    /* paquet plus récent accepté */
    n = mkpkt(pkt, PKR_TYPE_MOUSE, 11, 0xaa, 100);
    CHECK(pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_APPLY);

    /* réordonné (seq ancienne après nouvelle): ignoré */
    n = mkpkt(pkt, PKR_TYPE_MOUSE, 10, 0xaa, 100);
    CHECK(pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_DROP_DUP);

    /* trou de séquence: toléré (compté en gap, pas rejeté) */
    n = mkpkt(pkt, PKR_TYPE_MOUSE, 15, 0xaa, 100);
    CHECK(pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_APPLY);
    CHECK(c.gaps == 1);

    /* --- suivi par type: clavier et souris numérotés dans la même
     * séquence globale ne se perturbent pas mutuellement --- */
    pkrecv_core_init(&c);
    n = mkpkt(pkt, PKR_TYPE_KEYBOARD, 20, 0xaa, 100);
    CHECK(pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_NEW_SESSION);
    n = mkpkt(pkt, PKR_TYPE_MOUSE, 21, 0xaa, 100);
    CHECK(pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_APPLY);
    n = mkpkt(pkt, PKR_TYPE_KEYBOARD, 22, 0xaa, 100);
    CHECK(pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_APPLY);
    /* clavier obsolète ne rétablit pas un état révolu */
    n = mkpkt(pkt, PKR_TYPE_KEYBOARD, 20, 0xaa, 100);
    CHECK(pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_DROP_DUP);

    /* --- générations: redémarrage reconnu, ancienne génération rejetée --- */
    pkrecv_core_init(&c);
    n = mkpkt(pkt, PKR_TYPE_KEYBOARD, 5, 0xaa, 100);
    CHECK(pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_NEW_SESSION);
    /* redémarrage: nouvelle génération acceptée même avec seq plus basse */
    n = mkpkt(pkt, PKR_TYPE_KEYBOARD, 1, 0xaa, 101);
    CHECK(pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_NEW_SESSION);
    /* paquet retardé de l'ancienne génération: stale */
    n = mkpkt(pkt, PKR_TYPE_KEYBOARD, 6, 0xaa, 100);
    CHECK(pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_DROP_STALE);
    CHECK(c.stale == 1);
    /* cas piège: génération inférieure arrivant AVANT la supérieure
     * puis re-retour — toujours stale après le redémarrage */
    n = mkpkt(pkt, PKR_TYPE_KEYBOARD, 2, 0xaa, 100);
    CHECK(pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_DROP_STALE);

    /* --- multi-émetteur: deux sources suivies indépendamment --- */
    pkrecv_core_init(&c);
    n = mkpkt(pkt, PKR_TYPE_MOUSE, 10, 0xaa, 100);
    CHECK(pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_NEW_SESSION);
    n = mkpkt(pkt, PKR_TYPE_MOUSE, 7, 0xbb, 50);
    CHECK(pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_NEW_SESSION);
    /* la séquence de aa n'est pas polluée par bb */
    n = mkpkt(pkt, PKR_TYPE_MOUSE, 11, 0xaa, 100);
    CHECK(pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_APPLY);
    n = mkpkt(pkt, PKR_TYPE_MOUSE, 8, 0xbb, 50);
    CHECK(pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_APPLY);
    CHECK(c.em_count == 2);

    /* --- compatibilité v1: best-effort, dédup par type aussi --- */
    pkrecv_core_init(&c);
    n = mkpkt_v1(pkt, PKR_TYPE_MOUSE, 100);
    CHECK(pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_APPLY);
    CHECK(pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_DROP_DUP);
    n = mkpkt_v1(pkt, PKR_TYPE_MOUSE, 101);
    CHECK(pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_APPLY);

    /* --- release-all toujours appliqué, jamais filtré --- */
    pkrecv_core_init(&c);
    n = mkpkt(pkt, PKR_TYPE_KEYBOARD, 10, 0xaa, 100);
    pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq);
    n = mkpkt(pkt, PKR_TYPE_RELEASE_ALL, 5, 0xaa, 100); /* seq même plus basse */
    CHECK(pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_APPLY);

    /* --- wraparound 16 bits --- */
    pkrecv_core_init(&c);
    n = mkpkt(pkt, PKR_TYPE_MOUSE, 65530, 0xaa, 100);
    pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq);
    n = mkpkt(pkt, PKR_TYPE_MOUSE, 3, 0xaa, 100); /* wrap */
    CHECK(pkrecv_process(&c, pkt, n, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_APPLY);

    /* --- paquets malformés --- */
    pkrecv_core_init(&c);
    CHECK(pkrecv_process(&c, pkt, 3, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_DROP_BAD);
    pkt[3] = '9';
    CHECK(pkrecv_process(&c, pkt, 32, &type, &pl, &pll, &em, &gen, &sq) == PKRECV_DROP_BAD);

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
