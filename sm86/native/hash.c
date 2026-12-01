/* SHA-256 (FIPS 180-4) for translate.py's sha256(control + trimmed_code) program key.
 * Standard algorithm constants; no external library or mutable global state.
 */
#include "hash.h"
#include <stdio.h>
#include <string.h>
typedef struct {
    uint32_t h[8];
    unsigned char block[64];
    size_t used;
    uint64_t bytes;
} Hash;
static uint32_t ror(uint32_t x, unsigned n) { return x >> n | x << (32 - n); }
static void compress(Hash *s) {
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t w[64];
    for (int j = 0; j < 16; j++) {
        const unsigned char *p = s->block + 4 * j;
        w[j] = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
    }
    for (int j = 16; j < 64; j++) {
        uint32_t a = w[j - 15], b = w[j - 2];
        w[j] = w[j - 16] + (ror(a, 7) ^ ror(a, 18) ^ (a >> 3)) + w[j - 7] + (ror(b, 17) ^ ror(b, 19) ^ (b >> 10));
    }
    uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int j = 0; j < 64; j++) {
        uint32_t t = h + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + k[j] + w[j],
                 u = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g;
        g = f;
        f = e;
        e = d + t;
        d = c;
        c = b;
        b = a;
        a = t + u;
    }
    s->h[0] += a;
    s->h[1] += b;
    s->h[2] += c;
    s->h[3] += d;
    s->h[4] += e;
    s->h[5] += f;
    s->h[6] += g;
    s->h[7] += h;
}
static void update(Hash *s, const void *data, size_t n) {
    const unsigned char *p = data;
    s->bytes += n;
    while (n) {
        size_t k = 64 - s->used;
        if (k > n)
            k = n;
        memcpy(s->block + s->used, p, k);
        s->used += k;
        p += k;
        n -= k;
        if (s->used == 64) {
            compress(s);
            s->used = 0;
        }
    }
}
void sm86_program_key(const void *control, size_t cn, const void *code, size_t n, char out[65]) {
    Hash s = {.h = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19}};
    update(&s, control, cn);
    update(&s, code, n);
    uint64_t bits = s.bytes * 8;
    s.block[s.used++] = 0x80;
    if (s.used > 56) {
        memset(s.block + s.used, 0, 64 - s.used);
        compress(&s);
        s.used = 0;
    }
    memset(s.block + s.used, 0, 56 - s.used);
    for (int j = 0; j < 8; j++)
        s.block[63 - j] = (unsigned char)(bits >> (8 * j));
    compress(&s);
    for (int j = 0; j < 8; j++)
        snprintf(out + 8 * j, 9, "%08x", s.h[j]);
}
