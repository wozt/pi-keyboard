/* test_pkpatchbay — non-régression du modèle patchbay (pkcap + pkmodel).
 * compile: gcc -Icommon/patchbay test_pkpatchbay.c ../../common/patchbay/pkcap.c \
 *          ../../common/patchbay/pkmodel.c -o test_pkpatchbay */
#include "../../common/patchbay/pkmodel.h"
#include <stdio.h>
#include <string.h>

static int checks, fails;
#define CK(cond, msg) do { checks++; \
    if (!(cond)) { fails++; printf("FAIL %d: %s\n", checks, msg); } } while (0)

int main(void)
{
    struct pkmodel m;
    char reason[PKM_REASON_LEN];
    int kbd_fn, mouse_fn, pad_fn;
    int rc;

    pkm_init(&m);

    /* --- inventaire : clavier evision, récepteur logitech composite,
     * manette xbox, clé usb --- */
    int evis = pkm_dev_add(&m, "evision", "1-1.1", PKDEV_HID, 0x320f, 0x505b,
                           "RGB Keyboard") - m.dev;
    int recv = pkm_dev_add(&m, "logi", "1-1.4", PKDEV_COMPOSITE, 0x046d, 0xc534,
                           "Nano Receiver") - m.dev;
    int xbox = pkm_dev_add(&m, "xbox", "1-1.2", PKDEV_PROPRIETARY, 0x045e, 0x0b12,
                           "Xbox Controller") - m.dev;
    int key  = pkm_dev_add(&m, "key", "1-1.3", PKDEV_STORAGE, 0x0781, 0x5567,
                           "USB Disk") - m.dev;
    int hub  = pkm_dev_add(&m, "hub", "1-1", PKDEV_HUB, 0x1a40, 0x0101,
                           "USB2.0 Hub") - m.dev;
    CK(m.dev_count == 5, "5 devices");

    /* fonctions hid : evision=kbd(+consumer), logi=kbd+souris */
    kbd_fn   = pkm_fn_add(&m, "evision:kbd", PKFN_KEYBOARD, evis, "clavier") - m.fn;
    pkm_fn_add(&m, "evision:cons", PKFN_CONSUMER, evis, "multimedia");
    int lk   = pkm_fn_add(&m, "logi:kbd", PKFN_KEYBOARD, recv, "clavier logi") - m.fn;
    mouse_fn = pkm_fn_add(&m, "logi:mouse", PKFN_MOUSE, recv, "souris logi") - m.fn;
    pad_fn   = pkm_fn_add(&m, "xbox:pad", PKFN_GAMEPAD, xbox, "manette") - m.fn;
    CK(m.fn_count == 5, "5 functions");

    int pc1 = pkm_pc_add(&m, "main", "PC principal", "192.168.2.100") - m.pc;
    int pc2 = pkm_pc_add(&m, "laptop", "Portable", "192.168.2.50") - m.pc;
    CK(m.pc_count == 2, "2 pcs");

    /* --- matrice : acceptations --- */
    CK(PKCAP_FN_OK(PKFN_KEYBOARD, PKT_USB_PICO), "kbd→pico ok");
    CK(PKCAP_FN_OK(PKFN_KEYBOARD, PKT_UDP_ZERO), "kbd→udp ok");
    CK(PKCAP_FN_OK(PKFN_KEYBOARD, PKT_BT_ZERO), "kbd→bt ok");
    CK(PKCAP_FN_OK(PKFN_KEYBOARD, PKT_USBIP_VIRT), "kbd→usbip-virt ok");
    CK(pkcap_fn_support(PKFN_KEYBOARD, PKT_USBIP_REAL) == PKS_TESTED, "kbd→real ok");
    CK(pkcap_fn_support(PKFN_GAMEPAD, PKT_UDP_ZERO) == PKS_PLANNED, "pad→udp planned");
    CK(pkcap_fn_support(PKFN_GAMEPAD, PKT_USBIP_REAL) == PKS_TESTED, "pad→real ok");
    CK(pkcap_dev_support(PKDEV_STORAGE, PKT_UDP_ZERO) == PKS_UNSUPPORTED, "key→udp no");
    CK(pkcap_dev_support(PKDEV_STORAGE, PKT_USBIP_REAL) == PKS_EXPERIMENTAL, "key→real exp");
    CK(pkcap_dev_support(PKDEV_HUB, PKT_USBIP_REAL) == PKS_UNSUPPORTED, "hub→real no");

    /* --- liaisons logiques --- */
    rc = pkm_link_add(&m, -1, kbd_fn, PKT_USB_PICO, pc1, 0, "", reason, sizeof(reason));
    CK(rc == 0, "kbd→pico→pc1 linké");
    rc = pkm_link_add(&m, -1, mouse_fn, PKT_UDP_ZERO, pc2, 0, "192.168.2.50:7210", reason, sizeof(reason));
    CK(rc == 1, "mouse→udp→pc2 linké");

    /* diffusion : même fonction vers 2 pc — autorisée en logique */
    rc = pkm_link_add(&m, -1, lk, PKT_UDP_ZERO, pc1, 0, "192.168.2.100:7210", reason, sizeof(reason));
    CK(rc == 2, "logi:kbd→pc1 diffusé");
    rc = pkm_link_add(&m, -1, lk, PKT_UDP_ZERO, pc2, 0, "192.168.2.50:7210", reason, sizeof(reason));
    CK(rc == 3, "logi:kbd→pc2 diffusé");

    /* --- refus attendus --- */
    rc = pkm_link_validate(&m, key, -1, PKT_UDP_ZERO, pc1, 0, reason, sizeof(reason));
    CK(rc == PKL_ERR_UNSUPPORTED, "clé→udp refusé");
    rc = pkm_link_validate(&m, key, -1, PKT_BT_ZERO, pc1, 0, reason, sizeof(reason));
    CK(rc == PKL_ERR_UNSUPPORTED, "clé→bt refusé");
    rc = pkm_link_validate(&m, -1, kbd_fn, PKT_USBIP_REAL, pc1, 0, reason, sizeof(reason));
    CK(rc == PKL_ERR_BADARG, "fn→real refusé (brut=périphérique entier)");
    rc = pkm_link_validate(&m, evis, -1, PKT_UDP_ZERO, pc1, 0, reason, sizeof(reason));
    CK(rc == PKL_ERR_BADARG, "dev→logique refusé");
    rc = pkm_link_validate(&m, -1, pad_fn, PKT_UDP_ZERO, pc1, 0, reason, sizeof(reason));
    CK(rc == PKL_ERR_PLANNED, "pad→udp refusé (planned)");
    rc = pkm_link_validate(&m, hub, -1, PKT_USBIP_REAL, pc1, 0, reason, sizeof(reason));
    CK(rc == PKL_ERR_HUB, "hub→real refusé");

    /* duplicate injection : deux primaires fn→même pc */
    rc = pkm_link_validate(&m, -1, kbd_fn, PKT_UDP_ZERO, pc1, 0, reason, sizeof(reason));
    CK(rc == PKL_ERR_DUP_INJECT, "kbd déjà injecté dans pc1 via pico → refus");
    /* la même paire en backup : autorisée */
    rc = pkm_link_add(&m, -1, kbd_fn, PKT_UDP_ZERO, pc1, 1, "192.168.2.100:7210", reason, sizeof(reason));
    CK(rc == 4, "kbd→udp→pc1 en backup ok");

    /* export réel exclusif */
    m.dev[xbox].captured = 0;
    rc = pkm_link_add(&m, xbox, -1, PKT_USBIP_REAL, pc1, 0, "usbip", reason, sizeof(reason));
    CK(rc == 5, "xbox→real→pc1 exporté");
    rc = pkm_link_validate(&m, xbox, -1, PKT_USBIP_REAL, pc2, 0, reason, sizeof(reason));
    CK(rc == PKL_ERR_EXCLUSIVE, "xbox→real→pc2 refusé (exclusif)");

    /* export réel pendant capture locale → conflit */
    m.dev[evis].captured = 1;
    rc = pkm_link_validate(&m, evis, -1, PKT_USBIP_REAL, pc2, 0, reason, sizeof(reason));
    CK(rc == PKL_ERR_CAPTURE_CONFLICT, "evis réel pendant capture refusé");
    m.dev[evis].captured = 0;
    /* routes logiques actives → bascule requise */
    rc = pkm_link_validate(&m, evis, -1, PKT_USBIP_REAL, pc2, 0, reason, sizeof(reason));
    CK(rc == PKL_ERR_CAPTURE_CONFLICT, "evis réel avec routes actives → bascule");

    /* storage monté → refus */
    m.dev[key].mounted = 1;
    rc = pkm_link_validate(&m, key, -1, PKT_USBIP_REAL, pc1, 0, reason, sizeof(reason));
    CK(rc == PKL_ERR_STORAGE_BUSY, "clé montée → refus");
    m.dev[key].mounted = 0;
    rc = pkm_link_validate(&m, key, -1, PKT_USBIP_REAL, pc1, 0, reason, sizeof(reason));
    CK(rc == PKL_OK_EXPERIMENTAL, "clé démontée → ok experimental");

    /* pc sans capacité transport */
    m.pc[pc2].transports_mask &= ~(1u << PKT_BT_ZERO);
    rc = pkm_link_validate(&m, -1, kbd_fn, PKT_BT_ZERO, pc2, 0, reason, sizeof(reason));
    CK(rc == PKL_ERR_UNSUPPORTED, "pc2 sans bt refusé");

    /* périphérique déconnecté */
    m.dev[recv].connected = 0;
    rc = pkm_link_validate(&m, -1, lk, PKT_UDP_ZERO, pc1, 0, reason, sizeof(reason));
    CK(rc == PKL_ERR_BADARG, "logi déconnecté refusé");
    m.dev[recv].connected = 1;

    /* suppression de liaison */
    CK(m.link_count > 0, "links existants");
    CK(pkm_link_del(&m, m.link[5].id) == 0, "del xbox real ok");
    rc = pkm_link_validate(&m, xbox, -1, PKT_USBIP_REAL, pc2, 0, reason, sizeof(reason));
    CK(rc == PKL_OK, "xbox→real→pc2 libéré après del");

    /* --- agrégateurs HID : couche indépendante entre matériel et transport --- */
    struct pkagg *desk = pkm_agg_add(&m, "desk", "Bureau", PKAGG_HID_COMPOSITE, 1, 0);
    CK(desk != NULL, "agrégateur Bureau créé");
    int desk_i = (int)(desk - m.agg);
    rc = pkm_agg_input_add(&m, desk_i, kbd_fn, reason, sizeof(reason));
    CK(rc >= 0, "clavier physique→agrégateur accepté");
    rc = pkm_agg_input_add(&m, desk_i, mouse_fn, reason, sizeof(reason));
    CK(rc >= 0, "souris physique→même agrégateur acceptée");
    rc = pkm_agg_input_validate(&m, desk_i, pad_fn, reason, sizeof(reason));
    CK(rc == PKL_ERR_PROFILE, "manette→agrégateur composite refusée");
    rc = pkm_agg_link_add(&m, desk_i, PKT_USB_PICO, pc2, 0, "", 0, reason, sizeof(reason));
    CK(rc >= 0, "agrégateur→pico accepté");
    rc = pkm_agg_link_add(&m, desk_i, PKT_BT_ZERO, pc1, 1, "", 0, reason, sizeof(reason));
    CK(rc >= 0, "agrégateur→bluetooth en repli accepté");
    rc = pkm_agg_link_validate(&m, desk_i, PKT_USBIP_REAL, pc1, 0, reason, sizeof(reason));
    CK(rc == PKL_ERR_UNSUPPORTED, "agrégateur→usbip réel refusé");
    CK(pkm_agg_del(&m, "desk") == 0, "suppression agrégateur neutralise ses liens");

    /* --- projection : le graphe décide des routes réelles --- */
    struct pkmodel m2;
    pkm_init(&m2);
    int k2 = pkm_dev_add(&m2, "evision", "1-1.1", PKDEV_HID, 0x320f, 0x505b, "RGB") - m2.dev;
    int f2 = pkm_fn_add(&m2, "evision:keyboard", PKFN_KEYBOARD, k2, "kbd") - m2.fn;
    int mo2 = pkm_dev_add(&m2, "logi", "1-1.4", PKDEV_COMPOSITE, 0x046d, 0xc534, "Logi") - m2.dev;
    int mf2 = pkm_fn_add(&m2, "logi:mouse", PKFN_MOUSE, mo2, "mouse") - m2.fn;
    int p2a = pkm_pc_add(&m2, "main", "Principal", "192.168.2.100") - m2.pc;
    int p2b = pkm_pc_add(&m2, "lap", "Portable", "192.168.2.50") - m2.pc;
    struct pkagg *ag = pkm_agg_add(&m2, "compat", "Migré", PKAGG_HID_COMPOSITE, 1, 0);
    int agi = (int)(ag - m2.agg);
    /* wildcard : toutes les fonctions acceptées par le profil */
    rc = pkm_agg_input_add(&m2, agi, PKM_FN_WILDCARD, reason, sizeof(reason));
    CK(rc >= 0, "wildcard accepté");
    CK(pkm_agg_has_fn(&m2, agi, f2), "wildcard couvre le clavier");
    CK(pkm_agg_has_fn(&m2, agi, mf2), "wildcard couvre la souris");
    CK((pkm_agg_kinds(&m2, agi) & ((1u<<PKFN_KEYBOARD)|(1u<<PKFN_MOUSE))) ==
       ((1u<<PKFN_KEYBOARD)|(1u<<PKFN_MOUSE)), "kinds = kbd|mouse");
    rc = pkm_agg_input_validate(&m2, agi, PKM_FN_WILDCARD, reason, sizeof(reason));
    CK(rc == PKL_ERR_DUP, "double wildcard refusé");

    /* sorties : usb primaire + udp repli vers pc1, udp primaire vers pc2 */
    rc = pkm_agg_link_add(&m2, agi, PKT_USB_PICO, p2a, 0, "", 0, reason, sizeof(reason));
    CK(rc >= 0, "agg→pico→pc1");
    rc = pkm_agg_link_add(&m2, agi, PKT_UDP_ZERO, p2a, 1, "192.168.2.100:7210", 0, reason, sizeof(reason));
    CK(rc >= 0, "agg→udp→pc1 repli");
    rc = pkm_agg_link_add(&m2, agi, PKT_UDP_ZERO, p2b, 0, "192.168.2.50:7210", 0, reason, sizeof(reason));
    CK(rc >= 0, "agg→udp→pc2 primaire");

    struct pkm_env env = { .usb_owner_pc = p2a, .usb_healthy = 1,
                           .udp_enabled = 1, .bt_connected = 0,
                           .usbip_virt_ready = 0, .usbip_real_ready = 0 };
    pkm_project(&m2, &env);
    CK(m2.link[0].pstatus == PKLS_ACTIVE, "pico→pc1 actif");
    CK(m2.link[1].pstatus == PKLS_STANDBY, "udp→pc1 repli en attente");
    CK(m2.link[2].pstatus == PKLS_ACTIVE, "udp→pc2 actif");

    /* bascule : usb en panne → le repli prend le relais */
    env.usb_healthy = 0;
    pkm_project(&m2, &env);
    CK(m2.link[0].pstatus == PKLS_UNAVAILABLE, "pico coupé = indisponible");
    CK(m2.link[1].pstatus == PKLS_FALLBACK, "udp→pc1 en repli");
    env.usb_healthy = 1;

    /* usb branché sur l'autre pc : le lien pico de pc1 tombe, udp remplace */
    env.usb_owner_pc = p2b;
    pkm_project(&m2, &env);
    CK(m2.link[0].pstatus == PKLS_UNAVAILABLE, "pico→pc1 impossible (usb ailleurs)");
    CK(m2.link[1].pstatus == PKLS_FALLBACK, "udp→pc1 prend le relais");
    env.usb_owner_pc = p2a;

    /* agrégateur sans entrée effective → liaisons indisponibles */
    struct pkagg *empty = pkm_agg_add(&m2, "vide", "Vide", PKAGG_KEYBOARD, 1, 0);
    int ei = (int)(empty - m2.agg);
    rc = pkm_agg_link_add(&m2, ei, PKT_UDP_ZERO, p2a, 0, "192.168.2.100:7210", 0,
                          reason, sizeof(reason));
    CK(rc >= 0, "agg vide→udp autorisé à la config");
    pkm_project(&m2, &env);
    CK(m2.link[3].pstatus == PKLS_UNAVAILABLE, "agg sans entrée → indisponible");

    /* agrégateur désactivé */
    m2.agg[ei].enabled = 0;
    CK(pkm_agg_kinds(&m2, ei) == 0, "agg désactivé = kinds 0");
    m2.agg[ei].enabled = 1;

    /* entrées explicites : une souris seule ne produit que la souris */
    struct pkagg *ms = pkm_agg_add(&m2, "souris", "Souris", PKAGG_MOUSE, 1, 0);
    int msi = (int)(ms - m2.agg);
    rc = pkm_agg_input_add(&m2, msi, mf2, reason, sizeof(reason));
    CK(rc >= 0, "souris explicite acceptée");
    CK(pkm_agg_kinds(&m2, msi) == (1u<<PKFN_MOUSE), "agg souris = mouse only");
    rc = pkm_agg_input_validate(&m2, msi, f2, reason, sizeof(reason));
    CK(rc == PKL_ERR_PROFILE, "clavier refusé par profil souris");

    /* noms */
    CK(!strcmp(pks_name(PKS_TESTED), "tested"), "pks_name");
    CK(!strcmp(pku_state_name(PKU_ATTACHED), "attached"), "pku_state");
    CK(!strcmp(pkls_name(PKLS_FALLBACK), "fallback"), "pkls_name");

    printf("%d verifications, %d echecs\n", checks, fails);
    return fails ? 1 : 0;
}
