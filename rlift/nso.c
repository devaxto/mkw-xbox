// C port of recomp/nso.py (adapted there from LAS Recomp tools/nso.py @ da35b83, MIT, Copyright (c) 2026 Peiikai).
#include "nso.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DT_NULL 0
#define DT_NEEDED 1
#define DT_PLTRELSZ 2
#define DT_HASH 4
#define DT_STRTAB 5
#define DT_SYMTAB 6
#define DT_RELA 7
#define DT_RELASZ 8
#define DT_JMPREL 23
#define DT_RELRSZ 0x23
#define DT_RELR 0x24
#define DT_GNU_HASH 0x6FFFFEF5

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }

// LZ4 block format (no frame): sequences of literals and back-references. Returns the bytes written or -1.
static long lz4_block(const uint8_t *src, size_t n, uint8_t *dst, size_t cap) {
    const uint8_t *s = src, *end = src + n;
    uint8_t *d = dst;
    while (s < end) {
        unsigned token = *s++;
        size_t lit = token >> 4;
        if (lit == 15) {
            unsigned b;
            do {
                if (s >= end) return -1;
                b = *s++;
                lit += b;
            } while (b == 255);
        }
        if ((size_t)(end - s) < lit || (size_t)(dst + cap - d) < lit) return -1;
        memcpy(d, s, lit);
        d += lit;
        s += lit;
        if (s >= end) break;   // the last sequence has literals only
        if (end - s < 2) return -1;
        size_t off = s[0] | s[1] << 8;
        s += 2;
        if (off == 0 || off > (size_t)(d - dst)) return -1;
        size_t len = token & 15;
        if (len == 15) {
            unsigned b;
            do {
                if (s >= end) return -1;
                b = *s++;
                len += b;
            } while (b == 255);
        }
        len += 4;
        if ((size_t)(dst + cap - d) < len) return -1;
        const uint8_t *m = d - off;
        for (size_t i = 0; i < len; i++) d[i] = m[i];   // byte by byte: the match may overlap its own output
        d += len;
    }
    return (long)(d - dst);
}

static uint64_t dyn_get(const uint64_t (*dyn)[2], size_t ndyn, uint64_t tag, int *found) {
    for (size_t i = 0; i < ndyn; i++)
        if (dyn[i][0] == tag) {   // first occurrence, as nso.py's dyn.setdefault
            if (found) *found = 1;
            return dyn[i][1];
        }
    if (found) *found = 0;
    return 0;
}

static int push_reloc(Nso *n, size_t *cap, uint64_t off, uint32_t type, uint32_t sym, int64_t addend) {
    if (n->nrelocs == *cap) {
        *cap = *cap ? *cap * 2 : 4096;
        NsoReloc *r = realloc(n->relocs, *cap * sizeof *r);
        if (!r) return -1;
        n->relocs = r;
    }
    n->relocs[n->nrelocs++] = (NsoReloc){off, type, sym, addend};
    return 0;
}

int nso_load(Nso *n, const char *path, char *err, size_t errlen) {
    memset(n, 0, sizeof *n);
    FILE *f = fopen(path, "rb");
    if (!f) return snprintf(err, errlen, "%s: cannot open", path), -1;
    fseek(f, 0, SEEK_END);
    long rawlen = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *raw = malloc(rawlen > 0 ? rawlen : 1);
    if (!raw || fread(raw, 1, rawlen, f) != (size_t)rawlen) {
        fclose(f);
        free(raw);
        return snprintf(err, errlen, "%s: cannot read", path), -1;
    }
    fclose(f);
    if (rawlen < 0x100 || memcmp(raw, "NSO0", 4)) {
        free(raw);
        return snprintf(err, errlen, "%s: not an NSO", path), -1;
    }
    uint32_t flags = rd32(raw + 0xC);
    int idlen = 32;
    while (idlen > 0 && raw[0x40 + idlen - 1] == 0) idlen--;
    for (int i = 0; i < idlen; i++) sprintf(n->build_id + 2 * i, "%02x", raw[0x40 + i]);

    uint32_t mem_off[3], dec_size[3], file_off[3], comp_size[3];
    for (int i = 0; i < 3; i++) {
        file_off[i] = rd32(raw + 0x10 + i * 0x10);
        mem_off[i] = rd32(raw + 0x14 + i * 0x10);
        dec_size[i] = rd32(raw + 0x18 + i * 0x10);
        comp_size[i] = rd32(raw + 0x60 + i * 4);
    }
    n->bss_size = rd32(raw + 0x3C);
    uint64_t end = (uint64_t)mem_off[2] + dec_size[2] + n->bss_size;
    n->size = (end + 0xFFF) & ~(uint64_t)0xFFF;
    n->image = calloc(1, n->size);
    if (!n->image) {
        free(raw);
        return snprintf(err, errlen, "%s: out of memory", path), -1;
    }
    for (int i = 0; i < 3; i++) {
        if ((uint64_t)file_off[i] + comp_size[i] > (uint64_t)rawlen || mem_off[i] + (uint64_t)dec_size[i] > n->size) {
            free(raw);
            return snprintf(err, errlen, "%s: segment %d out of range", path, i), -1;
        }
        if (flags & (1u << i)) {
            long got = lz4_block(raw + file_off[i], comp_size[i], n->image + mem_off[i], dec_size[i]);
            if (got != (long)dec_size[i]) {
                free(raw);
                return snprintf(err, errlen, "%s: segment %d LZ4 error", path, i), -1;
            }
        } else {
            memcpy(n->image + mem_off[i], raw + file_off[i], comp_size[i]);
        }
    }
    free(raw);
    n->text_off = mem_off[0], n->text_size = dec_size[0];
    n->rodata_off = mem_off[1], n->rodata_size = dec_size[1];
    n->data_off = mem_off[2], n->data_size = dec_size[2];

    const uint8_t *img = n->image;
    uint32_t mod0 = rd32(img + 4);
    if (mod0 + 28 > n->size || memcmp(img + mod0, "MOD0", 4)) return snprintf(err, errlen, "%s: no MOD0", path), -1;
    uint64_t rel[6];
    for (int i = 0; i < 6; i++) rel[i] = mod0 + (int64_t)(int32_t)rd32(img + mod0 + 4 + i * 4);
    n->dynamic = rel[0], n->bss_start = rel[1], n->bss_end = rel[2];
    n->eh_start = rel[3], n->eh_end = rel[4], n->module_obj = rel[5];

    size_t ndyn = 0;
    for (uint64_t off = n->dynamic; off + 16 <= n->size; off += 16, ndyn++)
        if (rd64(img + off) == DT_NULL) break;
    uint64_t (*dyn)[2] = malloc((ndyn + 1) * sizeof *dyn);
    for (size_t i = 0; i < ndyn; i++) {
        dyn[i][0] = rd64(img + n->dynamic + i * 16);
        dyn[i][1] = rd64(img + n->dynamic + i * 16 + 8);
    }
    int has;
    uint64_t strtab = dyn_get(dyn, ndyn, DT_STRTAB, NULL);

    // dynsym count from DT_HASH nchain, or from DT_GNU_HASH
    size_t nsyms = 0;
    uint64_t hash = dyn_get(dyn, ndyn, DT_HASH, &has);
    if (has) {
        nsyms = rd32(img + hash + 4);
    } else {
        uint64_t h = dyn_get(dyn, ndyn, DT_GNU_HASH, &has);
        if (has) {
            uint32_t nbuckets = rd32(img + h), symoffset = rd32(img + h + 4), bloom = rd32(img + h + 8);
            uint64_t buckets = h + 16 + (uint64_t)bloom * 8;
            uint32_t last = 0;
            for (uint32_t i = 0; i < nbuckets; i++)
                if (rd32(img + buckets + 4 * i) > last) last = rd32(img + buckets + 4 * i);
            if (last < symoffset) {
                nsyms = symoffset;
            } else {
                uint64_t chains = buckets + 4 * (uint64_t)nbuckets;
                while (!(rd32(img + chains + 4 * (uint64_t)(last - symoffset)) & 1)) last++;
                nsyms = last + 1;
            }
        }
    }
    uint64_t symtab = dyn_get(dyn, ndyn, DT_SYMTAB, &has);
    if (nsyms && has) {
        n->syms = calloc(nsyms, sizeof *n->syms);
        n->nsyms = nsyms;
        for (size_t i = 0; i < nsyms; i++) {
            const uint8_t *o = img + symtab + i * 24;
            n->syms[i] = (NsoSym){(const char *)img + strtab + rd32(o), o[4], (uint16_t)(o[6] | o[7] << 8),
                                  rd64(o + 8), rd64(o + 16)};
        }
    }

    size_t cap = 0;
    const uint64_t pairs[2][2] = {{DT_RELA, DT_RELASZ}, {DT_JMPREL, DT_PLTRELSZ}};
    for (int p = 0; p < 2; p++) {
        uint64_t b = dyn_get(dyn, ndyn, pairs[p][0], &has);
        if (!has) continue;
        uint64_t cnt = dyn_get(dyn, ndyn, pairs[p][1], NULL) / 24;
        for (uint64_t i = 0; i < cnt; i++) {
            const uint8_t *o = img + b + i * 24;
            uint64_t info = rd64(o + 8);
            push_reloc(n, &cap, rd64(o), (uint32_t)info, (uint32_t)(info >> 32), (int64_t)rd64(o + 16));
        }
    }
    // DT_RELR: packed RELATIVE relocations whose addend is the word in place. An even entry is an address (relocate
    // it, continue after it); an odd entry is a bitmap of the next 63 words.
    uint64_t relr = dyn_get(dyn, ndyn, DT_RELR, &has);
    if (has) {
        uint64_t where = 0, cnt = dyn_get(dyn, ndyn, DT_RELRSZ, NULL) / 8;
        for (uint64_t i = 0; i < cnt; i++) {
            uint64_t e = rd64(img + relr + i * 8);
            if (!(e & 1)) {
                push_reloc(n, &cap, e, R_AARCH64_RELATIVE, 0, (int64_t)rd64(img + e));
                where = e + 8;
                continue;
            }
            for (int k = 0; k < 63; k++)
                if (e >> (k + 1) & 1) {
                    uint64_t a = where + (uint64_t)k * 8;
                    push_reloc(n, &cap, a, R_AARCH64_RELATIVE, 0, (int64_t)rd64(img + a));
                }
            where += 63 * 8;
        }
    }
    free(dyn);
    return 0;
}

void nso_free(Nso *n) {
    free(n->image);
    free(n->syms);
    free(n->relocs);
    memset(n, 0, sizeof *n);
}
