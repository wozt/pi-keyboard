#include "pk_boot_control.h"

#include <string.h>
#include "pico/bootrom.h"
#include "pk_protocol.h"

#include "hardware/flash.h"

#define PK_BOOT_CONTROL_MAGIC 0x504b4354u
#define PK_BOOT_CONTROL_VERSION 2u
#define CONTROL_RUNTIME_ADDR (XIP_BASE + PK_BOOT_CONTROL_OFFSET)

static void serialize_control(uint32_t request, uint32_t sequence, int8_t active_slot,
                              uint32_t boot_attempts, uint8_t out[256]) {
    memset(out, 0, 256);
    pk_put_u32le(out, PK_BOOT_CONTROL_MAGIC);
    pk_put_u32le(out + 4, PK_BOOT_CONTROL_VERSION);
    pk_put_u32le(out + 8, request);
    pk_put_u32le(out + 12, sequence);
    out[16] = (uint8_t)active_slot;
    pk_put_u32le(out + 20, boot_attempts);
    uint32_t crc = pk_crc32(out, 252);
    pk_put_u32le(out + 252, crc);
}

static int flash_op(uint32_t op, uintptr_t addr, uint32_t size, uint8_t *buf) {
    cflash_flags_t flags = {
        .flags = (op << CFLASH_OP_LSB) |
                 (CFLASH_SECLEVEL_VALUE_SECURE << CFLASH_SECLEVEL_LSB) |
                 (CFLASH_ASPACE_VALUE_STORAGE << CFLASH_ASPACE_LSB)
    };
    return rom_flash_op(flags, addr, size, buf);
}

bool pk_boot_control_read(uint32_t *request, uint32_t *sequence, int8_t *active_slot, uint32_t *boot_attempts) {
    uint8_t data[256];
    memcpy(data, (const void *)CONTROL_RUNTIME_ADDR, sizeof(data));
    if (pk_get_u32le(data) != PK_BOOT_CONTROL_MAGIC) return false;
    uint32_t version = pk_get_u32le(data + 4);
    if (version < 1u || version > PK_BOOT_CONTROL_VERSION) return false;
    if (pk_crc32(data, 252) != pk_get_u32le(data + 252)) return false;
    if (request) *request = pk_get_u32le(data + 8);
    if (sequence) *sequence = pk_get_u32le(data + 12);
    if (active_slot) *active_slot = (int8_t)data[16];
    if (boot_attempts) *boot_attempts = version >= 2u ? pk_get_u32le(data + 20) : 0u;
    return true;
}

bool pk_boot_control_write(uint32_t request, uint32_t sequence, int8_t active_slot, uint32_t boot_attempts) {
    uint8_t data[256];
    serialize_control(request, sequence, active_slot, boot_attempts, data);
    if (flash_op(CFLASH_OP_VALUE_ERASE, CONTROL_RUNTIME_ADDR, 4096, NULL) != 0) return false;
    if (flash_op(CFLASH_OP_VALUE_PROGRAM, CONTROL_RUNTIME_ADDR, sizeof(data), data) != 0) return false;
    rom_flash_flush_cache();
    return true;
}

bool pk_boot_control_clear(void) {
    return pk_boot_control_write(PK_BOOT_CONTROL_REQUEST_NONE, 0, -1, 0);
}
