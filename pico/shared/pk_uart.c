#include "pk_uart.h"

#include "hardware/gpio.h"
#include "hardware/uart.h"

static uint32_t current_baud = PK_UART_DEFAULT_BAUD;

void pk_uart_init(uint32_t baud) {
    uart_init(uart0, baud);
    gpio_set_function(PK_UART_TX_PIN, GPIO_FUNC_UART);
    gpio_set_function(PK_UART_RX_PIN, GPIO_FUNC_UART);
    uart_set_format(uart0, 8, 1, UART_PARITY_NONE);
    uart_set_fifo_enabled(uart0, true);
    current_baud = baud;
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
    while (uart_is_readable(uart0)) {
        pk_rx_parser_push(parser, uart_getc(uart0));
        count++;
    }
    return count;
}
