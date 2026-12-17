#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "pico/stdlib.h"
#include "pico/bootrom.h"
#include "boot/picoboot_constants.h"
#include "hardware/clocks.h"
#include "hardware/uart.h"
#include "hardware/vreg.h"
#include "hardware/watchdog.h"
#include "pico/multicore.h"
#include "pico/flash.h"
#include "pico/cyw43_arch.h"
#include "tusb.h"

#include "pk_protocol.h"
#include "pk_uart.h"
#include "pk_boot_control.h"

/* usb_descriptors.c — the daemon drives the gadget identity */
void pk_usb_set_id(const char *prod);
void pk_usb_set_gpcount(uint8_t n);
uint8_t pk_usb_gpcount_get(void);
void pk_usb_cable(int up);
void pk_usb_task(int vbus_up);
#include "pk_status_led.h"
#include "pk_bt.h"

#ifndef PK_FIRMWARE_VERSION
#define PK_FIRMWARE_VERSION "PI-KEYBOARD 0001-A"
#endif
#ifndef PK_IMAGE_VERSION_MAJOR
#define PK_IMAGE_VERSION_MAJOR 1
#endif
#ifndef PK_IMAGE_VERSION_MINOR
#define PK_IMAGE_VERSION_MINOR 0
#endif

#define HID_INSTANCE_KEYBOARD 0u
#define HID_INSTANCE_CONSUMER 1u
#define HID_INSTANCE_MOUSE 2u
#define HID_INSTANCE_GAMEPAD0 3u
#define HID_GAMEPADS 8u
#define PK_GAMEPAD_REPORT_LEN 16u
/* no hold timeout: the absence of uart traffic is never a
 * release instruction — a valid hid state stays stable
 * indefinitely. state resync is explicit:
 * the daemon polls status every ~5 s; if no valid frame
 * arrives for PK_LINK_GAP_US the link is considered lost and the
 * first byte received afterwards triggers a full-state request. */
#define PK_LINK_GAP_US 10000000u
#define PK_SYNC_RETRY_US 1000000u
#define PK_BOOT_VALIDATE_MS 5000u

static uint32_t rx_frames;
static uint32_t tx_frames;
static uint32_t rx_errors;
static uint32_t hid_reports;
static uint32_t hid_dropped;
static uint32_t hid_timeouts;
static uint32_t hid_latency_last_us;
static uint32_t hid_latency_max_us;
static uint32_t loop_led_max_us;
static uint32_t loop_usb_max_us;
static bool kbd_active;
static bool consumer_active;
#define PK_KBD_REPORT_LEN 17u  /* 1 modifier byte + 16 byte usage bitmap */
static uint8_t kbd_report[PK_KBD_REPORT_LEN];
static uint8_t kbd_boot_protocol;
static bool kbd_dirty;
static uint8_t consumer_report[2];
static uint8_t mouse_buttons;         /* absolute buttons state */
static int mouse_dx, mouse_dy, mouse_wheel;  /* accumulated relative deltas */
static bool mouse_dirty;
static bool mouse_active;
static bool consumer_dirty;
static uint8_t gamepad_report[HID_GAMEPADS][PK_GAMEPAD_REPORT_LEN];
static bool gamepad_dirty[HID_GAMEPADS];
static uint32_t last_hid_rx_us;
static uint32_t last_link_rx_us;    /* any valid uart frame received */
static bool peer_seen;
static bool sync_request_due;
static uint32_t last_sync_req_us;
static bool hid_ack_enabled;
static bool hid_pending;
static uint16_t hid_pending_seq;
static uint32_t hid_rx_timestamp_us;
static bool boot_validated;
static bool reboot_to_update;
static bool reboot_normal_pending;
/* boot diagnostic: current step in scratch[1] — survives a
 * watchdog reset; the next boot reads it to report where
 * the previous boot died. */
static uint32_t prev_boot_stage;
static uint32_t prev_panic_stage;
static int8_t active_partition = -1;
static bool explicit_buy_done;
static __attribute__((aligned(4))) uint8_t rom_workarea[4096];


/* ---- status LED on core1 ------------------------------------------------
 * Every CYW43 GPIO transaction can block for ~1ms (cyw43_delay_ms inside
 * the driver), which is incompatible with the input critical path. The LED
 * PWM therefore runs entirely on core1; core0 never touches the CYW43.
 * flash_safe_execute_core_init() lets core0 pause core1 around flash writes.
 */
static volatile uint32_t led_mode_shared;
static volatile uint32_t led_input_until_ms; /* core0 sets — off pulse on input */
static bool led_core1_available;
/* vbus sense — read on core1 via the cyw43 gpio (the tinyusb port
 * force-detects vbus, so a physical unplug is otherwise invisible:
 * suspend ≠ disconnect and tud_umount_cb never fires). core1 owns all
 * cyw43 traffic; core0 consumes edges as the real plug/unplug events.
 * -1 = never read (cyw43 down → old force-detect semantics kept) */
static volatile int usb_vbus = -1;
static volatile int usb_vbus_pending = -1;
static volatile int cyw_init_rc = -1;   /* cyw43_arch_init rc — exposed in GET_STATUS */
static void boot_stage(uint32_t stage);
#define PK_STAGE_VALIDATED   0x10u
#define PK_STAGE_CYW43_PRE   0x12u
#define PK_STAGE_CYW43_POST  0x13u
#define PK_STAGE_CORE1_UP    0x14u
#define PK_STAGE_MAIN_LOOP   0x15u

#define LED_INPUT_OFF_MS 50u   /* input activity window (retriggered) */
#define LED_BLINK_PERIOD_MS 50u /* while active: 25ms off / 25ms on */

/* led cadence sleep that still services the bt radio promptly: when the
 * stack is up we wait on the cyw43 async context (returns early on bt
 * work) instead of a plain sleep that would add up-to-10ms bt latency */
static void led_sleep_ms(uint32_t ms) {
    if (pk_bt_armed()) {
        cyw43_arch_wait_for_work_until(make_timeout_time_ms(ms));
    } else {
        sleep_ms(ms);
    }
}

static void led_core1_main(void) {
    /* cyw43 init on core1, for the led only — the radio path
     * (0004-D) was removed: no association, no network traffic.
     * cyw43 spi blocks up to ~1ms per transaction — incompatible
     * with core0's usb critical path. */
    boot_stage(PK_STAGE_CYW43_PRE);
    cyw_init_rc = cyw43_arch_init();
    boot_stage(PK_STAGE_CYW43_POST);
    led_core1_available = cyw_init_rc == 0;
    bool value = false;
    for (;;) {
        /* bt-pico: btstack work + uart commands — polled on this core
         * (cyw43 spi ~1ms blocks stay off core0's usb path) */
        pk_bt_core1_step();
        /* vbus poll: 2-sample debounce at 50 ms. the read lives on
         * core1 where cyw43 spi ~1ms blocks are already tolerated */
        if (led_core1_available) {
            static uint32_t vbus_next_ms;
            uint32_t vnow = to_ms_since_boot(get_absolute_time());
            if ((int32_t)(vnow - vbus_next_ms) >= 0) {
                vbus_next_ms = vnow + 50u;
                cyw43_arch_lwip_begin();
                int v = cyw43_arch_gpio_get(CYW43_WL_GPIO_VBUS_PIN) ? 1 : 0;
                cyw43_arch_lwip_end();
                if (v == usb_vbus_pending) usb_vbus = v;
                else usb_vbus_pending = v;
            }
        }
        if (!led_core1_available) {
            sleep_ms(50);
            continue;
        }
        /* solid green, blinking off/on (~20hz) while input flows —
         * no pwm cadence: led transitions only, ~2 spi transactions
         * per blink, so btstack keeps the bus */
        uint32_t lnow = to_ms_since_boot(get_absolute_time());
        bool in_window = (int32_t)(lnow - led_input_until_ms) < 0;
        bool on = led_mode_shared != 0u &&
                  (!in_window ||
                   lnow % LED_BLINK_PERIOD_MS >= LED_BLINK_PERIOD_MS / 2);
        if (on != value) {
            cyw43_arch_lwip_begin();
            cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, on);
            cyw43_arch_lwip_end();
            value = on;
        }
        led_sleep_ms(10);
    }
}

static bool report_all_neutral(const uint8_t *bitmap, uint8_t modifier) {
    if (modifier != 0) return false;
    for (int i = 0; i < 16; i++) {
        if (bitmap[i] != 0) return false;
    }
    return true;
}

static void neutral_keyboard(void) {
    memset(kbd_report, 0, sizeof(kbd_report));
    memset(consumer_report, 0, sizeof(consumer_report));
    kbd_dirty = true;
    consumer_dirty = true;
    kbd_active = false;
    consumer_active = false;
}

/* release all controls — only on explicit command
 * (PK_MSG_HID_RELEASE_ALL) or usb remount, never on a
 * mere traffic-less delay */
static void release_all_controls(void) {
    neutral_keyboard();
    mouse_buttons = 0;
    mouse_dx = mouse_dy = mouse_wheel = 0;
    mouse_dirty = true;
    mouse_active = false;
    for (unsigned i = 0; i < HID_GAMEPADS; i++) {
        memset(gamepad_report[i], 0, sizeof(gamepad_report[i]));
        gamepad_dirty[i] = true;
    }
    hid_timeouts++;
}

/* ask the zero for the full hid state (actually-held keys) —
 * sent at boot until the first received frame, on usb remount and
 * on uart link recovery after a silence */
static void request_hid_sync(void) {
    pk_uart_send(PK_MSG_HID_SYNC_REQUEST, 0, NULL, 0);
    tx_frames++;
    last_sync_req_us = time_us_32();
    sync_request_due = false;
}

/* Canonical TinyUSB pattern: reports are full-state, so when the endpoint
 * is busy the latest state simply replaces the pending one and is sent on
 * a later poll. Nothing is ever lost. */
static int8_t clamp_i8(int v) {
    return v > 127 ? 127 : v < -128 ? -128 : (int8_t)v;
}

static void hid_pump(void) {
    if (!tud_mounted()) return;
    /* mouse first: relative deltas lose shape when batched behind a
     * keyboard emit on the same poll window */
    if (mouse_dirty && tud_hid_n_ready(HID_INSTANCE_MOUSE)) {
        int8_t dx = clamp_i8(mouse_dx);
        int8_t dy = clamp_i8(mouse_dy);
        int8_t w  = clamp_i8(mouse_wheel);
        if (tud_hid_n_mouse_report(HID_INSTANCE_MOUSE, 0, mouse_buttons, dx, dy, w, 0)) {
            mouse_dx -= dx; mouse_dy -= dy; mouse_wheel -= w;
            if (!mouse_dx && !mouse_dy && !mouse_wheel)
                mouse_dirty = false;
        }
    }
    if (kbd_dirty && tud_hid_n_ready(HID_INSTANCE_KEYBOARD)) {
        bool sent;
        if (kbd_boot_protocol) {
            /* boot protocol hosts (BIOS/UEFI): convert the bitmap to the
             * fixed 8-byte boot format, first six usages win */
            uint8_t boot[8] = {0};
            boot[0] = kbd_report[0];
            int slot = 0;
            for (int u = 0; u < 128 && slot < 6; u++) {
                if (kbd_report[1 + (u >> 3)] & (1u << (u & 7))) {
                    boot[2 + slot++] = (uint8_t)u;
                }
            }
            sent = tud_hid_n_keyboard_report(HID_INSTANCE_KEYBOARD, 0, boot[0], boot + 2);
        } else {
            sent = tud_hid_n_report(HID_INSTANCE_KEYBOARD, 0, kbd_report, PK_KBD_REPORT_LEN);
        }
        if (sent) {
            kbd_dirty = false;
        }
    }
    if (consumer_dirty && tud_hid_n_ready(HID_INSTANCE_CONSUMER)) {
        if (tud_hid_n_report(HID_INSTANCE_CONSUMER, 0, consumer_report, sizeof(consumer_report))) {
            consumer_dirty = false;
        }
    }
    for (unsigned i = 0; i < HID_GAMEPADS; i++) {
        uint8_t instance = HID_INSTANCE_GAMEPAD0 + i;
        if (gamepad_dirty[i] && tud_hid_n_ready(instance) &&
            tud_hid_n_report(instance, 0, gamepad_report[i], PK_GAMEPAD_REPORT_LEN))
            gamepad_dirty[i] = false;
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
    uint8_t payload[56];
    memset(payload, 0, sizeof(payload));
    /* effective link state, not the tinyusb flag: forced vbus detect
     * keeps mounted() true after a physical unplug */
    payload[0] = (tud_mounted() && usb_vbus != 0) ? 1u : 0u;
    payload[1] = tud_hid_n_ready(HID_INSTANCE_KEYBOARD) ? 1u : 0u;
    payload[2] = (uint8_t)active_partition;
    payload[3] = explicit_buy_done ? 1u : 0u;
    pk_put_u32le(payload + 4, to_ms_since_boot(get_absolute_time()));
    pk_put_u32le(payload + 8, pk_uart_baud());
    pk_put_u32le(payload + 12, hid_reports);
    pk_put_u32le(payload + 16, hid_dropped);
    pk_put_u32le(payload + 20, hid_timeouts);
    payload[24] = boot_validated ? 1u : 0u;
    payload[25] = kbd_active ? 1u : 0u;
    payload[26] = consumer_active ? 1u : 0u;
    payload[27] = led_core1_available ? 1u : 0u;
    pk_put_u16le(payload + 28, (uint16_t)cyw_init_rc);
    payload[30] = pk_bt_state_diag();
    payload[31] = pk_bt_ring_diag();
    pk_bt_conn_diag(payload + 32);
    payload[42] = (uint8_t)watchdog_hw->scratch[4];
    payload[43] = (uint8_t)watchdog_hw->scratch[5];
    payload[44] = (uint8_t)watchdog_hw->scratch[6];
    payload[45] = pk_bt_adv_diag();
    payload[46] = pk_bt_adv_calls_diag();
    pk_bt_tlv_diag(payload + 47);
    payload[51] = pk_bt_tlv_applied_diag();
    pk_bt_hid_diag(payload + 52);
    payload[54] = pk_usb_gpcount_get();
    payload[55] = (uint8_t)(usb_vbus < 0 ? 0xff : usb_vbus);
    pk_uart_send(PK_MSG_GET_STATUS, sequence, payload, sizeof(payload));
    tx_frames++;
}

static void send_stats(uint16_t sequence) {
    uint8_t payload[48];
    memset(payload, 0, sizeof(payload));
    pk_put_u32le(payload, rx_frames);
    pk_put_u32le(payload + 4, tx_frames);
    pk_put_u32le(payload + 8, rx_errors);
    pk_put_u32le(payload + 12, hid_reports);
    pk_put_u32le(payload + 16, hid_dropped);
    pk_put_u32le(payload + 20, hid_timeouts);
    pk_put_u32le(payload + 24, hid_latency_last_us);
    pk_put_u32le(payload + 28, hid_latency_max_us);
    pk_put_u32le(payload + 32, loop_usb_max_us);
    pk_put_u32le(payload + 36, loop_led_max_us);
    pk_put_u32le(payload + 40, prev_boot_stage);
    pk_put_u32le(payload + 44, prev_panic_stage);
    pk_uart_send(PK_MSG_GET_STATS, sequence, payload, sizeof(payload));
    tx_frames++;
}

static bool valid_baud(uint32_t baud) {
    return baud == 115200u || baud == 460800u || baud == 921600u || baud == 1000000u || baud == 2000000u;
}

static volatile bool bootctl_write_result;

static void bootctl_write_update_trampoline(void *param) {
    int8_t slot = *(const int8_t *)param;
    bootctl_write_result = pk_boot_control_write(PK_BOOT_CONTROL_REQUEST_UPDATE, 1, slot, 0);
}

/* update entry with no hot flash write: a flag
 * is set in a watchdog scratch register (preserved across reboot,
 * scratch 0-3 reserved to the application), then we reboot. at boot,
 * BEFORE core1 launches, the application consumes the flag and
 * writes the request via direct boot-validation write — the only
 * flash path proven on hardware. history: the multicore lockout
 * failed (NACK 6) as soon as core1 runs the cyw43, and resetting
 * core1 mid-spi-traffic left a held lock: core0 frozen. */
#define PK_UPDATE_SCRATCH_MAGIC 0x504b5550u /* 'PKUP' */

static void boot_stage(uint32_t stage) {
    watchdog_hw->scratch[1] = stage;
}

/* PICO_PANIC_FUNCTION: any sdk panic/assert (including the
 * weak "no ethernet" stubs of the cyw43 driver, the hardfault
 * handler, etc.) must reboot the chip instead of freezing a core
 * in a loop — a panic on core1 left core0 alive but with no led
 * or wi-fi; a panic on core0 froze everything with the watchdog
 * (fed nowhere) never reacting. */
void __attribute__((noreturn)) pk_panic(const char *fmt, ...) {
    (void)fmt;
    watchdog_hw->scratch[2] = watchdog_hw->scratch[1] | 0x80000000u;
    watchdog_reboot(0, 0, 10);
    for (;;) tight_loop_contents();
}

static void enter_update_mode(uint16_t sequence) {
    watchdog_hw->scratch[0] = PK_UPDATE_SCRATCH_MAGIC;
    pk_uart_send_ack(sequence, 0);
    reboot_to_update = true;
}

/* called at boot, core1 not started: no concurrent flash access */
static void consume_update_request(void) {
    if (watchdog_hw->scratch[0] != PK_UPDATE_SCRATCH_MAGIC) return;
    watchdog_hw->scratch[0] = 0;
    int8_t slot = active_partition;
    bootctl_write_update_trampoline(&slot);
    if (!bootctl_write_result) return;
    rom_reboot(REBOOT2_FLAG_REBOOT_TYPE_NORMAL | REBOOT2_FLAG_NO_RETURN_ON_SUCCESS, 20, 0, 0);
}

static void handle_keyboard_report(const pk_frame_t *frame) {
    if (frame->payload_len != PK_KBD_REPORT_LEN) {
        rx_errors++;
        return;
    }
    hid_reports++;
    uint32_t now = time_us_32();
    last_hid_rx_us = now;
    memcpy(kbd_report, frame->payload, PK_KBD_REPORT_LEN);
    kbd_dirty = true;
    kbd_active = !report_all_neutral(frame->payload + 1, frame->payload[0]);
    if (hid_ack_enabled) {
        hid_pending = true;
        hid_pending_seq = frame->sequence;
        hid_rx_timestamp_us = now;
    }
}

static void handle_mouse_report(const pk_frame_t *frame) {
    if (frame->payload_len != 4) {
        rx_errors++;
        return;
    }
    hid_reports++;
    last_hid_rx_us = time_us_32();
    /* buttons are absolute — replace; dx/dy/wheel are relative — must
     * accumulate, not overwrite, or a fast burst (2 uart frames between
     * two usb polls) silently drops motion */
    mouse_buttons = frame->payload[0];
    mouse_dx    += (int8_t)frame->payload[1];
    mouse_dy    += (int8_t)frame->payload[2];
    mouse_wheel += (int8_t)frame->payload[3];
    mouse_dirty = true;
    mouse_active = mouse_buttons != 0;
}

static void handle_consumer_report(const pk_frame_t *frame) {
    if (frame->payload_len != 2) {
        rx_errors++;
        return;
    }
    hid_reports++;
    uint32_t now = time_us_32();
    last_hid_rx_us = now;
    memcpy(consumer_report, frame->payload, 2);
    consumer_dirty = true;
    consumer_active = pk_get_u16le(frame->payload) != 0;
}

static void handle_gamepad_report(const pk_frame_t *frame) {
    if (frame->payload_len != PK_GAMEPAD_REPORT_LEN + 1 ||
        frame->payload[0] >= HID_GAMEPADS) {
        rx_errors++;
        return;
    }
    uint8_t id = frame->payload[0];
    hid_reports++;
    last_hid_rx_us = time_us_32();
    memcpy(gamepad_report[id], frame->payload + 1, PK_GAMEPAD_REPORT_LEN);
    gamepad_dirty[id] = true;
}

static uint8_t keyboard_leds;

static void handle_frame(void *context, const pk_frame_t *frame) {
    (void)context;
    rx_frames++;
    /* link recovery after a long silence: the hid state may have
     * diverged (releases lost during the cut) → full resync.
     * a corrupted frame never reaches this point, so it cannot
     * artificially extend the silence window. */
    uint32_t rx_now = time_us_32();
    if (peer_seen && (uint32_t)(rx_now - last_link_rx_us) > PK_LINK_GAP_US)
        sync_request_due = true;
    last_link_rx_us = rx_now;
    peer_seen = true;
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
        case PK_MSG_HID_LED_QUERY:
            /* answer with the last LED state the usb host pushed, so the
             * daemon can restore physical keyboard leds at startup */
            pk_uart_send(PK_MSG_HID_LED, frame->sequence, &keyboard_leds, 1);
            tx_frames++;
            break;
        case PK_MSG_GET_STATUS:
            send_status(frame->sequence);
            break;
        case PK_MSG_GET_STATS:
            send_stats(frame->sequence);
            break;
        case PK_MSG_RESET_STATS:
            rx_frames = tx_frames = rx_errors = hid_reports = hid_dropped = hid_timeouts = 0;
            hid_latency_last_us = hid_latency_max_us = 0;
            loop_led_max_us = loop_usb_max_us = 0;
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
            led_input_until_ms = to_ms_since_boot(get_absolute_time()) + LED_INPUT_OFF_MS;
            handle_keyboard_report(frame);
            break;
        case PK_MSG_HID_CONSUMER:
            led_input_until_ms = to_ms_since_boot(get_absolute_time()) + LED_INPUT_OFF_MS;
            handle_consumer_report(frame);
            break;
        case PK_MSG_HID_MOUSE:
            led_input_until_ms = to_ms_since_boot(get_absolute_time()) + LED_INPUT_OFF_MS;
            handle_mouse_report(frame);
            break;
        case PK_MSG_HID_GAMEPAD:
            led_input_until_ms = to_ms_since_boot(get_absolute_time()) + LED_INPUT_OFF_MS;
            handle_gamepad_report(frame);
            break;
        case PK_MSG_BT_UP: {
            /* "seed|name|target" — arm the bt service */
            char pl[192];
            size_t n = frame->payload_len < sizeof(pl) - 1
                       ? frame->payload_len : sizeof(pl) - 1;
            memcpy(pl, frame->payload, n);
            pl[n] = 0;
            char *s1 = strchr(pl, '|');
            char *s2 = s1 ? strchr(s1 + 1, '|') : NULL;
            if (s1) *s1 = 0;
            if (s2) *s2 = 0;
            pk_bt_up(pl, s1 ? s1 + 1 : "", s2 ? s2 + 1 : "");
            break;
        }
        case PK_MSG_BT_DOWN:
            pk_bt_down();
            break;
        case PK_MSG_BT_HID:
            led_input_until_ms = to_ms_since_boot(get_absolute_time()) + LED_INPUT_OFF_MS;
            if (frame->payload_len >= 2)
                pk_bt_hid(frame->payload[0], frame->payload + 1,
                          frame->payload_len - 1);
            break;
        case PK_MSG_BT_PAIR:
            pk_bt_pair(frame->payload_len >= 1 ? frame->payload[0] : 60);
            break;
        case PK_MSG_BT_LKEY:
            pk_bt_lkey(frame->payload, frame->payload_len);
            break;
        case PK_MSG_BT_TLV:
            pk_bt_tlv(frame->payload, frame->payload_len);
            break;
        case PK_MSG_GP_COUNT:
            /* gamepad slots to expose — one port per live source,
             * not a fixed bank of eight */
            if (frame->payload_len >= 1) {
                pk_usb_set_gpcount(frame->payload[0]);
                pk_bt_gpcount(frame->payload[0]);
            }
            break;
        case PK_MSG_USB_ID: {
            /* "<agg>-usb-pico" product string — empty keeps the
             * gadget detached: an unsolicited path leaves no device
             * on the host */
            char pl[48];
            size_t n = frame->payload_len < sizeof(pl) - 1
                       ? frame->payload_len : sizeof(pl) - 1;
            memcpy(pl, frame->payload, n);
            pl[n] = 0;
            pk_usb_set_id(pl);
            break;
        }
        case PK_MSG_BT_RECOVER:
            pk_bt_recover(frame->payload_len >= 1 ? frame->payload[0] : 0);
            break;
        case PK_MSG_HID_RELEASE_ALL:
            release_all_controls();
            break;
        case PK_MSG_HID_ACK_CTRL:
            if (frame->payload_len == 1) {
                hid_ack_enabled = frame->payload[0] != 0;
                if (!hid_ack_enabled) hid_pending = false;
                pk_uart_send_ack(frame->sequence, 0);
            } else {
                pk_uart_send_nack(frame->sequence, 2);
            }
            tx_frames++;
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
    release_all_controls();
    /* the host restarts on a clean state: ask the zero for the current
     * physical state again (a still-held key re-presses cleanly) */
    sync_request_due = true;
    /* tell the zero immediately: the usb link is usable again — it
     * switches to it on this edge instead of waiting the status poll */
    uint8_t m = 1u;
    pk_uart_send(PK_MSG_USB_LINK, 0, &m, 1);
}

void tud_umount_cb(void) {
    uint8_t m = 0u;
    pk_uart_send(PK_MSG_USB_LINK, 0, &m, 1);
}

void tud_hid_report_complete_cb(uint8_t instance, uint8_t const *report, uint16_t len) {
    (void)report;
    (void)len;
    if (instance != HID_INSTANCE_KEYBOARD) return;
    if (!hid_pending) return;
    uint32_t now = time_us_32();
    uint32_t latency = now - hid_rx_timestamp_us;
    hid_latency_last_us = latency;
    if (latency > hid_latency_max_us) hid_latency_max_us = latency;
    uint8_t payload[8];
    pk_put_u32le(payload, hid_rx_timestamp_us);
    pk_put_u32le(payload + 4, now);
    pk_uart_send(PK_MSG_HID_COMPLETE, hid_pending_seq, payload, sizeof(payload));
    tx_frames++;
    hid_pending = false;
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
    (void)report_id;
    if (instance == HID_INSTANCE_KEYBOARD && report_type == HID_REPORT_TYPE_OUTPUT && bufsize >= 1) {
        keyboard_leds = buffer[0];
        /* forward the host LED state to the daemon, which applies it to the
         * physical keyboard LEDs through evdev */
        uint8_t payload[1] = { buffer[0] };
        pk_uart_send(PK_MSG_HID_LED, 0, payload, sizeof(payload));
    }
}

void tud_hid_set_protocol_cb(uint8_t instance, uint8_t protocol) {
    if (instance == HID_INSTANCE_KEYBOARD) {
        kbd_boot_protocol = protocol == HID_PROTOCOL_BOOT;
    }
}

uint8_t tud_hid_get_protocol_cb(uint8_t instance) {
    (void)instance;
    return kbd_boot_protocol ? HID_PROTOCOL_BOOT : HID_PROTOCOL_REPORT;
}

int main(void) {
    /* diagnostic: reads the step reached by the previous boot before
     * writing ours — survives a watchdog reset */
    prev_boot_stage = watchdog_hw->scratch[1];
    prev_panic_stage = watchdog_hw->scratch[2];
    watchdog_hw->scratch[1] = 0;
    watchdog_hw->scratch[2] = 0;
    /* 240MHz — the usb/uart loop tightens (emit window, fifo drain) */
    vreg_set_voltage(VREG_VOLTAGE_1_20);
    set_sys_clock_khz(240000, true);
    stdio_init_all();
    pk_uart_init(PK_UART_DEFAULT_BAUD);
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
    consume_update_request();
    if (rom_get_last_boot_type() == BOOT_TYPE_FLASH_UPDATE) {
        explicit_buy_done = rom_explicit_buy(rom_workarea, sizeof(rom_workarea)) == 0;
    } else {
        explicit_buy_done = true;
    }

    pk_rx_parser_t parser;
    pk_rx_parser_init(&parser, handle_frame, handle_error, NULL);

    /* Boot validation: prove the application survives its first seconds
     * (UART + USB running), then clear the boot attempt counter. This flash
     * write happens BEFORE core1 is launched, so there is no concurrent
     * flash access; core0 simply pauses for the duration of the write.
     * The LED stays off during these first seconds. */
    absolute_time_t validate_deadline = make_timeout_time_ms(PK_BOOT_VALIDATE_MS);
    while (!time_reached(validate_deadline)) {
        watchdog_update();
        tud_task();
        pk_uart_pump(&parser);
        hid_pump();
    }
    boot_validated = pk_boot_control_write(PK_BOOT_CONTROL_REQUEST_NONE, 0, active_partition, 0);
    boot_stage(PK_STAGE_VALIDATED);
    led_mode_shared = 1u;
    /* core1 gets a real stack in sram — the default .stack1 scratch
     * region is 2kb, way under btstack's init depth */
    static uint32_t __attribute__((aligned(8))) core1_stack[16 * 1024 / 4];
    multicore_launch_core1_with_stack(led_core1_main, core1_stack,
                                      sizeof(core1_stack));
    boot_stage(PK_STAGE_CORE1_UP);

    for (;;) {
        boot_stage(PK_STAGE_MAIN_LOOP);
        watchdog_update();
        uint32_t t0 = time_us_32();
        tud_task();
        uint32_t t1 = time_us_32();
        pk_uart_pump(&parser);
        hid_pump();
        pk_bt_poll();
        /* real cable presence — self-powered device semantics: the
         * pullup follows host vbus. falling edge = physical unplug:
         * detach + report (tinyusb's forced detect can't see it);
         * rising edge = plug: pk_usb_cable re-attaches if the path is
         * solicited, enumeration remounts and mount_cb pushes the
         * link-up edge */
        {
            static int vbus_seen = -1;
            int vb = usb_vbus;
            if (vb >= 0 && vb != vbus_seen) {
                vbus_seen = vb;
                if (!vb) {
                    release_all_controls();
                    uint8_t m = 0u;
                    pk_uart_send(PK_MSG_USB_LINK, 0, &m, 1);
                }
                pk_usb_cable(vb);
            }
            pk_usb_task(vb != 0);
        }
        uint32_t usb_cost = t1 - t0;
        if (usb_cost > loop_usb_max_us) loop_usb_max_us = usb_cost;
        uint32_t iter_cost = time_us_32() - t0;
        if (iter_cost > loop_led_max_us) loop_led_max_us = iter_cost;

        /* explicit resync: at boot until the first valid
         * frame received, then only on events (uart link recovery
         * after silence, usb remount). no hold timeout. */
        if (sync_request_due ||
            (!peer_seen && (uint32_t)(time_us_32() - last_sync_req_us) > PK_SYNC_RETRY_US)) {
            request_hid_sync();
        }

        if (reboot_to_update || reboot_normal_pending) {
            neutral_keyboard();
            uart_tx_wait_blocking(uart0);
            sleep_ms(20);
            rom_reboot(REBOOT2_FLAG_REBOOT_TYPE_NORMAL | REBOOT2_FLAG_NO_RETURN_ON_SUCCESS, 20, 0, 0);
        }
        tight_loop_contents();
    }
}
