// NUP v1 packages for the console build: the reader of tools/ps5/nup_reader.py (a base package with its updates
// over it, files raw or zstd, each SHA-256 checked) and the flat writer of tools/ps5/nup_writer.py (spirv.nup: one
// base package, romfs/ = one folder of files stored raw, 16-byte aligned). Layout, all little-endian:
//   superblock 0x80: "NUP\1", u16 header size, u16 version 1, u64 TOC offset, u64 TOC size, TOC SHA-256,
//                    u64 blob offset, u64 file size, u32 package count, u32 flags, 16-byte UUID, 32 reserved
//   TOC: "TOC\1", u32 packages, u64 dirs, u64 files, u64 string offset, u64 string size, u64 0;
//        packages (0x40: u64 title, u32 root/exefs/romfs dirs, u32 version, u8 kind, u8 flags, ...),
//        dirs (0x18: u32 name offset, u32 name length, u32 first child, u32 child count, u64 0),
//        files (0x50: u32 name offset, u32 name length, u64 size, u64 extent offset, u64 extent size, SHA-256,
//               u8 codec, u8 flags, u16 0, 12 reserved),
//        children (u32: < dirs a directory, else dirs + file index), then the names.
#include "nup.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <zstd.h>

#include "../ps5link/sha256.h"
#include "../ps5link/zalloc.h"

#define NO_DIR 0xFFFFFFFFu

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)rd16(p) | (uint32_t)rd16(p + 2) << 16; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, (uint16_t)v), wr16(p + 2, (uint16_t)(v >> 16)); }
static void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)v), wr32(p + 4, (uint32_t)(v >> 32)); }

static int fail(char *err, size_t errn, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, errn, fmt, ap);
    va_end(ap);
    return -1;
}

// ---- reading ----

typedef struct {
    NupEntry *v;
    size_t n, cap;
    size_t *slot;   // open-addressing index by path (size: power of two), entry index + 1
    size_t nslot;
} Table;

static uint64_t hash_str(const char *s) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (; *s; s++) h = (h ^ (uint8_t)*s) * 0x100000001b3ull;
    return h;
}

static void table_grow(Table *t) {
    size_t ns = t->nslot ? t->nslot * 2 : 1024;
    size_t *s = zcalloc(ns, sizeof *s);
    for (size_t i = 0; i < t->n; i++) {
        size_t h = (size_t)hash_str(t->v[i].path) & (ns - 1);
        while (s[h]) h = (h + 1) & (ns - 1);
        s[h] = i + 1;
    }
    free(t->slot);
    t->slot = s, t->nslot = ns;
}

// A path seen again (an update's file) replaces the entry in place, as nup_reader.py's dict assignment does.
static void table_put(Table *t, NupEntry e) {
    if ((t->n + 1) * 2 > t->nslot) table_grow(t);
    size_t h = (size_t)hash_str(e.path) & (t->nslot - 1);
    while (t->slot[h]) {
        NupEntry *x = &t->v[t->slot[h] - 1];
        if (!strcmp(x->path, e.path)) {
            free(x->path);
            *x = e;
            return;
        }
        h = (h + 1) & (t->nslot - 1);
    }
    if (t->n == t->cap) t->v = realloc(t->v, sizeof *t->v * (t->cap = t->cap ? t->cap * 2 : 4096));
    t->v[t->n] = e;
    t->slot[h] = ++t->n;
}

typedef struct {
    const uint8_t *toc;
    size_t toc_size, ndirs, nfiles, nslots;
    const uint8_t *dirs, *files, *children, *strs;
    uint64_t str_size, blob, file_size;
} Toc;

static int collect(const Toc *c, uint32_t d, const char *prefix, Table *out, int depth, char *err, size_t errn) {
    if (depth > 128) return fail(err, errn, "directory depth limit exceeded");
    if (d >= c->ndirs) return fail(err, errn, "directory index %u out of range", d);
    const uint8_t *dr = c->dirs + (size_t)d * 0x18;
    uint32_t first = rd32(dr + 8), count = rd32(dr + 12);
    if (rd64(dr + 16) || (uint64_t)first + count > c->nslots) return fail(err, errn, "invalid directory child range");
    for (uint32_t s = first; s < first + count; s++) {
        uint32_t node = rd32(c->children + (size_t)s * 4);
        const uint8_t *rec = node < c->ndirs ? c->dirs + (size_t)node * 0x18 : c->files + (size_t)(node - c->ndirs) * 0x50;
        if (node >= c->ndirs && node - c->ndirs >= c->nfiles) return fail(err, errn, "file node %u out of range", node);
        uint32_t noff = rd32(rec), nlen = rd32(rec + 4);
        if ((uint64_t)noff + nlen > c->str_size) return fail(err, errn, "string out of pool bounds");
        size_t pl = strlen(prefix);
        char *rel = malloc(pl + nlen + 2);
        if (pl) memcpy(rel, prefix, pl), rel[pl] = '/';
        memcpy(rel + (pl ? pl + 1 : 0), c->strs + noff, nlen);
        rel[(pl ? pl + 1 : 0) + nlen] = 0;
        if (node < c->ndirs) {
            int r = collect(c, node, rel, out, depth + 1, err, errn);
            free(rel);
            if (r) return r;
            continue;
        }
        NupEntry e = {rel, rd64(rec + 8), rd64(rec + 16), rd64(rec + 24), {0}, rec[0x40]};
        memcpy(e.sha256, rec + 0x20, 32);
        if (e.codec > 1 || rec[0x41] || rd16(rec + 0x42)) {
            free(rel);
            return fail(err, errn, "unsupported file codec/flags");
        }
        if (e.size && (!e.extent || e.offset < c->blob || e.offset + e.extent > c->file_size || e.offset % 16)) {
            free(rel);
            return fail(err, errn, "invalid blob extent");
        }
        table_put(out, e);
    }
    return 0;
}

int nupk_open(Nup *n, const char *path, char *err, size_t errn) {
    memset(n, 0, sizeof *n);
    n->f = fopen(path, "rb");
    if (!n->f) return fail(err, errn, "cannot open %s", path);
    uint8_t sb[0x80];
    fseek(n->f, 0, SEEK_END);
    long long actual = ftell(n->f);
    fseek(n->f, 0, SEEK_SET);
    if (fread(sb, 1, sizeof sb, n->f) != sizeof sb || memcmp(sb, "NUP\x01", 4)) {
        nupk_close(n);
        return fail(err, errn, "%s: not a NUP package", path);
    }
    uint64_t toc_off = rd64(sb + 8), toc_size = rd64(sb + 16), blob = rd64(sb + 0x38), fsize = rd64(sb + 0x40);
    uint32_t pkgs = rd32(sb + 0x48);
    if (rd16(sb + 4) < 0x80 || toc_off != rd16(sb + 4) || fsize != (uint64_t)actual || toc_off + toc_size > blob ||
        blob > fsize || blob % 16 || !pkgs || rd32(sb + 0x4c) || toc_size < 48) {
        nupk_close(n);
        return fail(err, errn, "%s: invalid NUP superblock", path);
    }
    uint8_t *toc = malloc(toc_size);
    fseek(n->f, (long)toc_off, SEEK_SET);
    uint8_t dg[32];
    if (fread(toc, 1, toc_size, n->f) != toc_size || (pl_sha256(toc, toc_size, dg), memcmp(dg, sb + 24, 32)) ||
        memcmp(toc, "TOC\x01", 4) || rd32(toc + 4) != pkgs) {
        free(toc);
        nupk_close(n);
        return fail(err, errn, "%s: bad or corrupt table of contents", path);
    }
    Toc c = {toc, toc_size, rd64(toc + 8), rd64(toc + 16), 0, NULL, NULL, NULL, NULL, rd64(toc + 32), blob, fsize};
    uint64_t str_off = rd64(toc + 24);
    size_t pkg_end = 48 + (size_t)pkgs * 0x40, dir_end = pkg_end + c.ndirs * 0x18, file_end = dir_end + c.nfiles * 0x50;
    if (file_end > toc_size || str_off < file_end || str_off + c.str_size > toc_size) {
        free(toc);
        nupk_close(n);
        return fail(err, errn, "%s: table arrays out of bounds", path);
    }
    c.dirs = toc + pkg_end, c.files = toc + dir_end, c.children = toc + file_end, c.strs = toc + str_off;
    for (size_t i = 0; i < c.ndirs; i++) c.nslots += rd32(c.dirs + i * 0x18 + 12);
    if (file_end + c.nslots * 4 > str_off) {
        free(toc);
        nupk_close(n);
        return fail(err, errn, "%s: children overlap the names", path);
    }
    // the base package, then the updates by (version, index)
    int base = -1, nupd = 0, order[64];
    for (uint32_t i = 0; i < pkgs && i < 64; i++) {
        const uint8_t *p = toc + 48 + (size_t)i * 0x40;
        if (p[24] == 0) {
            if (base >= 0) {
                free(toc);
                nupk_close(n);
                return fail(err, errn, "%s: several base packages", path);
            }
            base = (int)i;
        } else if (p[24] == 1) {
            int k = nupd++;
            while (k > 0 && rd32(toc + 48 + (size_t)order[k - 1] * 0x40 + 20) > rd32(p + 20)) order[k] = order[k - 1], k--;
            order[k] = (int)i;
        }
    }
    // No base package, but an update that holds the whole game (a console dump's updates/917504, packed by nup as an
    // update): take the oldest update as the base, as tools/ps5/nup_reader.py does since 23/11/2026. find_game's build
    // id and RomFS file count still refuse a real update-only patch.
    if (base < 0 && nupd > 0) {
        base = order[0];
        for (int k = 1; k < nupd; k++) order[k - 1] = order[k];
        nupd--;
    }
    if (base < 0) {
        free(toc);
        nupk_close(n);
        return fail(err, errn, "%s: no base game package", path);
    }
    Table rt = {0}, et = {0};
    int r = 0;
    for (int k = -1; k < nupd && !r; k++) {
        const uint8_t *p = toc + 48 + (size_t)(k < 0 ? base : order[k]) * 0x40;
        if (rd32(p + 12) != NO_DIR) r = collect(&c, rd32(p + 12), "", &et, 0, err, errn);
        if (!r && rd32(p + 16) != NO_DIR) r = collect(&c, rd32(p + 16), "", &rt, 0, err, errn);
    }
    free(toc);
    free(rt.slot), free(et.slot);
    n->romfs = rt.v, n->nromfs = rt.n, n->exefs = et.v, n->nexefs = et.n;
    if (r) nupk_close(n);
    return r;
}

void nupk_close(Nup *n) {
    for (size_t i = 0; i < n->nromfs; i++) free(n->romfs[i].path);
    for (size_t i = 0; i < n->nexefs; i++) free(n->exefs[i].path);
    free(n->romfs), free(n->exefs);
    if (n->f) fclose(n->f);
    memset(n, 0, sizeof *n);
}

uint8_t *nupk_read(Nup *n, const NupEntry *e, size_t *len, char *err, size_t errn) {
    uint8_t *raw = malloc(e->size ? e->size : 1);
    if (e->size) {
        uint8_t *stored = e->codec ? malloc(e->extent) : raw;
        fseek(n->f, (long)e->offset, SEEK_SET);
        if (fread(stored, 1, e->extent, n->f) != e->extent) {
            if (stored != raw) free(stored);
            free(raw);
            return fail(err, errn, "truncated extent for %s", e->path), NULL;
        }
        if (e->codec) {
            size_t got = ZSTD_decompress(raw, e->size, stored, e->extent);
            free(stored);
            if (ZSTD_isError(got) || got != e->size) {
                free(raw);
                return fail(err, errn, "zstd decode failed for %s", e->path), NULL;
            }
        }
    }
    uint8_t dg[32];
    pl_sha256(raw, e->size, dg);
    if (memcmp(dg, e->sha256, 32)) {
        free(raw);
        return fail(err, errn, "SHA-256 mismatch for %s", e->path), NULL;
    }
    *len = e->size;
    return raw;
}

// ---- writing ----

#define MKW_TITLE_ID 0x0100152000022000ull   // informational: readers use the last package whatever its id

int nupk_write_flat(const char *out, const NupFile *files, size_t n, const uint8_t uuid[16], char *err, size_t errn) {
    // dirs: root "", exefs, romfs; root's children are exefs and romfs (slots 0-1), romfs's the files
    size_t ndirs = 3, nslots = 2 + n;
    // names: "exefs", "romfs", then each file name, one copy of each string
    size_t names_cap = 16;
    for (size_t i = 0; i < n; i++) names_cap += strlen(files[i].name);
    char *names = malloc(names_cap);
    size_t nlen = 0;
    uint32_t *noff = malloc(sizeof *noff * (n + 2));
    const char *fixed[2] = {"exefs", "romfs"};
    for (size_t i = 0; i < n + 2; i++) {
        const char *s = i < 2 ? fixed[i] : files[i - 2].name;
        size_t l = strlen(s);
        uint32_t at = UINT32_MAX;
        // nup_writer.py's name(): a string already in the pool is reused (file names are unique; "exefs"/"romfs"
        // could repeat as a file name)
        for (size_t k = 0; k < i && at == UINT32_MAX; k++) {
            const char *t = k < 2 ? fixed[k] : files[k - 2].name;
            if (!strcmp(s, t)) at = noff[k];
        }
        if (at == UINT32_MAX) {
            at = (uint32_t)nlen;
            memcpy(names + nlen, s, l);
            nlen += l;
        }
        noff[i] = at;
    }
    size_t toc_size = 48 + 0x40 + ndirs * 0x18 + n * 0x50 + 4 * nslots, str_off = toc_size;
    toc_size += nlen;
    size_t blob = (0x80 + toc_size + 15) & ~(size_t)15;
    uint64_t *off = zcalloc(n + 1, sizeof *off);
    size_t pos = blob;
    for (size_t i = 0; i < n; i++)
        if (files[i].len) off[i] = pos, pos += (files[i].len + 15) & ~(size_t)15;
    size_t file_size = pos;
    uint8_t *toc = zcalloc(1, toc_size);
    memcpy(toc, "TOC\x01", 4);
    wr32(toc + 4, 1), wr64(toc + 8, ndirs), wr64(toc + 16, n), wr64(toc + 24, str_off), wr64(toc + 32, nlen);
    uint8_t *p = toc + 48;
    wr64(p, MKW_TITLE_ID), wr32(p + 8, 0), wr32(p + 12, 1), wr32(p + 16, 2);   // root, exefs, romfs; version 0
    uint8_t *d = toc + 48 + 0x40;
    wr32(d + 8, 0), wr32(d + 12, 2);                                            // root: children 0-1
    wr32(d + 0x18, noff[0]), wr32(d + 0x18 + 4, 5);                            // exefs: no children (first 0)
    wr32(d + 0x30, noff[1]), wr32(d + 0x30 + 4, 5), wr32(d + 0x30 + 8, 2), wr32(d + 0x30 + 12, (uint32_t)n);
    uint8_t *fr = d + ndirs * 0x18;
    for (size_t i = 0; i < n; i++) {
        uint8_t *r = fr + i * 0x50;
        wr32(r, noff[i + 2]), wr32(r + 4, (uint32_t)strlen(files[i].name)), wr64(r + 8, files[i].len);
        wr64(r + 16, off[i]), wr64(r + 24, files[i].len);
        pl_sha256(files[i].data, files[i].len, r + 32);
    }
    uint8_t *ch = fr + n * 0x50;
    wr32(ch, 1), wr32(ch + 4, 2);   // exefs, romfs
    for (size_t i = 0; i < n; i++) wr32(ch + (2 + i) * 4, (uint32_t)(ndirs + i));
    memcpy(toc + str_off, names, nlen);
    uint8_t sb[0x80] = {0};
    memcpy(sb, "NUP\x01", 4);
    wr16(sb + 4, 0x80), wr16(sb + 6, 1), wr64(sb + 8, 0x80), wr64(sb + 16, toc_size);
    pl_sha256(toc, toc_size, sb + 24);
    wr64(sb + 0x38, blob), wr64(sb + 0x40, file_size), wr32(sb + 0x48, 1), wr32(sb + 0x4c, 0);
    memcpy(sb + 0x50, uuid, 16);
    int r = 0;
    FILE *f = fopen(out, "wb");
    if (!f) r = fail(err, errn, "cannot write %s", out);
    static const uint8_t zero[16];
    if (!r) {
        int ok = fwrite(sb, 1, sizeof sb, f) == sizeof sb && fwrite(toc, 1, toc_size, f) == toc_size &&
                 fwrite(zero, 1, blob - 0x80 - toc_size, f) == blob - 0x80 - toc_size;
        for (size_t i = 0; ok && i < n; i++) {
            if (!files[i].len) continue;
            size_t pad = ((files[i].len + 15) & ~(size_t)15) - files[i].len;
            ok = fwrite(files[i].data, 1, files[i].len, f) == files[i].len && fwrite(zero, 1, pad, f) == pad;
        }
        if (fclose(f) || !ok) r = fail(err, errn, "cannot write %s", out);
    }
    free(names), free(noff), free(off), free(toc);
    return r;
}
