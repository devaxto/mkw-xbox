// C ports of recomp/module.py and recomp/layout.py. The seeds and the .eh_frame_hdr reader are adapted there from
// LAS Recomp tools/analyze.py and tools/gen.py @ da35b83 (MIT, Copyright (c) 2026 Peiikai).
#include "module.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

int module_load(Module *m, const char *name, const char *path, uint64_t base, char *err, size_t errlen) {
    memset(m, 0, sizeof *m);
    if (nso_load(&m->nso, path, err, errlen)) return -1;
    m->name = name;
    m->base = base;
    m->image = m->nso.image;
    m->lo = base + m->nso.text_off;
    m->hi = m->lo + m->nso.text_size;
    m->words = (const uint32_t *)(m->nso.image + m->nso.text_off);
    m->nwords = m->nso.text_size / 4;
    return 0;
}

void module_free(Module *m) { nso_free(&m->nso); }

// .eh_frame_hdr pointer encodings: value and size at off.
static int read_encoded(const uint8_t *img, uint64_t off, unsigned enc, uint64_t pc_base, int64_t *v) {
    unsigned fmt = enc & 0x0F, app = enc & 0x70;
    int size;
    const uint8_t *p = img + off;
    uint64_t u32 = p[0] | p[1] << 8 | p[2] << 16 | (uint64_t)p[3] << 24;
    uint64_t u64 = u32 | (uint64_t)(p[4] | p[5] << 8 | p[6] << 16 | (uint64_t)p[7] << 24) << 32;
    if (fmt == 0x0B) *v = (int32_t)u32, size = 4;              // sdata4
    else if (fmt == 0x03) *v = (int64_t)u32, size = 4;         // udata4
    else if (fmt == 0x0C || fmt == 0x04) *v = (int64_t)u64, size = 8;   // sdata8, udata8
    else return -1;
    if (app == 0x10) *v += (int64_t)off;           // pcrel
    else if (app == 0x30) *v += (int64_t)pc_base;  // datarel
    return size;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

long module_seeds(const Module *m, uint64_t **out) {
    const Nso *n = &m->nso;
    size_t cap = 1024, cnt = 0;
    uint64_t *v = malloc(cap * sizeof *v);
#define PUSH(x)                                         \
    do {                                                \
        if (cnt == cap) v = realloc(v, (cap *= 2) * sizeof *v); \
        v[cnt++] = (x);                                 \
    } while (0)
    uint64_t hdr = n->eh_start;
    if (hdr && hdr < n->size) {
        const uint8_t *img = m->image;
        unsigned ptr_enc = img[hdr + 1], cnt_enc = img[hdr + 2], tbl_enc = img[hdr + 3];
        uint64_t off = hdr + 4;
        int64_t val, count;
        int sz = read_encoded(img, off, ptr_enc, hdr, &val);
        if (sz < 0) return free(v), -1;
        off += sz;
        sz = read_encoded(img, off, cnt_enc, hdr, &count);
        if (sz < 0) return free(v), -1;
        off += sz;
        for (int64_t i = 0; i < count; i++) {
            int64_t loc, fde;
            sz = read_encoded(img, off, tbl_enc, hdr, &loc);
            if (sz < 0) return free(v), -1;
            off += sz;
            sz = read_encoded(img, off, tbl_enc, hdr, &fde);
            if (sz < 0) return free(v), -1;
            off += sz;
            PUSH(m->base + (uint64_t)loc);
        }
    }
    for (size_t i = 0; i < n->nsyms; i++)
        if (n->syms[i].shndx && (n->syms[i].info & 0xF) == 2) PUSH(m->base + n->syms[i].value);
    for (size_t i = 0; i < n->nrelocs; i++)
        if (n->relocs[i].type == R_AARCH64_RELATIVE) PUSH(m->base + (uint64_t)n->relocs[i].addend);
#undef PUSH
    qsort(v, cnt, sizeof *v, cmp_u64);
    size_t k = 0;
    for (size_t i = 0; i < cnt; i++)
        if ((k == 0 || v[i] != v[k - 1]) && module_in_text(m, v[i])) v[k++] = v[i];
    *out = v;
    return (long)k;
}

// ---- layout

#define GIB (1ull << 30)
#define KERNEL_SIZE (256ull << 20)
#define ALIGN 0x200000ull

static const Placement PLACEMENTS[] = {
    {"desktop", 0x7000000000ull, 0x7010000000ull, 0x7020000000ull, 0, 0},
    {"ps5-smoke", 160 * GIB, 160 * GIB + KERNEL_SIZE, 160 * GIB + 2 * KERNEL_SIZE, 16 * GIB, 32 * GIB},
    {"ps5-low36", 160 * GIB, 160 * GIB + KERNEL_SIZE, 160 * GIB + 2 * KERNEL_SIZE, 36 * GIB, 64 * GIB},
    {"ps5-high144", 160 * GIB, 160 * GIB + KERNEL_SIZE, 160 * GIB + 2 * KERNEL_SIZE, 144 * GIB, 64 * GIB},
};

const Placement *placement_find(const char *profile) {
    for (size_t i = 0; i < sizeof PLACEMENTS / sizeof *PLACEMENTS; i++)
        if (!strcmp(PLACEMENTS[i].name, profile)) return &PLACEMENTS[i];
    return NULL;
}

int layout_modules(const char *exefs, const Placement *p, ModuleSlot out[12], char *err, size_t errlen) {
    static const char *order[] = {"main", "subsdk0", "subsdk1", "subsdk2", "subsdk3", "subsdk4", "subsdk5",
                                  "subsdk6", "subsdk7", "subsdk8", "subsdk9", "sdk"};
    int cnt = 0;
    uint64_t base = p->module_base;
    for (int i = 0; i < 12; i++) {
        char path[4096];
        struct stat st;
        snprintf(path, sizeof path, "%s/%s", exefs, order[i]);
        if (stat(path, &st)) continue;
        Nso n;
        if (nso_load(&n, path, err, errlen)) return -1;
        snprintf(out[cnt].name, sizeof out[cnt].name, "%s", order[i]);
        out[cnt].base = base;
        out[cnt].size = n.size;
        nso_free(&n);
        if (cnt == 0 && i != 0) return snprintf(err, errlen, "modules must start with main"), -1;
        if (base + out[cnt].size > p->kernel_base) return snprintf(err, errlen, "%s reaches the kernel window", order[i]), -1;
        base = (base + out[cnt].size + ALIGN - 1) & ~(ALIGN - 1);
        cnt++;
    }
    return cnt;
}
