#ifndef PK_PROTOCOL_H
#define PK_PROTOCOL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PK_PROTOCOL_MAJOR 1u
#define PK_PROTOCOL_MINOR 0u
#define PK_MAGIC0 'P'
#define PK_MAGIC1 'K'
#define PK_HEADER_SIZE 8u
#define PK_CRC_SIZE 4u
#define PK_MAX_PAYLOAD 1056u
#define PK_MAX_FRAME_SIZE (PK_HEADER_SIZE + PK_MAX_PAYLOAD + PK_CRC_SIZE)
#define PK_MAX_ENCODED_SIZE (PK_MAX_FRAME_SIZE + (PK_MAX_FRAME_SIZE / 254u) + 2u)

#define PK_MSG_HELLO 0x01u
#define PK_MSG_GET_VERSION 0x02u
#define PK_MSG_GET_CAPABILITIES 0x03u
#define PK_MSG_PING 0x04u
#define PK_MSG_PONG 0x05u
#define PK_MSG_GET_STATUS 0x06u
#define PK_MSG_GET_STATS 0x07u
#define PK_MSG_RESET_STATS 0x08u
#define PK_MSG_HID_REPORT 0x09u
#define PK_MSG_ENTER_UPDATE 0x0au
#define PK_MSG_SET_BAUD 0x0bu
#define PK_MSG_REBOOT 0x0cu
#define PK_MSG_WATCHDOG_TEST 0x0du
#define PK_MSG_HID_CONSUMER 0x0eu
#define PK_MSG_HID_ACK_CTRL 0x0fu
#define PK_MSG_HID_COMPLETE 0x10u
#define PK_MSG_BOOT_OK 0x11u
#define PK_MSG_HID_LED 0x12u
#define PK_MSG_HID_MOUSE 0x13u
#define PK_MSG_HID_LED_QUERY 0x14u
/* explicit state sync — hid hold is never limited
 * by a timeout: the pico requests the full state after link
 * loss/recovery, and the daemon can order a voluntary release-all */
#define PK_MSG_HID_SYNC_REQUEST 0x15u  /* pico -> zero: send back the full state */
#define PK_MSG_HID_RELEASE_ALL 0x16u   /* zero -> pico: release all controls */
#define PK_MSG_HID_GAMEPAD 0x17u       /* zero -> pico: [aggregate id][16B HID gamepad] */
/* bt-pico transport: the pico w's own cyw43439 radios the hid
 * composite — a separate path from bt-zero (the zero's bcm43438,
 * throttled by its mini-uart). */
#define PK_MSG_BT_UP 0x18u         /* zero -> pico: "seed|name|target" — arm the bt service */
#define PK_MSG_BT_DOWN 0x19u       /* zero -> pico: power the bt service down */
#define PK_MSG_BT_STATE 0x1au      /* pico -> zero: [connected] host link status */
#define PK_MSG_BT_HID 0x1bu        /* zero -> pico: [report id][report bytes] */
#define PK_MSG_BT_PAIR 0x1cu       /* zero -> pico: [seconds] discoverable+pairable window */
#define PK_MSG_BT_LKEY 0x1du       /* zero -> pico: [bd_addr 6][link key 16][type 1] — push a stored key */
#define PK_MSG_BT_LKEY_RPT 0x1eu   /* pico -> zero: same layout — a newly learned link key to persist */
#define PK_MSG_BT_RECOVER 0x1fu    /* zero -> pico: [0=HCI Reset, 1=CYW43 power-cycle + BT reinit] */
#define PK_MSG_UPDATE_BEGIN 0x20u
#define PK_MSG_UPDATE_CHUNK 0x21u
#define PK_MSG_UPDATE_END 0x22u
#define PK_MSG_UPDATE_STATUS 0x23u
#define PK_MSG_BT_TLV 0x24u        /* zero -> pico: [tag u32][data] — restore one le bond tlv record */
#define PK_MSG_BT_TLV_RPT 0x25u    /* pico -> zero: same layout; tag-only = record deleted */
#define PK_MSG_GP_COUNT 0x27u      /* zero -> pico: [u8] gamepad slots to expose
                                    * (usb interfaces + ble report-map collections) */
#define PK_MSG_USB_LINK 0x28u      /* pico -> zero: [u8 mounted] — usb cable mount/umount event (push) */
#define PK_MSG_USB_ID 0x26u        /* zero -> pico: usb gadget identity — "<name>" product string,
                                    * empty = stay detached (path not solicited) */
#define PK_MSG_ACK 0x7eu
#define PK_MSG_NACK 0x7fu

#define PK_ERR_NONE 0u
#define PK_ERR_SHORT 1u
#define PK_ERR_BAD_MAGIC 2u
#define PK_ERR_BAD_VERSION 3u
#define PK_ERR_BAD_LENGTH 4u
#define PK_ERR_BAD_CRC 5u
#define PK_ERR_BAD_COBS 6u

typedef struct {
    uint8_t type;
    uint8_t protocol_major;
    uint8_t protocol_minor;
    uint16_t sequence;
    uint16_t payload_len;
    const uint8_t *payload;
    uint8_t payload_buffer[PK_MAX_PAYLOAD];
} pk_frame_t;

typedef void (*pk_frame_handler_t)(void *context, const pk_frame_t *frame);
typedef void (*pk_error_handler_t)(void *context, uint8_t error);

typedef struct {
    uint8_t encoded[PK_MAX_ENCODED_SIZE];
    size_t encoded_len;
    uint8_t decoded[PK_MAX_FRAME_SIZE];
    pk_frame_handler_t on_frame;
    pk_error_handler_t on_error;
    void *context;
    uint32_t rx_frames;
    uint32_t rx_errors;
} pk_rx_parser_t;

uint32_t pk_crc32(const uint8_t *data, size_t len);
size_t pk_cobs_encode(const uint8_t *input, size_t input_len, uint8_t *output, size_t output_cap);
size_t pk_cobs_decode(const uint8_t *input, size_t input_len, uint8_t *output, size_t output_cap);
size_t pk_encode_frame(uint8_t type, uint16_t sequence, const uint8_t *payload, uint16_t payload_len,
                       uint8_t *output, size_t output_cap);
uint8_t pk_decode_frame(const uint8_t *input, size_t input_len, pk_frame_t *frame);
size_t pk_encode_message(uint8_t type, uint16_t sequence, const uint8_t *payload, uint16_t payload_len,
                         uint8_t *output, size_t output_cap);
void pk_rx_parser_init(pk_rx_parser_t *parser, pk_frame_handler_t on_frame, pk_error_handler_t on_error, void *context);
void pk_rx_parser_push(pk_rx_parser_t *parser, uint8_t byte);

static inline void pk_put_u16le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static inline void pk_put_u32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static inline uint16_t pk_get_u16le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t pk_get_u32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

#ifdef __cplusplus
}
#endif

#endif
