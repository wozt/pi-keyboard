#ifndef PK_BOOT_CONTROL_H
#define PK_BOOT_CONTROL_H

#include <stdbool.h>
#include <stdint.h>

#define PK_BOOT_CONTROL_OFFSET 0x003f0000u
#define PK_BOOT_CONTROL_REQUEST_NONE 0u
#define PK_BOOT_CONTROL_REQUEST_UPDATE 1u

bool pk_boot_control_read(uint32_t *request, uint32_t *sequence, int8_t *active_slot);
bool pk_boot_control_write(uint32_t request, uint32_t sequence, int8_t active_slot);
bool pk_boot_control_clear(void);

#endif
