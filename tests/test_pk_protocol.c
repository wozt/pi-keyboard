#include <stdio.h>
#include <string.h>
#include "pk_protocol.h"

static int failures;

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "CHECK failed line %d: %s\n", __LINE__, #expr); \
        failures++; \
    } \
} while (0)

static void on_frame(void *context, const pk_frame_t *frame) {
    int *count = (int *)context;
    (*count)++;
    CHECK(frame->type == PK_MSG_PING);
    CHECK(frame->payload_len == 5);
    CHECK(memcmp(frame->payload, "split", 5) == 0);
}

static void on_error(void *context, uint8_t error) {
    (void)context;
    (void)error;
    failures++;
}

int main(void) {
    const uint8_t payload[] = {'s', 'p', 'l', 'i', 't'};
    uint8_t encoded[PK_MAX_ENCODED_SIZE];
    size_t encoded_len = pk_encode_message(PK_MSG_PING, 9, payload, sizeof(payload), encoded, sizeof(encoded));
    CHECK(encoded_len > 0);
    CHECK(encoded[encoded_len - 1] == 0);
    for (size_t i = 0; i + 1 < encoded_len; i++) CHECK(encoded[i] != 0);

    uint8_t decoded[PK_MAX_FRAME_SIZE];
    size_t decoded_len = pk_cobs_decode(encoded, encoded_len - 1, decoded, sizeof(decoded));
    CHECK(decoded_len == PK_HEADER_SIZE + sizeof(payload) + PK_CRC_SIZE);

    pk_frame_t frame;
    CHECK(pk_decode_frame(decoded, decoded_len, &frame) == PK_ERR_NONE);
    CHECK(frame.type == PK_MSG_PING);
    CHECK(frame.sequence == 9);
    CHECK(frame.payload_len == sizeof(payload));
    CHECK(memcmp(frame.payload, payload, sizeof(payload)) == 0);

    decoded[decoded_len - 1] ^= 1u;
    CHECK(pk_decode_frame(decoded, decoded_len, &frame) == PK_ERR_BAD_CRC);

    int count = 0;
    pk_rx_parser_t parser;
    pk_rx_parser_init(&parser, on_frame, on_error, &count);
    for (size_t i = 0; i < encoded_len; i++) {
        pk_rx_parser_push(&parser, encoded[i]);
    }
    CHECK(count == 1);
    CHECK(parser.rx_frames == 1);
    CHECK(parser.rx_errors == 0);

    if (failures) {
        fprintf(stderr, "test_pk_protocol: %d failure(s)\n", failures);
        return 1;
    }
    puts("test_pk_protocol: OK");
    return 0;
}
