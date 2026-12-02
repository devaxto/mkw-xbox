// SHA-256 (FIPS 180-4), streaming or one call. pl_ (ps5link): the runtime the placeholder links has its own sha256().
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t h[8];
    uint64_t len;
    uint8_t buf[64];
    size_t fill;
} Sha256;

void pl_sha256_init(Sha256 *s);
void pl_sha256_update(Sha256 *s, const void *data, size_t n);
void pl_sha256_final(Sha256 *s, uint8_t out[32]);
void pl_sha256(const void *data, size_t n, uint8_t out[32]);
