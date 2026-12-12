#ifndef PK_SHA256_H
#define PK_SHA256_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t data[64];
    size_t datalen;
} pk_sha256_ctx;

void pk_sha256_init(pk_sha256_ctx *ctx);
void pk_sha256_update(pk_sha256_ctx *ctx, const uint8_t *data, size_t len);
void pk_sha256_final(pk_sha256_ctx *ctx, uint8_t out[32]);

/* one-shot helpers */
void pk_sha256(const uint8_t *data, size_t len, uint8_t out[32]);
void pk_sha256_hex(const uint8_t *data, size_t len, char out_hex[65]);

#endif
