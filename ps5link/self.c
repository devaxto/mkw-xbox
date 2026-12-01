// Fake-signed SELF writer: the PS5 module ELF in the container a jailbroken console loads as eboot.bin.
//
// The layout was worked out from the output of PS5_Vulkan's ps5-native-tool (`self --sign`, GPL: format facts only,
// no code), and selfcheck.py proves this writer gives the same bytes. All little-endian:
//
//   0x00  header: magic 0x1D3D154F, version 0, mode 1, endian 1, attributes 0x12, key type 0x101 (u32),
//         header size (u16), meta size (u16), file size (u64), segment count (u16), flags 0x22 (u16), 0 (u32)
//   0x20  segments, 0x20 bytes each (flags, file offset, stored size, size), two per stored program header:
//           a block-digest table: flags (data segment's index << 20) | 0x10004, one 32-byte slot per 16 KiB
//             block; a fake SELF leaves every slot zero
//           the data: flags (program header index << 20) | 0x2804 (signed, blocked, 16 KiB blocks), the bytes
//             as in the ELF
//   then  the ELF header and program headers as they are
//   then  (16-aligned) extended info: authority, program type 1, app version, firmware version, and the SHA-256 of
//         the ELF the SELF rebuilds (the headers plus the stored segments at their offsets, zero elsewhere)
//   then  0x30 bytes: u64 3, then zeros (the NPDRM control block of a fake SELF); the header ends here
//   then  meta: 0x50 zero bytes per segment, a 0x50-byte footer with u32 0x10000 at 0x30, a 0x100-byte zero
//         signature
//   then  per stored program header: its digest table, then its data, each data padded to 16 bytes
//   last  the version records (program header 0x6fffff01), right after the last data, unpadded and not a segment;
//         the header's file size stops at the padded end of the last data.
//
// Stored: program headers with bytes of type LOAD, SCE dynlib data (0x61000000), SCE RELRO (0x61000010) and SCE
// comment (0x6fffff00). Not stored: SCE process parameters (0x61000001, also inside a LOAD), dynamic, notes.
#include "self.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sha256.h"
#include "zalloc.h"

#define MAGIC 0x1D3D154Fu
#define BLOCK 0x4000u
#define PT_LOAD 1u
#define PT_SCE_DYNLIBDATA 0x61000000u
#define PT_SCE_RELRO 0x61000010u
#define PT_SCE_COMMENT 0x6fffff00u
#define PT_SCE_VERSION 0x6fffff01u

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)rd16(p) | (uint32_t)rd16(p + 2) << 16; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, (uint16_t)v), wr16(p + 2, (uint16_t)(v >> 16)); }
static void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)v), wr32(p + 4, (uint32_t)(v >> 32)); }
static size_t up16(size_t v) { return (v + 15) & ~(size_t)15; }

static void fail(char *err, size_t errn, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, errn, fmt, ap);
    va_end(ap);
}

typedef struct {
    size_t index, off, size;
} Stored;

typedef struct {
    uint64_t lo, hi;
} Range;

static int cmp_range(const void *a, const void *b) {
    const Range *x = a, *y = b;
    return x->lo < y->lo ? -1 : x->lo > y->lo;
}

// SHA-256 of the ELF the SELF rebuilds, streamed from the input instead of built: every byte the rebuild holds is
// the input's byte at the same offset (headers, stored segments, version records), every other byte zero, and the
// size is the end of the furthest program header's bytes.
static void rebuilt_digest(const uint8_t *elf, const Range *r, size_t nr, uint64_t size, uint8_t out[32]) {
    Sha256 s;
    pl_sha256_init(&s);
    static const uint8_t zeros[4096];
    uint64_t at = 0;
    for (size_t i = 0; i <= nr; i++) {
        uint64_t lo = i < nr ? r[i].lo : size, hi = i < nr ? r[i].hi : size;
        for (; at < lo; at += at + sizeof zeros <= lo ? sizeof zeros : lo - at)
            pl_sha256_update(&s, zeros, at + sizeof zeros <= lo ? sizeof zeros : (size_t)(lo - at));
        if (hi > at) {
            pl_sha256_update(&s, elf + at, (size_t)(hi - at));
            at = hi;
        }
    }
    pl_sha256_final(&s, out);
}

uint8_t *self_write(const uint8_t *elf, size_t n, const SelfOptions *o, size_t *out_n, char *err, size_t errn) {
    if (n < 0x40 || rd32(elf) != 0x464c457fu || elf[4] != 2)
        return fail(err, errn, "not a 64-bit ELF"), NULL;
    uint64_t phoff = rd64(elf + 0x20);
    size_t phn = rd16(elf + 0x38);
    if (rd16(elf + 0x36) != 0x38 || phoff != 0x40 || phn * 0x38 > n - 0x40)
        return fail(err, errn, "the program headers must follow the ELF header"), NULL;
    size_t hdrs = 0x40 + phn * 0x38;

    Stored *st = zcalloc(phn, sizeof *st);
    Range *rg = zcalloc(phn + 2, sizeof *rg);
    size_t ns = 0, nr = 0;
    uint64_t rebuilt = hdrs, ver_off = 0, ver_size = 0;
    rg[nr++] = (Range){0, hdrs};
    for (size_t i = 0; i < phn; i++) {
        const uint8_t *ph = elf + 0x40 + i * 0x38;
        uint32_t type = rd32(ph), flags = rd32(ph + 4);
        uint64_t off = rd64(ph + 8), size = rd64(ph + 0x20);
        if (off + size > rebuilt) rebuilt = off + size;
        if (!size) {
            if (type == PT_LOAD && flags) {
                free(st), free(rg);
                return fail(err, errn, "program header %zu is mapped but stores no bytes", i), NULL;
            }
            continue;
        }
        if (off > n || size > n - off) {
            free(st), free(rg);
            return fail(err, errn, "program header %zu reaches past the ELF", i), NULL;
        }
        if (type == PT_SCE_VERSION && !ver_size) ver_off = off, ver_size = size;
        if (type != PT_LOAD && type != PT_SCE_DYNLIBDATA && type != PT_SCE_RELRO && type != PT_SCE_COMMENT) continue;
        st[ns++] = (Stored){i, (size_t)off, (size_t)size};
        rg[nr++] = (Range){off, off + size};
    }
    if (!ns) {
        free(st), free(rg);
        return fail(err, errn, "the ELF stores no segment bytes"), NULL;
    }
    if (ver_size) rg[nr++] = (Range){ver_off, ver_off + ver_size};
    qsort(rg, nr, sizeof *rg, cmp_range);
    size_t m = 0;   // merge overlapping ranges
    for (size_t i = 0; i < nr; i++) {
        if (m && rg[i].lo <= rg[m - 1].hi) {
            if (rg[i].hi > rg[m - 1].hi) rg[m - 1].hi = rg[i].hi;
        } else rg[m++] = rg[i];
    }

    size_t nseg = ns * 2;
    size_t ext = up16(0x20 + nseg * 0x20 + hdrs);
    size_t header_size = ext + 0x40 + 0x30;
    size_t meta_size = nseg * 0x50 + 0x50 + 0x100;
    if (header_size > 0xffff || meta_size > 0xffff) {
        free(st), free(rg);
        return fail(err, errn, "too many program headers for a SELF header"), NULL;
    }
    size_t *dig = zcalloc(ns, sizeof *dig), *dat = zcalloc(ns, sizeof *dat);
    size_t cur = header_size + meta_size;
    for (size_t i = 0; i < ns; i++) {
        dig[i] = cur;
        cur += (st[i].size + BLOCK - 1) / BLOCK * 32;
        dat[i] = cur;
        cur = up16(cur + st[i].size);
    }
    size_t file_size = cur, ver_at = dat[ns - 1] + st[ns - 1].size;
    size_t total = ver_size && ver_at + ver_size > file_size ? ver_at + ver_size : file_size;
    uint8_t *out = zcalloc(1, total);
    if (!out) {
        free(st), free(rg), free(dig), free(dat);
        return fail(err, errn, "out of memory (%zu bytes)", total), NULL;
    }
    wr32(out, MAGIC);
    out[4] = 0, out[5] = 1, out[6] = 1, out[7] = 0x12;
    wr32(out + 8, 0x101);
    wr16(out + 0x0c, (uint16_t)header_size);
    wr16(out + 0x0e, (uint16_t)meta_size);
    wr64(out + 0x10, file_size);
    wr16(out + 0x18, (uint16_t)nseg);
    wr16(out + 0x1a, 0x22);
    for (size_t i = 0; i < ns; i++) {
        uint8_t *d = out + 0x20 + (2 * i) * 0x20, *s = d + 0x20;
        size_t dsz = dat[i] - dig[i];
        wr64(d, (uint64_t)(2 * i + 1) << 20 | 0x10004), wr64(d + 8, dig[i]), wr64(d + 16, dsz), wr64(d + 24, dsz);
        wr64(s, (uint64_t)st[i].index << 20 | 0x2804), wr64(s + 8, dat[i]), wr64(s + 16, st[i].size),
            wr64(s + 24, st[i].size);
        memcpy(out + dat[i], elf + st[i].off, st[i].size);
    }
    memcpy(out + 0x20 + nseg * 0x20, elf, hdrs);
    wr64(out + ext, o->authority);
    wr64(out + ext + 8, 1);
    wr64(out + ext + 0x10, o->app_version);
    wr64(out + ext + 0x18, o->fw_version);
    rebuilt_digest(elf, rg, m, rebuilt, out + ext + 0x20);
    wr64(out + ext + 0x40, 3);
    wr32(out + header_size + nseg * 0x50 + 0x30, 0x10000);
    if (ver_size) memcpy(out + ver_at, elf + ver_off, ver_size);
    free(st), free(rg), free(dig), free(dat);
    *out_n = total;
    return out;
}
