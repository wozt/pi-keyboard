/* pk_bt — bt-pico transport: BLE HID over GATT (HOGP) served by the
 * pico 2 w's cyw43439 (spi bus + dedicated antenna). armed by the zero
 * over uart; forwards PK_MSG_BT_HID reports as att notifications.
 *
 * classic sdp/l2cap was retired: the chip's classic baseband proved
 * unreliable (docs/incident-0003) — the same radio works fine in LE.
 *
 * threading: cyw43 spi transactions block ~1ms — the reason the led
 * lives on core1. btstack therefore also runs entirely on core1:
 * cyw43_arch_poll() is only ever called there, and core0 hands work
 * over through an spsc ring. core0 never touches the chip while
 * emitting hid over usb.
 *
 * bond persistence: le_device_db_memory — ram only. a pico reboot
 * costs one re-pair on the host side (the ble irk/ltk cannot ride our
 * uart lkey channel, which speaks classic link keys); tlv flash is
 * documented but unsafe while core1 owns cyw43 traffic
 * (flash_safe_execute deadlock — see docs/incident-0003). */

#include "pk_bt.h"
#include "pk_protocol.h"
#include "pk_uart.h"
#include "pk_composite_desc.h"

#include <stdatomic.h>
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
#include "ble/att_db.h"
#include "ble/att_db_util.h"
#include "ble/le_device_db.h"
#include "ble/le_device_db_tlv.h"
#include "ble/sm.h"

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
static bd_addr_t want_host;
static volatile bool have_want_host;
static uint16_t con_handle = HCI_CON_HANDLE_INVALID;
static volatile bool link_encrypted;
static bd_addr_t peer_addr;
static uint8_t peer_addr_type;
/* connected via a resolvable private address that didn't match the
 * gate synchronously — identity proven later by sm resolving or
 * pairing; rejected then if it isn't the solicited host */
static volatile bool peer_verify_pending;
/* pairing window: PK_MSG_BT_PAIR accepts unbonded pairing for N s;
 * bonded peers always reconnect (selection stays daemon-driven) */
static uint32_t pair_until_ms;

/* ---------- report queue (core1 local) ---------- */
#define REPORT_QUEUE_SIZE 16
#define HID_REPORT_MAX_LEN 33   /* 1 report id + up to 32 bytes */
typedef struct {
    uint8_t id;
    uint8_t len;
    uint8_t data[32];
} hid_qitem;
static volatile hid_qitem report_q[REPORT_QUEUE_SIZE];
static volatile uint32_t q_head, q_tail;   /* head=writer(tail=reader, same core) */
static atomic_bool send_pending;
static uint32_t last_report_ms;            /* last report activity — drives
                                            * the heartbeat below */

/* led output report, core1 -> core0 single slot (PK_MSG_HID_LED) */
static volatile bool led_pending;
static volatile uint8_t led_state_rpt;

/* hid gatt mapping parsed from pk_composite_desc */
#define MAX_BLE_REPORTS 16
typedef struct {
    uint8_t id;
    uint8_t type;          /* 1 input, 2 output, 3 feature */
    uint16_t value_handle;
    uint16_t cccd_handle;  /* auto-added by att_db_util for notify reports */
    uint16_t cccd_state;   /* live cccd value served via att callbacks */
} hid_report_info_t;
static hid_report_info_t ble_reports[MAX_BLE_REPORTS];
static uint8_t num_ble_reports;
static uint16_t out_report_handle;           /* keyboard led output char */
static uint16_t protocol_mode_handle;
static uint16_t control_point_handle;
static uint16_t report_map_handle;
static uint8_t protocol_mode = 1;            /* report protocol mode */

static uint8_t adv_data[64];
static uint8_t adv_data_len;
static char bt_name[48];

/* diagnostics for GET_STATUS[32..41] */
static volatile uint8_t diag_hci_event;
static volatile uint8_t diag_sm_event;
static volatile uint8_t diag_att_status;     /* last att/conn-update status */
static volatile uint8_t diag_disconnect;
static volatile uint8_t diag_pair_cmds;      /* pair/adv cmds seen */
static volatile uint8_t diag_hardware_error;
static volatile uint8_t diag_vendor_event;
static volatile uint8_t diag_reset;
static volatile uint8_t diag_recover;
static volatile bool recover_requested;
static uint16_t diag_mtu;

static void bt_packet_handler(uint8_t packet_type, uint16_t channel,
                              uint8_t *packet, uint16_t packet_size);
static void sm_packet_handler(uint8_t packet_type, uint16_t channel,
                              uint8_t *packet, uint16_t packet_size);
static void att_packet_handler(uint8_t packet_type, uint16_t channel,
                               uint8_t *packet, uint16_t packet_size);

static btstack_packet_callback_registration_t hci_cb = {
    .callback = &bt_packet_handler
};
static btstack_packet_callback_registration_t sm_cb = {
    .callback = &sm_packet_handler
};

static bool pair_window_open(void) {
    return pair_until_ms &&
        (int32_t)(to_ms_since_boot(get_absolute_time()) - pair_until_ms) < 0;
}

static bool peer_bonded(void) {
    /* any le_device_db entry for this address means a bond exists */
    int n = le_device_db_count();
    for (int i = 0; i < n; i++) {
        int at; bd_addr_t a;
        le_device_db_info(i, &at, a, NULL);
        if (at == peer_addr_type && memcmp(a, peer_addr, 6) == 0)
            return true;
    }
    return false;
}

/* the solicited host may always (re)pair — covers a stale host bond
 * after a pico reboot dropped our ram bonds */
static bool is_want_peer(void) {
    return have_want_host && memcmp(peer_addr, want_host, 6) == 0;
}

static bool pair_accept(void) {
    return pair_window_open() || peer_bonded() || is_want_peer() ||
           peer_verify_pending;
}

/* ---------- gatt ---------- */

/* enumerate report ids/types by walking the descriptor — same logic as
 * the reference bridge, over our static composite map */
/* ---------- dynamic report map ----------
 * the composite map is [kbd][consumer][mouse][8 x gp collection].
 * the daemon pushes the live gamepad-slot count (PK_MSG_GP_COUNT):
 * the served map only carries that many gamepad collections — one
 * controller per live source on the host, not a fixed bank of eight */
static const uint8_t gp_map_block[] = { PK_GP_REPORT_DESC(0x04) };
#define GP_MAP_HEAD ((uint16_t)(sizeof(pk_composite_desc) - 8 * sizeof(gp_map_block)))
#define GP_ID_OFF   7u    /* report-id byte offset inside PK_GP_REPORT_DESC */

static uint8_t dyn_map[sizeof(pk_composite_desc)];
static uint16_t dyn_map_len;
static volatile uint8_t bt_gp_count = 8;

static void build_report_map(void) {
    memcpy(dyn_map, pk_composite_desc, GP_MAP_HEAD);
    dyn_map_len = GP_MAP_HEAD;
    for (uint8_t i = 0; i < bt_gp_count; i++) {
        memcpy(dyn_map + dyn_map_len, gp_map_block, sizeof(gp_map_block));
        dyn_map[dyn_map_len + GP_ID_OFF] = (uint8_t)(4 + i);
        dyn_map_len += (uint16_t)sizeof(gp_map_block);
    }
}

static void parse_report_map(void) {
    num_ble_reports = 0;
    uint8_t current_id = 0;
    /* the characteristic set is built from the FULL descriptor —
     * stable handles across count changes (a bonded host's cached
     * att db keeps working); only the served map value is trimmed */
    const uint8_t *d = pk_composite_desc;
    for (uint16_t i = 0; i < sizeof(pk_composite_desc);) {
        uint8_t item = d[i];
        uint16_t size = item & 0x03;
        if (size == 3) size = 4;
        uint8_t type = item & 0xFC;
        if (type == 0x84) {                    /* report id */
            if (i + 1 < sizeof(pk_composite_desc))
                current_id = d[i + 1];
        } else if (type == 0x80 || type == 0x90 || type == 0xB0) {
            uint8_t rtype = (type == 0x80) ? 1 : (type == 0x90) ? 2 : 3;
            bool found = false;
            for (int r = 0; r < num_ble_reports; r++)
                if (ble_reports[r].id == current_id &&
                    ble_reports[r].type == rtype) { found = true; break; }
            if (!found && num_ble_reports < MAX_BLE_REPORTS) {
                ble_reports[num_ble_reports].id = current_id;
                ble_reports[num_ble_reports].type = rtype;
                num_ble_reports++;
            }
        }
        i += size + 1;
    }
}

static void mark_dynamic(uint16_t handle);
static void build_gatt(void) {
    att_db_util_init();
    /* gap service */
    att_db_util_add_service_uuid16(0x1800);
    att_db_util_add_characteristic_uuid16(
        0x2A00, ATT_PROPERTY_READ, ATT_SECURITY_NONE, ATT_SECURITY_NONE,
        (uint8_t *)bt_name, (uint16_t)strlen(bt_name));
    static uint16_t appearance = 0x03C0;       /* generic hid */
    att_db_util_add_characteristic_uuid16(
        0x2A01, ATT_PROPERTY_READ, ATT_SECURITY_NONE, ATT_SECURITY_NONE,
        (uint8_t *)&appearance, 2);
    static const uint8_t ppcp[] = {0x0A,0x00, 0x0C,0x00, 0x00,0x00, 0x90,0x01};
    att_db_util_add_characteristic_uuid16(
        0x2A04, ATT_PROPERTY_READ, ATT_SECURITY_NONE, ATT_SECURITY_NONE,
        (uint8_t *)ppcp, sizeof(ppcp));

    /* device information */
    att_db_util_add_service_uuid16(0x180A);
    att_db_util_add_characteristic_uuid16(
        0x2A29, ATT_PROPERTY_READ, ATT_SECURITY_NONE, ATT_SECURITY_NONE,
        (uint8_t *)"pi-keyboard", 11);
    static uint8_t pnp_id[] = {0x02, 0x8A, 0x2E, 0x55, 0x61, 0x00, 0x01};
    att_db_util_add_characteristic_uuid16(
        0x2A50, ATT_PROPERTY_READ, ATT_SECURITY_NONE, ATT_SECURITY_NONE,
        pnp_id, 7);

    /* hid service 0x1812 */
    att_db_util_add_service_uuid16(0x1812);
    static uint8_t hid_info[] = {0x11, 0x01, 0x00, 0x02};
    att_db_util_add_characteristic_uuid16(
        0x2A4A, ATT_PROPERTY_READ, ATT_SECURITY_NONE, ATT_SECURITY_NONE,
        hid_info, 4);
    protocol_mode_handle = att_db_util_add_characteristic_uuid16(
        0x2A4E, ATT_PROPERTY_READ | ATT_PROPERTY_WRITE_WITHOUT_RESPONSE,
        ATT_SECURITY_NONE, ATT_SECURITY_NONE, &protocol_mode, 1);
    static uint8_t hid_control_point = 0;
    control_point_handle = att_db_util_add_characteristic_uuid16(
        0x2A4C, ATT_PROPERTY_WRITE_WITHOUT_RESPONSE, ATT_SECURITY_NONE,
        ATT_SECURITY_NONE, &hid_control_point, 1);
    /* report map — plaintext readable so hosts can identify the
     * composite before pairing */
    report_map_handle = att_db_util_add_characteristic_uuid16(
        0x2A4B, ATT_PROPERTY_READ, ATT_SECURITY_NONE, ATT_SECURITY_NONE,
        dyn_map, dyn_map_len);

    static uint8_t empty_report[32];
    static uint8_t rep_refs[MAX_BLE_REPORTS][2];
    out_report_handle = 0;
    for (int i = 0; i < num_ble_reports; i++) {
        uint16_t props = ATT_PROPERTY_READ;
        if (ble_reports[i].type == 1)
            props |= ATT_PROPERTY_NOTIFY;
        else
            props |= ATT_PROPERTY_WRITE | ATT_PROPERTY_WRITE_WITHOUT_RESPONSE;
        /* report values require encryption — subscribing the cccd is
         * what triggers pairing on a fresh host. att_db_util auto-adds a
         * DYNAMIC cccd at value_handle+1 — served via att callbacks */
        ble_reports[i].value_handle = att_db_util_add_characteristic_uuid16(
            0x2A4D, props, ATT_SECURITY_ENCRYPTED, ATT_SECURITY_ENCRYPTED,
            empty_report, sizeof(empty_report));
        ble_reports[i].cccd_handle =
            (props & ATT_PROPERTY_NOTIFY) ? ble_reports[i].value_handle + 1 : 0;
        if (ble_reports[i].type == 2 && ble_reports[i].id == 1)
            out_report_handle = ble_reports[i].value_handle;
        rep_refs[i][0] = ble_reports[i].id;
        rep_refs[i][1] = ble_reports[i].type;
        att_db_util_add_descriptor_uuid16(
            0x2908, ATT_PROPERTY_READ, ATT_SECURITY_NONE,
            ATT_SECURITY_NONE, rep_refs[i], 2);
    }

    /* att_db_util never marks value attributes DYNAMIC, but att_db only
     * permits writes to DYNAMIC handles — flip the flag on the writable
     * handles so protocol-mode, control-point and output-report writes
     * reach att_write_cb */
    /* att_copy_value's static path ignores the read offset (upstream
     * btstack bug since 2012) — blob reads of static values return the
     * data from offset 0. mark the map dynamic so reads go through
     * att_read_cb which honours the offset */
    mark_dynamic(report_map_handle);
    mark_dynamic(protocol_mode_handle);
    mark_dynamic(control_point_handle);
    for (int i = 0; i < num_ble_reports; i++) {
        if (ble_reports[i].type != 1)
            mark_dynamic(ble_reports[i].value_handle);
    }
}

/* walk the att_db_util record stream and set ATT_PROPERTY_DYNAMIC on a
 * value attribute. record layout: size u16, flags u16, handle u16, uuid,
 * data; stream ends on a zero size tag */
static void mark_dynamic(uint16_t handle) {
    if (!handle) return;
    uint8_t *db = (uint8_t *)att_db_util_get_address();
    uint32_t pos = 1; /* skip ATT_DB_VERSION byte */
    for (;;) {
        uint16_t size = little_endian_read_16(db, pos);
        if (size < 8) return;
        if (little_endian_read_16(db, pos + 4) == handle) {
            uint16_t flags = little_endian_read_16(db, pos + 2);
            little_endian_store_16(db, pos + 2, flags | ATT_PROPERTY_DYNAMIC);
            return;
        }
        pos += size;
    }
}

/* ---------- advertising ---------- */
static void build_adv(void) {
    uint8_t *p = adv_data;
    *p++ = 0x02; *p++ = BLUETOOTH_DATA_TYPE_FLAGS; *p++ = 0x06;
    uint8_t nl = (uint8_t)strlen(bt_name);
    *p++ = nl + 1; *p++ = BLUETOOTH_DATA_TYPE_COMPLETE_LOCAL_NAME;
    memcpy(p, bt_name, nl); p += nl;
    *p++ = 0x03; *p++ = BLUETOOTH_DATA_TYPE_COMPLETE_LIST_OF_16_BIT_SERVICE_CLASS_UUIDS;
    *p++ = ORG_BLUETOOTH_SERVICE_HUMAN_INTERFACE_DEVICE & 0xff;
    *p++ = ORG_BLUETOOTH_SERVICE_HUMAN_INTERFACE_DEVICE >> 8;
    *p++ = 0x03; *p++ = BLUETOOTH_DATA_TYPE_APPEARANCE;
    *p++ = 0xC0; *p++ = 0x03;
    adv_data_len = (uint8_t)(p - adv_data);
}

static volatile uint8_t diag_adv_rc;     /* [opcode<<4 | status] of last adv hci cmd */
static volatile uint8_t diag_hid_tx;         /* att notifications accepted */
static volatile uint8_t diag_hid_fail;       /* notify err / missing handle */
static volatile uint8_t diag_adv_calls;  /* advertisements_on invocations */

static void advertisements_on(void) {
    uint16_t iv = 0x0030;                    /* 30 ms */
    bd_addr_t null_addr = {0};
    gap_advertisements_set_params(iv, iv, 0, 0, null_addr, 0x07, 0x00);
    gap_advertisements_set_data(adv_data_len, adv_data);
    gap_advertisements_enable(1);
    diag_adv_calls++;
}

/* ---------- report pump ---------- */
static void typing_can_send_now(void) {
    hid_qitem it;
    while (q_tail != q_head) {
        memcpy(&it, (const void *)&report_q[q_tail], sizeof(it));
        uint16_t vh = 0;
        for (int i = 0; i < num_ble_reports; i++)
            if (ble_reports[i].id == it.id && ble_reports[i].type == 1) {
                vh = ble_reports[i].value_handle;
                break;
            }
        if (!vh) { diag_hid_fail++; q_tail = (q_tail + 1) % REPORT_QUEUE_SIZE; continue; }
        uint8_t st = att_server_notify(con_handle, vh, it.data, it.len);
        if (st == ERROR_CODE_SUCCESS) {
            diag_hid_tx++;
            q_tail = (q_tail + 1) % REPORT_QUEUE_SIZE;
        } else {
            diag_hid_fail++;
            att_server_request_can_send_now_event(con_handle);
            return;
        }
    }
}

/* ---------- att write (led output report) ---------- */
static uint16_t att_read_cb(hci_con_handle_t h, uint16_t attr,
                            uint16_t offset, uint8_t *buf, uint16_t bufsize) {
    (void)h;
    for (int i = 0; i < num_ble_reports; i++) {
        if (ble_reports[i].cccd_handle == attr) {
            return att_read_callback_handle_little_endian_16(
                ble_reports[i].cccd_state, offset, buf, bufsize);
        }
    }
    if (attr == report_map_handle) {
        return att_read_callback_handle_blob(
            dyn_map, dyn_map_len, offset, buf, bufsize);
    }
    if (attr == protocol_mode_handle && offset == 0) {
        if (buf && bufsize >= 1) buf[0] = protocol_mode;
        return 1;
    }
    return 0;
}

static int att_write_cb(hci_con_handle_t h, uint16_t attr, uint16_t mode,
                        uint16_t offset, uint8_t *buf, uint16_t bufsize) {
    (void)h; (void)mode; (void)offset;
    if (attr == out_report_handle && bufsize >= 1) {
        led_state_rpt = buf[0];
        __dmb();
        led_pending = true;
        return 0;
    }
    if (attr == protocol_mode_handle && bufsize >= 1) {
        protocol_mode = buf[0];
        return 0;
    }
    for (int i = 0; i < num_ble_reports; i++) {
        if (ble_reports[i].cccd_handle == attr && bufsize == 2) {
            ble_reports[i].cccd_state = little_endian_read_16(buf, 0);
            return 0;
        }
    }
    return 0;
}

/* ---------- event handlers ---------- */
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
        packet_size >= 6 && little_endian_read_16(packet, 3) == 0x0c03)
        diag_reset = (uint8_t)(2u + packet[5]);
    /* capture status of advert-related hci commands (LE set adv
     * params/data/enable = 0x2006/0x2008/0x200a) — silent failures
     * leave the radio armed but invisible */
    if (diag_hci_event == HCI_EVENT_COMMAND_COMPLETE && packet_size >= 6) {
        uint16_t op = little_endian_read_16(packet, 3);
        if (op == 0x2006 || op == 0x2008 || op == 0x200a)
            diag_adv_rc = (uint8_t)((op & 0x0f) << 4) | (packet[5] & 0x0f);
    }
    if (diag_hci_event == HCI_EVENT_COMMAND_STATUS && packet_size >= 6) {
        uint16_t op = little_endian_read_16(packet, 4);
        if (op == 0x2006 || op == 0x2008 || op == 0x200a)
            diag_adv_rc = (uint8_t)((op & 0x0f) << 4) | (packet[2] & 0x0f);
    }
    switch (diag_hci_event) {
        case BTSTACK_EVENT_STATE:
            hci_working = btstack_event_state_get_state(packet) == HCI_STATE_WORKING;
            if (hci_working && bt_armed) advertisements_on();
            break;
        case HCI_EVENT_DISCONNECTION_COMPLETE:
            diag_disconnect = hci_event_disconnection_complete_get_reason(packet);
            con_handle = HCI_CON_HANDLE_INVALID;
            host_connected = false;
            link_encrypted = false;
            peer_verify_pending = false;
            /* drop queued reports — never send stale input after a
             * reconnection */
            q_head = q_tail = 0;
            if (bt_armed) advertisements_on();
            break;
        case HCI_EVENT_ENCRYPTION_CHANGE:
            if (packet[2] == ERROR_CODE_SUCCESS && packet[5] != 0) {
                link_encrypted = true;
                host_connected = true;
                gap_request_connection_parameter_update(
                    con_handle, 10, 12, 0, 400);
            } else if (con_handle != HCI_CON_HANDLE_INVALID) {
                /* never delete the bond on an encryption failure — a
                 * dropped link heals by reconnecting; a deleted bond
                 * forces a destructive re-pair on both sides */
                gap_disconnect(con_handle);
            }
            break;
        case HCI_EVENT_LE_META:
            if (hci_event_le_meta_get_subevent_code(packet) ==
                    HCI_SUBEVENT_LE_CONNECTION_COMPLETE ||
                hci_event_le_meta_get_subevent_code(packet) ==
                    HCI_SUBEVENT_LE_ENHANCED_CONNECTION_COMPLETE_V1) {
                if (packet[3] != ERROR_CODE_SUCCESS) {
                    if (bt_armed) advertisements_on();
                    break;
                }
                con_handle = packet[4] | (packet[5] << 8);
                peer_addr_type = packet[7];
                reverse_bd_addr(&packet[8], peer_addr);
                link_encrypted = false;
                peer_verify_pending = false;
                q_head = q_tail = 0;
                /* a resolvable private address cannot be compared to
                 * the wanted host yet — sm resolves it asynchronously;
                 * verified in IDENTITY_RESOLVING_* / IDENTITY_CREATED */
                bool rpa = peer_addr_type == 1 &&
                           (peer_addr[0] & 0xC0) == 0x40;
                /* host selection — the patchbay is the only truth:
                 * with a target mac set, ONLY it may proceed (a bonded
                 * peer that lost its solicitation is dropped like any
                 * stranger); without one, bonded peers attach, fresh
                 * ones need the pairing window */
                if (have_want_host
                        ? memcmp(peer_addr, want_host, 6) != 0
                        : !peer_bonded() && !pair_window_open()) {
                    if (!rpa) {
                        gap_disconnect(con_handle);
                        con_handle = HCI_CON_HANDLE_INVALID;
                        break;
                    }
                    peer_verify_pending = true;
                }
                /* bonded hosts restore encryption with their stored
                 * ltk themselves — a security request would just spam
                 * "unexpected SMP command 0x0b" on the kernel side.
                 * for a fresh peer it is the nudge that starts pairing.
                 * rpa peers: the resolving events drive the next step */
                if (!rpa && !peer_bonded())
                    sm_request_pairing(con_handle);
            }
            break;
        default:
            break;
    }
}

static void sm_packet_handler(uint8_t packet_type, uint16_t channel,
                              uint8_t *packet, uint16_t packet_size) {
    (void)channel; (void)packet_size;
    if (packet_type != HCI_EVENT_PACKET) return;
    diag_sm_event = hci_event_packet_get_type(packet);
    switch (diag_sm_event) {
        case SM_EVENT_JUST_WORKS_REQUEST:
            if (pair_accept())
                sm_just_works_confirm(
                    sm_event_just_works_request_get_handle(packet));
            else
                gap_disconnect(sm_event_just_works_request_get_handle(packet));
            break;
        case SM_EVENT_NUMERIC_COMPARISON_REQUEST:
            if (pair_accept())
                sm_numeric_comparison_confirm(
                    sm_event_numeric_comparison_request_get_handle(packet));
            else
                gap_disconnect(
                    sm_event_numeric_comparison_request_get_handle(packet));
            break;
        case SM_EVENT_AUTHORIZATION_REQUEST:
            if (pair_accept())
                sm_authorization_grant(
                    sm_event_authorization_request_get_handle(packet));
            else
                sm_authorization_decline(
                    sm_event_authorization_request_get_handle(packet));
            break;
        case SM_EVENT_IDENTITY_RESOLVING_SUCCEEDED: {
            /* rpa peer proved to be a stored bond — the resolved
             * identity must still be the solicited host */
            bd_addr_t id;
            sm_event_identity_resolving_succeeded_get_identity_address(
                packet, id);
            peer_verify_pending = false;
            if (have_want_host && memcmp(id, want_host, 6) != 0) {
                /* wrong identity — drop the link but keep the stored
                 * bond: deleting it while the peer keeps its own half
                 * produces the permanent key-mismatch death spiral */
                gap_disconnect(con_handle);
                con_handle = HCI_CON_HANDLE_INVALID;
            }
            break;
        }
        case SM_EVENT_IDENTITY_RESOLVING_FAILED:
            /* unresolvable rpa while solicited: pairing reveals the
             * identity — checked in IDENTITY_CREATED */
            if (peer_verify_pending &&
                (have_want_host || pair_window_open())) {
                sm_request_pairing(con_handle);
            } else {
                gap_disconnect(con_handle);
                con_handle = HCI_CON_HANDLE_INVALID;
            }
            break;
        case SM_EVENT_IDENTITY_CREATED: {
            /* fresh bond recorded — the revealed identity must be the
             * solicited host, else drop the link. the just-created
             * bond is left in place: it is harmless, and deleting
             * bonds from an event handler has repeatedly caused
             * unrecoverable mismatches */
            bd_addr_t id;
            sm_event_identity_created_get_identity_address(packet, id);
            peer_verify_pending = false;
            if (have_want_host && memcmp(id, want_host, 6) != 0) {
                gap_disconnect(con_handle);
                con_handle = HCI_CON_HANDLE_INVALID;
            }
            break;
        }
        case SM_EVENT_PAIRING_COMPLETE:
            diag_att_status = sm_event_pairing_complete_get_status(packet);
            break;
        default:
            break;
    }
}

static void att_packet_handler(uint8_t packet_type, uint16_t channel,
                               uint8_t *packet, uint16_t packet_size) {
    (void)channel; (void)packet_size;
    if (packet_type != HCI_EVENT_PACKET) return;
    uint8_t t = hci_event_packet_get_type(packet);
    if (t == ATT_EVENT_CAN_SEND_NOW) {
        atomic_store(&send_pending, false);
        typing_can_send_now();
    } else if (t == ATT_EVENT_MTU_EXCHANGE_COMPLETE) {
        diag_mtu = att_event_mtu_exchange_complete_get_MTU(packet);
    }
}

/* ---------- in-ram tlv store for le_device_db_tlv ---------- */
#define RAM_TLV_MAX_ENTRIES 24
#define RAM_TLV_VALUE_SIZE  160
typedef struct {
    uint32_t tag;
    uint16_t len;
    uint8_t  used;
    uint8_t  data[RAM_TLV_VALUE_SIZE];
} ram_tlv_entry_t;
static ram_tlv_entry_t ram_tlv[RAM_TLV_MAX_ENTRIES];

static ram_tlv_entry_t *ram_tlv_find(uint32_t tag) {
    for (int i = 0; i < RAM_TLV_MAX_ENTRIES; i++) {
        if (ram_tlv[i].used && ram_tlv[i].tag == tag) return &ram_tlv[i];
    }
    return NULL;
}

static ram_tlv_entry_t *ram_tlv_slot(uint32_t tag) {
    ram_tlv_entry_t *free_slot = NULL;
    for (int i = 0; i < RAM_TLV_MAX_ENTRIES; i++) {
        if (ram_tlv[i].used && ram_tlv[i].tag == tag) return &ram_tlv[i];
        if (!ram_tlv[i].used && !free_slot) free_slot = &ram_tlv[i];
    }
    return free_slot;
}

static int ram_tlv_get(void *ctx, uint32_t tag, uint8_t *buffer, uint32_t buffer_size) {
    (void)ctx;
    for (int i = 0; i < RAM_TLV_MAX_ENTRIES; i++) {
        if (ram_tlv[i].used && ram_tlv[i].tag == tag) {
            uint16_t n = ram_tlv[i].len < buffer_size ? ram_tlv[i].len
                                                    : (uint16_t)buffer_size;
            memcpy(buffer, ram_tlv[i].data, n);
            return n;
        }
    }
    return 0;
}

/* tlv mutations reported back to the zero for persistence:
 * core1 (btstack context) enqueues, core0 drains onto the uart in
 * pk_bt_poll — PK_MSG_BT_TLV_RPT frames, tag-only = deleted */
struct tlv_rpt {
    uint32_t tag;
    uint16_t len;
    uint8_t data[RAM_TLV_VALUE_SIZE];
};
#define TLV_RPT_RING 8
static volatile struct tlv_rpt tlv_rpt[TLV_RPT_RING];
static volatile uint32_t tlv_rpt_head, tlv_rpt_tail;
static volatile uint8_t diag_tlv_queued, diag_tlv_sent, diag_tlv_dropped;
static volatile uint8_t diag_tlv_applied;    /* restore records processed */
/* set while injecting daemon-pushed records — don't echo restores
 * back as newly learned bonds */
static volatile bool tlv_restore_active;

static void tlv_rpt_push(uint32_t tag, const uint8_t *data, uint32_t size) {
    if (tlv_restore_active) return;
    uint32_t next = (tlv_rpt_head + 1) % TLV_RPT_RING;
    if (next == tlv_rpt_tail) { diag_tlv_dropped++; return; }
    tlv_rpt[tlv_rpt_head].tag = tag;
    tlv_rpt[tlv_rpt_head].len = (uint16_t)size;
    if (size) memcpy((void *)tlv_rpt[tlv_rpt_head].data, data, size);
    __dmb();
    tlv_rpt_head = next;
    diag_tlv_queued++;
}

static int ram_tlv_store(void *ctx, uint32_t tag, const uint8_t *data, uint32_t size) {
    (void)ctx;
    ram_tlv_entry_t *e = ram_tlv_slot(tag);
    if (!e || size > RAM_TLV_VALUE_SIZE) return -1;
    e->used = 1;
    e->tag = tag;
    e->len = (uint16_t)size;
    memcpy(e->data, data, size);
    tlv_rpt_push(tag, data, size);
    return 0;
}

static void ram_tlv_delete(void *ctx, uint32_t tag) {
    (void)ctx;
    for (int i = 0; i < RAM_TLV_MAX_ENTRIES; i++) {
        if (ram_tlv[i].used && ram_tlv[i].tag == tag) ram_tlv[i].used = 0;
    }
    tlv_rpt_push(tag, NULL, 0);
}

static const btstack_tlv_t ram_tlv_impl = {
    ram_tlv_get, ram_tlv_store, ram_tlv_delete
};

/* ---------- stack init ---------- */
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
    hci_set_chipset(btstack_chipset_cyw43_instance());
    watchdog_hw->scratch[3] = 5;

    l2cap_init();
    sm_init();
    sm_set_io_capabilities(IO_CAPABILITY_NO_INPUT_NO_OUTPUT);
    sm_set_authentication_requirements(
        SM_AUTHREQ_SECURE_CONNECTION | SM_AUTHREQ_BONDING);
    /* ram-backed tlv store for le_device_db — bonds survive
     * reconnects within this boot; a reboot costs one re-pair.
     * le_device_db_memory.c is compiled out by NVM_NUM_DEVICE_DB_ENTRIES,
     * and btstack_tlv_none would blackhole every store — so we provide a
     * static table here */
    le_device_db_tlv_configure(&ram_tlv_impl, NULL);
    le_device_db_init();

    build_report_map();
    parse_report_map();
    build_gatt();
    att_server_init(att_db_util_get_address(), att_read_cb, att_write_cb);

    hci_add_event_handler(&hci_cb);
    sm_add_event_handler(&sm_cb);
    att_server_register_packet_handler(att_packet_handler);
    watchdog_hw->scratch[3] = 8;

    hci_power_control(HCI_POWER_ON);
    __dmb();
    bt_inited = true;
    watchdog_hw->scratch[3] = 10;
}

static void pk_bt_apply_up(const struct bt_cmd *c) {
    /* payload "seed|name|target" */
    watchdog_hw->scratch[3] = 0xa0;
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
    /* bt_name must exist before the gatt db is built — the device
     * name carries the transport tag so the host sees one device per
     * path: "<agg>-bt-pico" */
    snprintf(bt_name, sizeof(bt_name), "%s-bt-pico", (const char *)want_name);
    if (!bt_inited) { pk_bt_stack_init(); if (!bt_inited) return; }
    build_adv();
    bt_armed = true;
    const char *target = s2 ? s2 + 1 : "";
    have_want_host = strcmp(target, "any") != 0 &&
                     sscanf_bd_addr(target, want_host) != 0;
    /* retarget while connected: the held peer must pass the new gate —
     * drop it before it can keep streaming to the stale pc */
    if (con_handle != HCI_CON_HANDLE_INVALID &&
        (have_want_host ? memcmp(peer_addr, want_host, 6) != 0
                        : !peer_bonded() && !pair_window_open()))
        gap_disconnect(con_handle);
    if (hci_working) advertisements_on();
    watchdog_hw->scratch[3] = 0xb0;
}

/* ---------- recovery (cyw43 cycle — kept as a diagnostic) ---------- */
static void pk_bt_recover_cyw43(void) {
    if (!bt_inited) return;
    diag_recover = 1;
    watchdog_hw->scratch[3] = 0xc0;
    bt_inited = false;
    bt_armed = false;
    hci_working = false;
    host_connected = false;
    link_encrypted = false;
    con_handle = HCI_CON_HANDLE_INVALID;
    state_sent = false;
    cyw43_arch_deinit();
    watchdog_hw->scratch[3] = 0xc1;
    int rc = cyw43_arch_init();
    if (rc != 0) {
        diag_recover = (uint8_t)(0x80u | ((unsigned)-rc & 0x7fu));
        return;
    }
    pk_bt_stack_init();
    if (!bt_inited) { diag_recover = 0x80u; return; }
    if (want_armed) {
        snprintf(bt_name, sizeof(bt_name), "%s-bt-pico", (const char *)want_name);
        build_adv();
        bt_armed = true;
        if (hci_working) advertisements_on();
    }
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
                state_sent = false;
                pk_bt_apply_up(&c);
                break;
            case PK_MSG_BT_DOWN:
                want_armed = false;
                bt_armed = false;
                if (bt_inited) {
                    gap_advertisements_enable(0);
                    if (con_handle != HCI_CON_HANDLE_INVALID)
                        gap_disconnect(con_handle);
                }
                break;
            case PK_MSG_BT_PAIR:
                diag_pair_cmds++;
                if (bt_inited && bt_armed) {
                    pair_until_ms = to_ms_since_boot(get_absolute_time()) +
                                    (c.len >= 1 && c.data[0] ? c.data[0] : 60) * 1000u;
                    if (!host_connected && hci_working)
                        advertisements_on();
                }
                break;
            case PK_MSG_BT_LKEY:
                /* classic link keys don't map onto ble bonds — the
                 * daemon may still push them; consume + ignore */
                break;
            case PK_MSG_BT_TLV: {
                /* restore one persisted le_device_db tlv record. never
                 * overwrite a present tag: a fresh bond landed on the
                 * same index this boot must not regress to the
                 * daemon's stale snapshot */
                if (c.len < 4) break;
                uint32_t tag = little_endian_read_32(
                    (const uint8_t *)c.data, 0);
                tlv_restore_active = true;
                if (c.len == 4) {
                    ram_tlv_delete(NULL, tag);
                    le_device_db_tlv_configure(&ram_tlv_impl, NULL);
                } else if (!ram_tlv_find(tag)) {
                    ram_tlv_store(NULL, tag,
                                  (const uint8_t *)c.data + 4,
                                  c.len - 4);
                    /* entry_map is a configure-time cache — rescan
                     * so the restored record exists to the db */
                    le_device_db_tlv_configure(&ram_tlv_impl, NULL);
                }
                tlv_restore_active = false;
                /* received AND processed — a skipped record (tag
                 * already present) counts too: the resulting state
                 * matches what the daemon pushed */
                diag_tlv_applied++;
                break;
            }
            case PK_MSG_BT_RECOVER:
                if (c.len && c.data[0] == 1) {
                    recover_requested = true;
                } else if (bt_inited && hci_working) {
                    diag_reset = 1;
                    hci_send_cmd(&hci_reset);
                }
                break;
            case PK_MSG_BT_HID:
                if (bt_inited && host_connected && link_encrypted &&
                    con_handle != HCI_CON_HANDLE_INVALID &&
                    c.len >= 2 && c.len - 1 <= 32) {
                    uint32_t next = (q_head + 1) % REPORT_QUEUE_SIZE;
                    if (next == q_tail) {
                        /* queue full: hid is state-based — drop the
                         * oldest, keep the newest */
                        q_tail = (q_tail + 1) % REPORT_QUEUE_SIZE;
                    }
                    report_q[q_head].id = c.data[0];
                    memcpy((void *)report_q[q_head].data,
                           (const void *)c.data + 1, c.len - 1);
                    report_q[q_head].len = (uint8_t)(c.len - 1);
                    __dmb();
                    q_head = next;
                    last_report_ms = to_ms_since_boot(get_absolute_time());
                    if (!atomic_exchange(&send_pending, true)) {
                        att_server_request_can_send_now_event(con_handle);
                    }
                }
                break;
            case PK_MSG_GP_COUNT:
                /* gamepad slots changed — the map is served live via
                 * att_read_cb and handles are stable, so a plain
                 * reconnect re-reads the new shape (no radio bounce) */
                if (c.len >= 1 && c.data[0] != bt_gp_count) {
                    bt_gp_count = c.data[0] <= 8 ? c.data[0] : 8;
                    build_report_map();
                    if (con_handle != HCI_CON_HANDLE_INVALID)
                        gap_disconnect(con_handle);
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
    /* heartbeat: while the host has the consumer report subscribed,
     * emit a benign usage-0 report every ~1s so the pc agent can
     * prove the notify path is live end-to-end — hogp's silent
     * partial-attach drops reports with no other host-visible
     * symptom, and an idle user produces no traffic to tell the
     * two apart */
    if (host_connected && link_encrypted &&
        con_handle != HCI_CON_HANDLE_INVALID) {
        uint32_t now = to_ms_since_boot(get_absolute_time());
        if ((int32_t)(now - last_report_ms) >= 1000) {
            last_report_ms = now;
            static const uint8_t zero[2] = {0, 0};
            for (int i = 0; i < num_ble_reports; i++)
                if (ble_reports[i].id == 2 && ble_reports[i].type == 1 &&
                    (ble_reports[i].cccd_state & 1u)) {
                    att_server_notify(con_handle,
                                      ble_reports[i].value_handle, zero, 2);
                    break;
                }
        }
    }
    if (bt_inited) cyw43_arch_poll();
}

/* ---------- core0 side ---------- */

static void pk_bt_post(uint8_t type, const uint8_t *data, size_t len) {
    uint32_t next = (cmd_head + 1) % BT_CMD_RING;
    if (next == cmd_tail || len > sizeof(cmd_ring[0].data)) return;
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

void pk_bt_tlv(const uint8_t *record, size_t len) {
    if (record && len >= 4) pk_bt_post(PK_MSG_BT_TLV, record, len);
}

void pk_bt_recover(uint8_t mode) {
    pk_bt_post(PK_MSG_BT_RECOVER, &mode, 1);
}

static uint8_t gp_count_core0 = 8;

void pk_bt_gpcount(uint8_t n) {
    if (n > 8) n = 8;
    if (n == gp_count_core0) return;
    gp_count_core0 = n;
    pk_bt_post(PK_MSG_GP_COUNT, &n, 1);
}

void pk_bt_hid(uint8_t report_id, const uint8_t *data, size_t len) {
    if (!host_connected || !data || len > 31) return;
    uint8_t msg[32];
    msg[0] = report_id;
    memcpy(msg + 1, data, len);
    pk_bt_post(PK_MSG_BT_HID, msg, len + 1);
}

/* core0's per-iteration step: mirrors state and the led mailbox back
 * to the zero — never touches the chip */
void pk_bt_poll(void) {
    /* extended state: [connected][encrypted][peer addr_type][peer 6] —
     * resent whenever any field flips */
    static uint8_t prev[9];
    uint8_t st[9] = {0};
    st[0] = host_connected ? 1 : 0;
    st[1] = link_encrypted ? 1 : 0;
    if (host_connected) {
        st[2] = peer_addr_type;
        memcpy(st + 3, (const void *)peer_addr, 6);
    }
    if (memcmp(st, prev, sizeof(st)) || !state_sent) {
        state_sent = true;
        memcpy(prev, st, sizeof(st));
        pk_uart_send(PK_MSG_BT_STATE, 0, st, sizeof(st));
    }
    /* bond db mutations → the zero persists them and pushes the
     * snapshot back on the next arm (PK_MSG_BT_TLV) */
    while (tlv_rpt_tail != tlv_rpt_head) {
        uint8_t buf[4 + RAM_TLV_VALUE_SIZE];
        uint32_t t = tlv_rpt_tail;
        uint16_t l = tlv_rpt[t].len;
        if (l > RAM_TLV_VALUE_SIZE) l = 0;
        little_endian_store_32(buf, 0, tlv_rpt[t].tag);
        if (l) memcpy(buf + 4, (const void *)tlv_rpt[t].data, l);
        __dmb();
        tlv_rpt_tail = (t + 1) % TLV_RPT_RING;
        if (pk_uart_send(PK_MSG_BT_TLV_RPT, 0, buf, 4u + l))
            diag_tlv_sent++;
    }
    if (led_pending) {
        uint8_t b = led_state_rpt;
        __dmb();
        led_pending = false;
        pk_uart_send(PK_MSG_HID_LED, 0, &b, 1);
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

uint8_t pk_bt_ring_diag(void) {
    return watchdog_hw->scratch[3]
               ? (uint8_t)watchdog_hw->scratch[3]
                                        : (uint8_t)((cmd_head & 0x0f) | ((cmd_tail & 0x0f) << 4));
}

/* conn/recovery diag for GET_STATUS[32..41] */
void pk_bt_conn_diag(uint8_t out[10]) {
    out[0] = diag_hci_event;
    out[1] = diag_sm_event;
    out[2] = diag_att_status;
    out[3] = diag_disconnect;
    out[4] = diag_pair_cmds;
    out[5] = (con_handle != HCI_CON_HANDLE_INVALID ? 1 : 0) |
             (link_encrypted ? 2 : 0) | (pair_window_open() ? 4 : 0) |
             (peer_bonded() ? 8 : 0);
    out[6] = diag_hardware_error;
    out[7] = diag_vendor_event;
    out[8] = diag_reset;
    out[9] = diag_recover;
}

/* packed adv diag for GET_STATUS[45]: full rc byte + call counter */
uint8_t pk_bt_adv_diag(void) {
    return diag_adv_rc;
}

uint8_t pk_bt_adv_calls_diag(void) {
    return diag_adv_calls;
}

void pk_bt_tlv_diag(uint8_t out[4]) {
    out[0] = (uint8_t)le_device_db_count();
    out[1] = diag_tlv_queued;
    out[2] = diag_tlv_sent;
    out[3] = diag_tlv_dropped;
}

uint8_t pk_bt_tlv_applied_diag(void) {
    return diag_tlv_applied;
}

void pk_bt_hid_diag(uint8_t out[2]) {
    out[0] = diag_hid_tx;
    out[1] = diag_hid_fail;
}
