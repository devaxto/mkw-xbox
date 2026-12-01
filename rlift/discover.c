// C port of discover(), estimate_sizes() and partition() in recomp/gen.py. Comments there say why each rule exists;
// these say only where the C differs in form.
#include "discover.h"

#include <stdlib.h>
#include <string.h>

// Bytes of C per instruction, by class (recomp/gen.py EST_*).
#define EST_INT 62
#define EST_SIMD 75
#define EST_SIMD_LDST 48
#define EST_FN 38
#define EST_BR_LABELS 10

static int64_t sext(uint64_t v, int n) { return (v & (1ull << (n - 1))) ? (int64_t)v - (int64_t)(1ull << n) : (int64_t)v; }

static int64_t imm21(uint32_t v) { return sext(((uint64_t)((v >> 5) & 0x7FFFF) << 2) | ((v >> 29) & 3), 21); }

typedef struct {
    int64_t *v;
    size_t n, cap;
} Vec;

static void push(Vec *a, int64_t x) {
    if (a->n == a->cap) {
        a->cap = a->cap ? a->cap * 2 : 1024;
        a->v = realloc(a->v, a->cap * sizeof *a->v);
    }
    a->v[a->n++] = x;
}

static int cmp64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

// Sorts and removes duplicates (numpy unique).
static void unique(Vec *a) {
    if (!a->n) return;
    qsort(a->v, a->n, sizeof *a->v, cmp64);
    size_t k = 1;
    for (size_t i = 1; i < a->n; i++)
        if (a->v[i] != a->v[k - 1]) a->v[k++] = a->v[i];
    a->n = k;
}

// First index i with v[i] > x (numpy searchsorted side='right').
static size_t upper(const int64_t *v, size_t n, int64_t x) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (v[mid] <= x) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

// First index i with v[i] >= x (numpy searchsorted side='left').
static size_t lower(const int64_t *v, size_t n, int64_t x) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (v[mid] < x) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

long discover(const Module *m, int64_t **starts_out, DiscoverStats *st) {
    const uint32_t *w = m->words;
    const int64_t n = (int64_t)m->nwords;
    const int64_t pc0 = (int64_t)m->lo;
    Vec starts = {0}, br_src = {0}, br_tgt = {0}, bl = {0}, mat = {0}, br = {0};

    uint64_t *seeds;
    long nseeds = module_seeds(m, &seeds);
    if (nseeds < 0) return -1;
    for (long i = 0; i < nseeds; i++) push(&starts, (int64_t)(seeds[i] - m->lo) >> 2);
    free(seeds);
    memset(st, 0, sizeof *st);
    st->seeds = nseeds;

    for (int64_t i = 0; i < n; i++) {
        uint32_t x = w[i];
        int64_t t;
        if ((x & 0x7C000000) == 0x14000000) {   // B, BL: imm26
            t = i + sext(x & 0x03FFFFFF, 26);
            if (x >> 31) {
                if (t >= 0 && t < n) push(&bl, t);
            } else if (t >= 0 && t < n) {
                push(&br_src, i), push(&br_tgt, t);
            }
            continue;
        }
        int nb = 0;
        if ((x & 0xFE000010) == 0x54000000 || (x & 0x7E000000) == 0x34000000) nb = 19;   // B.cond, CBZ/CBNZ
        else if ((x & 0x7E000000) == 0x36000000) nb = 14;                                // TBZ/TBNZ
        if (nb) {
            t = i + sext((x >> 5) & ((1u << nb) - 1), nb);
            if (t >= 0 && t < n) push(&br_src, i), push(&br_tgt, t);
        }
        if ((x & 0xFFFFFC1F) == 0xD61F0000) push(&br, i);   // BR Xn (sorted by construction)
    }

    // ADR targets, minus jump-table anchors (a `br` within 16 instructions, or an ADD (shifted/extended register)
    // with it as the base in the next 4).
    for (int64_t i = 0; i < n; i++) {
        uint32_t x = w[i];
        if ((x & 0x9F000000) != 0x10000000) continue;
        size_t nx = lower(br.v, br.n, i);
        int near = nx < br.n && br.v[nx] - i <= 16;
        uint32_t rd = x & 31;
        for (int k = 1; k <= 4 && !near; k++) {
            uint32_t y = w[i + k < n ? i + k : n - 1];
            near = (((y & 0xFF200000) == 0x8B000000) || ((y & 0xFFE00000) == 0x8B200000)) && ((y >> 5) & 31) == rd;
        }
        if (near) continue;
        int64_t a = pc0 + i * 4 + imm21(x);
        if (a >= (int64_t)m->lo && a < (int64_t)m->hi && a % 4 == 0) push(&mat, (a - pc0) >> 2);
    }
    // ADRP + ADD (immediate, 64-bit, unshifted) of the same register within 8 instructions; an instruction in
    // between that writes the register (data processing or a load, not another ADRP) ends the search.
    for (int64_t i = 0; i < n; i++) {
        uint32_t x = w[i];
        if ((x & 0xFFC00000) != 0x91000000) continue;
        uint32_t rn = (x >> 5) & 31;
        for (int k = 1; k <= 8; k++) {
            int64_t p = i - k;
            if (p < 0) break;
            uint32_t y = w[p];
            if ((y & 31) != rn) continue;
            if ((y & 0x9F000000) == 0x90000000) {
                int64_t page = ((pc0 + p * 4) & ~(int64_t)0xFFF) + imm21(y) * 4096;
                int64_t a = page + ((x >> 10) & 0xFFF);
                if (a >= (int64_t)m->lo && a < (int64_t)m->hi && a % 4 == 0) push(&mat, (a - pc0) >> 2);
                break;
            }
            int dp = (y & 0x1C000000) == 0x10000000 || (y & 0x0E000000) == 0x0A000000;
            int load = (y & 0x0A000000) == 0x08000000 && ((y >> 22) & 1);
            if (dp || load) break;   // clobbered
        }
    }

    Vec ublt = {0}, umat = {0};
    for (size_t i = 0; i < bl.n; i++) push(&ublt, bl.v[i]), push(&starts, bl.v[i]);
    for (size_t i = 0; i < mat.n; i++) push(&umat, mat.v[i]), push(&starts, mat.v[i]);
    unique(&ublt);
    unique(&umat);
    unique(&starts);
    st->bl_targets = (long)ublt.n;
    st->materialised_targets = (long)umat.n;
    st->initial_starts = (long)starts.n;
    free(ublt.v), free(umat.v), free(bl.v), free(mat.v), free(br.v);

    // Fixpoint: a branch leaving its function's [start, next start) starts a function at its target.
    Vec add = {0};
    for (;;) {
        st->rounds++;
        add.n = 0;
        for (size_t j = 0; j < br_src.n; j++) {
            size_t f = upper(starts.v, starts.n, br_src.v[j]);
            if (f == 0) continue;
            f--;
            int64_t lo = starts.v[f], hi = f + 1 < starts.n ? starts.v[f + 1] : n, t = br_tgt.v[j];
            if (t < lo || t >= hi) {
                size_t k = lower(starts.v, starts.n, t);
                if (k == starts.n || starts.v[k] != t) push(&add, t);
            }
        }
        if (!add.n) break;
        for (size_t j = 0; j < add.n; j++) push(&starts, add.v[j]);
        unique(&starts);
    }
    free(add.v), free(br_src.v), free(br_tgt.v);
    st->functions = (long)starts.n;
    *starts_out = starts.v;
    return (long)starts.n;
}

void estimate_sizes(const Module *m, const int64_t *starts, long nstarts, int64_t **sizes) {
    const uint32_t *w = m->words;
    size_t n = m->nwords;
    int64_t *csum = malloc((n + 1) * sizeof *csum), *bsum = malloc((n + 1) * sizeof *bsum);
    csum[0] = bsum[0] = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t x = w[i];
        int64_t cost = EST_INT;
        if ((x & 0x0E000000) == 0x0E000000) cost = EST_SIMD;
        if ((x & 0x0A000000) == 0x08000000 && ((x >> 26) & 1)) cost = EST_SIMD_LDST;
        csum[i + 1] = csum[i] + cost;
        bsum[i + 1] = bsum[i] + ((x & 0xFFFFFC1F) == 0xD61F0000);
    }
    int64_t *s = malloc((nstarts ? nstarts : 1) * sizeof *s);
    for (long i = 0; i < nstarts; i++) {
        int64_t a = starts[i], e = i + 1 < nstarts ? starts[i + 1] : (int64_t)n;
        s[i] = csum[e] - csum[a] + EST_FN;
        if (bsum[e] - bsum[a] > 0) s[i] += (e - a) * EST_BR_LABELS;
    }
    free(csum), free(bsum);
    *sizes = s;
}

long partition(const int64_t *est, long n, long max_fns, int64_t max_bytes, int64_t big_fn, Chunk **out) {
    Chunk *c = malloc((size_t)(2 * n + 2) * sizeof *c);
    long k = 0, i0 = 0;
    int64_t size = 0;
    for (long i = 0; i < n; i++) {
        int64_t s = est[i];
        if (s > big_fn) {
            if (i > i0) c[k++] = (Chunk){i0, i};
            c[k++] = (Chunk){i, i + 1};
            i0 = i + 1, size = 0;
            continue;
        }
        if (i > i0 && (i - i0 >= max_fns || size + s > max_bytes)) {
            c[k++] = (Chunk){i0, i};
            i0 = i, size = 0;
        }
        size += s;
    }
    if (n > i0) c[k++] = (Chunk){i0, n};
    *out = c;
    return k;
}
