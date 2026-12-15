#ifndef PK_BTSTACK_CONFIG_H
#define PK_BTSTACK_CONFIG_H

/* bt-pico transport: BLE HID over GATT (HOGP) on the pico 2 w's
 * cyw43439 — composite kbd/consumer/mouse/gamepads as att
 * notifications. classic sdp/l2cap was removed after the cyw43439
 * classic baseband proved unreliable (docs/incident-0003).
 * ENABLE_BLE itself arrives via pico_btstack_ble's -D. */
#define ENABLE_LOG_INFO
#define ENABLE_LOG_ERROR
#define ENABLE_PRINTF_HEXDUMP

#ifdef ENABLE_BLE
#define ENABLE_LE_PERIPHERAL
#define ENABLE_LE_SECURE_CONNECTIONS
#define ENABLE_LE_DATA_LENGTH_EXTENSION
#define ENABLE_L2CAP_LE_CREDIT_BASED_FLOW_CONTROL_MODE
#endif

#ifdef ENABLE_CLASSIC
#define ENABLE_L2CAP_ENHANCED_RETRANSMISSION_MODE
#endif

#define HCI_OUTGOING_PRE_BUFFER_SIZE 4
#define HCI_ACL_PAYLOAD_SIZE (1691 + 4)
#define HCI_ACL_CHUNK_SIZE_ALIGNMENT 4
#define HCI_INCOMING_PRE_BUFFER_SIZE 14
#define MAX_NR_BTSTACK_LINK_KEY_DB_MEMORY_ENTRIES 2
#define MAX_NR_GATT_CLIENTS 0
#define MAX_NR_HCI_CONNECTIONS 2
#define MAX_NR_LE_DEVICE_DB_ENTRIES 16
#define MAX_NR_L2CAP_CHANNELS 4
#define MAX_NR_L2CAP_SERVICES 3
#define MAX_NR_SERVICE_RECORD_ITEMS 4
#define MAX_NR_SM_LOOKUP_ENTRIES 4
#define MAX_NR_WHITELIST_ENTRIES 4

/* limit acl buffers to avoid cyw43 shared bus overrun */
#define MAX_NR_CONTROLLER_ACL_BUFFERS 3
#define MAX_NR_CONTROLLER_SCO_PACKETS 3

#define ENABLE_HCI_CONTROLLER_TO_HOST_FLOW_CONTROL
#define HCI_HOST_ACL_PACKET_LEN 1024
#define HCI_HOST_ACL_PACKET_NUM 3
#define HCI_HOST_SCO_PACKET_LEN 120
#define HCI_HOST_SCO_PACKET_NUM 3

/* bonding keys db — RAM-backed. le_device_db_tlv.c is compiled
 * unconditionally by pico_btstack_ble and requires
 * NVM_NUM_DEVICE_DB_ENTRIES to be defined; pk_bt.c configures it with a
 * static in-RAM btstack_tlv store, so bonds survive connections but not
 * reboots. flash persistence stays disabled — see docs/incident-0003 /
 * phase-0006 for the flash_safe_execute vs core1-cyw43 deadlock
 * analysis */
#define NVM_NUM_DEVICE_DB_ENTRIES 16
#define NVM_NUM_LINK_KEYS 16

/* fixed-size att db — the composite hids service is built with
 * att_db_util at runtime (~40 attributes) */
#define MAX_ATT_DB_SIZE 8192

#define HAVE_EMBEDDED_TIME_MS
#define HAVE_ASSERT

#define HCI_RESET_RESEND_TIMEOUT_MS 1000

#define ENABLE_SOFTWARE_AES128
#define ENABLE_MICRO_ECC_FOR_LE_SECURE_CONNECTIONS

#endif
