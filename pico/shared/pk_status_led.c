#include "pk_status_led.h"

#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"

#ifndef CYW43_WL_GPIO_LED_PIN
#define CYW43_WL_GPIO_LED_PIN 0
#endif

static bool led_available;
static bool led_state;
static bool led_output_valid;
static bool uart_rx_activity_valid;
static uint32_t uart_rx_activity_ms;

static void led_put(bool value) {
    if (!led_available) return;
    if (!led_output_valid || led_state != value) {
        cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, value);
        led_state = value;
        led_output_valid = true;
    }
}

void pk_status_led_init(void) {
    led_available = cyw43_arch_init() == 0;
    led_state = false;
    led_output_valid = false;
    led_put(false);
}

void pk_status_led_notify_uart_rx(void) {
    uart_rx_activity_ms = to_ms_since_boot(get_absolute_time());
    uart_rx_activity_valid = true;
}

void pk_status_led_task(pk_led_mode_t mode) {
    if (!led_available) return;
    uint32_t now_ms = to_ms_since_boot(get_absolute_time());
    bool value = false;
    if (mode == PK_LED_APP_LOW) {
        value = (now_ms % 10u) == 0u;
    } else if (mode == PK_LED_UPDATE_FAST) {
        value = (now_ms % 100u) < 50u;
    }
    led_put(value);
}

bool pk_status_led_available(void) {
    return led_available;
}
