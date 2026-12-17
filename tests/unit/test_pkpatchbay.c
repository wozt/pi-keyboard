/* test_pkpatchbay — patchbay model non-regression (pkcap + pkmodel).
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

    /* --- inventory: evision keyboard, logitech composite receiver,
     * xbox gamepad, usb stick --- */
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

    /* hid functions: evision=kbd(+consumer), logi=kbd+mouse */
    kbd_fn   = pkm_fn_add(&m, "evision:kbd", PKFN_KEYBOARD, evis, "keyboard") - m.fn;
    pkm_fn_add(&m, "evision:cons", PKFN_CONSUMER, evis, "multimedia");
    int lk   = pkm_fn_add(&m, "logi:kbd", PKFN_KEYBOARD, recv, "logi keyboard") - m.fn;
    mouse_fn = pkm_fn_add(&m, "logi:mouse", PKFN_MOUSE, recv, "logi mouse") - m.fn;
    pad_fn   = pkm_fn_add(&m, "xbox:pad", PKFN_GAMEPAD, xbox, "gamepad") - m.fn;
    CK(m.fn_count == 5, "5 functions");

    int pc1 = pkm_pc_add(&m, "main", "PC principal", "192.168.1.100") - m.pc;
    int pc2 = pkm_pc_add(&m, "laptop", "Portable", "192.168.1.50") - m.pc;
    CK(m.pc_count == 2, "2 pcs");

    /* --- matrice : acceptations --- */
    CK(PKCAP_FN_OK(PKFN_KEYBOARD, PKT_USB_PICO), "kbd→pico ok");
    CK(PKCAP_FN_OK(PKFN_KEYBOARD, PKT_UDP_ZERO), "kbd→udp ok");
    CK(PKCAP_FN_OK(PKFN_KEYBOARD, PKT_BT_ZERO), "kbd→bt ok");
    CK(PKCAP_FN_OK(PKFN_KEYBOARD, PKT_USBIP_VIRT), "kbd→usbip-virt ok");
    CK(pkcap_fn_support(PKFN_KEYBOARD, PKT_USBIP_REAL) == PKS_TESTED, "kbd→real ok");
    CK(pkcap_fn_support(PKFN_GAMEPAD, PKT_UDP_ZERO) == PKS_IMPLEMENTED, "pad→udp implemented");
    CK(pkcap_fn_support(PKFN_GAMEPAD, PKT_USBIP_VIRT) == PKS_IMPLEMENTED, "pad→usbip-virt implemented");
    CK(pkcap_fn_support(PKFN_GAMEPAD, PKT_USBIP_REAL) == PKS_TESTED, "pad→real ok");
    CK(pkcap_dev_support(PKDEV_STORAGE, PKT_UDP_ZERO) == PKS_UNSUPPORTED, "key→udp no");
    CK(pkcap_dev_support(PKDEV_STORAGE, PKT_USBIP_REAL) == PKS_EXPERIMENTAL, "key→real exp");
    CK(pkcap_dev_support(PKDEV_HUB, PKT_USBIP_REAL) == PKS_UNSUPPORTED, "hub→real no");

    /* --- liaisons logiques --- */
    rc = pkm_link_add(&m, -1, kbd_fn, PKT_USB_PICO, pc1, 0, "", reason, sizeof(reason));
    CK(rc == 0, "kbd→pico→pc1 linked");
    rc = pkm_link_add(&m, -1, mouse_fn, PKT_UDP_ZERO, pc2, 0, "192.168.1.50:7210", reason, sizeof(reason));
    CK(rc == 1, "mouse→udp→pc2 linked");

    /* one function → one pc: broadcast to a second pc is refused —
     * multi-transport failover groups replace it */
    rc = pkm_link_add(&m, -1, lk, PKT_UDP_ZERO, pc1, 0, "192.168.1.100:7210", reason, sizeof(reason));
    CK(rc == 2, "logi:kbd→pc1");
    rc = pkm_link_validate(&m, -1, lk, PKT_UDP_ZERO, pc2, 0, "", reason, sizeof(reason));
    CK(rc == PKL_ERR_DUP_INJECT, "logi:kbd→pc2 refused (one pc per fn)");

    /* --- refus attendus --- */
    rc = pkm_link_validate(&m, key, -1, PKT_UDP_ZERO, pc1, 0, "", reason, sizeof(reason));
    CK(rc == PKL_ERR_UNSUPPORTED, "stick→udp refused");
    rc = pkm_link_validate(&m, key, -1, PKT_BT_ZERO, pc1, 0, "", reason, sizeof(reason));
    CK(rc == PKL_ERR_UNSUPPORTED, "stick→bt refused");
    rc = pkm_link_validate(&m, -1, kbd_fn, PKT_USBIP_REAL, pc1, 0, "", reason, sizeof(reason));
    CK(rc == PKL_ERR_BADARG, "fn→real refused (raw=whole device)");
    rc = pkm_link_validate(&m, evis, -1, PKT_UDP_ZERO, pc1, 0, "", reason, sizeof(reason));
    CK(rc == PKL_ERR_BADARG, "dev→logical refused");
    rc = pkm_link_validate(&m, -1, pad_fn, PKT_UDP_ZERO, pc1, 0, "", reason, sizeof(reason));
    CK(rc == PKL_OK, "pad→udp accepted");
    rc = pkm_link_validate(&m, hub, -1, PKT_USBIP_REAL, pc1, 0, "", reason, sizeof(reason));
    CK(rc == PKL_ERR_HUB, "hub→real refused");

    /* failover group: same fn → same pc on another transport —
     * allowed (the engine emits on one transport at a time) */
    rc = pkm_link_validate(&m, -1, kbd_fn, PKT_UDP_ZERO, pc1, 0, "", reason, sizeof(reason));
    CK(rc == PKL_OK, "kbd→udp→pc1 accepted (failover group)");
    rc = pkm_link_add(&m, -1, kbd_fn, PKT_UDP_ZERO, pc1, 0, "192.168.1.100:7210", reason, sizeof(reason));
    CK(rc == 3, "kbd→udp→pc1 added");
    /* double injection: same fn to a second pc — refused */
    rc = pkm_link_validate(&m, -1, kbd_fn, PKT_UDP_ZERO, pc2, 0, "", reason, sizeof(reason));
    CK(rc == PKL_ERR_DUP_INJECT, "kbd→pc2 refused (one pc per source)");
    /* exact duplicate refused — same transport+pc+target */
    rc = pkm_link_validate(&m, -1, kbd_fn, PKT_UDP_ZERO, pc1, 0,
                           "192.168.1.100:7210", reason, sizeof(reason));
    CK(rc == PKL_ERR_DUP, "kbd→udp→pc1 twice → refused");
    /* same transport + pc, different target = another instance → allowed */
    rc = pkm_link_validate(&m, -1, kbd_fn, PKT_UDP_ZERO, pc1, 0,
                           "192.168.1.100:7211", reason, sizeof(reason));
    CK(rc == PKL_OK, "kbd→udp→pc1 other port = instance ok");

    /* exclusive real export */
    m.dev[xbox].captured = 0;
    rc = pkm_link_add(&m, xbox, -1, PKT_USBIP_REAL, pc1, 0, "usbip", reason, sizeof(reason));
    CK(rc == 4, "xbox→real→pc1 exported");
    rc = pkm_link_validate(&m, xbox, -1, PKT_USBIP_REAL, pc2, 0, "", reason, sizeof(reason));
    CK(rc == PKL_ERR_EXCLUSIVE, "xbox→real→pc2 refused (exclusive)");

    /* real export during local capture → conflict */
    m.dev[evis].captured = 1;
    rc = pkm_link_validate(&m, evis, -1, PKT_USBIP_REAL, pc2, 0, "", reason, sizeof(reason));
    CK(rc == PKL_ERR_CAPTURE_CONFLICT, "evis real during capture refused");
    m.dev[evis].captured = 0;
    /* active logical routes → switch required */
    rc = pkm_link_validate(&m, evis, -1, PKT_USBIP_REAL, pc2, 0, "", reason, sizeof(reason));
    CK(rc == PKL_ERR_CAPTURE_CONFLICT, "evis real with active routes → switch");

    /* mounted storage → refused */
    m.dev[key].mounted = 1;
    rc = pkm_link_validate(&m, key, -1, PKT_USBIP_REAL, pc1, 0, "", reason, sizeof(reason));
    CK(rc == PKL_ERR_STORAGE_BUSY, "mounted stick → refused");
    m.dev[key].mounted = 0;
    rc = pkm_link_validate(&m, key, -1, PKT_USBIP_REAL, pc1, 0, "", reason, sizeof(reason));
    CK(rc == PKL_OK_EXPERIMENTAL, "unmounted stick → ok experimental");

    /* pc without transport capability */
    m.pc[pc2].transports_mask &= ~(1u << PKT_BT_ZERO);
    rc = pkm_link_validate(&m, -1, kbd_fn, PKT_BT_ZERO, pc2, 0, "", reason, sizeof(reason));
    CK(rc == PKL_ERR_UNSUPPORTED, "pc2 without bt refused");

    /* disconnected device */
    m.dev[recv].connected = 0;
    rc = pkm_link_validate(&m, -1, lk, PKT_UDP_ZERO, pc1, 0, "", reason, sizeof(reason));
    CK(rc == PKL_ERR_BADARG, "disconnected logi refused");
    m.dev[recv].connected = 1;

    /* link removal */
    CK(m.link_count > 0, "links existants");
    CK(pkm_link_del(&m, m.link[4].id) == 0, "del xbox real ok");
    rc = pkm_link_validate(&m, xbox, -1, PKT_USBIP_REAL, pc2, 0, "", reason, sizeof(reason));
    CK(rc == PKL_OK, "xbox→real→pc2 freed after del");

    /* --- HID aggregators: independent layer between hardware and transport --- */
    struct pkagg *desk = pkm_agg_add(&m, "desk", "Bureau", PKAGG_HID_COMPOSITE, 1, 0);
    CK(desk != NULL, "Desk aggregator created");
    int desk_i = (int)(desk - m.agg);
    rc = pkm_agg_input_add(&m, desk_i, kbd_fn, reason, sizeof(reason));
    CK(rc >= 0, "physical keyboard→aggregator accepted");
    rc = pkm_agg_input_add(&m, desk_i, mouse_fn, reason, sizeof(reason));
    CK(rc >= 0, "physical mouse→same aggregator accepted");
    rc = pkm_agg_input_validate(&m, desk_i, pad_fn, reason, sizeof(reason));
    CK(rc == PKL_OK, "gamepad→composite aggregator accepted");
    rc = pkm_agg_link_add(&m, desk_i, PKT_USB_PICO, pc2, 0, "", 0, reason, sizeof(reason));
    CK(rc >= 0, "aggregator→pico accepted");
    rc = pkm_agg_link_add(&m, desk_i, PKT_BT_ZERO, pc2, 1, "", 0, reason, sizeof(reason));
    CK(rc >= 0, "aggregator→bt→same pc accepted (failover group)");
    rc = pkm_agg_link_validate(&m, desk_i, PKT_UDP_ZERO, pc1, 0, "", reason, sizeof(reason));
    CK(rc == PKL_ERR_DUP_INJECT, "aggregator→second pc refused");
    rc = pkm_agg_link_validate(&m, desk_i, PKT_USBIP_REAL, pc2, 0, "", reason, sizeof(reason));
    CK(rc == PKL_ERR_UNSUPPORTED, "aggregator→real usbip refused");
    CK(pkm_agg_del(&m, "desk") == 0, "aggregator deletion neutralizes its links");

    struct pkagg *pads = pkm_agg_add(&m, "pads", "Manettes", PKAGG_GAMEPAD, 1, 1);
    CK(pads != NULL, "gamepad aggregator created");
    int pads_i = (int)(pads - m.agg);
    rc = pkm_agg_input_add(&m, pads_i, pad_fn, reason, sizeof(reason));
    CK(rc >= 0, "gamepad input accepted by gamepad aggregator");
    rc = pkm_agg_link_add(&m, pads_i, PKT_UDP_ZERO, pc2, 0,
                          "192.168.1.50:7210", 1, reason, sizeof(reason));
    CK(rc >= 0, "gamepad aggregator→udp accepted");
    rc = pkm_agg_link_validate(&m, pads_i, PKT_USB_PICO, pc2, 0, "", reason, sizeof(reason));
    CK(rc == PKL_OK, "gamepad aggregator→Pico accepted");

    /* --- projection: the graph decides real routes --- */
    struct pkmodel m2;
    pkm_init(&m2);
    int k2 = pkm_dev_add(&m2, "evision", "1-1.1", PKDEV_HID, 0x320f, 0x505b, "RGB") - m2.dev;
    int f2 = pkm_fn_add(&m2, "evision:keyboard", PKFN_KEYBOARD, k2, "kbd") - m2.fn;
    int mo2 = pkm_dev_add(&m2, "logi", "1-1.4", PKDEV_COMPOSITE, 0x046d, 0xc534, "Logi") - m2.dev;
    int mf2 = pkm_fn_add(&m2, "logi:mouse", PKFN_MOUSE, mo2, "mouse") - m2.fn;
    int gp2 = pkm_dev_add(&m2, "xbox", "1-1.2", PKDEV_PROPRIETARY, 0x045e, 0x0b12, "Xbox") - m2.dev;
    int gf2 = pkm_fn_add(&m2, "xbox:gamepad", PKFN_GAMEPAD, gp2, "gamepad") - m2.fn;
    int p2a = pkm_pc_add(&m2, "main", "Principal", "192.168.1.100") - m2.pc;
    int p2b = pkm_pc_add(&m2, "lap", "Portable", "192.168.1.50") - m2.pc;
    struct pkagg *ag = pkm_agg_add(&m2, "compat", "Migrated", PKAGG_HID_COMPOSITE, 1, 0);
    int agi = (int)(ag - m2.agg);
    /* wildcard: all functions accepted by the profile */
    rc = pkm_agg_input_add(&m2, agi, PKM_FN_WILDCARD, reason, sizeof(reason));
    CK(rc >= 0, "wildcard accepted");
    CK(pkm_agg_has_fn(&m2, agi, f2), "wildcard covers the keyboard");
    CK(pkm_agg_has_fn(&m2, agi, mf2), "wildcard covers the mouse");
    CK(pkm_agg_has_fn(&m2, agi, gf2), "wildcard covers the gamepad");
    CK((pkm_agg_kinds(&m2, agi) & ((1u<<PKFN_KEYBOARD)|(1u<<PKFN_MOUSE)|(1u<<PKFN_GAMEPAD))) ==
       ((1u<<PKFN_KEYBOARD)|(1u<<PKFN_MOUSE)|(1u<<PKFN_GAMEPAD)), "kinds = kbd|mouse|gamepad");
    rc = pkm_agg_input_validate(&m2, agi, PKM_FN_WILDCARD, reason, sizeof(reason));
    CK(rc == PKL_ERR_DUP, "double wildcard refused");

    /* outputs: three transports toward the same pc = failover group;
     * a link toward a different pc on the same agg is refused */
    rc = pkm_agg_link_add(&m2, agi, PKT_USB_PICO, p2a, 0, "", 0, reason, sizeof(reason));
    CK(rc >= 0, "agg→pico→pc1");
    rc = pkm_agg_link_add(&m2, agi, PKT_UDP_ZERO, p2a, 0, "192.168.1.100:7210", 0, reason, sizeof(reason));
    CK(rc >= 0, "agg→udp→pc1 same pc accepted");
    rc = pkm_agg_link_add(&m2, agi, PKT_BT_ZERO, p2a, 0, "", 0, reason, sizeof(reason));
    CK(rc >= 0, "agg→bt→pc1 same pc accepted");
    rc = pkm_agg_link_validate(&m2, agi, PKT_UDP_ZERO, p2a, 0,
                               "192.168.1.100:7210", reason, sizeof(reason));
    CK(rc == PKL_ERR_DUP, "agg→udp→pc1 twice refused");
    rc = pkm_agg_link_validate(&m2, agi, PKT_UDP_ZERO, p2a, 0,
                               "192.168.1.100:7211", reason, sizeof(reason));
    CK(rc == PKL_OK, "agg→udp→pc1 other port = instance ok");
    rc = pkm_agg_link_validate(&m2, agi, PKT_UDP_ZERO, p2b, 0, "", reason, sizeof(reason));
    CK(rc == PKL_ERR_DUP_INJECT, "agg→pc2 refused (one pc per agg)");

    /* a second aggregator may target the other pc independently */
    struct pkagg *ag2 = pkm_agg_add(&m2, "salon", "Salon", PKAGG_HID_COMPOSITE, 1, 0);
    int ag2i = (int)(ag2 - m2.agg);
    rc = pkm_agg_input_add(&m2, ag2i, PKM_FN_WILDCARD, reason, sizeof(reason));
    CK(rc >= 0, "agg2 wildcard accepted");
    rc = pkm_agg_link_add(&m2, ag2i, PKT_UDP_ZERO, p2b, 0, "192.168.1.50:7210", 0, reason, sizeof(reason));
    CK(rc >= 0, "agg2→udp→pc2 accepted");

    struct pkm_env env = { .usb_owner_pc = p2a, .usb_healthy = 1,
                           .usb_mounted = 1,
                           .udp_enabled = 1, .bt_connected = 0,
                           .usbip_virt_ready = 0, .usbip_real_ready = 0,
                           .selected_pc = p2a };
    memset(env.agg_manual_tr, -1, sizeof(env.agg_manual_tr));
    pkm_project(&m2, &env);
    /* Pico owns every supported composite function, including gamepad. */
    CK(m2.link[0].pstatus == PKLS_ACTIVE, "pico→pc1 active (best priority)");
    CK(m2.link[1].pstatus == PKLS_STANDBY, "udp→pc1 standby behind Pico");
    CK(m2.link[0].route_kinds & (1u << PKFN_GAMEPAD), "Pico carries gamepad");
    CK(m2.link[1].route_kinds == 0, "UDP is not duplicated in auto mode");
    CK(m2.link[2].pstatus == PKLS_UNAVAILABLE, "bt→pc1 unavailable (not connected)");
    /* the non-selected pc's link waits — no emission to pc2 */
    CK(m2.link[3].pstatus == PKLS_STANDBY, "agg2→pc2 waits (pc not selected)");

    /* failover: usb down → udp takes over (best remaining priority) */
    env.usb_healthy = 0;
    pkm_project(&m2, &env);
    CK(m2.link[0].pstatus == PKLS_UNAVAILABLE, "pico cut = unavailable");
    CK(m2.link[1].pstatus == PKLS_ACTIVE, "udp→pc1 takes over");
    /* failback: usb returns → usb wins again */
    env.usb_healthy = 1;
    pkm_project(&m2, &env);
    CK(m2.link[0].pstatus == PKLS_ACTIVE, "pico back = active (failback)");
    CK(m2.link[1].pstatus == PKLS_STANDBY, "udp returns to standby behind Pico");

    /* usb plugged to the other pc: pc1's pico link drops, udp replaces */
    env.usb_owner_pc = p2b;
    pkm_project(&m2, &env);
    CK(m2.link[0].pstatus == PKLS_UNAVAILABLE, "pico→pc1 impossible (usb elsewhere)");
    CK(m2.link[1].pstatus == PKLS_ACTIVE, "udp→pc1 takes over");
    env.usb_owner_pc = p2a;

    /* usb cable unplugged (uart still fine): pico link drops, udp replaces */
    env.usb_mounted = 0;
    pkm_project(&m2, &env);
    CK(m2.link[0].pstatus == PKLS_UNAVAILABLE, "usb unplugged = unavailable");
    CK(m2.link[1].pstatus == PKLS_ACTIVE, "udp takes over on unplug");
    env.usb_mounted = 1;
    pkm_project(&m2, &env);
    CK(m2.link[0].pstatus == PKLS_ACTIVE, "usb replugged = active again");

    /* manual protocol selection: force bt — unusable → auto wins */
    env.agg_manual_tr[agi] = PKT_BT_ZERO;
    pkm_project(&m2, &env);
    CK(m2.link[0].pstatus == PKLS_ACTIVE, "manual bt unusable → auto pico");
    /* manual udp: usb waits in standby even though usable */
    env.agg_manual_tr[agi] = PKT_UDP_ZERO;
    pkm_project(&m2, &env);
    CK(m2.link[1].pstatus == PKLS_ACTIVE, "manual udp forced");
    CK(m2.link[0].pstatus == PKLS_STANDBY, "pico usable but not chosen");
    env.agg_manual_tr[agi] = -1;
    pkm_project(&m2, &env);
    CK(m2.link[0].pstatus == PKLS_ACTIVE, "auto restores pico");

    /* pc switch: pc2 selected → its link emits, pc1's wait */
    env.selected_pc = p2b;
    env.usb_owner_pc = p2b;
    pkm_project(&m2, &env);
    CK(m2.link[3].pstatus == PKLS_ACTIVE, "agg2→pc2 active after selection");
    CK(m2.link[0].pstatus == PKLS_STANDBY, "pc1 waits (not selected)");
    env.selected_pc = p2a; env.usb_owner_pc = p2a;

    /* aggregator with no effective input → unavailable links */
    struct pkagg *empty = pkm_agg_add(&m2, "vide", "Vide", PKAGG_KEYBOARD, 1, 0);
    int ei = (int)(empty - m2.agg);
    rc = pkm_agg_link_add(&m2, ei, PKT_UDP_ZERO, p2a, 0, "192.168.1.100:7210", 0,
                          reason, sizeof(reason));
    CK(rc >= 0, "empty agg→udp allowed at config");
    pkm_project(&m2, &env);
    CK(m2.link[4].pstatus == PKLS_UNAVAILABLE, "agg without input → unavailable");

    /* disabled aggregator */
    m2.agg[ei].enabled = 0;
    CK(pkm_agg_kinds(&m2, ei) == 0, "disabled agg = kinds 0");
    m2.agg[ei].enabled = 1;

    /* explicit inputs: a lone mouse produces only the mouse */
    struct pkagg *ms = pkm_agg_add(&m2, "mouse", "Mouse", PKAGG_MOUSE, 1, 0);
    int msi = (int)(ms - m2.agg);
    rc = pkm_agg_input_add(&m2, msi, mf2, reason, sizeof(reason));
    CK(rc >= 0, "explicit mouse accepted");
    CK(pkm_agg_kinds(&m2, msi) == (1u<<PKFN_MOUSE), "mouse agg = mouse only");
    rc = pkm_agg_input_validate(&m2, msi, f2, reason, sizeof(reason));
    CK(rc == PKL_ERR_PROFILE, "keyboard refused by mouse profile");

    /* noms */
    CK(!strcmp(pks_name(PKS_TESTED), "tested"), "pks_name");
    CK(!strcmp(pku_state_name(PKU_ATTACHED), "attached"), "pku_state");
    CK(!strcmp(pkls_name(PKLS_FALLBACK), "fallback"), "pkls_name");

    printf("%d verifications, %d echecs\n", checks, fails);
    return fails ? 1 : 0;
}
