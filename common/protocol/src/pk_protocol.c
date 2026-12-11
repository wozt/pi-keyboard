#include "pk_protocol.h"

#include <string.h>

uint32_t pk_crc32(const uint8_t *data, size_t len) {
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; bit++) {
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

size_t pk_cobs_encode(const uint8_t *input, size_t input_len, uint8_t *output, size_t output_cap) {
    if (input_len == 0 || output_cap < input_len + 2) return 0;
    size_t read_index = 0;
    size_t write_index = 1;
    size_t code_index = 0;
    uint8_t code = 1;
    while (read_index < input_len) {
        if (write_index >= output_cap) return 0;
        if (input[read_index] == 0) {
            output[code_index] = code;
            code_index = write_index++;
            code = 1;
        } else {
            output[write_index++] = input[read_index];
            code++;
            if (code == 0xff) {
                output[code_index] = code;
                code_index = write_index++;
                code = 1;
            }
        }
        read_index++;
    }
    if (write_index >= output_cap) return 0;
    output[code_index] = code;
    output[write_index++] = 0;
    return write_index;
}

size_t pk_cobs_decode(const uint8_t *input, size_t input_len, uint8_t *output, size_t output_cap) {
    if (input_len == 0) return 0;
    size_t read_index = 0;
    size_t write_index = 0;
    while (read_index < input_len) {
        uint8_t code = input[read_index++];
        if (code == 0) return 0;
        for (uint8_t i = 1; i < code; i++) {
            if (read_index >= input_len || write_index >= output_cap) return 0;
            if (input[read_index] == 0) return 0;
            output[write_index++] = input[read_index++];
        }
        if (code != 0xff) {
            if (read_index < input_len) {
                if (write_index >= output_cap) return 0;
                output[write_index++] = 0;
            }
        }
    }
    return write_index;
}

size_t pk_encode_frame(uint8_t type, uint16_t sequence, const uint8_t *payload, uint16_t payload_len,
                       uint8_t *output, size_t output_cap) {
    size_t frame_len = PK_HEADER_SIZE + payload_len + PK_CRC_SIZE;
    if (payload_len > PK_MAX_PAYLOAD || output_cap < frame_len) return 0;
    output[0] = PK_MAGIC0;
    output[1] = PK_MAGIC1;
    output[2] = PK_PROTOCOL_MAJOR;
    output[3] = type;
    pk_put_u16le(output + 4, sequence);
    pk_put_u16le(output + 6, payload_len);
    if (payload_len && payload) memcpy(output + PK_HEADER_SIZE, payload, payload_len);
    uint32_t crc = pk_crc32(output, PK_HEADER_SIZE + payload_len);
    pk_put_u32le(output + PK_HEADER_SIZE + payload_len, crc);
    return frame_len;
}

uint8_t pk_decode_frame(const uint8_t *input, size_t input_len, pk_frame_t *frame) {
    if (!input || !frame) return PK_ERR_BAD_LENGTH;
    if (input_len < PK_HEADER_SIZE + PK_CRC_SIZE) return PK_ERR_SHORT;
    if (input[0] != PK_MAGIC0 || input[1] != PK_MAGIC1) return PK_ERR_BAD_MAGIC;
    if (input[2] != PK_PROTOCOL_MAJOR) return PK_ERR_BAD_VERSION;
    uint16_t payload_len = pk_get_u16le(input + 6);
    if (payload_len > PK_MAX_PAYLOAD) return PK_ERR_BAD_LENGTH;
    if (input_len != PK_HEADER_SIZE + payload_len + PK_CRC_SIZE) return PK_ERR_BAD_LENGTH;
    uint32_t expected = pk_get_u32le(input + PK_HEADER_SIZE + payload_len);
    uint32_t actual = pk_crc32(input, PK_HEADER_SIZE + payload_len);
    if (expected != actual) return PK_ERR_BAD_CRC;
    memset(frame, 0, sizeof(*frame));
    frame->type = input[3];
    frame->protocol_major = input[2];
    frame->protocol_minor = 0;
    frame->sequence = pk_get_u16le(input + 4);
    frame->payload_len = payload_len;
    if (payload_len) {
        memcpy(frame->payload_buffer, input + PK_HEADER_SIZE, payload_len);
        frame->payload = frame->payload_buffer;
    }
    return PK_ERR_NONE;
}

size_t pk_encode_message(uint8_t type, uint16_t sequence, const uint8_t *payload, uint16_t payload_len,
                         uint8_t *output, size_t output_cap) {
    uint8_t frame[PK_MAX_FRAME_SIZE];
    size_t frame_len = pk_encode_frame(type, sequence, payload, payload_len, frame, sizeof(frame));
    if (!frame_len) return 0;
    return pk_cobs_encode(frame, frame_len, output, output_cap);
}

void pk_rx_parser_init(pk_rx_parser_t *parser, pk_frame_handler_t on_frame, pk_error_handler_t on_error, void *context) {
    memset(parser, 0, sizeof(*parser));
    parser->on_frame = on_frame;
    parser->on_error = on_error;
    parser->context = context;
}

static void pk_rx_parser_finish(pk_rx_parser_t *parser) {
    if (parser->encoded_len == 0) return;
    size_t decoded_len = pk_cobs_decode(parser->encoded, parser->encoded_len, parser->decoded, sizeof(parser->decoded));
    parser->encoded_len = 0;
    if (!decoded_len) {
        parser->rx_errors++;
        if (parser->on_error) parser->on_error(parser->context, PK_ERR_BAD_COBS);
        return;
    }
    pk_frame_t frame;
    uint8_t rc = pk_decode_frame(parser->decoded, decoded_len, &frame);
    if (rc != PK_ERR_NONE) {
        parser->rx_errors++;
        if (parser->on_error) parser->on_error(parser->context, rc);
        return;
    }
    parser->rx_frames++;
    if (parser->on_frame) parser->on_frame(parser->context, &frame);
}

void pk_rx_parser_push(pk_rx_parser_t *parser, uint8_t byte) {
    if (byte == 0) {
        pk_rx_parser_finish(parser);
        return;
    }
    if (parser->encoded_len >= sizeof(parser->encoded)) {
        parser->encoded_len = 0;
        parser->rx_errors++;
        if (parser->on_error) parser->on_error(parser->context, PK_ERR_BAD_LENGTH);
    }
    parser->encoded[parser->encoded_len++] = byte;
}
