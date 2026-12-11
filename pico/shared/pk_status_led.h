#ifndef PK_STATUS_LED_H
#define PK_STATUS_LED_H

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    PK_LED_OFF = 0,
    PK_LED_APP_LOW = 1,
    PK_LED_UPDATE_FAST = 2
} pk_led_mode_t;

void pk_status_led_init(void);
void pk_status_led_task(pk_led_mode_t mode);
void pk_status_led_notify_uart_rx(void);
bool pk_status_led_available(void);

#endif
