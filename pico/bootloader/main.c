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
#define PARTITION_A 0u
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
static bool reboot_pending;
static bool reboot_normal_pending;
static uint32_t reboot_update_base;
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

static bool partition_location(uint partition, uint32_t *storage_start, uint32_t *storage_size) {
    uint32_t info[3] = {0};
    int rc = rom_get_partition_table_info(info, 3,
        PT_INFO_PARTITION_LOCATION_AND_FLAGS | PT_INFO_SINGLE_PARTITION | (partition << 24));
    if (rc < 0) return false;
    uint16_t first_sector = (uint16_t)((info[1] & PICOBIN_PARTITION_LOCATION_FIRST_SECTOR_BITS) >> PICOBIN_PARTITION_LOCATION_FIRST_SECTOR_LSB);
    uint16_t last_sector = (uint16_t)((info[1] & PICOBIN_PARTITION_LOCATION_LAST_SECTOR_BITS) >> PICOBIN_PARTITION_LOCATION_LAST_SECTOR_LSB);
    if (last_sector < first_sector) return false;
    *storage_start = (uint32_t)first_sector * 4096u;
    *storage_size = ((uint32_t)last_sector + 1u) * 4096u - *storage_start;
    return true;
}

static int choose_existing_boot_partition(void) {
    return rom_pick_ab_partition_during_update((uint32_t *)boot_workarea, sizeof(boot_workarea), PARTITION_A);
}

static uint8_t choose_update_partition(int8_t active_slot) {
    if (active_slot == 0) return 1;
    if (active_slot == 1) return 0;
    int existing = choose_existing_boot_partition();
    if (existing == 0) return 1;
    if (existing == 1) return 0;
    return 0;
}

/* rom_chain_image only returns when the chain has failed, so a failure
 * leaves the bootloader in control and the other partition can be tried. */
static void try_chain_partition(int partition, uint32_t flash_update_base) {
    uint32_t start = 0;
    uint32_t size = 0;
    if (chain_attempts < 2) last_chain_part[chain_attempts] = (int8_t)partition;
    if (!partition_location((uint)partition, &start, &size)) {
        if (chain_attempts < 2) last_chain_rc[chain_attempts] = -1000;
        chain_attempts++;
        return;
    }
    uint32_t region_base = XIP_BASE + start;
    if (flash_update_base == region_base) region_base = (uint32_t)(-(int32_t)region_base);
    memset(boot_workarea, 0, sizeof(boot_workarea));
    watchdog_hw->scratch[7] = 0x4b434800u | ((uint32_t)(uint8_t)partition << 8) |
                              (uint32_t)chain_attempts;
    int rc = rom_chain_image(boot_workarea, sizeof(boot_workarea), region_base, size);
    watchdog_hw->scratch[7] = 0x4b434000u | ((uint32_t)(uint8_t)partition << 8) |
                              ((uint32_t)(uint8_t)-rc << 16);
    if (chain_attempts < 2) last_chain_rc[chain_attempts] = rc;
    chain_attempts++;
}

static bool chain_to_application(void) {
    boot_info_t boot_info;
    memset(&boot_info, 0, sizeof(boot_info));
    rom_get_boot_info(&boot_info);
    uint32_t flash_update_base = 0;
    if (rom_get_last_boot_type() == BOOT_TYPE_FLASH_UPDATE) {
        flash_update_base = boot_info.reboot_params[0];
    }
    last_flash_update_base = flash_update_base;
    int partition = rom_pick_ab_partition_during_update((uint32_t *)boot_workarea, sizeof(boot_workarea), PARTITION_A);
    last_pick_rc = partition;
    if (partition < 0 || partition > 1) return false;
    try_chain_partition(partition, flash_update_base);
    /* first choice failed (corrupt, interrupted update, invalid image):
     * fall back to the other A/B partition before giving up */
    try_chain_partition(partition == 0 ? 1 : 0, flash_update_base);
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
    if ((reset & 0xff000001u) != 0x10000001u) return false;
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
    uint32_t total_size = pk_get_u32le(payload);
    if (total_size < 256u || total_size > UPDATE_MAX_IMAGE_SIZE) return false;
    uint8_t target = choose_update_partition(control_active_slot);
    uint32_t start = 0;
    uint32_t size = 0;
    if (!partition_location(target, &start, &size)) return false;
    if (total_size > size) return false;
    update_state.target_partition = target;
    update_state.storage_start = start;
    update_state.storage_size = size;
    update_state.total_size = total_size;
    memcpy(update_state.expected_sha, payload + 4, 32);
    uint32_t erase_size = (total_size + 4095u) & ~4095u;
    if (flash_op(CFLASH_OP_VALUE_ERASE, XIP_BASE + start, erase_size, NULL) != 0) {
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
    reboot_update_base = XIP_BASE + start;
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
    reboot_update_base = XIP_BASE + update_state.storage_start;
    reboot_pending = true;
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
    if (pt_rc < 0 && pt_rc != BOOTROM_ERROR_INVALID_STATE) {
        update_mode = true;
    }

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
        if (!chain_to_application()) {
            update_mode = true;
        }
    }

    update_mode = true;
    watchdog_enable(8000, true);
    for (;;) {
        watchdog_update();
        pk_uart_pump(&parser);
        pk_status_led_task(update_state.active ? PK_LED_UPDATE_FAST : PK_LED_OFF);
        if (reboot_pending) {
            uart_tx_wait_blocking(uart0);
            sleep_ms(30);
            rom_reboot(REBOOT2_FLAG_REBOOT_TYPE_FLASH_UPDATE | REBOOT2_FLAG_NO_RETURN_ON_SUCCESS,
                       20, reboot_update_base, 0);
        }
        if (reboot_normal_pending) {
            uart_tx_wait_blocking(uart0);
            sleep_ms(30);
            rom_reboot(REBOOT2_FLAG_REBOOT_TYPE_NORMAL | REBOOT2_FLAG_NO_RETURN_ON_SUCCESS, 20, 0, 0);
        }
        tight_loop_contents();
    }
}
