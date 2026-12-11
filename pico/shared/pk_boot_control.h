#ifndef PK_BOOT_CONTROL_H
#define PK_BOOT_CONTROL_H

#include <stdbool.h>
#include <stdint.h>

#define PK_BOOT_CONTROL_OFFSET 0x003f0000u
#define PK_BOOT_CONTROL_REQUEST_NONE 0u
#define PK_BOOT_CONTROL_REQUEST_UPDATE 1u
#define PK_BOOT_CONTROL_MAX_ATTEMPTS 3u

bool pk_boot_control_read(uint32_t *request, uint32_t *sequence, int8_t *active_slot, uint32_t *boot_attempts);
bool pk_boot_control_write(uint32_t request, uint32_t sequence, int8_t active_slot, uint32_t boot_attempts);
bool pk_boot_control_clear(void);

#endif
