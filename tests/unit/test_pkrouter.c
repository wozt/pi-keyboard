/* pkrouter routing engine unit tests — pure simulation,
 * no hardware interaction. covers phase 0004 §10 requirements:
 * single active pc, multi-pc broadcast, one/several transports per pc,
 * priorities, failover, return to preferred with hysteresis,
 * duplicate prevention. */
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

/* transport chosen for the pc at index pi, or -99 if unrouted */
static int routed_as(struct pkrouter *r, uint64_t now, int pi) {
    int n = pkrt_route(r, now, tg, 8);
    for (int i = 0; i < n; i++)
        if (tg[i].pc_index == pi) return tg[i].transport;
    return -99;
}

static void setup_default(struct pkrouter *r) {
    /* reproduces the pre-0004 production config: one pc, usb + udp */
    pkrt_init(r);
    struct pkrt_pc *pc = pkrt_pc_add(r, "default", "PC principal");
    pc->usb_owner = 1;
    pc->broadcast = 1;
    pkrt_ep_add(pc, PKRT_UDP_ZERO, "192.168.1.100:7210");
    snprintf(r->active_pc, sizeof(r->active_pc), "default");
}

static void test_single_usb_priority(void) {
    struct pkrouter r;
    setup_default(&r);
    /* healthy usb => never udp, single target */
    int n = pkrt_route(&r, 10000, tg, 8);
    CHECK(n == 1);
    CHECK(tg[0].transport == -2);
}

static void test_failover_immediat(void) {
    struct pkrouter r;
    setup_default(&r);
    pkrt_route(&r, 10000, tg, 8);
    /* usb down: immediate switch to udp, single target */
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
    /* usb returns: no switch back before settle_ms */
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
    /* usb flapping: every return too brief to be promoted */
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
    /* active pc switch */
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
    c->broadcast = 0;   /* excluded from broadcast */
    pkrt_ep_add(c, PKRT_UDP_ZERO, "10.0.0.3:7210");
    int n = pkrt_route(&r, 10000, tg, 8);
    CHECK(n == 2);
    /* never two targets for the same pc */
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
    pkrt_ep_add(pc, PKRT_USBIP, "10.0.0.1:3240");
    snprintf(r.active_pc, sizeof(r.active_pc), "multi");
    /* udp zero (cat 1) before usbip (cat 2) before bt (cat 3) */
    int n = pkrt_route(&r, 10000, tg, 8);
    CHECK(n == 1);
    CHECK(tg[0].transport == 1);
    /* udp zero down: usbip */
    pkrt_set_ep_health(pc, 1, false, 11000);
    n = pkrt_route(&r, 11001, tg, 8);
    CHECK(n == 1);
    CHECK(tg[0].transport == 2);
    /* usbip down too: bluetooth */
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
    /* usb dead + udp disabled: no target — reproduces wired mode */
    int n = pkrt_route(&r, 1001, tg, 8);
    CHECK(n == 0);
}

static void test_usb_desactive(void) {
    struct pkrouter r;
    setup_default(&r);
    r.usb_enabled = 0;
    /* reproduces wireless mode: udp chosen directly */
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
    /* usb drops while broadcasting: pca continues over udp, single copy */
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
    CHECK(a == b);   /* no endpoint duplicate */
    struct pkrt_pc *again = pkrt_pc_add(&r, "x", "other name");
    CHECK(again == pc);   /* no pc duplicate */
    CHECK(r.pc_count == 1);
}

/* --- configurable sub-priorities within a category --- */

/* helper: force a usb-less pc, two udp zero endpoints */
static void setup_two_udp(struct pkrouter *r, struct pkrt_pc **pc, int *ez, int *ep) {
    pkrt_init(r);
    *pc = pkrt_pc_add(r, "a", "a");
    strcpy(r->active_pc, "a");
    (*pc)->usb_owner = 0;
    *ez = pkrt_ep_add(*pc, PKRT_UDP_ZERO, "h:1");
    *ep = pkrt_ep_add(*pc, PKRT_UDP_ZERO, "h:2");
    /* the second endpoint is tier-2: at equal sub_prio hysteresis
     * keeps the current transport — hierarchy expressed by
     * sub_prio, not by add order */
    (*pc)->ep[*ep].sub_prio = 8;
}

static void test_sousprio_defaut_hierarchie(void) {
    struct pkrouter r;
    struct pkrt_pc *pc;
    int ez, ep;
    setup_two_udp(&r, &pc, &ez, &ep);
    struct pkrt_target out[4];
    int n = pkrt_route(&r, 100, out, 4);
    CHECK(n == 1 && out[0].transport == ez); /* tier-1 (sub_prio 0) prefere */
}

static void test_sousprio_inversee_second_dabord(void) {
    struct pkrouter r;
    struct pkrt_pc *pc;
    int ez, ep;
    setup_two_udp(&r, &pc, &ez, &ep);
    /* inverted preference: the second endpoint overtakes via sub_prio */
    pc->ep[ep].sub_prio = 0;
    pc->ep[ez].sub_prio = 8;
    struct pkrt_target out[4];
    int n = pkrt_route(&r, 100, out, 4);
    CHECK(n == 1 && out[0].transport == ep); /* second choisi */
}

static void test_sousprio_egale_ne_change_pas_la_categorie(void) {
    struct pkrouter r;
    pkrt_init(&r);
    struct pkrt_pc *pc = pkrt_pc_add(&r, "a", "a");
    strcpy(r.active_pc, "a");
    pc->usb_owner = 0;
    int eu = pkrt_ep_add(pc, PKRT_UDP_ZERO, "h:2");   /* udp, sub_prio defaut 0 */
    int eb = pkrt_ep_add(pc, PKRT_BT_ZERO, "bt:x");   /* bt, sub_prio defaut 0 */
    /* even with a more favorable bt sub-priority, udp stays the
     * higher category — the global order is fixed */
    pc->ep[eb].sub_prio = 0;
    struct pkrt_target out[4];
    int n = pkrt_route(&r, 100, out, 4);
    CHECK(n == 1 && out[0].transport == eu);
}

static void test_failover_intra_categorie(void) {
    struct pkrouter r;
    struct pkrt_pc *pc;
    int ez, ep;
    setup_two_udp(&r, &pc, &ez, &ep);
    struct pkrt_target out[4];
    pkrt_route(&r, 100, out, 4);
    /* first udp falls: the second takes over (same category) */
    pkrt_set_ep_health(pc, ez, false, 200);
    int n = pkrt_route(&r, 200, out, 4);
    CHECK(n == 1 && out[0].transport == ep);
    /* return: with hysteresis, zero doesn't take over right away */
    pkrt_set_ep_health(pc, ez, true, 300);
    pkrt_route(&r, 400, out, 4);
    CHECK(pc->cur == ep);
    /* after settle_ms it takes back its preferred place */
    pkrt_route(&r, 4000, out, 4);
    CHECK(pc->cur == ez);
}

static void test_etat_proven_degraded(void) {
    struct pkrouter r;
    struct pkrt_pc *pc;
    int ez, ep;
    setup_two_udp(&r, &pc, &ez, &ep);
    struct pkrt_target out[4];
    pkrt_route(&r, 100, out, 4);
    /* inactive endpoint with no proof: AVAILABLE */
    CHECK(pkrt_transport_state(&r, pc, ep) == PKRTS_AVAILABLE);
    /* inactive endpoint with recent acks: PROVEN */
    pkrt_set_ep_proof(pc, ep, PKRT_PROOF_ACKED);
    CHECK(pkrt_transport_state(&r, pc, ep) == PKRTS_PROVEN);
    /* preuves interrompues + malsain: DEGRADED */
    pkrt_set_ep_proof(pc, ep, PKRT_PROOF_LOST);
    pkrt_set_ep_health(pc, ep, false, 200);
    CHECK(pkrt_transport_state(&r, pc, ep) == PKRTS_DEGRADED);
    /* never proven + unhealthy: plain ERROR */
    pkrt_set_ep_proof(pc, ep, PKRT_PROOF_NONE);
    CHECK(pkrt_transport_state(&r, pc, ep) == PKRTS_ERROR);
}

/* --- non-regression 0004 dead-end: only zero transports exist --- */
static void test_modele_transports_restreint(void) {
    /* the enum now only carries usb + the three zero transports */
    CHECK(PKRT_TYPE_COUNT == 4);
    CHECK(pkrt_ep_category(PKRT_USB) == PKRT_CAT_USB);
    CHECK(pkrt_ep_category(PKRT_UDP_ZERO) == PKRT_CAT_UDP);
    CHECK(pkrt_ep_category(PKRT_USBIP) == PKRT_CAT_USBIP);
    CHECK(pkrt_ep_category(PKRT_BT_ZERO) == PKRT_CAT_BT);
    /* ordre global fige: usb > udp > usbip > bt */
    CHECK(pkrt_ep_category(PKRT_USB) < pkrt_ep_category(PKRT_UDP_ZERO));
    CHECK(pkrt_ep_category(PKRT_UDP_ZERO) < pkrt_ep_category(PKRT_USBIP));
    CHECK(pkrt_ep_category(PKRT_USBIP) < pkrt_ep_category(PKRT_BT_ZERO));
    /* types hors enum (anciens transports pico) = categorie inconnue */
    CHECK(pkrt_ep_category(9) == 99);
}

int main(void) {
    test_modele_transports_restreint();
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
    test_sousprio_defaut_hierarchie();
    test_sousprio_inversee_second_dabord();
    test_sousprio_egale_ne_change_pas_la_categorie();
    test_failover_intra_categorie();
    test_etat_proven_degraded();
    printf("%d verifications, %d echecs\n", checks, failures);
    return failures ? 1 : 0;
}
