/* tests unitaires du moteur de routage pkrouter — simulation pure,
 * aucune interaction materielle. couvre les exigences phase 0004 §10:
 * pc actif unique, diffusion multi-pc, un/plusieurs transports par pc,
 * priorites, failover, retour au prioritaire avec hysteresis,
 * prevention des doublons. */
#include "../../zero/daemon/pkrouter.h"

#include <stdio.h>
#include <string.h>

static int failures;
static int checks;

#define CHECK(cond) do { \
    checks++; \
    if (!(cond)) { \
        failures++; \
        printf("FAIL ligne %d: %s\n", __LINE__, #cond); \
    } \
} while (0)

static struct pkrt_target tg[8];

/* transport choisi pour le pc d'index pi, ou -99 si non route */
static int routed_as(struct pkrouter *r, uint64_t now, int pi) {
    int n = pkrt_route(r, now, tg, 8);
    for (int i = 0; i < n; i++)
        if (tg[i].pc_index == pi) return tg[i].transport;
    return -99;
}

static void setup_default(struct pkrouter *r) {
    /* reproduit la config de production pre-0004: un pc, usb + udp */
    pkrt_init(r);
    struct pkrt_pc *pc = pkrt_pc_add(r, "default", "PC principal");
    pc->usb_owner = 1;
    pc->broadcast = 1;
    pkrt_ep_add(pc, PKRT_UDP_ZERO, "192.168.2.100:7210");
    snprintf(r->active_pc, sizeof(r->active_pc), "default");
}

static void test_single_usb_priority(void) {
    struct pkrouter r;
    setup_default(&r);
    /* usb sain => jamais udp, une seule cible */
    int n = pkrt_route(&r, 10000, tg, 8);
    CHECK(n == 1);
    CHECK(tg[0].transport == -2);
}

static void test_failover_immediat(void) {
    struct pkrouter r;
    setup_default(&r);
    pkrt_route(&r, 10000, tg, 8);
    /* panne usb: bascule immediate sur udp, une seule cible */
    pkrt_set_usb_health(&r, false, 11000);
    int n = pkrt_route(&r, 11001, tg, 8);
    CHECK(n == 1);
    CHECK(tg[0].transport == 0);
}

static void test_retour_avec_hysteresis(void) {
    struct pkrouter r;
    setup_default(&r);
    pkrt_route(&r, 10000, tg, 8);
    pkrt_set_usb_health(&r, false, 11000);
    pkrt_route(&r, 11001, tg, 8);
    /* usb revient: pas de retour avant settle_ms */
    pkrt_set_usb_health(&r, true, 12000);
    int n = pkrt_route(&r, 12500, tg, 8);
    CHECK(n == 1);
    CHECK(tg[0].transport == 0);
    /* apres settle_ms (3000): retour usb */
    n = pkrt_route(&r, 15100, tg, 8);
    CHECK(n == 1);
    CHECK(tg[0].transport == -2);
}

static void test_oscillation_evitee(void) {
    struct pkrouter r;
    setup_default(&r);
    r.settle_ms = 3000;
    pkrt_route(&r, 10000, tg, 8);
    pkrt_set_usb_health(&r, false, 11000);
    pkrt_route(&r, 11001, tg, 8);
    /* usb flapping: chaque retour est trop bref pour etre promu */
    for (int i = 0; i < 5; i++) {
        pkrt_set_usb_health(&r, true, 12000 + i * 1000);
        pkrt_route(&r, 12000 + i * 1000 + 500, tg, 8);
        pkrt_set_usb_health(&r, false, 12000 + i * 1000 + 900);
        pkrt_route(&r, 12000 + i * 1000 + 950, tg, 8);
    }
    CHECK(routed_as(&r, 17500, 0) == 0);
}

static void test_aucun_transport(void) {
    struct pkrouter r;
    pkrt_init(&r);
    struct pkrt_pc *pc = pkrt_pc_add(&r, "solo", "solo");
    pc->usb_owner = 0;   /* pas d'usb, pas d'endpoint */
    snprintf(r.active_pc, sizeof(r.active_pc), "solo");
    int n = pkrt_route(&r, 1000, tg, 8);
    CHECK(n == 0);
}

static void test_single_mode_exclut_autres_pc(void) {
    struct pkrouter r;
    pkrt_init(&r);
    struct pkrt_pc *a = pkrt_pc_add(&r, "pca", "A");
    a->usb_owner = 1;
    pkrt_ep_add(a, PKRT_UDP_ZERO, "10.0.0.1:7210");
    struct pkrt_pc *b = pkrt_pc_add(&r, "pcb", "B");
    pkrt_ep_add(b, PKRT_UDP_ZERO, "10.0.0.2:7210");
    snprintf(r.active_pc, sizeof(r.active_pc), "pca");
    int n = pkrt_route(&r, 10000, tg, 8);
    CHECK(n == 1);
    CHECK(tg[0].pc_index == 0);
    /* bascule de pc actif */
    snprintf(r.active_pc, sizeof(r.active_pc), "pcb");
    n = pkrt_route(&r, 10001, tg, 8);
    CHECK(n == 1);
    CHECK(tg[0].pc_index == 1);
    CHECK(tg[0].transport == 0);
}

static void test_broadcast_multi_pc(void) {
    struct pkrouter r;
    pkrt_init(&r);
    r.mode = PKRT_BROADCAST;
    struct pkrt_pc *a = pkrt_pc_add(&r, "pca", "A");
    a->usb_owner = 1;
    a->broadcast = 1;
    pkrt_ep_add(a, PKRT_UDP_ZERO, "10.0.0.1:7210");
    struct pkrt_pc *b = pkrt_pc_add(&r, "pcb", "B");
    b->broadcast = 1;
    pkrt_ep_add(b, PKRT_UDP_ZERO, "10.0.0.2:7210");
    struct pkrt_pc *c = pkrt_pc_add(&r, "pcc", "C");
    c->broadcast = 0;   /* exclu de la diffusion */
    pkrt_ep_add(c, PKRT_UDP_ZERO, "10.0.0.3:7210");
    int n = pkrt_route(&r, 10000, tg, 8);
    CHECK(n == 2);
    /* jamais deux cibles pour le meme pc */
    int seen[8] = {0};
    for (int i = 0; i < n; i++) {
        CHECK(seen[tg[i].pc_index] == 0);
        seen[tg[i].pc_index] = 1;
    }
    /* pca par usb, pcb par udp */
    CHECK(routed_as(&r, 10000, 0) == -2);
    CHECK(routed_as(&r, 10000, 1) == 0);
}

static void test_priorite_categories(void) {
    struct pkrouter r;
    pkrt_init(&r);
    struct pkrt_pc *pc = pkrt_pc_add(&r, "multi", "multi");
    pc->usb_owner = 0;
    pkrt_ep_add(pc, PKRT_BT_ZERO, "aa:bb:cc:dd:ee:ff");
    pkrt_ep_add(pc, PKRT_UDP_ZERO, "10.0.0.1:7210");
    pkrt_ep_add(pc, PKRT_UDP_PICO, "10.0.0.1:7211");
    snprintf(r.active_pc, sizeof(r.active_pc), "multi");
    /* udp zero (cat 1) avant udp pico (cat 2) avant bt (cat 4) */
    int n = pkrt_route(&r, 10000, tg, 8);
    CHECK(n == 1);
    CHECK(tg[0].transport == 1);
    /* udp zero en panne: udp pico */
    pkrt_set_ep_health(pc, 1, false, 11000);
    n = pkrt_route(&r, 11001, tg, 8);
    CHECK(n == 1);
    CHECK(tg[0].transport == 2);
    /* udp pico en panne aussi: bluetooth */
    pkrt_set_ep_health(pc, 2, false, 12000);
    n = pkrt_route(&r, 12001, tg, 8);
    CHECK(n == 1);
    CHECK(tg[0].transport == 0);
}

static void test_udp_desactive_globalement(void) {
    struct pkrouter r;
    setup_default(&r);
    r.udp_enabled = 0;
    pkrt_set_usb_health(&r, false, 1000);
    /* usb mort + udp desactive: aucune cible — reproduit le mode wired */
    int n = pkrt_route(&r, 1001, tg, 8);
    CHECK(n == 0);
}

static void test_usb_desactive(void) {
    struct pkrouter r;
    setup_default(&r);
    r.usb_enabled = 0;
    /* reproduit le mode wireless: udp choisi direct */
    int n = pkrt_route(&r, 1000, tg, 8);
    CHECK(n == 1);
    CHECK(tg[0].transport == 0);
}

static void test_failover_en_broadcast(void) {
    struct pkrouter r;
    pkrt_init(&r);
    r.mode = PKRT_BROADCAST;
    struct pkrt_pc *a = pkrt_pc_add(&r, "pca", "A");
    a->usb_owner = 1;
    a->broadcast = 1;
    pkrt_ep_add(a, PKRT_UDP_ZERO, "10.0.0.1:7210");
    pkrt_route(&r, 10000, tg, 8);
    /* usb tombe en diffusion: pca continue par udp, une seule copie */
    pkrt_set_usb_health(&r, false, 11000);
    int n = pkrt_route(&r, 11001, tg, 8);
    CHECK(n == 1);
    CHECK(tg[0].transport == 0);
}

static void test_ep_persistant_ids(void) {
    struct pkrouter r;
    pkrt_init(&r);
    struct pkrt_pc *pc = pkrt_pc_add(&r, "x", "x");
    int a = pkrt_ep_add(pc, PKRT_UDP_ZERO, "h:1");
    int b = pkrt_ep_add(pc, PKRT_UDP_ZERO, "h:1");
    CHECK(a == b);   /* pas de doublon d'endpoint */
    struct pkrt_pc *again = pkrt_pc_add(&r, "x", "autre nom");
    CHECK(again == pc);   /* pas de doublon de pc */
    CHECK(r.pc_count == 1);
}

int main(void) {
    test_single_usb_priority();
    test_failover_immediat();
    test_retour_avec_hysteresis();
    test_oscillation_evitee();
    test_aucun_transport();
    test_single_mode_exclut_autres_pc();
    test_broadcast_multi_pc();
    test_priorite_categories();
    test_udp_desactive_globalement();
    test_usb_desactive();
    test_failover_en_broadcast();
    test_ep_persistant_ids();
    printf("%d verifications, %d echecs\n", checks, failures);
    return failures ? 1 : 0;
}
