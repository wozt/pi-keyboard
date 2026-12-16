#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "pico/stdlib.h"
#include "pico/bootrom.h"
#include "pico/sha256.h"
#include "boot/picobin.h"
#include "boot/picoboot_constants.h"
#include "hardware/flash.h"
#include "hardware/uart.h"
#include "hardware/watchdog.h"

#include "pk_protocol.h"
#include "pk_uart.h"
#include "pk_boot_control.h"
#include "pk_status_led.h"

#define BOOTLOADER_VERSION "PI-KEYBOARD-BOOT 0001"
#define BOOT_WINDOW_MS 700u
/* single app slot: the image sits right after the bootloader and below
 * the boot-control block. no partition table, no a/b pick — every boot
 * chains this fixed region, updates always rewrite it. */
#define PK_APP_BASE 0x00010000u
#define PK_APP_SIZE (PK_BOOT_CONTROL_OFFSET - PK_APP_BASE)
#define WORKAREA_SIZE 4096u
#define UPDATE_MAX_IMAGE_SIZE (1536u * 1024u)

typedef struct {
    bool active;
    uint8_t target_partition;
    uint32_t storage_start;
    uint32_t storage_size;
    uint32_t total_size;
    uint32_t bytes_hashed;
    uint32_t next_offset;
    uint8_t expected_sha[32];
    bool first_chunk_checked;
    pico_sha256_state_t sha_state;
} update_state_t;

static update_state_t update_state;
static bool update_mode;
static bool reboot_normal_pending;
static uint32_t tx_frames;
static uint32_t rx_crc_errors;
static uint32_t rx_frames;
static uint16_t next_sequence = 10;
static uint32_t current_boot_attempts;
static int last_pt_rc;
static int last_pick_rc;
static int last_chain_rc[2];
static int8_t last_chain_part[2] = {-1, -1};
static uint8_t chain_attempts;
static uint8_t last_control_valid;
static uint8_t last_request;
static int8_t remembered_active_slot = -1;
static uint32_t last_flash_update_base;
static uint32_t prev_app_stage;
static uint32_t prev_app_panic;
static uint32_t prev_chain_marker;
static __attribute__((aligned(4))) uint8_t boot_workarea[WORKAREA_SIZE];

static int flash_op(uint32_t op, uintptr_t addr, uint32_t size, uint8_t *buf) {
    cflash_flags_t flags = {
        .flags = (op << CFLASH_OP_LSB) |
                 (CFLASH_SECLEVEL_VALUE_SECURE << CFLASH_SECLEVEL_LSB) |
                 (CFLASH_ASPACE_VALUE_STORAGE << CFLASH_ASPACE_LSB)
    };
    return rom_flash_op(flags, addr, size, buf);
}

/* the app image is linked at PK_APP_BASE (its real storage address),
 * so no bootrom chain/partition pick is needed: a plain vector-table
 * handoff starts it. sanity-check SP + reset vector first — a bad or
 * half-written image falls back to update mode instead of jumping
 * into garbage. */
static bool app_image_present(void) {
    const uint32_t *vt = (const uint32_t *)(XIP_BASE + PK_APP_BASE);
    uint32_t sp = vt[0];
    uint32_t reset = vt[1];
    if (sp < 0x20000000u || sp > 0x20082000u || (sp & 3u)) return false;
    if (reset < XIP_BASE + PK_APP_BASE ||
        reset >= XIP_BASE + PK_APP_BASE + PK_APP_SIZE || !(reset & 1u))
        return false;
    return true;
}

static void try_chain_app(void) {
    watchdog_hw->scratch[7] = 0x4b434800u | (uint32_t)chain_attempts;
    if (chain_attempts < 2) last_chain_part[chain_attempts] = 0;
    if (!app_image_present()) {
        watchdog_hw->scratch[7] = 0x4b4340e9u;
        if (chain_attempts < 2) last_chain_rc[chain_attempts] = -1001;
        chain_attempts++;
        return;
    }
    if (chain_attempts < 2) last_chain_rc[chain_attempts] = 0;
    chain_attempts++;
    uint32_t sp = *(const uint32_t *)(XIP_BASE + PK_APP_BASE);
    uint32_t entry = *(const uint32_t *)(XIP_BASE + PK_APP_BASE + 4u);
    scb_hw->vtor = XIP_BASE + PK_APP_BASE;
    __asm volatile(
        "cpsid i\n"
        "msr msp, %0\n"
        "bx %1\n"
        :
        : "r"(sp), "r"(entry)
        : "memory");
    __builtin_unreachable();
}

static bool chain_to_application(void) {
    boot_info_t boot_info;
    memset(&boot_info, 0, sizeof(boot_info));
    rom_get_boot_info(&boot_info);
    if (rom_get_last_boot_type() == BOOT_TYPE_FLASH_UPDATE) {
        last_flash_update_base = boot_info.reboot_params[0];
    }
    try_chain_app();
    return false;
}

static void send_version(uint16_t sequence) {
    uint8_t payload[48];
    memset(payload, 0, sizeof(payload));
    payload[0] = 1;
    payload[1] = PK_PROTOCOL_MAJOR;
    payload[2] = PK_PROTOCOL_MINOR;
    payload[3] = 0xff;
    pk_put_u32le(payload + 4, to_ms_since_boot(get_absolute_time()));
    pk_put_u32le(payload + 8, pk_uart_baud());
    strncpy((char *)(payload + 12), BOOTLOADER_VERSION, 35);
    pk_uart_send(PK_MSG_GET_VERSION, sequence, payload, sizeof(payload));
    tx_frames++;
}

static void send_capabilities(uint16_t sequence) {
    uint8_t payload[16];
    pk_put_u32le(payload, 0x0000007fu);
    pk_put_u32le(payload + 4, PK_MAX_PAYLOAD);
    pk_put_u32le(payload + 8, 1024u);
    pk_put_u32le(payload + 12, UPDATE_MAX_IMAGE_SIZE);
    pk_uart_send(PK_MSG_GET_CAPABILITIES, sequence, payload, sizeof(payload));
    tx_frames++;
}

static void send_status(uint16_t sequence) {
    uint8_t payload[64];
    memset(payload, 0, sizeof(payload));
    payload[0] = update_mode ? 1u : 0u;
    payload[1] = update_state.active ? 1u : 0u;
    payload[2] = update_state.target_partition;
    pk_put_u32le(payload + 4, to_ms_since_boot(get_absolute_time()));
    pk_put_u32le(payload + 8, pk_uart_baud());
    pk_put_u32le(payload + 12, update_state.total_size);
    pk_put_u32le(payload + 16, update_state.bytes_hashed);
    pk_put_u32le(payload + 20, update_state.next_offset);
    pk_put_u32le(payload + 24, (uint32_t)last_pt_rc);
    pk_put_u32le(payload + 28, (uint32_t)last_pick_rc);
    pk_put_u32le(payload + 32, (uint32_t)last_chain_rc[0]);
    pk_put_u32le(payload + 36, (uint32_t)last_chain_rc[1]);
    pk_put_u32le(payload + 40, ((uint32_t)(uint8_t)last_chain_part[0]) |
                                 ((uint32_t)(uint8_t)last_chain_part[1] << 8) |
                                 ((uint32_t)chain_attempts << 16) |
                                 ((uint32_t)rom_get_last_boot_type() << 24));
    pk_put_u32le(payload + 44, ((uint32_t)last_control_valid) |
                                 ((uint32_t)last_request << 8) |
                                 ((uint32_t)(uint8_t)remembered_active_slot << 16) |
                                 ((uint32_t)current_boot_attempts << 24));
    pk_put_u32le(payload + 48, last_flash_update_base);
    pk_put_u32le(payload + 52, prev_app_stage);
    pk_put_u32le(payload + 56, prev_app_panic);
    pk_put_u32le(payload + 60, prev_chain_marker);
    pk_uart_send(PK_MSG_GET_STATUS, sequence, payload, sizeof(payload));
    tx_frames++;
}

static void send_stats(uint16_t sequence) {
    uint8_t payload[64];
    memset(payload, 0, sizeof(payload));
    pk_put_u32le(payload, rx_frames);
    pk_put_u32le(payload + 4, tx_frames);
    pk_put_u32le(payload + 8, rx_crc_errors);
    pk_put_u32le(payload + 12, 0);
    pk_uart_send(PK_MSG_GET_STATS, sequence, payload, sizeof(payload));
    tx_frames++;
}


static bool valid_baud(uint32_t baud) {
    switch (baud) {
        case 115200u:
        case 460800u:
        case 921600u:
        case 1000000u:
        case 2000000u:
            return true;
        default:
            return false;
    }
}

static bool image_marker_present(const uint8_t *data, size_t len) {
    if (len < 8) return false;
    uint32_t sp = pk_get_u32le(data);
    uint32_t reset = pk_get_u32le(data + 4);
    if (sp < 0x20000000u || sp > 0x20082000u || (sp & 3u)) return false;
    /* the slot image is linked at PK_APP_BASE — its reset vector must
     * land inside the slot */
    if (reset < XIP_BASE + PK_APP_BASE ||
        reset >= XIP_BASE + PK_APP_BASE + PK_APP_SIZE || !(reset & 1u))
        return false;
    for (size_t i = 8; i + 4 <= len; i += 4) {
        if (pk_get_u32le(data + i) == PICOBIN_BLOCK_MARKER_START) return true;
    }
    return false;
}

static void abort_update(void) {
    if (update_state.active) pico_sha256_cleanup(&update_state.sha_state);
    memset(&update_state, 0, sizeof(update_state));
}

static bool begin_update(const uint8_t *payload, uint16_t len, int8_t control_active_slot) {
    if (len != 36) return false;
    abort_update();
    (void)control_active_slot;
    uint32_t total_size = pk_get_u32le(payload);
    if (total_size < 256u || total_size > UPDATE_MAX_IMAGE_SIZE) return false;
    if (total_size > PK_APP_SIZE) return false;
    update_state.target_partition = 0;
    update_state.storage_start = PK_APP_BASE;
    update_state.storage_size = PK_APP_SIZE;
    update_state.total_size = total_size;
    memcpy(update_state.expected_sha, payload + 4, 32);
    uint32_t erase_size = (total_size + 4095u) & ~4095u;
    if (flash_op(CFLASH_OP_VALUE_ERASE, XIP_BASE + PK_APP_BASE, erase_size, NULL) != 0) {
        memset(&update_state, 0, sizeof(update_state));
        return false;
    }
    rom_flash_flush_cache();
    if (pico_sha256_start_blocking(&update_state.sha_state, SHA256_BIG_ENDIAN, true) != PICO_OK) {
        memset(&update_state, 0, sizeof(update_state));
        return false;
    }
    update_state.active = true;
    update_mode = true;
    return true;
}

static bool write_update_chunk(const uint8_t *payload, uint16_t len) {
    if (!update_state.active || len < 4) return false;
    uint32_t offset = pk_get_u32le(payload);
    const uint8_t *data = payload + 4;
    uint32_t data_len = len - 4u;
    if ((offset & 0xffu) || (data_len & 0xffu) || data_len == 0 || data_len > 1024u) return false;
    if (offset != update_state.next_offset) return false;
    if (offset >= update_state.total_size) return false;
    if ((uint64_t)offset + data_len > update_state.storage_size) return false;
    if (!update_state.first_chunk_checked) {
        if (!image_marker_present(data, data_len)) return false;
        update_state.first_chunk_checked = true;
    }
    if (flash_op(CFLASH_OP_VALUE_PROGRAM, XIP_BASE + update_state.storage_start + offset, data_len, (uint8_t *)data) != 0) return false;
    uint32_t valid_len = data_len;
    if (offset + valid_len > update_state.total_size) valid_len = update_state.total_size - offset;
    if (valid_len) {
        pico_sha256_update_blocking(&update_state.sha_state, data, valid_len);
        update_state.bytes_hashed += valid_len;
    }
    update_state.next_offset = offset + data_len;
    return true;
}

static bool finish_update(void) {
    if (!update_state.active || update_state.bytes_hashed != update_state.total_size) return false;
    sha256_result_t result;
    pico_sha256_finish(&update_state.sha_state, &result);
    bool ok = memcmp(result.bytes, update_state.expected_sha, 32) == 0;
    uint8_t target = update_state.target_partition;
    uint32_t total = update_state.total_size;
    update_state.active = false;
    if (!ok) return false;
    /* normal reboot: the next boot's window ends in the vector jump —
     * no flash-update bootrom path needed for a single slot */
    reboot_normal_pending = true;
    (void)target;
    (void)total;
    return true;
}

static void handle_frame(void *context, const pk_frame_t *frame) {
    (void)context;
    rx_frames++;
    switch (frame->type) {
        case PK_MSG_HELLO: {
            const char text[] = "pi-keyboard-bootloader";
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
            rx_frames = tx_frames = rx_crc_errors = 0;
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
        case PK_MSG_ENTER_UPDATE:
            update_mode = true;
            pk_uart_send_ack(frame->sequence, 0);
            tx_frames++;
            break;
        case PK_MSG_REBOOT:
            /* An operator-requested reboot is a fresh start: reset the boot
             * attempt counter so the application gets new chances. This is
             * the documented escape path from recovery mode besides flashing
             * a new firmware. */
            pk_boot_control_write(PK_BOOT_CONTROL_REQUEST_NONE, 0, remembered_active_slot, 0);
            pk_uart_send_ack(frame->sequence, 0);
            reboot_normal_pending = true;
            tx_frames++;
            break;
        case PK_MSG_UPDATE_BEGIN:
            if (begin_update(frame->payload, frame->payload_len, remembered_active_slot)) {
                pk_uart_send_ack(frame->sequence, 0);
            } else {
                pk_uart_send_nack(frame->sequence, 3);
            }
            tx_frames++;
            break;
        case PK_MSG_UPDATE_CHUNK:
            if (write_update_chunk(frame->payload, frame->payload_len)) {
                pk_uart_send_ack(frame->sequence, 0);
            } else {
                pk_uart_send_nack(frame->sequence, 4);
                abort_update();
            }
            tx_frames++;
            break;
        case PK_MSG_UPDATE_END:
            if (finish_update()) {
                pk_uart_send_ack(frame->sequence, 0);
            } else {
                pk_uart_send_nack(frame->sequence, 5);
                abort_update();
            }
            tx_frames++;
            break;
        default:
            pk_uart_send_nack(frame->sequence, 1);
            tx_frames++;
            break;
    }
}

static void handle_error(void *context, uint8_t error) {
    (void)context;
    if (error == PK_ERR_BAD_CRC || error == PK_ERR_BAD_COBS) rx_crc_errors++;
}

int main(void) {
    stdio_init_all();
    pk_uart_init(PK_UART_DEFAULT_BAUD);
    pk_status_led_init();

    prev_app_stage = watchdog_hw->scratch[1];
    prev_app_panic = watchdog_hw->scratch[2];
    prev_chain_marker = watchdog_hw->scratch[7];
    watchdog_hw->scratch[7] = 0;

    int pt_rc = rom_load_partition_table(boot_workarea, sizeof(boot_workarea), false);
    last_pt_rc = pt_rc;
    /* a missing/corrupt partition table is expected now — the app slot
     * is a fixed region, so the boot must never depend on the PT */

    uint32_t request = 0;
    uint32_t control_sequence = 0;
    int8_t control_active = -1;
    uint32_t boot_attempts = 0;
    bool control_valid = pk_boot_control_read(&request, &control_sequence, &control_active, &boot_attempts);
    last_control_valid = control_valid ? 1u : 0u;
    last_request = (uint8_t)request;
    bool requested = control_valid && request == PK_BOOT_CONTROL_REQUEST_UPDATE;
    remembered_active_slot = control_active;
    if (requested) {
        pk_boot_control_write(PK_BOOT_CONTROL_REQUEST_NONE, 0, control_active, 0);
        update_mode = true;
    } else {
        boot_attempts++;
        current_boot_attempts = boot_attempts;
        pk_boot_control_write(PK_BOOT_CONTROL_REQUEST_NONE, control_sequence, control_active, boot_attempts);
        if (boot_attempts >= PK_BOOT_CONTROL_MAX_ATTEMPTS) {
            update_mode = true;
        }
    }

    pk_rx_parser_t parser;
    pk_rx_parser_init(&parser, handle_frame, handle_error, NULL);
    absolute_time_t deadline = make_timeout_time_ms(BOOT_WINDOW_MS);
    while (!time_reached(deadline) && !update_mode) {
        pk_uart_pump(&parser);
        tight_loop_contents();
    }

    if (!update_mode) {
        /* arm the watchdog before chaining: if rom_chain_image wedges
         * (e.g. chaining a TBYB image outside a flash-update boot) or
         * the application dies before its own watchdog_enable, the
         * reset brings us back here instead of leaving the chip
         * silent until a power cycle */
        watchdog_enable(8000, true);
        if (!chain_to_application()) {
            update_mode = true;
        }
    } else {
        watchdog_enable(8000, true);
    }

    update_mode = true;
    for (;;) {
        watchdog_update();
        pk_uart_pump(&parser);
        pk_status_led_task(update_state.active ? PK_LED_UPDATE_FAST : PK_LED_OFF);
        if (reboot_normal_pending) {
            uart_tx_wait_blocking(uart0);
            sleep_ms(30);
            rom_reboot(REBOOT2_FLAG_REBOOT_TYPE_NORMAL | REBOOT2_FLAG_NO_RETURN_ON_SUCCESS, 20, 0, 0);
        }
        tight_loop_contents();
    }
}
