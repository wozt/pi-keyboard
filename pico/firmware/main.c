#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "pico/stdlib.h"
#include "pico/bootrom.h"
#include "boot/picoboot_constants.h"
#include "hardware/uart.h"
#include "hardware/watchdog.h"
#include "tusb.h"

#include "pk_protocol.h"
#include "pk_uart.h"
#include "pk_boot_control.h"
#include "pk_status_led.h"

#ifndef PK_FIRMWARE_VERSION
#define PK_FIRMWARE_VERSION "PI-KEYBOARD 0001-A"
#endif
#ifndef PK_IMAGE_VERSION_MAJOR
#define PK_IMAGE_VERSION_MAJOR 1
#endif
#ifndef PK_IMAGE_VERSION_MINOR
#define PK_IMAGE_VERSION_MINOR 0
#endif

static uint16_t next_sequence = 100;
static uint32_t rx_frames;
static uint32_t tx_frames;
static uint32_t rx_errors;
static uint32_t hid_reports;
static uint32_t hid_dropped;
static bool reboot_to_update;
static bool reboot_normal_pending;
static int8_t active_partition = -1;
static bool explicit_buy_done;
static __attribute__((aligned(4))) uint8_t rom_workarea[4096];

static void neutral_keyboard(void) {
    if (tud_mounted() && tud_hid_ready()) {
        tud_hid_keyboard_report(0, 0, NULL);
    }
}

static void send_version(uint16_t sequence) {
    uint8_t payload[48];
    memset(payload, 0, sizeof(payload));
    payload[0] = 2;
    payload[1] = PK_PROTOCOL_MAJOR;
    payload[2] = PK_PROTOCOL_MINOR;
    payload[3] = (uint8_t)active_partition;
    pk_put_u32le(payload + 4, to_ms_since_boot(get_absolute_time()));
    pk_put_u32le(payload + 8, pk_uart_baud());
    strncpy((char *)(payload + 12), PK_FIRMWARE_VERSION, 35);
    pk_uart_send(PK_MSG_GET_VERSION, sequence, payload, sizeof(payload));
    tx_frames++;
}

static void send_capabilities(uint16_t sequence) {
    uint8_t payload[16];
    pk_put_u32le(payload, 0x000000ffu);
    pk_put_u32le(payload + 4, PK_MAX_PAYLOAD);
    pk_put_u32le(payload + 8, 8u);
    pk_put_u32le(payload + 12, 0u);
    pk_uart_send(PK_MSG_GET_CAPABILITIES, sequence, payload, sizeof(payload));
    tx_frames++;
}

static void send_status(uint16_t sequence) {
    uint8_t payload[32];
    memset(payload, 0, sizeof(payload));
    payload[0] = tud_mounted() ? 1u : 0u;
    payload[1] = tud_hid_ready() ? 1u : 0u;
    payload[2] = (uint8_t)active_partition;
    payload[3] = explicit_buy_done ? 1u : 0u;
    pk_put_u32le(payload + 4, to_ms_since_boot(get_absolute_time()));
    pk_put_u32le(payload + 8, pk_uart_baud());
    pk_put_u32le(payload + 12, hid_reports);
    pk_put_u32le(payload + 16, hid_dropped);
    pk_uart_send(PK_MSG_GET_STATUS, sequence, payload, sizeof(payload));
    tx_frames++;
}

static void send_stats(uint16_t sequence) {
    uint8_t payload[32];
    memset(payload, 0, sizeof(payload));
    pk_put_u32le(payload, rx_frames);
    pk_put_u32le(payload + 4, tx_frames);
    pk_put_u32le(payload + 8, rx_errors);
    pk_put_u32le(payload + 12, hid_reports);
    pk_put_u32le(payload + 16, hid_dropped);
    pk_uart_send(PK_MSG_GET_STATS, sequence, payload, sizeof(payload));
    tx_frames++;
}

static bool valid_baud(uint32_t baud) {
    return baud == 115200u || baud == 460800u || baud == 921600u || baud == 1000000u || baud == 2000000u;
}

static void enter_update_mode(uint16_t sequence) {
    pk_uart_send_ack(sequence, 0);
    uart_tx_wait_blocking(uart0);
    if (!pk_boot_control_write(PK_BOOT_CONTROL_REQUEST_UPDATE, 1, active_partition)) {
        pk_uart_send_nack(sequence, 6);
        return;
    }
    reboot_to_update = true;
}

static void handle_frame(void *context, const pk_frame_t *frame) {
    (void)context;
    rx_frames++;
    switch (frame->type) {
        case PK_MSG_HELLO: {
            const char text[] = "pi-keyboard-application";
            pk_uart_send(PK_MSG_HELLO, frame->sequence, (const uint8_t *)text, sizeof(text) - 1);
            tx_frames++;
            break;
        }
        case PK_MSG_GET_VERSION:
            send_version(frame->sequence);
            break;
        case PK_MSG_GET_CAPABILITIES:
            send_capabilities(frame->sequence);
            break;
        case PK_MSG_PING:
            pk_uart_send(PK_MSG_PONG, frame->sequence, frame->payload, frame->payload_len);
            tx_frames++;
            break;
        case PK_MSG_GET_STATUS:
            send_status(frame->sequence);
            break;
        case PK_MSG_GET_STATS:
            send_stats(frame->sequence);
            break;
        case PK_MSG_RESET_STATS:
            rx_frames = tx_frames = rx_errors = hid_reports = hid_dropped = 0;
            pk_uart_send_ack(frame->sequence, 0);
            tx_frames++;
            break;
        case PK_MSG_SET_BAUD:
            if (frame->payload_len == 4 && valid_baud(pk_get_u32le(frame->payload))) {
                uint32_t baud = pk_get_u32le(frame->payload);
                pk_uart_send_ack(frame->sequence, 0);
                uart_tx_wait_blocking(uart0);
                sleep_ms(20);
                pk_uart_set_baud(baud);
                tx_frames++;
            } else {
                pk_uart_send_nack(frame->sequence, 2);
            }
            break;
        case PK_MSG_HID_REPORT:
            if (frame->payload_len == 8) {
                hid_reports++;
                if (tud_mounted() && tud_hid_ready()) {
                    tud_hid_keyboard_report(0, frame->payload[0], frame->payload + 2);
                } else {
                    hid_dropped++;
                }
            } else {
                rx_errors++;
            }
            break;
        case PK_MSG_ENTER_UPDATE:
            enter_update_mode(frame->sequence);
            break;
        case PK_MSG_REBOOT:
            pk_uart_send_ack(frame->sequence, 0);
            reboot_normal_pending = true;
            tx_frames++;
            break;
        case PK_MSG_WATCHDOG_TEST:
            pk_uart_send_ack(frame->sequence, 0);
            uart_tx_wait_blocking(uart0);
            sleep_ms(20);
            for (;;) {
                tight_loop_contents();
            }
            break;
        default:
            pk_uart_send_nack(frame->sequence, 1);
            tx_frames++;
            break;
    }
}

static void handle_error(void *context, uint8_t error) {
    (void)context;
    (void)error;
    rx_errors++;
}

void tud_mount_cb(void) {
    neutral_keyboard();
}

void tud_umount_cb(void) {
}

void tud_hid_report_complete_cb(uint8_t instance, uint8_t const *report, uint16_t len) {
    (void)instance;
    (void)report;
    (void)len;
}

uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type, uint8_t *buffer, uint16_t reqlen) {
    (void)instance;
    (void)report_id;
    (void)report_type;
    (void)buffer;
    (void)reqlen;
    return 0;
}

void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type, uint8_t const *buffer, uint16_t bufsize) {
    (void)instance;
    (void)report_id;
    (void)report_type;
    (void)buffer;
    (void)bufsize;
}

int main(void) {
    stdio_init_all();
    pk_uart_init(PK_UART_DEFAULT_BAUD);
    pk_status_led_init();
    watchdog_enable(2000, true);
    tusb_rhport_init_t usb_init = {
        .role = TUSB_ROLE_DEVICE,
        .speed = TUSB_SPEED_AUTO
    };
    tusb_init(BOARD_TUD_RHPORT, &usb_init);
    neutral_keyboard();

    intptr_t storage_base = rom_flash_runtime_to_storage_addr(XIP_BASE);
    if (storage_base == (intptr_t)(XIP_BASE + 0x10000u)) {
        active_partition = 0;
    } else if (storage_base == (intptr_t)(XIP_BASE + 0x190000u)) {
        active_partition = 1;
    }
    if (rom_get_last_boot_type() == BOOT_TYPE_FLASH_UPDATE) {
        explicit_buy_done = rom_explicit_buy(rom_workarea, sizeof(rom_workarea)) == 0;
    } else {
        explicit_buy_done = true;
    }

    pk_rx_parser_t parser;
    pk_rx_parser_init(&parser, handle_frame, handle_error, NULL);

    for (;;) {
        watchdog_update();
        tud_task();
        pk_uart_pump(&parser);
        pk_status_led_task(PK_LED_APP_LOW);
        if (reboot_to_update || reboot_normal_pending) {
            uart_tx_wait_blocking(uart0);
            sleep_ms(20);
            rom_reboot(REBOOT2_FLAG_REBOOT_TYPE_NORMAL | REBOOT2_FLAG_NO_RETURN_ON_SUCCESS, 20, 0, 0);
        }
        tight_loop_contents();
    }
}
