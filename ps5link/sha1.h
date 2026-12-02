// SHA-1 (FIPS 180-4), streaming or one call. pl_ (ps5link), as pl_sha256.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t h[5];
    uint64_t len;
    uint8_t buf[64];
    size_t fill;
} Sha1;

void pl_sha1_init(Sha1 *s);
void pl_sha1_update(Sha1 *s, const void *data, size_t n);
void pl_sha1_final(Sha1 *s, uint8_t out[20]);
void pl_sha1(const void *data, size_t n, uint8_t out[20]);
