#ifndef PK_UART_H
#define PK_UART_H

#include <stdbool.h>
#include <stdint.h>
#include "pk_protocol.h"

#define PK_UART_TX_PIN 0u
#define PK_UART_RX_PIN 1u
#define PK_UART_DEFAULT_BAUD 115200u

void pk_uart_init(uint32_t baud);
uint32_t pk_uart_baud(void);
void pk_uart_set_baud(uint32_t baud);
bool pk_uart_send(uint8_t type, uint16_t sequence, const uint8_t *payload, uint16_t payload_len);
bool pk_uart_send_ack(uint16_t sequence, uint8_t status);
bool pk_uart_send_nack(uint16_t sequence, uint8_t reason);
uint32_t pk_uart_pump(pk_rx_parser_t *parser);
uint32_t pk_uart_rx_overflow(void);

#endif
