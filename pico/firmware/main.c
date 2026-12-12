#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "pico/stdlib.h"
#include "pico/bootrom.h"
#include "boot/picoboot_constants.h"
#include "hardware/uart.h"
#include "hardware/watchdog.h"
#include "pico/multicore.h"
#include "pico/flash.h"
#include "pico/cyw43_arch.h"
#include "tusb.h"

#include "pk_protocol.h"
#include "pk_uart.h"
#include "pk_boot_control.h"
#include "pk_status_led.h"
#include "pk_wifi.h"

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
#define PK_HID_TIMEOUT_US 500000u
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
static uint8_t mouse_report[4];   /* buttons, dx, dy, wheel - boot mouse */
static bool mouse_dirty;
static bool mouse_active;
static bool consumer_dirty;
static uint32_t last_hid_rx_us;
static bool hid_ack_enabled;
static bool hid_pending;
static uint16_t hid_pending_seq;
static uint32_t hid_rx_timestamp_us;
static bool boot_validated;
static bool reboot_to_update;
static bool reboot_normal_pending;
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
static bool led_core1_available;
static void boot_stage(uint32_t stage);
#define PK_STAGE_VALIDATED   0x10u
#define PK_STAGE_WIFI_INIT   0x11u
#define PK_STAGE_CYW43_PRE   0x12u
#define PK_STAGE_CYW43_POST  0x13u
#define PK_STAGE_CORE1_UP    0x14u
#define PK_STAGE_MAIN_LOOP   0x15u

#define LED_PWM_PERIOD_MS 10u

static void led_core1_main(void) {
    /* init cyw43 sur core1 — chemin éprouvé (identique à arch_none depuis
     * des mois) maintenant que CYW43_USE_FIRMWARE_PARTITION est retiré:
     * les appels bootrom qui bloquaient core1 ont disparu avec lui.
     * arch lwip_poll: le polling reste intégralement sur ce cœur. */
    /* init cyw43 sur core1 — chemin éprouvé depuis des mois (même config
     * que arch_none: threadsafe_background + driver, sans lwip). les appels
     * bootrom de la partition firmware ont disparu avec le blob embarqué,
     * et lwip a été retiré: tx ethernet/udp construit à la main. */
    pk_wifi_note_init(0x7ffe);   /* 0x7ffe: appel en cours */
    boot_stage(PK_STAGE_CYW43_PRE);
#if PK_SKIP_CYW43_INIT
    int init_rc = -99;
#else
    int init_rc = cyw43_arch_init();
#endif
    pk_wifi_note_init(init_rc);
    boot_stage(PK_STAGE_CYW43_POST);
    led_core1_available = init_rc == 0;
    /* réseau wi-fi udp (0004-D): tout le trafic vit sur core1 — le spi
     * cyw43 bloque jusqu'à ~1ms par transaction, incompatible avec core0 */
    if (led_core1_available) pk_wifi_core1_init();
    bool value = false;
    for (;;) {
        if (led_core1_available) {
            /* arch threadsafe_background: travail cyw43 dispatché par irq
             * — pas de cyw43_arch_poll() explicite à appeler */
            pk_wifi_core1_poll();
        }
        uint32_t mode = led_mode_shared;
        uint32_t on_ms = 0;
        if (mode == 1u) on_ms = LED_PWM_PERIOD_MS; /* solid: immunise au blocage du poll */
        else if (mode == 2u) on_ms = 5u;    /* fast blink: 50% */
        else if (mode == 3u) on_ms = LED_PWM_PERIOD_MS; /* full */
        if (!led_core1_available) {
            sleep_ms(50);
            continue;
        }
        if (on_ms == 0) {
            if (value) {
                cyw43_arch_lwip_begin();
                cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, false);
                cyw43_arch_lwip_end();
                value = false;
            }
            sleep_ms(LED_PWM_PERIOD_MS);
            continue;
        }
        if (!value) {
            cyw43_arch_lwip_begin();
            cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, true);
            cyw43_arch_lwip_end();
            value = true;
        }
        /* mode led solide: pas de cadence pwm necessaire — on dort a peine
         * pour repoller le wi-fi quasi en continu (latence des touches) */
        sleep_ms(mode == 1u ? 1 : on_ms);
        if (on_ms < LED_PWM_PERIOD_MS) {
            if (value) {
                cyw43_arch_lwip_begin();
                cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, false);
                cyw43_arch_lwip_end();
                value = false;
            }
            sleep_ms(LED_PWM_PERIOD_MS - on_ms);
        }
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

/* Canonical TinyUSB pattern: reports are full-state, so when the endpoint
 * is busy the latest state simply replaces the pending one and is sent on
 * a later poll. Nothing is ever lost. */
static void hid_pump(void) {
    if (!tud_mounted()) return;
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
    if (mouse_dirty && tud_hid_n_ready(HID_INSTANCE_MOUSE)) {
        if (tud_hid_n_mouse_report(HID_INSTANCE_MOUSE, 0, mouse_report[0],
                                   (int8_t)mouse_report[1], (int8_t)mouse_report[2],
                                   (int8_t)mouse_report[3], 0)) {
            mouse_dirty = false;
        }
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

/* entrée en mise à jour sans aucune écriture flash à chaud: un drapeau
 * est posé dans un registre scratch du watchdog (préservé au reboot,
 * scratch 0-3 réservés à l'application), puis on redémarre. au boot,
 * AVANT le lancement de core1, l'application consomme le drapeau et
 * écrit la demande par l'écriture directe de la validation boot — seul
 * chemin flash éprouvé sur matériel. historique: le lockout multicore
 * échouait (NACK 6) dès que core1 fait vivre le cyw43, et réinitialiser
 * core1 en plein trafic spi laissait un verrou tenu: core0 figé. */
#define PK_UPDATE_SCRATCH_MAGIC 0x504b5550u /* 'PKUP' */

/* diagnostic boot: étape courante en scratch[1] — survit au reset
 * watchdog; le boot suivant la relit pour rapporter où
 * le boot précédent a mouru. */
static uint32_t prev_boot_stage;
static uint32_t prev_panic_stage;
static void boot_stage(uint32_t stage) {
    watchdog_hw->scratch[1] = stage;
}

/* PICO_PANIC_FUNCTION: tout panic/assert du sdk (y compris les stubs
 * weak « no ethernet » du driver cyw43, le hardfault handler, etc.) doit
 * redémarrer la puce au lieu de figer un cœur en boucle — un panic sur
 * core1 laissait core0 vivant mais sans led ni wi-fi; un panic sur core0
 * figeait tout sans que le watchdog (nourri nulle part) ne réagisse. */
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

/* appelé au boot, core1 non lancé: aucun accès flash concurrent */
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
    memcpy(mouse_report, frame->payload, 4);
    mouse_dirty = true;
    mouse_active = mouse_report[0] != 0;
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

static uint8_t keyboard_leds;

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
            handle_keyboard_report(frame);
            break;
        case PK_MSG_HID_CONSUMER:
            handle_consumer_report(frame);
            break;
        case PK_MSG_HID_MOUSE:
            handle_mouse_report(frame);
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
        case PK_MSG_HID_UDP:
            /* [udp_type:1][slot_destination:1][rapport hid] — le zero
             * décide le routage trame par trame: ce message ne sort PAS
             * sur usb, il est paquetisé en udp v2 et émis vers le seul
             * destinataire désigné. aucun doublon possible, même en
             * diffusion multi-pc. */
            if (frame->payload_len >= 3) {
                pk_wifi_emit_report(frame->payload[0], frame->payload[1],
                                    frame->payload + 2, frame->payload_len - 2);
                pk_uart_send_ack(frame->sequence, 0);
            } else {
                pk_uart_send_nack(frame->sequence, 2);
            }
            tx_frames++;
            break;
        case PK_MSG_WIFI_CONFIG: {
            /* [flags:1][ssid:32][pass:64] — 97 octets en dhcp (forme actuelle
             * du daemon); 109 octets si l'ip statique est jointe. le mot de
             * passe ne ressort jamais. */
            if (frame->payload_len != 97 && frame->payload_len != 109) {
                pk_uart_send_nack(frame->sequence, 2);
            } else {
                pk_wifi_config_t cfg;
                memset(&cfg, 0, sizeof(cfg));
                cfg.use_static = frame->payload[0] & 1u;
                memcpy(cfg.ssid, frame->payload + 1, PK_WIFI_SSID_LEN);
                memcpy(cfg.pass, frame->payload + 33, PK_WIFI_PASS_LEN);
                if (frame->payload_len == 109) {
                    memcpy(cfg.static_ip, frame->payload + 97, 4);
                    memcpy(cfg.static_gw, frame->payload + 101, 4);
                    memcpy(cfg.static_mask, frame->payload + 105, 4);
                } else {
                    cfg.use_static = 0;
                }
                /* zéro-terminaison garantie quelle que soit la saisie */
                cfg.ssid[PK_WIFI_SSID_LEN - 1] = 0;
                cfg.pass[PK_WIFI_PASS_LEN - 1] = 0;
                pk_wifi_set_config(&cfg);
                pk_uart_send_ack(frame->sequence, 0);
            }
            tx_frames++;
            break;
        }
        case PK_MSG_WIFI_CTRL:
            /* [op:1] 0=stop 1=start — active/désactive le transport udp */
            /* forme étendue: [op:1][generation:4le] attribuée par le zero;
             * la forme 1 octet reste acceptée (compatibilité) */
            if (frame->payload_len == 1 || frame->payload_len == 5) {
                if (frame->payload_len == 5) pk_wifi_set_generation(pk_get_u32le(frame->payload + 1));
                pk_wifi_set_enabled(frame->payload[0] == 1);
                pk_uart_send_ack(frame->sequence, 0);
            } else {
                pk_uart_send_nack(frame->sequence, 2);
            }
            tx_frames++;
            break;
        case PK_MSG_UDP_DESTS:
            /* n × [ip:4][port:2le] — table de diffusion, max 4 */
            if (frame->payload_len % 6 != 0 || frame->payload_len > 24) {
                pk_uart_send_nack(frame->sequence, 2);
            } else {
                pk_wifi_set_dests(frame->payload, frame->payload_len);
                pk_uart_send_ack(frame->sequence, 0);
            }
            tx_frames++;
            break;
        case PK_MSG_WIFI_STATUS: {
            pk_wifi_status_t st;
            pk_wifi_get_status(&st);
            uint8_t payload[48];
            memset(payload, 0, sizeof(payload));
            payload[0] = st.state;
            payload[1] = (uint8_t)st.rssi;
            memcpy(payload + 2, st.ip, 4);
            pk_put_u32le(payload + 6, st.tx_packets);
            pk_put_u32le(payload + 10, st.tx_dropped_ring);
            pk_put_u32le(payload + 14, st.tx_dropped_link);
            pk_put_u32le(payload + 18, st.tx_errors);
            pk_put_u32le(payload + 22, st.reconnects);
            pk_put_u32le(payload + 26, st.generation);
            pk_put_u32le(payload + 30, st.uptime_ms);
            payload[34] = (uint8_t)st.link;
            payload[35] = st.core1_ok;
            payload[36] = st.enabled;
            payload[37] = st.has_ssid;
            pk_put_u16le(payload + 38, (uint16_t)st.init_rc);
            pk_put_u32le(payload + 40, prev_boot_stage);
            pk_put_u32le(payload + 44, prev_panic_stage);
            pk_uart_send(PK_MSG_WIFI_STATUS, frame->sequence, payload, sizeof(payload));
            tx_frames++;
            break;
        }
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
    /* diagnostic: relit l'étape atteinte par le boot précédent avant de
     * poser la nôtre — survit au reset watchdog */
    prev_boot_stage = watchdog_hw->scratch[1];
    prev_panic_stage = watchdog_hw->scratch[2];
    watchdog_hw->scratch[1] = 0;
    watchdog_hw->scratch[2] = 0;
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
    /* configuration wi-fi + génération monotone: persistance flash sur core0,
     * avant tout lancement de core1 — écriture directe, zéro lockout */
    pk_wifi_boot_init();
    boot_stage(PK_STAGE_WIFI_INIT);
    led_mode_shared = 1u;
    multicore_launch_core1(led_core1_main);
    boot_stage(PK_STAGE_CORE1_UP);

    for (;;) {
        boot_stage(PK_STAGE_MAIN_LOOP);
        watchdog_update();
        uint32_t t0 = time_us_32();
        tud_task();
        uint32_t t1 = time_us_32();
        pk_uart_pump(&parser);
        hid_pump();
        uint32_t usb_cost = t1 - t0;
        if (usb_cost > loop_usb_max_us) loop_usb_max_us = usb_cost;
        uint32_t iter_cost = time_us_32() - t0;
        if (iter_cost > loop_led_max_us) loop_led_max_us = iter_cost;

        if ((kbd_active || consumer_active || mouse_active) && (uint32_t)(time_us_32() - last_hid_rx_us) > PK_HID_TIMEOUT_US) {
            neutral_keyboard();
            memset(mouse_report, 0, sizeof(mouse_report));
            mouse_dirty = true;
            mouse_active = false;
            hid_timeouts++;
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
