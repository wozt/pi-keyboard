/* pk_bt — bt-pico transport: classic bluetooth hid device served by the
 * pico w's cyw43439 (spi bus + dedicated antenna — nothing is shared
 * with the zero's wifi/bt combo chip). armed by the zero over uart;
 * forwards PK_MSG_BT_HID reports as hid interrupt messages.
 *
 * threading: cyw43 spi transactions block ~1ms — the reason the led
 * lives on core1. btstack therefore also runs entirely on core1:
 * cyw43_arch_poll() is only ever called there, and core0 hands work
 * over through an spsc ring. core0 never touches the chip while
 * emitting hid over usb.
 *
 * flash: no tlv — the flash bank writes via flash_safe_execute
 * (multicore lockout) which deadlocks against core1's cyw43 traffic
 * (see PK_UPDATE_SCRATCH_MAGIC history). persistence lives on the
 * zero instead: learned keys go up as PK_MSG_BT_LKEY_RPT and come back
 * down as PK_MSG_BT_LKEY on the next arm — a pico reboot keeps the
 * host bond intact. */

#include "pk_bt.h"
#include "pk_protocol.h"
#include "pk_uart.h"
#include "pk_composite_desc.h"

#include <stdio.h>
#include <string.h>
#include "hardware/sync.h"
#include "hardware/watchdog.h"
#include "btstack.h"
#include "btstack_memory.h"
#include "btstack_run_loop.h"
#include "pico/cyw43_arch.h"
#include "pico/time.h"
#include "pico/btstack_run_loop_async_context.h"
#include "pico/btstack_hci_transport_cyw43.h"
#include "pico/btstack_chipset_cyw43.h"
#include "classic/btstack_link_key_db_memory.h"

/* ---------- core0 -> core1 command ring ---------- */
struct bt_cmd {
    uint8_t type;                 /* PK_MSG_BT_UP/DOWN/PAIR/HID */
    uint8_t len;
    uint8_t data[192];
};
#define BT_CMD_RING 4
static volatile struct bt_cmd cmd_ring[BT_CMD_RING];
static volatile uint32_t cmd_head, cmd_tail;   /* head=writer(core0) tail=reader(core1) */
static volatile bool bt_inited;
static volatile bool bt_armed;
static volatile bool want_armed;
static volatile bool host_connected;
static volatile bool hci_working;
static volatile bool state_sent;   /* BT_STATE mirrored to the zero since last change */
static volatile char want_name[48];
/* host re-dial: the daemon hands us the target pc's mac in BT_UP. bluez
 * never pages a hid device back after a link drop — the device has to
 * call. dialed on core1 once hci is working, retried every 2s. */
static bd_addr_t want_host;
static volatile bool have_want_host;
static volatile bool host_secured;   /* auth+encrypt done on the live acl */
static uint32_t next_dial_ms;
static const btstack_link_key_db_t *lk_db;
/* pairing window: PK_MSG_BT_PAIR opens discoverable for N seconds, a
 * hid open or the deadline closes it — the zero owns the radio's
 * discoverable policy and re-opens windows as needed */
static uint32_t disc_until_ms;
static volatile bool bond_known;     /* a link key was pushed or learned */
/* newly learned link key, core1 -> core0 single slot for uart report */
static volatile bool rpt_pending;
static volatile uint8_t rpt[23];     /* [bd_addr 6][key 16][type 1] */

static uint16_t hid_cid;
/* connection diagnostics exported via GET_STATUS[32..35] */
static volatile uint8_t diag_hid_subevent;   /* last hid meta subevent */
static volatile uint8_t diag_hid_status;     /* last opened/closed status */
static volatile uint8_t diag_disconnect;     /* last hci disconnect reason */
static volatile uint8_t diag_hci_event;      /* last non-hid hci event */
static volatile uint8_t diag_lkey_cmds;      /* BT_LKEY cmds seen on core1 */
static volatile uint8_t diag_lkey_set;       /* keys actually put into lk_db */
static volatile uint8_t diag_scan_enable;    /* chip-readback of scan_enable */
static volatile uint8_t diag_hardware_error; /* last HCI hardware-error code */
static volatile uint8_t diag_vendor_event;   /* last vendor-specific HCI event */
static volatile uint8_t diag_reset;          /* 0 idle, 1 pending, 2+status complete */
static volatile uint8_t diag_recover;        /* 0 idle, 1 running, 2 ok, 0x80|rc fail */
static volatile bool recover_requested;
static uint8_t cached_lkey[23];
static bool cached_lkey_valid;
static uint32_t next_scan_probe_ms;
static uint8_t sdp_buffer[1600];
static uint8_t device_id_buffer[200];
static char bt_name[48];

/* latest-state coalescing: keep the newest report and emit on
 * CAN_SEND_NOW (same model as pkbt) */
static struct {
    uint8_t id;
    uint8_t data[32];
    uint8_t len;
    bool valid;
} pend;

static void flush_pending(void) {
    if (!host_connected || !hid_cid || !pend.valid) return;
    uint8_t msg[2 + 32];
    msg[0] = 0xa1;
    msg[1] = pend.id;
    memcpy(msg + 2, pend.data, pend.len);
    hid_device_send_interrupt_message(hid_cid, msg, 2 + pend.len);
    pend.valid = false;
}

/* ---------- core1 side: btstack ---------- */

static void bt_packet_handler(uint8_t packet_type, uint16_t channel,
                              uint8_t *packet, uint16_t packet_size);
static btstack_packet_callback_registration_t hci_cb = {
    .callback = &bt_packet_handler
};

static void bt_packet_handler(uint8_t packet_type, uint16_t channel,
                              uint8_t *packet, uint16_t packet_size) {
    (void)channel; (void)packet_size;
    if (packet_type != HCI_EVENT_PACKET) return;
    diag_hci_event = hci_event_packet_get_type(packet);
    if (diag_hci_event == HCI_EVENT_HARDWARE_ERROR && packet_size >= 3)
        diag_hardware_error = hci_event_hardware_error_get_hardware_code(packet);
    if (diag_hci_event == HCI_EVENT_VENDOR_SPECIFIC && packet_size >= 3)
        diag_vendor_event = packet[2];
    if (diag_hci_event == HCI_EVENT_COMMAND_COMPLETE &&
        packet_size >= 7 &&
        little_endian_read_16(packet, 3) == 0x0c19)   /* Read_Scan_Enable */
        diag_scan_enable = packet[6];
    if (diag_hci_event == HCI_EVENT_COMMAND_COMPLETE &&
        packet_size >= 6 && little_endian_read_16(packet, 3) == 0x0c03)
        diag_reset = (uint8_t)(2u + packet[5]);
    switch (diag_hci_event) {
        case BTSTACK_EVENT_STATE:
            hci_working = btstack_event_state_get_state(packet) == HCI_STATE_WORKING;
            if (!hci_working) break;
            if (bt_armed) gap_connectable_control(1);
            break;
        case HCI_EVENT_DISCONNECTION_COMPLETE:
            diag_disconnect = hci_event_disconnection_complete_get_reason(packet);
            host_secured = false;
            break;
        case HCI_EVENT_AUTHENTICATION_COMPLETE:
            /* security done → let the dial tick fire immediately */
            if (hci_event_authentication_complete_get_status(packet) == 0)
                host_secured = true;
            next_dial_ms = 0;
            break;
        case HCI_EVENT_LINK_KEY_NOTIFICATION:
            /* no generated getter in this btstack — classic layout is
             * [evt,len,bd_addr(6),link_key(16),key_type(1)]; the wire
             * address is lsb-first, bd_addr_t is msb-first */
            if (packet_size >= 25 && !rpt_pending) {
                uint8_t tmp[23];
                reverse_bd_addr(packet + 2, tmp);
                memcpy(tmp + 6, packet + 8, 17);
                memcpy((void *)rpt, tmp, 23);
                __dmb();
                rpt_pending = true;
            }
            bond_known = true;
            break;
        case HCI_EVENT_USER_CONFIRMATION_REQUEST: {
            bd_addr_t addr;
            hci_event_user_confirmation_request_get_bd_addr(packet, addr);
            gap_ssp_confirmation_response(addr);
            break;
        }
        case HCI_EVENT_HID_META:
            diag_hid_subevent = hci_event_hid_meta_get_subevent_code(packet);
            switch (diag_hid_subevent) {
                case HID_SUBEVENT_CONNECTION_OPENED:
                    diag_hid_status = hid_subevent_connection_opened_get_status(packet);
                    if (diag_hid_status != ERROR_CODE_SUCCESS) {
                        hid_cid = 0;
                        /* host refuses l2cap until the acl is secured —
                         * escalate, the auth-complete event re-arms the
                         * dial tick */
                        if (diag_hid_status ==
                            L2CAP_CONNECTION_RESPONSE_RESULT_REFUSED_SECURITY) {
                            gap_request_security_level(
                                hid_subevent_connection_opened_get_con_handle(packet),
                                LEVEL_2);
                        }
                        break;
                    }
                    hid_cid = hid_subevent_connection_opened_get_hid_cid(packet);
                    host_connected = true;
                    disc_until_ms = 0;
                    gap_discoverable_control(0);
                    break;
                case HID_SUBEVENT_CONNECTION_CLOSED:
                    host_connected = false;
                    hid_cid = 0;
                    pend.valid = false;
                    if (bt_armed) gap_connectable_control(1);
                    break;
                case HID_SUBEVENT_CAN_SEND_NOW:
                    flush_pending();
                    if (pend.valid)
                        hid_device_request_can_send_now_event(hid_cid);
                    break;
                default:
                    break;
            }
            break;
        default:
            break;
    }
}


static void pk_bt_stack_init(void) {
    if (bt_inited) return;
    async_context_t *ctx = cyw43_arch_async_context();
    if (!ctx) return;
    watchdog_hw->scratch[3] = 1;
    btstack_memory_init();
    watchdog_hw->scratch[3] = 2;
    btstack_run_loop_init(btstack_run_loop_async_context_get_instance(ctx));
    watchdog_hw->scratch[3] = 3;
    hci_init(hci_transport_cyw43_instance(), NULL);
    watchdog_hw->scratch[3] = 4;
    /* in-memory link key db — required for classic bonding (ssp stores
     * the session link key; without a db the host's l2cap auth fails
     * and it drops the link right after acl up). keys are mirrored to
     * the zero over uart (PK_MSG_BT_LKEY_RPT) and pushed back in on
     * the next BT_UP (PK_MSG_BT_LKEY) — persistence lives daemon-side */
    lk_db = btstack_link_key_db_memory_instance();
    hci_set_link_key_db(lk_db);
    hci_set_chipset(btstack_chipset_cyw43_instance());
    watchdog_hw->scratch[3] = 5;

    gap_discoverable_control(0);
    gap_connectable_control(0);
    /* keyboard+mouse class of device */
    gap_set_class_of_device(0x2580);
    gap_set_default_link_policy_settings(
        LM_LINK_POLICY_ENABLE_ROLE_SWITCH | LM_LINK_POLICY_ENABLE_SNIFF_MODE);
    gap_set_allow_role_switch(true);
    /* just-works ssp: the zero asks for a pairing window, the host
     * confirms on its side — the pico has no display/keyboard to
     * compare a pin */
    gap_set_security_level(LEVEL_2);
    hci_set_inquiry_mode(INQUIRY_MODE_RSSI_AND_EIR);
    /* bondable: without it hci.c caches the negotiated link key in
     * conn but NEVER stores it to the link key db — every later
     * authentication would redo full ssp and hosts refuse duplicate
     * pairings (observed: negative user-confirmation reply) */
    gap_set_bondable_mode(1);
    gap_ssp_set_io_capability(SSP_IO_CAPABILITY_NO_INPUT_NO_OUTPUT);
    gap_ssp_set_authentication_requirement(
        SSP_IO_AUTHREQ_MITM_PROTECTION_NOT_REQUIRED_GENERAL_BONDING);
    watchdog_hw->scratch[3] = 6;
    l2cap_init();
    sdp_init();
    watchdog_hw->scratch[3] = 7;
    memset(sdp_buffer, 0, sizeof(sdp_buffer));
    hid_sdp_record_t hid_params = {
        .hid_device_subclass = 0x2540,
        .hid_country_code = 33,
        .hid_virtual_cable = 0,
        .hid_remote_wake = 1,
        .hid_reconnect_initiate = 1,
        .hid_normally_connectable = 1,
        .hid_boot_device = 0,
        /* ask the host to poll tight — bt-zero's lag came from the
         * 1 s default window */
        .hid_ssr_host_max_latency = 0x0030,   /* 48 slots = 30 ms */
        .hid_ssr_host_min_timeout = 0x0030,
        .hid_supervision_timeout = 3200,
        .hid_descriptor = pk_composite_desc,
        .hid_descriptor_size = sizeof(pk_composite_desc),
        .device_name = "pi-keyboard-pico"
    };
    hid_create_sdp_record(sdp_buffer, sdp_create_service_record_handle(),
                          &hid_params);
    sdp_register_service(sdp_buffer);
    device_id_create_sdp_record(device_id_buffer,
                              sdp_create_service_record_handle(),
                              DEVICE_ID_VENDOR_ID_SOURCE_BLUETOOTH,
                              0x1D50, 0x6155, 0x0106);
    sdp_register_service(device_id_buffer);
    watchdog_hw->scratch[3] = 8;

    hid_device_init(0, sizeof(pk_composite_desc),
                    (uint8_t *)pk_composite_desc);
    hci_add_event_handler(&hci_cb);
    hid_device_register_packet_handler(&bt_packet_handler);
    watchdog_hw->scratch[3] = 9;

    hci_power_control(HCI_POWER_ON);
    __dmb();
    bt_inited = true;
    watchdog_hw->scratch[3] = 10;
}

static void pk_bt_apply_up(const struct bt_cmd *c) {
    /* payload "seed|name|target" */
    watchdog_hw->scratch[3] = 0xa0;   /* apply_up entered */
    char pl[192];
    memcpy(pl, (const void *)c->data, c->len < sizeof(pl) ? c->len : sizeof(pl) - 1);
    pl[c->len < sizeof(pl) ? c->len : sizeof(pl) - 1] = 0;
    char *s1 = strchr(pl, '|');
    char *s2 = s1 ? strchr(s1 + 1, '|') : NULL;
    if (s1) *s1 = 0;
    if (s2) *s2 = 0;
    const char *name = s1 ? s1 + 1 : "";
    snprintf((char *)want_name, sizeof(want_name), "%s",
             name[0] ? name : "pi-keyboard");
    want_armed = true;
    if (!bt_inited) { pk_bt_stack_init(); if (!bt_inited) return; }
    snprintf(bt_name, sizeof(bt_name), "%s-pico", (const char *)want_name);
    gap_set_local_name(bt_name);
    bt_armed = true;
    gap_connectable_control(1);
    const char *target = s2 ? s2 + 1 : "";
    have_want_host = strcmp(target, "any") != 0 &&
                     sscanf_bd_addr(target, want_host) != 0;
    watchdog_hw->scratch[3] = 0xb0;   /* armed — init + arm survived */
}

/* A complete CYW43 recovery has to occur on core1, which owns both the
 * async context and the SPI bus.  cyw43_arch_deinit() drives WL_REG_ON low;
 * the following init pulses it high again and downloads the controller image.
 * Keep the current arm target and link key locally so the daemon does not need
 * to wait for its periodic BT_UP/LKEY reassertion after a recovery. */
static void pk_bt_recover_cyw43(void) {
    if (!bt_inited) return;
    diag_recover = 1;
    watchdog_hw->scratch[3] = 0xc0;
    bt_inited = false;
    bt_armed = false;
    hci_working = false;
    host_connected = false;
    host_secured = false;
    hid_cid = 0;
    pend.valid = false;
    state_sent = false;
    cyw43_arch_deinit();
    watchdog_hw->scratch[3] = 0xc1;
    int rc = cyw43_arch_init();
    if (rc != 0) {
        diag_recover = (uint8_t)(0x80u | ((unsigned)-rc & 0x7fu));
        return;
    }
    pk_bt_stack_init();
    if (!bt_inited) {
        diag_recover = 0x80u;
        return;
    }
    if (cached_lkey_valid && lk_db) {
        bd_addr_t a;
        link_key_t k;
        memcpy(a, cached_lkey, 6);
        memcpy(k, cached_lkey + 6, 16);
        lk_db->put_link_key(a, k, (link_key_type_t)cached_lkey[22]);
        bond_known = true;
        diag_lkey_set++;
    }
    if (want_armed) {
        snprintf(bt_name, sizeof(bt_name), "%s-pico", (const char *)want_name);
        gap_set_local_name(bt_name);
        bt_armed = true;
        gap_connectable_control(1);
    }
    next_dial_ms = 0;
    diag_recover = 2;
    watchdog_hw->scratch[3] = 0xc2;
}

/* core1's per-iteration step: drain uart commands then poll the chip */
void pk_bt_core1_step(void) {
    while (cmd_tail != cmd_head) {
        const struct bt_cmd c = cmd_ring[cmd_tail];
        __dmb();
        switch (c.type) {
            case PK_MSG_BT_UP:
                /* daemon re-solicits on restart/uart recovery — force the
                 * next poll to re-mirror host_connected so the zero can
                 * relearn an already-open link */
                state_sent = false;
                pk_bt_apply_up(&c);
                break;
            case PK_MSG_BT_DOWN:
                want_armed = false;
                bt_armed = false;
                if (bt_inited) {
                    gap_discoverable_control(0);
                    gap_connectable_control(0);
                    if (host_connected && hid_cid)
                        hid_device_disconnect(hid_cid);
                }
                break;
            case PK_MSG_BT_PAIR:
                diag_lkey_cmds |= 0x80;   /* pair cmd seen */
                if (bt_inited && bt_armed && !host_connected) {
                    gap_discoverable_control(1);
                    disc_until_ms = to_ms_since_boot(get_absolute_time()) +
                                    (c.len >= 1 && c.data[0] ? c.data[0] : 60) * 1000u;
                }
                break;
            case PK_MSG_BT_LKEY:
                /* the zero hands back a previously reported link key so
                 * a host re-bond survives a pico reboot */
                diag_lkey_cmds++;
                if (bt_inited && lk_db && c.len >= 23) {
                    bd_addr_t a;
                    link_key_t k;
                    memcpy(a, (const void *)c.data, 6);
                    memcpy(k, (const void *)c.data + 6, 16);
                    lk_db->put_link_key(a, k, (link_key_type_t)c.data[22]);
                    bond_known = true;
                    diag_lkey_set++;
                    memcpy(cached_lkey, (const void *)c.data, 23);
                    cached_lkey_valid = true;
                    gap_discoverable_control(0);
                    disc_until_ms = 0;
                }
                break;
            case PK_MSG_BT_RECOVER:
                if (c.len && c.data[0] == 1) {
                    recover_requested = true;
                } else if (bt_inited && hci_working) {
                    /* Mid-session HCI Reset is deliberately a separate,
                     * observable probe; a full recovery below is the path
                     * that re-applies the BTstack configuration afterwards. */
                    diag_reset = 1;
                    hci_send_cmd(&hci_reset);
                }
                break;
            case PK_MSG_BT_HID:
                if (bt_inited && host_connected && hid_cid && c.len >= 2 &&
                    c.len - 1 <= sizeof(pend.data)) {
                    pend.id = c.data[0];
                    memcpy(pend.data, (const void *)c.data + 1, c.len - 1);
                    pend.len = (uint8_t)(c.len - 1);
                    if (!pend.valid) {
                        pend.valid = true;
                        hid_device_request_can_send_now_event(hid_cid);
                    }
                }
                break;
            default:
                break;
        }
        __dmb();
        cmd_tail = (cmd_tail + 1) % BT_CMD_RING;
    }
    if (recover_requested) {
        recover_requested = false;
        pk_bt_recover_cyw43();
    }
    if (bt_inited) cyw43_arch_poll();
    /* probe the controller's real scan_enable every ~3s — tells us the
     * write actually landed (readback is the only truth on-air) */
    if (bt_inited && hci_working) {
        uint32_t now = to_ms_since_boot(get_absolute_time());
        if ((int32_t)(now - next_scan_probe_ms) >= 0) {
            next_scan_probe_ms = now + 3000;
            /* force-wanted value, then read it back next tick */
            static const uint8_t wr_scan[] = {0x1a, 0x0c, 0x01, 0x03};
            static const uint8_t rd_scan[] = {0x19, 0x0c, 0x00};
            if (disc_until_ms || bt_armed)
                hci_send_cmd_packet((uint8_t *)wr_scan, sizeof(wr_scan));
            hci_send_cmd_packet((uint8_t *)rd_scan, sizeof(rd_scan));
        }
    }
    /* close the pairing window at its deadline */
    if (disc_until_ms &&
        (int32_t)(to_ms_since_boot(get_absolute_time()) - disc_until_ms) >= 0) {
        disc_until_ms = 0;
        gap_discoverable_control(0);
    }
    /* re-dial the host until the hid link is up: secure the acl first
     * (bluez refuses hid psm on an unauthenticated link), then open the
     * hid channels. also doubles as the pairing path — an incoming hid
     * connect makes bluez start bonding, which the companion agent
     * auto-accepts. */
    if (bt_inited && hci_working && want_armed && have_want_host &&
        !host_connected && !hid_cid) {
        uint32_t now = to_ms_since_boot(get_absolute_time());
        if ((int32_t)(now - next_dial_ms) >= 0) {
            next_dial_ms = now + 4000;
            hci_connection_t *conn =
                hci_connection_for_bd_addr_and_type(want_host, BD_ADDR_TYPE_ACL);
            if (conn && !host_secured) {
                gap_request_security_level(conn->con_handle, LEVEL_2);
            } else {
                uint16_t cid = 0;
                if (hid_device_connect(want_host, &cid) == ERROR_CODE_SUCCESS)
                    hid_cid = cid;   /* outgoing cid assigned immediately */
            }
        }
    }
}

/* ---------- core0 side ---------- */

static void pk_bt_post(uint8_t type, const uint8_t *data, size_t len) {
    uint32_t next = (cmd_head + 1) % BT_CMD_RING;
    if (next == cmd_tail || len > sizeof(cmd_ring[0].data)) return; /* drop */
    cmd_ring[cmd_head].type = type;
    cmd_ring[cmd_head].len = (uint8_t)len;
    memcpy((void *)cmd_ring[cmd_head].data, data, len);
    __dmb();
    cmd_head = next;
}

void pk_bt_init(void) { /* bring-up deferred to core1 */ }

void pk_bt_up(const char *seed, const char *name, const char *target) {
    char pl[192];
    int n = snprintf(pl, sizeof(pl), "%s|%s|%s", seed, name, target);
    if (n > 0) pk_bt_post(PK_MSG_BT_UP, (const uint8_t *)pl, (size_t)n);
}

void pk_bt_down(void) {
    pk_bt_post(PK_MSG_BT_DOWN, NULL, 0);
}

void pk_bt_pair(uint8_t seconds) {
    pk_bt_post(PK_MSG_BT_PAIR, &seconds, 1);
}

void pk_bt_lkey(const uint8_t *addr_key_type, size_t len) {
    if (addr_key_type && len >= 23)
        pk_bt_post(PK_MSG_BT_LKEY, addr_key_type, 23);
}

void pk_bt_recover(uint8_t mode) {
    pk_bt_post(PK_MSG_BT_RECOVER, &mode, 1);
}

void pk_bt_hid(uint8_t report_id, const uint8_t *data, size_t len) {
    if (!host_connected || !data || len > 31) return;
    uint8_t msg[32];
    msg[0] = report_id;
    memcpy(msg + 1, data, len);
    pk_bt_post(PK_MSG_BT_HID, msg, len + 1);
}

/* core0's per-iteration step: only mirrors state back to the zero —
 * never touches the chip */
void pk_bt_poll(void) {
    bool cur = host_connected;
    if (cur != state_sent) {
        state_sent = cur;
        uint8_t b = cur ? 1 : 0;
        pk_uart_send(PK_MSG_BT_STATE, 0, &b, 1);
    }
    if (rpt_pending) {
        uint8_t b[23];
        memcpy(b, (const void *)rpt, 23);
        __dmb();
        rpt_pending = false;
        pk_uart_send(PK_MSG_BT_LKEY_RPT, 0, b, 23);
    }
}

bool pk_bt_connected(void) { return host_connected; }
bool pk_bt_armed(void) { return bt_armed || want_armed; }

/* packed diag for GET_STATUS[30]: bit0 want_armed, bit1 stack inited,
 * bit2 armed, bit3 host connected, bit4 hci working */
uint8_t pk_bt_state_diag(void) {
    return (want_armed ? 1u : 0u) | (bt_inited ? 2u : 0u) |
           (bt_armed ? 4u : 0u) | (host_connected ? 8u : 0u) |
           (hci_working ? 16u : 0u);
}

/* packed ring diag for GET_STATUS[31]: low nibble cmd_head, high nibble
 * cmd_tail — tells whether uart commands ever landed on core1. the
 * init-stage counter doubles as a crash breadcrumb: if the pico wedges
 * or reboots inside pk_bt_stack_init, the last stage shows where */
uint8_t pk_bt_ring_diag(void) {
    return watchdog_hw->scratch[3]
               ? (uint8_t)watchdog_hw->scratch[3]
                                        : (uint8_t)((cmd_head & 0x0f) | ((cmd_tail & 0x0f) << 4));
}
/* connection/recovery diag for GET_STATUS[32..41] */
void pk_bt_conn_diag(uint8_t out[10]) {
    out[0] = diag_hci_event;
    out[1] = diag_hid_subevent;
    out[2] = diag_hid_status;
    out[3] = diag_disconnect;
    out[4] = diag_lkey_cmds;
    /* lk lookup for the wanted host: tells whether the pushed key is
     * actually retrievable (addr-order bugs would show here) */
    out[5] = diag_lkey_set ? 2 : 0;
    if (disc_until_ms) out[5] |= 4;
    if (bond_known) out[5] |= 8;
    out[5] |= diag_scan_enable << 4;
    if (lk_db && have_want_host) {
        link_key_t k; link_key_type_t t;
        if (lk_db->get_link_key(want_host, k, &t)) out[5] |= 1;
    }
    out[6] = diag_hardware_error;
    out[7] = diag_vendor_event;
    out[8] = diag_reset;
    out[9] = diag_recover;
}
