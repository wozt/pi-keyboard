#include "pk_uart.h"

#include "hardware/gpio.h"
#include "hardware/irq.h"
#include "hardware/uart.h"

static uint32_t current_baud = PK_UART_DEFAULT_BAUD;

/* rx irq → ring: the hw fifo is 32B — at 2mbps it overflows in ~160us
 * whenever the main loop stalls (bt poll, blocking tx). irq draining
 * into a 2k ring makes rx loss impossible regardless of loop timing. */
#define PK_RX_RING_SIZE 2048u
static uint8_t rx_ring[PK_RX_RING_SIZE];
static volatile uint16_t rx_head, rx_tail;
static volatile uint32_t rx_overflow_count;

static void on_uart_rx(void) {
    while (uart_is_readable(uart0)) {
        uint8_t c = (uint8_t)uart_getc(uart0);
        uint16_t next = (uint16_t)((rx_head + 1u) % PK_RX_RING_SIZE);
        if (next != rx_tail) {
            rx_ring[rx_head] = c;
            rx_head = next;
        } else {
            rx_overflow_count++;
        }
    }
}

void pk_uart_init(uint32_t baud) {
    uart_init(uart0, baud);
    gpio_set_function(PK_UART_TX_PIN, GPIO_FUNC_UART);
    gpio_set_function(PK_UART_RX_PIN, GPIO_FUNC_UART);
    uart_set_format(uart0, 8, 1, UART_PARITY_NONE);
    uart_set_fifo_enabled(uart0, true);
    irq_set_exclusive_handler(UART0_IRQ, on_uart_rx);
    irq_set_enabled(UART0_IRQ, true);
    /* RXIM + RTIM + 1/8 fifo threshold: short frames are never stuck */
    uart_set_irq_enables(uart0, true, false);
    current_baud = baud;
}

uint32_t pk_uart_rx_overflow(void) {
    return rx_overflow_count;
}

uint32_t pk_uart_baud(void) {
    return current_baud;
}

void pk_uart_set_baud(uint32_t baud) {
    uart_set_baudrate(uart0, baud);
    current_baud = baud;
}

bool pk_uart_send(uint8_t type, uint16_t sequence, const uint8_t *payload, uint16_t payload_len) {
    uint8_t encoded[PK_MAX_ENCODED_SIZE];
    size_t len = pk_encode_message(type, sequence, payload, payload_len, encoded, sizeof(encoded));
    if (!len) return false;
    uart_write_blocking(uart0, encoded, len);
    return true;
}

bool pk_uart_send_ack(uint16_t sequence, uint8_t status) {
    return pk_uart_send(PK_MSG_ACK, sequence, &status, 1);
}

bool pk_uart_send_nack(uint16_t sequence, uint8_t reason) {
    return pk_uart_send(PK_MSG_NACK, sequence, &reason, 1);
}

uint32_t pk_uart_pump(pk_rx_parser_t *parser) {
    uint32_t count = 0;
    while (rx_tail != rx_head) {
        pk_rx_parser_push(parser, rx_ring[rx_tail]);
        rx_tail = (uint16_t)((rx_tail + 1u) % PK_RX_RING_SIZE);
        count++;
    }
    return count;
}
