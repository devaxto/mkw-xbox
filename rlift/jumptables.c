// C port of recomp/jumptables.py. The Python is the reference: comments there say why each rule exists; comments here
// say only where the C has to work to keep Python's semantics:
// - Expressions are tuples there. Here every node is created where the Python creates a tuple and reused where it
//   returns an existing one, because _facts renames a register whose slot holds a different object (`is_not`) even
//   when the value is equal. Equality is a separate deep compare (ex_eq), as tuple == is.
// - Flags records ('sub'/'add', sz, a, b), ('logic', sz, r), ('ccmp', ...) are expression nodes too: a 'sub' record
//   equals a 'sub' expression in Python, and _indices/_domain walk into records held by a csel.
// - Orders the Python depends on are kept: dict insertion orders, predecessor lists, stable sorts, combinations and
//   products, domain value orders. Sets of target addresses are sorted arrays (only their contents matter there).
// - _Unknown is a return code, _Exhausted (the MAX_STEPS budget) a longjmp out of the function's resolution.
#include "jumptables.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_BLOCK 64
#define MAX_DEPTH 4
#define MAX_PATHS 32
#define MAX_COUNT 4096
#define MAX_CANDS 8
#define MAX_SET 8
#define MAX_STEPS (1 << 19)
#define MAX_ROUNDS 8

#define M32 0xFFFFFFFFull
#define M64 0xFFFFFFFFFFFFFFFFull
enum { HS = 2, LO_ = 3, HI = 8, LS = 9 };

static uint64_t mask(int sz) { return sz == 32 ? M32 : M64; }
static int bits(uint32_t w, int lo, int n) { return (int)((w >> lo) & ((1u << n) - 1)); }
static int64_t sext(uint64_t v, int n) {
    if (n >= 64) return (int64_t)v;
    v &= (1ull << n) - 1;
    return (v >> (n - 1)) & 1 ? (int64_t)(v - (1ull << n)) : (int64_t)v;
}

// ---------------------------------------------------------------- arena

typedef struct Blk {
    struct Blk *next;
    size_t used, cap;
    char data[];
} Blk;

typedef struct {
    Blk *head;
} Arena;

static void *aalloc(Arena *a, size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (!a->head || a->head->used + n > a->head->cap) {
        size_t cap = n > (1 << 20) ? n : (1 << 20);
        Blk *b = malloc(sizeof *b + cap);
        if (!b) abort();
        b->next = a->head, b->used = 0, b->cap = cap;
        a->head = b;
    }
    void *p = a->head->data + a->head->used;
    a->head->used += n;
    return p;
}

static void afree(Arena *a) {
    while (a->head) {
        Blk *n = a->head->next;
        free(a->head);
        a->head = n;
    }
}

// ---------------------------------------------------------------- expressions

enum {
    K_C, K_R, K_U, K_V, K_VW, K_LO, K_ZX, K_SX,
    K_ADD, K_SUB, K_AND, K_ORR, K_EOR, K_BIC, K_ORN, K_EON,   // (sz, a, b)
    K_LSL, K_LSR, K_ASR, K_ROR,                               // (sz, a, n)
    K_BFM, K_BFI, K_XT, K_LD, K_ONEOF, K_CSEL, K_LOGIC, K_CCMP
};

// Fields in the Python tuple's order:
//   C v | R i0=r | U i0=id | V/VW i0=a i1=r | LO/ZX/SX x0
//   binop i0=sz x0=a x1=b | shift i0=sz x0=a i1=n | BFM i0=sz i1=signed i2=immr i3=imms x0
//   BFI i0=sz i1=immr i2=imms x0=dst x1=src | XT i0=b i1=signed i2=sz x0 | LD i0=size i1=signed i2=sz i3=epoch x0=addr
//   ONEOF i0=r vals | CSEL i0=sz i1=cond x0=x x1=y x2=sel | LOGIC i0=sz x0 | CCMP i0=sz i1=add i2=cond i3=imm x0 x1 x2=prev
typedef struct Ex Ex;
struct Ex {
    int k;
    uint64_t v;
    int64_t i[4];
    Ex *x[3];
    const uint64_t *vals;
    int nvals;
    uint64_t h;
};

typedef struct J J;
static Ex *ex_new(J *j, int k, uint64_t v, int64_t i0, int64_t i1, int64_t i2, int64_t i3, Ex *x0, Ex *x1, Ex *x2);

static uint64_t mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h;
}

static int ex_eq(const Ex *a, const Ex *b) {
    if (a == b) return 1;
    if (!a || !b) return 0;
    if (a->h != b->h || a->k != b->k || a->v != b->v || a->nvals != b->nvals) return 0;
    for (int n = 0; n < 4; n++)
        if (a->i[n] != b->i[n]) return 0;
    for (int n = 0; n < a->nvals; n++)
        if (a->vals[n] != b->vals[n]) return 0;
    for (int n = 0; n < 3; n++)
        if (!ex_eq(a->x[n], b->x[n])) return 0;
    return 1;
}

static int is_bin(int k) { return k >= K_ADD && k <= K_EON; }
static int is_sh(int k) { return k >= K_LSL && k <= K_ROR; }

// ---------------------------------------------------------------- resolution context

typedef struct {
    uint64_t *v;
    int n;
} USet;   // sorted, unique

struct JtModule {
    const Module *m;
    uint64_t *dst, *src;   // direct branches sorted by target (stable)
    size_t nbr;
    // landing pads: sorted pad addresses, each with its ranges (in file order)
    uint64_t *pad;
    int npad;
    int *pad_off;          // npad + 1
    uint64_t (*ranges)[2];
};

struct J {
    JtModule *jm;
    const Module *m;
    Arena ar;
    long budget;
    jmp_buf exhausted;
};

static Ex *ex_new(J *j, int k, uint64_t v, int64_t i0, int64_t i1, int64_t i2, int64_t i3, Ex *x0, Ex *x1, Ex *x2) {
    Ex *e = aalloc(&j->ar, sizeof *e);
    e->k = k, e->v = v;
    e->i[0] = i0, e->i[1] = i1, e->i[2] = i2, e->i[3] = i3;
    e->x[0] = x0, e->x[1] = x1, e->x[2] = x2;
    e->vals = NULL, e->nvals = 0;
    uint64_t h = mix(mix((uint64_t)k * 0x100000001b3ull, v), (uint64_t)i0);
    h = mix(mix(mix(h, (uint64_t)i1), (uint64_t)i2), (uint64_t)i3);
    for (int n = 0; n < 3; n++) h = mix(h, e->x[n] ? e->x[n]->h : 0x51ull);
    e->h = h;
    return e;
}

static Ex *ex_oneof(J *j, int r, const uint64_t *vals, int n) {
    Ex *e = ex_new(j, K_ONEOF, 0, r, 0, 0, 0, NULL, NULL, NULL);
    uint64_t *c = aalloc(&j->ar, sizeof *c * (size_t)(n ? n : 1));
    memcpy(c, vals, sizeof *c * (size_t)n);
    e->vals = c, e->nvals = n;
    uint64_t h = e->h;
    for (int i = 0; i < n; i++) h = mix(h, vals[i]);
    e->h = mix(h, (uint64_t)n);
    return e;
}

static void spend(J *j, long n) {
    j->budget -= n;
    if (j->budget < 0) longjmp(j->exhausted, 1);
}

// ---------------------------------------------------------------- expression builders (jumptables.py top section)

#define NEW(k, ...) ex_new(j, k, __VA_ARGS__)

static Ex *Cv(J *j, uint64_t v, int sz) { return ex_new(j, K_C, v & mask(sz), 0, 0, 0, 0, NULL, NULL, NULL); }
static Ex *C64(J *j, uint64_t v) { return Cv(j, v, 64); }

static Ex *lo(J *j, Ex *e) {
    if (e->k == K_C) return ex_new(j, K_C, e->v & M32, 0, 0, 0, 0, NULL, NULL, NULL);
    if (e->k == K_ZX || e->k == K_SX) return e->x[0];
    if (e->k == K_ONEOF && e->vals[e->nvals - 1] <= M32) return e;   // max(e[2]) <= M32 (vals sorted)
    return NEW(K_LO, 0, 0, 0, 0, 0, e, NULL, NULL);
}

static Ex *zx(J *j, Ex *e) { return (e->k == K_C || e->k == K_ONEOF) ? e : NEW(K_ZX, 0, 0, 0, 0, 0, e, NULL, NULL); }

static Ex *sx(J *j, Ex *e) {
    return e->k == K_C ? C64(j, (uint64_t)sext(e->v, 32)) : NEW(K_SX, 0, 0, 0, 0, 0, e, NULL, NULL);
}

static uint64_t bin_val(int k, uint64_t a, uint64_t b, int sz) {
    switch (k) {
    case K_ADD: return (a + b) & mask(sz);
    case K_SUB: return (a - b) & mask(sz);
    case K_AND: return a & b;
    case K_ORR: return a | b;
    case K_EOR: return a ^ b;
    case K_BIC: return a & ~b & mask(sz);
    case K_ORN: return (a | ~b) & mask(sz);
    default: return (a ^ ~b) & mask(sz);   // K_EON
    }
}

static uint64_t sh_val(int k, uint64_t a, int n, int sz) {
    switch (k) {
    case K_LSL: return (a << n) & mask(sz);
    case K_LSR: return a >> n;
    case K_ASR: return (uint64_t)(sext(a, sz) >> n) & mask(sz);
    default: return ((a >> n) | (a << (sz - n))) & mask(sz);   // K_ROR, n in 1..sz-1
    }
}

static Ex *binop(J *j, int op, int sz, Ex *a, Ex *b) {
    if (a->k == K_C && b->k == K_C) return Cv(j, bin_val(op, a->v, b->v, sz), sz);
    if ((op == K_ADD || op == K_ORR || op == K_EOR) && a->k == K_C && a->v == 0) return b;
    if ((op == K_ADD || op == K_SUB || op == K_ORR || op == K_EOR) && b->k == K_C && b->v == 0) return a;
    if (op == K_AND && b->k == K_C && sz == 64 && b->v <= M32)
        return b->v != M32 ? zx(j, binop(j, K_AND, 32, lo(j, a), b)) : zx(j, lo(j, a));
    if (op == K_AND && b->k == K_C && b->v == mask(sz)) return a;
    return NEW(op, 0, sz, 0, 0, 0, a, b, NULL);
}

static Ex *shift(J *j, int op, int sz, Ex *a, int n) {
    n %= sz;
    if (n == 0) return a;
    if (a->k == K_C) return Cv(j, sh_val(op, a->v, n, sz), sz);
    return NEW(op, 0, sz, n, 0, 0, a, NULL, NULL);
}

static uint64_t ones(int n) { return n >= 64 ? M64 : (1ull << n) - 1; }

static uint64_t bfm_val(int sz, int sgn, int immr, int imms, uint64_t v) {
    uint64_t m = mask(sz);
    if (imms >= immr) {
        int w = imms - immr + 1;
        uint64_t f = (v >> immr) & ones(w);
        return (sgn ? (uint64_t)sext(f, w) : f) & m;
    }
    uint64_t f = v & ones(imms + 1);
    if (sgn) f = (uint64_t)sext(f, imms + 1);
    return (f << (sz - immr)) & m;
}

// lifter.py decode_bit_masks (immediate=False); a reserved encoding would make the Python raise out of the generator.
static void decode_bit_masks(int N, int imms, int immr, int size, uint64_t *wmask, uint64_t *tmask) {
    int x = (N << 6) | (~imms & 0x3F), length = 0;
    while (x >> (length + 1)) length++;
    if (x == 0 || length < 1) {
        fprintf(stderr, "jumptables: reserved bitmask (the Python would raise lifter.Unsupported here)\n");
        abort();
    }
    int levels = (int)ones(length), S = imms & levels, R = immr & levels;
    int esize = 1 << length, d = ((S - R) & 0x3F) & levels;
    uint64_t welem = ones(S + 1), telem = ones(d + 1);
    int r = R % esize;
    uint64_t rot = r ? ((welem >> r) | (welem << (esize - r))) & ones(esize) : welem;
    uint64_t wm = 0, tm = 0;
    for (int i = 0; i < size; i += esize) wm |= rot << i, tm |= telem << i;
    *wmask = wm, *tmask = tm;
}

static uint64_t bfi_val(int sz, int immr, int imms, uint64_t d, uint64_t v) {
    uint64_t wmask, tmask, m = mask(sz);
    decode_bit_masks(sz == 64 ? 1 : 0, imms, immr, sz, &wmask, &tmask);
    uint64_t r = immr ? sh_val(K_ROR, v, immr, sz) : v;
    uint64_t bot = (d & ~wmask & m) | (r & wmask);
    return (d & ~tmask & m) | (bot & tmask);
}

static Ex *bfm(J *j, int sz, int sgn, int immr, int imms, Ex *x) {
    if (!sgn && immr == 0 && imms == 31 && sz == 64) return zx(j, lo(j, x));
    if (sgn && immr == 0 && imms == 31 && sz == 64) return sx(j, lo(j, x));
    if (imms == sz - 1) return shift(j, sgn ? K_ASR : K_LSR, sz, x, immr);
    if (!sgn && imms + 1 == immr) return shift(j, K_LSL, sz, x, sz - immr);
    if (!sgn && immr == 0) return binop(j, K_AND, sz, x, C64(j, ones(imms + 1)));
    if (!sgn && sz == 64 && immr <= imms && imms < 32) return zx(j, bfm(j, 32, 0, immr, imms, lo(j, x)));
    Ex *e = NEW(K_BFM, 0, sz, sgn, immr, imms, x, NULL, NULL);
    return x->k == K_C ? Cv(j, bfm_val(sz, sgn, immr, imms, x->v), sz) : e;
}

static Ex *bfi(J *j, int sz, int immr, int imms, Ex *dst, Ex *src) {
    if (dst->k == K_C && src->k == K_C) return Cv(j, bfi_val(sz, immr, imms, dst->v, src->v), sz);
    return NEW(K_BFI, 0, sz, immr, imms, 0, dst, src, NULL);
}

static Ex *extend(J *j, Ex *e, int option, int sz) {
    if (option == 3 || option == 7) return sz == 64 ? e : lo(j, e);
    if (option == 2) return sz == 64 ? zx(j, lo(j, e)) : lo(j, e);
    if (option == 6) return sz == 64 ? sx(j, lo(j, e)) : lo(j, e);
    int b = (option & 3) == 0 ? 8 : 16, sgn = option >= 4;
    Ex *v = lo(j, e);
    if (v->k == K_C) {
        uint64_t x = v->v & ones(b);
        return Cv(j, sgn ? (uint64_t)sext(x, b) : x, sz);
    }
    return NEW(K_XT, 0, b, sgn, sz, 0, v, NULL, NULL);
}

// ---------------------------------------------------------------- symbolic state

typedef struct {
    Ex *base;
    unsigned __int128 off;
    int size;
    Ex *val;
} Mem;

enum { CD_FLAGS, CD_ZERO, CD_BIT };
typedef struct {
    int t, cond, holds, sz, bit;
    Ex *f, *x;
} Cond;

typedef struct {
    Ex *regs[32];
    Ex *flags;
    int64_t epoch;
    Mem *mem;
    int nmem, capmem;
    Cond *conds;
    int nconds, capconds;
    int64_t fresh;
} St;

static void st_init(J *j, St *s) {
    memset(s, 0, sizeof *s);
    for (int r = 0; r < 32; r++) s->regs[r] = NEW(K_R, 0, r, 0, 0, 0, NULL, NULL, NULL);
}

static void st_free(St *s) { free(s->mem), free(s->conds); }

static Ex *unknown(J *j, St *s) { return NEW(K_U, 0, ++s->fresh, 0, 0, 0, NULL, NULL, NULL); }

static Ex *st_get(J *j, St *s, int r, int sz, int sp) {
    if (r == 31 && !sp) return C64(j, 0);
    Ex *e = s->regs[r];
    return sz == 64 ? e : lo(j, e);
}

static void st_set(J *j, St *s, int r, int sz, Ex *e, int sp) {
    if (r == 31 && !sp) return;
    s->regs[r] = sz == 64 ? e : zx(j, e);
}

static void st_kill(J *j, St *s, int r, int sz, int sp) {
    if (r != 31 || sp) s->regs[r] = sz == 64 ? unknown(j, s) : NEW(K_ZX, 0, 0, 0, 0, 0, unknown(j, s), NULL, NULL);
}

static void clobber(St *s) {
    s->epoch++;
    s->nmem = 0;
}

static void kill_all(J *j, St *s) {
    for (int r = 0; r < 32; r++) s->regs[r] = unknown(j, s);
    s->flags = NULL;
    clobber(s);
}

static void st_call(J *j, St *s) {
    for (int r = 0; r < 19; r++) s->regs[r] = unknown(j, s);
    s->regs[30] = unknown(j, s);
    s->flags = NULL;
    clobber(s);
}

static void split(J *j, Ex *addr, Ex **base, unsigned __int128 *off) {
    if (addr->k == K_ADD && addr->x[1]->k == K_C) *base = addr->x[0], *off = addr->x[1]->v;
    else if (addr->k == K_C) *base = C64(j, 0), *off = addr->v;
    else *base = addr, *off = 0;
}

static void st_store(J *j, St *s, Ex *addr, int size, Ex *value) {
    Ex *base;
    unsigned __int128 off;
    split(j, addr, &base, &off);
    s->epoch++;
    int k = 0;
    for (int i = 0; i < s->nmem; i++) {
        Mem *m = &s->mem[i];
        if (ex_eq(m->base, base) && (m->off + (unsigned)m->size <= off || off + (unsigned)size <= m->off)) s->mem[k++] = *m;
    }
    s->nmem = k;
    if (s->nmem == s->capmem) s->mem = realloc(s->mem, sizeof *s->mem * (size_t)(s->capmem = s->capmem ? s->capmem * 2 : 8));
    s->mem[s->nmem++] = (Mem){base, off, size, value};
}

static Ex *st_load(J *j, St *s, int size, int sgn, int sz, Ex *addr) {
    Ex *base;
    unsigned __int128 off;
    split(j, addr, &base, &off);
    for (int i = 0; i < s->nmem; i++) {
        Mem *m = &s->mem[i];
        if (ex_eq(m->base, base) && m->off == off && m->size == size) {
            Ex *v = m->val;
            if (size == 8) return v;
            if (size == 4) return sgn && sz == 64 ? sx(j, v) : v;
            if (sgn && v->k == K_C) return Cv(j, (uint64_t)sext(v->v & ones(8 * size), 8 * size), sz);
            if (sgn) return NEW(K_XT, 0, 8 * size, 1, sz, 0, v, NULL, NULL);
            return binop(j, K_AND, 32, v, C64(j, ones(8 * size)));
        }
    }
    return NEW(K_LD, 0, size, sgn, sz, s->epoch, addr, NULL, NULL);
}

static void add_cond(St *s, Cond c) {
    if (s->nconds == s->capconds)
        s->conds = realloc(s->conds, sizeof *s->conds * (size_t)(s->capconds = s->capconds ? s->capconds * 2 : 8));
    s->conds[s->nconds++] = c;
}

// ---------------------------------------------------------------- instruction effects

// _addr_imm: base, address and new base (or NULL); returns 0 if the form is not handled (None).
static int addr_imm(J *j, St *s, uint32_t w, int scale, Ex **base, Ex **addr, Ex **nw) {
    int rn = bits(w, 5, 5);
    *base = st_get(j, s, rn, 64, 1);
    *nw = NULL;
    if (bits(w, 24, 1)) {
        *addr = binop(j, K_ADD, 64, *base, C64(j, (uint64_t)bits(w, 10, 12) << scale));
        return 1;
    }
    if (bits(w, 21, 1)) {
        if (bits(w, 10, 2) != 2) return 0;
        Ex *off = extend(j, st_get(j, s, bits(w, 16, 5), 64, 0), bits(w, 13, 3), 64);
        if (bits(w, 12, 1)) off = shift(j, K_LSL, 64, off, scale);
        *addr = binop(j, K_ADD, 64, *base, off);
        return 1;
    }
    int64_t imm = sext((uint64_t)bits(w, 12, 9), 9);
    int mode = bits(w, 10, 2);
    Ex *n = binop(j, K_ADD, 64, *base, C64(j, (uint64_t)imm));
    if (mode == 1) *addr = *base, *nw = n;
    else if (mode == 3) *addr = n, *nw = n;
    else *addr = n;
    return 1;
}

static void ldst(J *j, St *s, uint32_t w, uint64_t pc) {
    int rt = bits(w, 0, 5), rn = bits(w, 5, 5);
    if ((w & 0x3B000000) == 0x18000000) {   // load literal
        int opc = bits(w, 30, 2), v = bits(w, 26, 1);
        if (!v && opc != 3) {
            Ex *a = C64(j, pc + (uint64_t)(sext((uint64_t)bits(w, 5, 19), 19) * 4));
            st_set(j, s, rt, 64, opc ? st_load(j, s, opc == 1 ? 8 : 4, opc == 2, 64, a) : zx(j, st_load(j, s, 4, 0, 32, a)), 0);
        }
        return;
    }
    if ((w & 0x3A000000) == 0x28000000) {   // pair
        int mode = bits(w, 23, 2), load = bits(w, 22, 1), v = bits(w, 26, 1), opc = bits(w, 30, 2);
        int scale = 2 + (!v ? bits(w, 31, 1) : opc);
        Ex *base = st_get(j, s, rn, 64, 1);
        Ex *nw = binop(j, K_ADD, 64, base, C64(j, (uint64_t)(sext((uint64_t)bits(w, 15, 7), 7) * (1 << scale))));
        Ex *addr = mode == 1 ? base : nw;
        int rt2 = bits(w, 10, 5);
        if (load && !v) {
            int sz = opc ? 64 : 32;
            st_kill(j, s, rt, sz, 0);
            st_kill(j, s, rt2, sz, 0);
        } else if (!load && !v && opc != 1) {
            int n = 1 << scale;
            Ex *a = st_get(j, s, rt, 8 * n, 0), *b = st_get(j, s, rt2, 8 * n, 0);
            st_store(j, s, addr, n, a);
            st_store(j, s, binop(j, K_ADD, 64, addr, C64(j, (uint64_t)n)), n, b);
        } else if (!load) {
            clobber(s);
        }
        if (mode == 1 || mode == 3) st_set(j, s, rn, 64, nw, 1);
        return;
    }
    uint32_t m = w & 0x3B200C00;
    if (m == 0x38000000 || m == 0x38000400 || m == 0x38000C00 || m == 0x38200800 || (w & 0x3B000000) == 0x39000000) {
        int size = bits(w, 30, 2), v = bits(w, 26, 1), opc = bits(w, 22, 2);
        Ex *base, *addr, *nw;
        if (v) {
            int scale = size | (bits(w, 23, 1) << 2);
            if (!addr_imm(j, s, w, scale, &base, &addr, &nw)) {
                kill_all(j, s);
                return;
            }
            if (!(opc & 1)) clobber(s);
            if (nw) st_set(j, s, rn, 64, nw, 1);
            return;
        }
        if (!addr_imm(j, s, w, size, &base, &addr, &nw)) {
            kill_all(j, s);
            return;
        }
        if (opc == 0) {
            st_store(j, s, addr, 1 << size, st_get(j, s, rt, size == 3 ? 64 : 32, 0));
        } else if (opc == 1) {
            st_set(j, s, rt, 64, size < 3 ? zx(j, st_load(j, s, 1 << size, 0, 32, addr)) : st_load(j, s, 8, 0, 64, addr), 0);
        } else if (size == 3) {
            // prfm
        } else if (opc == 2) {
            st_set(j, s, rt, 64, st_load(j, s, 1 << size, 1, 64, addr), 0);
        } else if (size < 2) {
            st_set(j, s, rt, 32, st_load(j, s, 1 << size, 1, 32, addr), 0);
        } else {
            kill_all(j, s);
            return;
        }
        if (nw) st_set(j, s, rn, 64, nw, 1);
        return;
    }
    if ((w & 0xBE000000) == 0x0C000000) {   // SIMD structures
        if (!bits(w, 22, 1)) clobber(s);
        if (bits(w, 23, 1)) st_kill(j, s, rn, 64, 1);
        return;
    }
    int sz = bits(w, 30, 2) == 3 ? 64 : 32;
    if ((w & 0x3F000000) == 0x08000000) {   // exclusives, acquire/release
        st_kill(j, s, rt, sz, 0);
        st_kill(j, s, bits(w, 16, 5), 32, 0);
        st_kill(j, s, bits(w, 10, 5), sz, 0);
        clobber(s);
        return;
    }
    if ((w & 0x3B200C00) == 0x38200000) {   // LSE atomics
        st_kill(j, s, rt, sz, 0);
        clobber(s);
        return;
    }
    kill_all(j, s);
}

static void dp_imm(J *j, St *s, uint32_t w, uint64_t pc) {
    int sf = bits(w, 31, 1), rd = bits(w, 0, 5), rn = bits(w, 5, 5), sz = sf ? 64 : 32, op = bits(w, 23, 3);
    if (op == 0 || op == 1) {
        int64_t imm = sext(((uint64_t)bits(w, 5, 19) << 2) | (uint64_t)bits(w, 29, 2), 21);
        st_set(j, s, rd, 64, C64(j, sf ? (pc & ~0xFFFull) + (uint64_t)(imm * 4096) : pc + (uint64_t)imm), 0);
    } else if (op == 2) {
        int opc = bits(w, 30, 1), S = bits(w, 29, 1);
        Ex *imm = Cv(j, (uint64_t)bits(w, 10, 12) << (bits(w, 22, 1) ? 12 : 0), sz);
        Ex *a = st_get(j, s, rn, sz, 1);
        Ex *r = binop(j, opc ? K_SUB : K_ADD, sz, a, imm);
        if (S) s->flags = NEW(opc ? K_SUB : K_ADD, 0, sz, 0, 0, 0, a, imm, NULL);
        st_set(j, s, rd, sz, r, !S);
    } else if (op == 4) {
        int opc = bits(w, 29, 2), n = bits(w, 22, 1);
        if (!sf && n) {
            kill_all(j, s);
            return;
        }
        // decode_bit_masks with immediate=True: also reserved when imms covers every level
        int x = (n << 6) | (~bits(w, 10, 6) & 0x3F), length = 0;
        while (x >> (length + 1)) length++;
        if (x && length >= 1 && (bits(w, 10, 6) & (int)ones(length)) == (int)ones(length)) {
            fprintf(stderr, "jumptables: reserved logical immediate (the Python would raise lifter.Unsupported)\n");
            abort();
        }
        uint64_t imm, t;
        decode_bit_masks(n, bits(w, 10, 6), bits(w, 16, 6), sz, &imm, &t);
        static const int ops[] = {K_AND, K_ORR, K_EOR, K_AND};
        Ex *r = binop(j, ops[opc], sz, st_get(j, s, rn, sz, 0), Cv(j, imm, sz));
        if (opc == 3) s->flags = NEW(K_LOGIC, 0, sz, 0, 0, 0, r, NULL, NULL);
        st_set(j, s, rd, sz, r, opc != 3);
    } else if (op == 5) {
        int opc = bits(w, 29, 2), hw = bits(w, 21, 2);
        uint64_t imm = (uint64_t)bits(w, 5, 16) << (hw * 16);
        if (opc == 0) {
            st_set(j, s, rd, sz, Cv(j, ~imm, sz), 0);
        } else if (opc == 2) {
            st_set(j, s, rd, sz, Cv(j, imm, sz), 0);
        } else if (opc == 3) {
            Ex *old = st_get(j, s, rd, sz, 0);
            st_set(j, s, rd, sz, old->k == K_C ? Cv(j, (old->v & ~(0xFFFFull << (hw * 16))) | imm, sz) : unknown(j, s), 0);
        } else {
            kill_all(j, s);
        }
    } else if (op == 6) {
        int opc = bits(w, 29, 2);
        if (opc == 1) st_set(j, s, rd, sz, bfi(j, sz, bits(w, 16, 6), bits(w, 10, 6), st_get(j, s, rd, sz, 0), st_get(j, s, rn, sz, 0)), 0);
        else if (opc == 3) st_kill(j, s, rd, sz, 0);
        else st_set(j, s, rd, sz, bfm(j, sz, opc == 0, bits(w, 16, 6), bits(w, 10, 6), st_get(j, s, rn, sz, 0)), 0);
    } else if (bits(w, 16, 5) == rn) {   // ROR (EXTR with Rn = Rm); op 3 and 7 both come here, as in the Python
        st_set(j, s, rd, sz, shift(j, K_ROR, sz, st_get(j, s, rn, sz, 0), bits(w, 10, 6)), 0);
    } else {
        st_kill(j, s, rd, sz, 0);
    }
}

static const int SHIFT_KINDS[] = {K_LSL, K_LSR, K_ASR, K_ROR};

static void dp_reg(J *j, St *s, uint32_t w) {
    int sf = bits(w, 31, 1), rd = bits(w, 0, 5), rn = bits(w, 5, 5), rm = bits(w, 16, 5), sz = sf ? 64 : 32;
    if ((w & 0x1F000000) == 0x0A000000) {
        int opc = bits(w, 29, 2), n = bits(w, 21, 1);
        Ex *b = shift(j, SHIFT_KINDS[bits(w, 22, 2)], sz, st_get(j, s, rm, sz, 0), bits(w, 10, 6));
        static const int names[2][4] = {{K_AND, K_ORR, K_EOR, K_AND}, {K_BIC, K_ORN, K_EON, K_BIC}};
        Ex *r = binop(j, names[n][opc], sz, st_get(j, s, rn, sz, 0), b);
        if (opc == 3) s->flags = NEW(K_LOGIC, 0, sz, 0, 0, 0, r, NULL, NULL);
        st_set(j, s, rd, sz, r, 0);
    } else if ((w & 0x1F200000) == 0x0B000000) {
        int opc = bits(w, 30, 1), S = bits(w, 29, 1), typ = bits(w, 22, 2);
        if (typ == 3) {
            kill_all(j, s);
            return;
        }
        Ex *a = st_get(j, s, rn, sz, 0);
        Ex *b = shift(j, SHIFT_KINDS[typ], sz, st_get(j, s, rm, sz, 0), bits(w, 10, 6));
        if (S) s->flags = NEW(opc ? K_SUB : K_ADD, 0, sz, 0, 0, 0, a, b, NULL);
        st_set(j, s, rd, sz, binop(j, opc ? K_SUB : K_ADD, sz, a, b), 0);
    } else if ((w & 0x1F200000) == 0x0B200000) {
        int opc = bits(w, 30, 1), S = bits(w, 29, 1);
        Ex *a = st_get(j, s, rn, sz, 1);
        Ex *b = shift(j, K_LSL, sz, extend(j, st_get(j, s, rm, 64, 0), bits(w, 13, 3), sz), bits(w, 10, 3));
        if (S) s->flags = NEW(opc ? K_SUB : K_ADD, 0, sz, 0, 0, 0, a, b, NULL);
        st_set(j, s, rd, sz, binop(j, opc ? K_SUB : K_ADD, sz, a, b), !S);
    } else if ((w & 0x1FE00000) == 0x1A400000 && bits(w, 29, 1)) {   // ccmp, ccmn
        Ex *b = bits(w, 11, 1) ? Cv(j, (uint64_t)rm, sz) : st_get(j, s, rm, sz, 0);
        Ex *a = st_get(j, s, rn, sz, 0);
        s->flags = NEW(K_CCMP, 0, sz, !bits(w, 30, 1), bits(w, 12, 4), bits(w, 0, 4), a, b, s->flags);
    } else if ((w & 0x1FE00000) == 0x1A000000 && (w & 0xFC00)) {
        s->flags = NULL;
    } else if ((w & 0x1FE00800) == 0x1A800000 && !bits(w, 29, 1)) {   // csel family
        Ex *x = st_get(j, s, rn, sz, 0), *y = st_get(j, s, rm, sz, 0);
        if (bits(w, 10, 1)) y = !bits(w, 30, 1) ? binop(j, K_ADD, sz, y, C64(j, 1)) : binop(j, K_SUB, sz, C64(j, 0), y);
        else if (bits(w, 30, 1)) y = binop(j, K_EOR, sz, y, C64(j, mask(sz)));
        Ex *sel = s->flags ? s->flags : unknown(j, s);
        st_set(j, s, rd, sz, ex_eq(x, y) ? x : NEW(K_CSEL, 0, sz, bits(w, 12, 4), 0, 0, x, y, sel), 0);
    } else {
        st_kill(j, s, rd, sz, 0);
        if (bits(w, 29, 1)) s->flags = NULL;
    }
}

static void fp_simd(J *j, St *s, uint32_t w) {
    if ((w & 0x5F203C00) == 0x1E202000 || (w & 0x5F200C00) == 0x1E200400) {
        s->flags = NULL;
    } else if ((w & 0x5F200000) == 0x1E000000 || (w & 0x5F20FC00) == 0x1E200000) {
        int o = bits(w, 16, 3);
        if (o == 0 || o == 1 || o == 4 || o == 5 || o == 6) st_kill(j, s, bits(w, 0, 5), bits(w, 31, 1) ? 64 : 32, 0);
    } else if ((w & 0x9FE08400) == 0x0E000400 && (bits(w, 11, 4) == 5 || bits(w, 11, 4) == 7)) {
        st_kill(j, s, bits(w, 0, 5), bits(w, 30, 1) ? 64 : 32, 0);
    }
}

static void step(J *j, St *s, uint32_t w, uint64_t pc) {
    int op0 = bits(w, 25, 4);
    if ((op0 & 0xE) == 0x8) dp_imm(j, s, w, pc);
    else if ((op0 & 0x5) == 0x4) ldst(j, s, w, pc);
    else if ((op0 & 0x7) == 0x5) dp_reg(j, s, w);
    else if ((op0 & 0x7) == 0x7) fp_simd(j, s, w);
    else if ((w & 0xFC000000) == 0x94000000 || (w & 0xFFFFFC1F) == 0xD63F0000) st_call(j, s);
    else if ((w & 0xFFFFF01F) == 0xD503201F || (w & 0xFFFFF01F) == 0xD503301F) {}
    else if ((w & 0xFFF00000) == 0xD5300000) st_kill(j, s, bits(w, 0, 5), 64, 0);
    else if ((w & 0xFFF00000) == 0xD5100000) s->flags = NULL;
    else if ((w & 0xFFF80000) == 0xD5080000) clobber(s);
    else kill_all(j, s);
}

static void edge(J *j, St *s, uint32_t w, int taken) {
    if ((w & 0xFF000010) == 0x54000000) {
        int cond = bits(w, 0, 4);
        if (cond < 14 && s->flags) add_cond(s, (Cond){CD_FLAGS, cond, taken, 0, 0, s->flags, NULL});
    } else if ((w & 0x7E000000) == 0x34000000) {
        int sz = bits(w, 31, 1) ? 64 : 32;
        add_cond(s, (Cond){CD_ZERO, 0, taken != (bits(w, 24, 1) != 0), sz, 0, NULL, st_get(j, s, bits(w, 0, 5), sz, 0)});
    } else if ((w & 0x7E000000) == 0x36000000) {
        int bit = (bits(w, 31, 1) << 5) | bits(w, 19, 5);
        add_cond(s, (Cond){CD_BIT, 0, taken == (bits(w, 24, 1) != 0), 0, bit, NULL, st_get(j, s, bits(w, 0, 5), 64, 0)});
    }
}

// ---------------------------------------------------------------- facts

enum { F_NONE, F_EXPR, F_Z, F_SET };
typedef struct {
    int t;
    Ex *e;
    const uint64_t *vals;   // F_SET: sorted
    int nvals;
} Fact;

typedef struct {
    Fact f[31];
} Facts;   // a dict {reg: fact}; F_NONE = no entry

static void init_facts(J *j, St *s, const Facts *fs) {
    for (int r = 0; r < 31; r++) {
        const Fact *v = &fs->f[r];
        if (v->t == F_Z) s->regs[r] = NEW(K_ZX, 0, 0, 0, 0, 0, NEW(K_LO, 0, 0, 0, 0, 0, NEW(K_R, 0, r, 0, 0, 0, NULL, NULL, NULL), NULL, NULL), NULL, NULL);
        else if (v->t == F_SET) s->regs[r] = ex_oneof(j, r, v->vals, v->nvals);
        else if (v->t == F_EXPR) s->regs[r] = v->e;
    }
}

static int fact_eq(const Fact *a, const Fact *b) {
    if (a->t != b->t) return 0;
    if (a->t == F_EXPR) return ex_eq(a->e, b->e);
    if (a->t == F_SET) return a->nvals == b->nvals && !memcmp(a->vals, b->vals, sizeof *a->vals * (size_t)a->nvals);
    return 1;
}

static int facts_eq(const Facts *a, const Facts *b) {   // dict ==; NULL is None
    if (!a || !b) return a == b;
    for (int r = 0; r < 31; r++)
        if (!fact_eq(&a->f[r], &b->f[r])) return 0;
    return 1;
}

static int clean(const Ex *e, int depth) {
    if (e->k == K_C || e->k == K_V || e->k == K_VW) return 1;
    if (e->k == K_R || e->k == K_U || e->k == K_LD || e->k == K_ONEOF || !depth) return 0;
    for (int n = 0; n < 3; n++)
        if (e->x[n] && !clean(e->x[n], depth - 1)) return 0;
    return 1;
}

static int names(const Ex *e, uint64_t a) {
    if (e->k == K_V || e->k == K_VW) return (uint64_t)e->i[0] == a;
    if (e->k == K_C || e->k == K_R || e->k == K_U) return 0;
    for (int n = 0; n < 3; n++)
        if (e->x[n] && names(e->x[n], a)) return 1;
    return 0;
}

static Facts *facts_of(J *j, const St *s) {
    Facts *f = aalloc(&j->ar, sizeof *f);
    memset(f, 0, sizeof *f);
    for (int r = 0; r < 31; r++) {
        Ex *e = s->regs[r];
        if (clean(e, 8)) f->f[r] = (Fact){F_EXPR, e, NULL, 0};
        else if (e->k == K_ONEOF) f->f[r] = (Fact){F_SET, NULL, e->vals, e->nvals};
        else if (e->k == K_ZX) f->f[r].t = F_Z;
    }
    return f;
}

// _values: constant or set values; returns the count (-1: None), the values in *v (sorted).
static int fact_values(const Fact *f, const uint64_t **v, uint64_t *one) {
    if (f->t == F_EXPR && f->e->k == K_C) {
        *one = f->e->v;
        *v = one;
        return 1;
    }
    if (f->t == F_SET) {
        *v = f->vals;
        return f->nvals;
    }
    return -1;
}

static int fact_zext(const Fact *f) {
    if (f->t == F_Z) return 1;
    if (f->t == F_EXPR && f->e->k == K_ZX) return 1;
    const uint64_t *v;
    uint64_t one;
    int n = fact_values(f, &v, &one);
    return n > 0 && v[n - 1] <= M32;
}

static Facts *meet(J *j, Facts *a, Facts *b) {
    if (!a) return b;
    if (!b) return a;
    Facts *o = aalloc(&j->ar, sizeof *o);
    memset(o, 0, sizeof *o);
    for (int r = 0; r < 31; r++) {
        const Fact *v = &a->f[r], *u = &b->f[r];
        if (v->t == F_NONE || u->t == F_NONE) continue;
        if (fact_eq(u, v)) {
            o->f[r] = *v;
            continue;
        }
        if (u->t != F_Z && v->t != F_Z) {
            const uint64_t *av, *bv;
            uint64_t ao, bo;
            int an = fact_values(u, &av, &ao), bn = fact_values(v, &bv, &bo);
            if (an >= 0 && bn >= 0) {
                uint64_t tmp[2 * MAX_SET + 2];
                int k = 0, x = 0, y = 0;
                if (an + bn <= 2 * MAX_SET + 2) {
                    while (x < an || y < bn) {
                        uint64_t nv = (y >= bn || (x < an && av[x] < bv[y])) ? av[x++] : (x >= an || bv[y] < av[x]) ? bv[y++] : (y++, av[x++]);
                        tmp[k++] = nv;
                    }
                    if (k <= MAX_SET) {
                        uint64_t *c = aalloc(&j->ar, sizeof *c * (size_t)(k ? k : 1));
                        memcpy(c, tmp, sizeof *c * (size_t)k);
                        o->f[r] = (Fact){F_SET, NULL, c, k};
                        continue;
                    }
                }
            }
        }
        if (fact_zext(u) && fact_zext(v)) o->f[r].t = F_Z;
    }
    return o;
}

// ---------------------------------------------------------------- control flow

static uint64_t word(const Module *m, uint64_t a) { return module_word(m, a); }

static int branch_target(uint32_t w, uint64_t pc, uint64_t *t) {
    if ((w & 0xFC000000) == 0x14000000) return *t = pc + (uint64_t)(sext(w & 0x3FFFFFF, 26) * 4), 1;
    if ((w & 0xFF000010) == 0x54000000 || (w & 0x7E000000) == 0x34000000)
        return *t = pc + (uint64_t)(sext((uint64_t)bits(w, 5, 19), 19) * 4), 1;
    if ((w & 0x7E000000) == 0x36000000) return *t = pc + (uint64_t)(sext((uint64_t)bits(w, 5, 14), 14) * 4), 1;
    return 0;
}

static int no_fallthrough(uint32_t w) {
    return (w & 0xFC000000) == 0x14000000 || (w & 0xFF00001E) == 0x5400000E ||
           ((w & 0xFE000000) == 0xD6000000 && (w & 0x01E00000) != 0x00200000) || (w >> 16) == 0 ||
           (w & 0xFFE0001F) == 0xD4200000 || (w & 0xFFE0001F) == 0xD4400000;
}

static int ends_block(uint32_t w) {
    return no_fallthrough(w) || (w & 0xFF000010) == 0x54000000 || (w & 0x7C000000) == 0x34000000;
}

static int is_br(uint32_t w) { return (w & 0xFFFFFC1F) == 0xD61F0000; }
static int is_call(uint32_t w) { return (w & 0xFC000000) == 0x94000000 || (w & 0xFFFFFC1F) == 0xD63F0000; }

typedef struct {
    uint64_t src;
    int taken;   // -1 None, 0 False, 1 True
} Pred;

typedef struct {
    Pred *v;
    int n, cap;
} Preds;

// A function's table map: br -> targets (sorted) or None, in dict insertion order.
typedef struct {
    uint64_t br;
    int none;   // the value is None
    USet t;
} TEntry;

typedef struct {
    TEntry *e;
    int n, cap;
} Tables;

typedef struct {
    uint64_t lo, hi;
} Range;

typedef struct {
    const Module *m;
    uint64_t entry, end;
    uint64_t *leaders, *stops;
    int nl;
    char *unknown;   // per leader
    char *ispad;     // per leader
    const Range **pad_ranges;   // per leader: ranges (for pads)
    int *npad_ranges;
    Preds *preds;    // per leader
    uint64_t *everywhere;
    int ne;
} Cfg;

static int leader_index(const Cfg *c, uint64_t a) {   // exact
    int lo = 0, hi = c->nl;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (c->leaders[mid] < a) lo = mid + 1;
        else hi = mid;
    }
    return lo < c->nl && c->leaders[lo] == a ? lo : -1;
}

static int block_of(const Cfg *c, uint64_t a) {   // bisect_right - 1
    int lo = 0, hi = c->nl;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (c->leaders[mid] <= a) lo = mid + 1;
        else hi = mid;
    }
    return lo - 1;
}

static void preds_add(Preds *p, uint64_t src, int taken) {
    if (p->n == p->cap) p->v = realloc(p->v, sizeof *p->v * (size_t)(p->cap = p->cap ? p->cap * 2 : 4));
    p->v[p->n++] = (Pred){src, taken};
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

// Function pads (address -> ranges) as given to _Cfg.
typedef struct {
    uint64_t *pad;
    const Range **ranges;
    int *nranges;
    int n;
} FnPads;

static void cfg_build(J *j, Cfg *c, uint64_t entry, uint64_t end, const Tables *tables, const FnPads *pads) {
    const Module *m = j->m;
    JtModule *jm = j->jm;
    memset(c, 0, sizeof *c);
    c->m = m, c->entry = entry, c->end = end;
    size_t cap = 64, n = 0;
    uint64_t *L = malloc(sizeof *L * cap);
#define PUSHL(x) do { if (n == cap) L = realloc(L, sizeof *L * (cap *= 2)); L[n++] = (x); } while (0)
    PUSHL(entry);
    // labels: direct branch targets in [entry, end) (module-wide index)
    size_t lo = 0, hi = jm->nbr;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (jm->dst[mid] < entry) lo = mid + 1;
        else hi = mid;
    }
    size_t li0 = lo, li1 = lo;
    while (li1 < jm->nbr && jm->dst[li1] < end) li1++;
    for (size_t i = li0; i < li1; i++) PUSHL(jm->dst[i]);
    for (int i = 0; i < pads->n; i++) PUSHL(pads->pad[i]);
    for (int i = 0; i < tables->n; i++)
        if (!tables->e[i].none)
            for (int k = 0; k < tables->e[i].t.n; k++)
                if (entry <= tables->e[i].t.v[k] && tables->e[i].t.v[k] < end) PUSHL(tables->e[i].t.v[k]);
    for (uint64_t a = entry; a < end; a += 4)
        if (ends_block((uint32_t)word(m, a)) && a + 4 < end) PUSHL(a + 4);
#undef PUSHL
    qsort(L, n, sizeof *L, cmp_u64);
    size_t k = 0;
    for (size_t i = 0; i < n; i++)
        if (!k || L[i] != L[k - 1]) L[k++] = L[i];
    c->leaders = L, c->nl = (int)k;
    c->stops = malloc(sizeof *c->stops * k);
    for (size_t i = 0; i < k; i++) c->stops[i] = i + 1 < k ? L[i + 1] : end;
    c->unknown = calloc(k, 1);
    c->ispad = calloc(k, 1);
    c->pad_ranges = calloc(k, sizeof *c->pad_ranges);
    c->npad_ranges = calloc(k, sizeof *c->npad_ranges);
    c->preds = calloc(k, sizeof *c->preds);
    c->unknown[0] = 1;   // entry is the first leader
    for (size_t i = li0; i < li1; i++)
        if (!(entry <= jm->src[i] && jm->src[i] < end)) c->unknown[leader_index(c, jm->dst[i])] = 1;
    for (int i = 0; i < pads->n; i++) {
        int bi = leader_index(c, pads->pad[i]);
        c->ispad[bi] = 1, c->pad_ranges[bi] = pads->ranges[i], c->npad_ranges[bi] = pads->nranges[i];
    }
    c->everywhere = malloc(sizeof *c->everywhere * (size_t)(tables->n ? tables->n : 1));
    for (int i = 0; i < tables->n; i++)
        if (tables->e[i].none) c->everywhere[c->ne++] = tables->e[i].br;
    for (size_t bi = 0; bi < k; bi++) {
        uint64_t stop = c->stops[bi], last = stop - 4, t;
        uint32_t w = (uint32_t)word(m, last);
        int has_t = branch_target(w, last, &t);
        int cond = ((w & 0xFF000010) == 0x54000000 && (w & 0xE) != 0xE) || (w & 0x7C000000) == 0x34000000;
        if (has_t && entry <= t && t < end) preds_add(&c->preds[leader_index(c, t)], last, cond && t != stop ? 1 : -1);
        if (!no_fallthrough(w) && stop < end && (!has_t || t != stop))
            preds_add(&c->preds[leader_index(c, stop)], last, cond ? 0 : -1);
    }
    for (int i = 0; i < tables->n; i++)
        if (!tables->e[i].none)
            for (int q = 0; q < tables->e[i].t.n; q++) {
                uint64_t t = tables->e[i].t.v[q];
                if (entry <= t && t < end) preds_add(&c->preds[leader_index(c, t)], tables->e[i].br, -1);
            }
}

static void cfg_free(Cfg *c) {
    for (int i = 0; i < c->nl; i++) free(c->preds[i].v);
    free(c->leaders), free(c->stops), free(c->unknown), free(c->ispad), free(c->pad_ranges), free(c->npad_ranges);
    free(c->preds), free(c->everywhere);
}

// ---------------------------------------------------------------- _facts

typedef struct {
    uint64_t a;
    Facts *f;
} CallFacts;

// {block index: facts} (NULL entries: absent); returns NULL if the analysis does not settle.
static Facts **facts_analysis(J *j, Cfg *c) {
    const Module *m = j->m;
    int nb = c->nl;
    Facts **out = calloc((size_t)nb, sizeof *out), **ins = calloc((size_t)nb, sizeof *ins);
    CallFacts *calls = NULL;
    int ncalls = 0, capcalls = 0;
    // names: instructions that wrote a name (set)
    uint64_t *nm = NULL;
    int nnm = 0, capnm = 0;
    Facts *empty = aalloc(&j->ar, sizeof *empty);
    memset(empty, 0, sizeof *empty);
    for (int round = 0; round < 64; round++) {
        spend(j, c->nl);
        int changed = 0;
        Facts *anywhere = NULL;
        for (int i = 0; i < c->ne; i++) {
            int bi = block_of(c, c->everywhere[i]);
            anywhere = meet(j, anywhere, out[bi]);
        }
        for (int bi = 0; bi < nb; bi++) {
            uint64_t b = c->leaders[bi], stop = c->stops[bi];
            Facts *d;
            if (c->unknown[bi]) {
                d = empty;
            } else {
                d = NULL;
                for (int p = 0; p < c->preds[bi].n; p++) d = meet(j, d, out[block_of(c, c->preds[bi].v[p].src)]);
                for (int r = 0; r < c->npad_ranges[bi]; r++)
                    for (int q = 0; q < ncalls; q++)
                        if (c->pad_ranges[bi][r].lo <= calls[q].a && calls[q].a < c->pad_ranges[bi][r].hi)
                            d = meet(j, d, calls[q].f);
                d = meet(j, d, anywhere);
                if (!d) continue;
            }
            if (ins[bi] && facts_eq(ins[bi], d) && out[bi]) continue;
            ins[bi] = d;
            spend(j, (long)((stop - b) >> 2));
            St st;
            st_init(j, &st);
            init_facts(j, &st, d);
            for (uint64_t a = b; a < stop; a += 4) {
                uint32_t w = (uint32_t)word(m, a);
                if (is_call(w)) {
                    Facts *all = facts_of(j, &st), *cf = aalloc(&j->ar, sizeof *cf);
                    memset(cf, 0, sizeof *cf);
                    for (int r = 19; r < 30; r++) cf->f[r] = all->f[r];
                    int q = 0;
                    while (q < ncalls && calls[q].a != a) q++;
                    if (q == ncalls || !facts_eq(calls[q].f, cf)) {
                        if (q == ncalls) {
                            if (ncalls == capcalls) calls = realloc(calls, sizeof *calls * (size_t)(capcalls = capcalls ? capcalls * 2 : 8));
                            calls[ncalls++].a = a;
                        }
                        calls[q].f = cf;
                        changed = 1;
                    }
                }
                uint64_t t;
                if (a == stop - 4 && (is_br(w) || branch_target(w, a, &t))) break;
                Ex *before[31];
                memcpy(before, st.regs, sizeof before);
                step(j, &st, w, a);
                for (int r = 0; r < 31; r++) {
                    if (st.regs[r] == before[r]) continue;
                    Ex *e = st.regs[r];
                    if (e->k != K_ONEOF && !clean(e, 8)) {
                        st.regs[r] = e->k == K_ZX ? NEW(K_ZX, 0, 0, 0, 0, 0, NEW(K_VW, 0, (int64_t)a, r, 0, 0, NULL, NULL, NULL), NULL, NULL)
                                                  : NEW(K_V, 0, (int64_t)a, r, 0, 0, NULL, NULL, NULL);
                        int q = 0;
                        while (q < nnm && nm[q] != a) q++;
                        if (q == nnm) {
                            if (nnm == capnm) nm = realloc(nm, sizeof *nm * (size_t)(capnm = capnm ? capnm * 2 : 16));
                            nm[nnm++] = a;
                        }
                    }
                }
                int named = 0;
                for (int q = 0; q < nnm && !named; q++) named = nm[q] == a;
                if (named)
                    for (int r = 0; r < 31; r++)
                        if (st.regs[r] == before[r] && names(st.regs[r], a)) st.regs[r] = unknown(j, &st);
            }
            Facts *df = facts_of(j, &st);
            st_free(&st);
            if (!facts_eq(out[bi], df)) {
                out[bi] = df;
                changed = 1;
            }
        }
        if (!changed) {
            free(out), free(calls), free(nm);
            return ins;
        }
    }
    free(out), free(ins), free(calls), free(nm);
    return NULL;
}

// ---------------------------------------------------------------- evaluation

typedef struct {
    Ex *e;
    uint64_t v;
} Bind;

static int const_mem(const Module *m, uint64_t a, int n) {
    const Nso *s = &m->nso;
    uint64_t segs[2][2] = {{s->text_off, s->text_size}, {s->rodata_off, s->rodata_size}};
    for (int i = 0; i < 2; i++) {
        uint64_t lo = m->base + segs[i][0], hi = lo + segs[i][1];
        if (lo <= a && a <= hi && (unsigned __int128)a + (unsigned)n <= hi) return 1;
    }
    return 0;
}

static uint64_t read_img(const Module *m, uint64_t a, int n, int sgn) {
    uint64_t v = 0, o = a - m->base;
    for (int i = 0; i < n; i++) v |= (uint64_t)m->image[o + (uint64_t)i] << (8 * i);
    if (sgn && n < 8) v = (uint64_t)sext(v, 8 * n);
    return v;
}

// _eval: 0 and *out, or -1 (_Unknown).
static int ev(J *j, const Ex *e, const Bind *env, int nenv, uint64_t *out) {
    for (int i = 0; i < nenv; i++)
        if (e == env[i].e) return *out = env[i].v, 0;
    if (e->k == K_C) return *out = e->v, 0;
    for (int i = 0; i < nenv; i++)
        if (ex_eq(e, env[i].e)) return *out = env[i].v, 0;
    uint64_t a, b;
    switch (e->k) {
    case K_LO:
        if (ev(j, e->x[0], env, nenv, &a)) return -1;
        return *out = a & M32, 0;
    case K_ZX:
        return ev(j, e->x[0], env, nenv, out);
    case K_SX:
        if (ev(j, e->x[0], env, nenv, &a)) return -1;
        return *out = (uint64_t)sext(a, 32), 0;
    case K_XT:
        if (ev(j, e->x[0], env, nenv, &a)) return -1;
        a &= ones((int)e->i[0]);
        return *out = (e->i[1] ? (uint64_t)sext(a, (int)e->i[0]) : a) & mask((int)e->i[2]), 0;
    case K_BFM:
        if (ev(j, e->x[0], env, nenv, &a)) return -1;
        return *out = bfm_val((int)e->i[0], (int)e->i[1], (int)e->i[2], (int)e->i[3], a), 0;
    case K_BFI:
        if (ev(j, e->x[0], env, nenv, &a) || ev(j, e->x[1], env, nenv, &b)) return -1;
        return *out = bfi_val((int)e->i[0], (int)e->i[1], (int)e->i[2], a, b), 0;
    case K_LD:
        if (ev(j, e->x[0], env, nenv, &a)) return -1;
        if (!const_mem(j->m, a, (int)e->i[0])) return -1;
        return *out = read_img(j->m, a, (int)e->i[0], (int)e->i[1]) & mask((int)e->i[2]), 0;
    }
    if (is_bin(e->k)) {
        if (ev(j, e->x[0], env, nenv, &a) || ev(j, e->x[1], env, nenv, &b)) return -1;
        return *out = bin_val(e->k, a, b, (int)e->i[0]), 0;
    }
    if (is_sh(e->k)) {
        if (ev(j, e->x[0], env, nenv, &a)) return -1;
        return *out = sh_val(e->k, a, (int)e->i[1], (int)e->i[0]), 0;
    }
    return -1;
}

// NZCV as 4 bits n z c v (n = bit 3); -1 for None.
static int nzcv(int kind, int sz, uint64_t x, uint64_t y) {
    uint64_t m = mask(sz);
    int top = sz - 1;
    if (kind == K_LOGIC) return (int)((x >> top) & 1) << 3 | (x == 0) << 2;
    if (kind == K_ADD) {
        uint64_t r = (x + y) & m;
        int c = (unsigned __int128)x + y > m;
        return (int)((r >> top) & 1) << 3 | (r == 0) << 2 | c << 1 | (int)(((~(x ^ y) & (x ^ r)) >> top) & 1);
    }
    uint64_t r = (x - y) & m;
    return (int)((r >> top) & 1) << 3 | (r == 0) << 2 | (x >= y) << 1 | (int)((((x ^ y) & (x ^ r)) >> top) & 1);
}

static int holds(int cond, int f) {
    int n = f >> 3 & 1, z = f >> 2 & 1, c = f >> 1 & 1, v = f & 1;
    int t[8] = {z, c, n, v, c && !z, n == v, n == v && !z, 1};
    int r = t[cond >> 1];
    return r != ((cond & 1) && cond != 15);
}

// _flags: possible NZCV values (or -1) of record f, into out (at most 2); returns the count.
static int flags_opts(J *j, const Ex *f, const Bind *env, int nenv, int *out) {
    if (f->k == K_CCMP) {
        int compare = 0, fixed = 0, prev[2], np = 0;
        if (f->x[2]) np = flags_opts(j, f->x[2], env, nenv, prev);
        else prev[0] = -1, np = 1;
        int cond = (int)f->i[2];
        for (int i = 0; i < np; i++) {
            if (prev[i] < 0 || holds(cond, prev[i])) compare = 1;
            if (prev[i] < 0 || !holds(cond, prev[i])) fixed = 1;
        }
        int n = 0;
        if (fixed) out[n++] = (int)f->i[3];
        if (compare) {
            uint64_t a, b;
            if (ev(j, f->x[0], env, nenv, &a) || ev(j, f->x[1], env, nenv, &b)) out[n++] = -1;
            else out[n++] = nzcv(f->i[1] ? K_ADD : K_SUB, (int)f->i[0], a, b);
        }
        return n;
    }
    uint64_t a, b = 0;
    if (f->k == K_LOGIC) {
        if (ev(j, f->x[0], env, nenv, &a)) return out[0] = -1, 1;
        return out[0] = nzcv(K_LOGIC, (int)f->i[0], a, 0), 1;
    }
    if (ev(j, f->x[0], env, nenv, &a) || ev(j, f->x[1], env, nenv, &b)) return out[0] = -1, 1;
    return out[0] = nzcv(f->k, (int)f->i[0], a, b), 1;
}

static int violated(J *j, const Cond *rec, const Bind *env, int nenv) {
    if (rec->t == CD_FLAGS) {
        int o[2], n = flags_opts(j, rec->f, env, nenv, o);
        for (int i = 0; i < n; i++)
            if (o[i] < 0) return 0;
        for (int i = 0; i < n; i++)
            if (holds(rec->cond, o[i]) == rec->holds) return 0;
        return 1;
    }
    uint64_t x;
    if (ev(j, rec->x, env, nenv, &x)) return 0;
    if (rec->t == CD_ZERO) return ((x & mask(rec->sz)) == 0) != rec->holds;
    return (int)((x >> rec->bit) & 1) != rec->holds;
}

// ---------------------------------------------------------------- candidates

typedef struct {
    Ex *e;
    uint64_t *d;   // values, in the Python's order
    int n;
} Cand;

typedef struct {
    Cand *v;
    int n, cap;
} Cands;

static void cands_add(Cands *c, Ex *e, uint64_t *d, int n) {
    if (c->n == c->cap) c->v = realloc(c->v, sizeof *c->v * (size_t)(c->cap = c->cap ? c->cap * 2 : 8));
    c->v[c->n++] = (Cand){e, d, n};
}

static uint64_t *range_vals(J *j, uint64_t lo, uint64_t hi, int *n) {
    *n = (int)(hi - lo);
    uint64_t *d = aalloc(&j->ar, sizeof *d * (size_t)(*n ? *n : 1));
    for (int i = 0; i < *n; i++) d[i] = lo + (uint64_t)i;
    return d;
}

static int swap_cond(int c) {   // _SWAP.get(c), -1 for None
    switch (c) {
    case HS: return LS;
    case LS: return HS;
    case HI: return LO_;
    case LO_: return HI;
    case 10: return 13;
    case 13: return 10;
    case 11: return 12;
    case 12: return 11;
    case 0: return 0;
    case 1: return 1;
    default: return -1;
    }
}

static void bounds(J *j, const St *s, Cands *out) {
    for (int i = 0; i < s->nconds; i++) {
        const Cond *rec = &s->conds[i];
        if (rec->t == CD_ZERO) {
            if (rec->holds) {
                uint64_t *d = aalloc(&j->ar, sizeof *d);
                d[0] = 0;
                cands_add(out, rec->x, d, 1);
            }
            continue;
        }
        if (rec->t != CD_FLAGS) continue;
        const Ex *f = rec->f;
        int cond = rec->cond, sz;
        Ex *a, *b;
        if (f->k == K_CCMP) {
            if (f->i[1] || holds(cond, (int)f->i[3]) == rec->holds) continue;
            sz = (int)f->i[0], a = f->x[0], b = f->x[1];
        } else if (f->k == K_SUB) {
            sz = (int)f->i[0], a = f->x[0], b = f->x[1];
        } else {
            continue;
        }
        (void)sz;
        int c = rec->holds ? cond : cond ^ 1;
        if (a->k == K_C && b->k != K_C) {
            Ex *t = a;
            a = b, b = t, c = swap_cond(c);
        }
        if (b->k != K_C || a->k == K_C) continue;
        uint64_t n = b->v;
        uint64_t *d = NULL;
        int cnt = 0;
        if (c == LS) {
            if (n + 1 == 0 || n + 1 > MAX_COUNT) continue;
            d = range_vals(j, 0, n + 1, &cnt);
        } else if (c == LO_) {
            if (n > MAX_COUNT) continue;
            d = range_vals(j, 0, n, &cnt);
        } else if (c == 0) {
            d = aalloc(&j->ar, sizeof *d);
            d[0] = n, cnt = 1;
        } else {
            continue;
        }
        if (cnt <= 0 || cnt > MAX_COUNT) continue;
        cands_add(out, (a->k == K_ZX || a->k == K_SX) ? lo(j, a) : a, d, cnt);
    }
}

static int leaf(int k) { return k == K_C || k == K_R || k == K_U || k == K_V || k == K_VW; }

typedef struct {
    Ex **v;
    int n, cap;
} ExList;

static void exl_add(ExList *l, Ex *e) {
    if (l->n == l->cap) l->v = realloc(l->v, sizeof *l->v * (size_t)(l->cap = l->cap ? l->cap * 2 : 16));
    l->v[l->n++] = e;
}

static void subexprs(Ex *e, ExList *out) {
    if (leaf(e->k)) return;
    exl_add(out, e);
    if (e->k == K_ONEOF) return;
    for (int n = 0; n < 3; n++)
        if (e->x[n]) subexprs(e->x[n], out);
}

static void indices(Ex *e, ExList *out) {
    if (e->k == K_LD) subexprs(e->x[0], out);
    if (!leaf(e->k))
        for (int n = 0; n < 3; n++)
            if (e->x[n]) indices(e->x[n], out);
}

static int popcount64(uint64_t v) { return __builtin_popcountll(v); }

static uint64_t *sorted_unique(J *j, uint64_t *v, int n, int *out_n) {
    qsort(v, (size_t)n, sizeof *v, cmp_u64);
    int k = 0;
    for (int i = 0; i < n; i++)
        if (!k || v[i] != v[k - 1]) v[k++] = v[i];
    uint64_t *d = aalloc(&j->ar, sizeof *d * (size_t)(k ? k : 1));
    memcpy(d, v, sizeof *d * (size_t)k);
    *out_n = k;
    return d;
}

// _domain: values e can take by construction, or NULL (None).
static uint64_t *domain(J *j, Ex *e, int *n) {
    int k = e->k;
    if (k == K_AND && e->x[1]->k == K_C && popcount64(e->x[1]->v) <= 10) {
        uint64_t m = e->x[1]->v, x = 0;
        int cnt = 1 << popcount64(m), i = 0;
        uint64_t *d = aalloc(&j->ar, sizeof *d * (size_t)cnt);
        for (;;) {
            d[i++] = x;
            x = (x - m) & m;
            if (!x) break;
        }
        *n = i;
        return d;
    }
    if (k == K_BFM && !e->i[1] && e->i[2] <= e->i[3] && e->i[3] < e->i[2] + 10)
        return range_vals(j, 0, 1ull << (e->i[3] - e->i[2] + 1), n);
    if (k == K_BFM && !e->i[1] && e->i[3] < e->i[2] && e->i[3] < 8) {
        int cnt = 1 << (e->i[3] + 1), sz = (int)e->i[0];
        uint64_t *d = aalloc(&j->ar, sizeof *d * (size_t)cnt);
        for (int v = 0; v < cnt; v++) d[v] = ((uint64_t)v << (sz - e->i[2])) & mask(sz);
        *n = cnt;
        return d;
    }
    if (k == K_ORR || k == K_ADD || k == K_EOR) {
        int na, nb;
        uint64_t one_a, one_b, *a, *b;
        if (e->x[0]->k != K_C) a = domain(j, e->x[0], &na);
        else one_a = e->x[0]->v, a = &one_a, na = 1;
        if (e->x[1]->k != K_C) b = domain(j, e->x[1], &nb);
        else one_b = e->x[1]->v, b = &one_b, nb = 1;
        if (!a || !b || (long)na * nb > 256) return NULL;
        uint64_t *t = malloc(sizeof *t * (size_t)(na * nb ? na * nb : 1));
        int c = 0;
        for (int x = 0; x < na; x++)
            for (int y = 0; y < nb; y++) t[c++] = bin_val(k, a[x], b[y], (int)e->i[0]);
        uint64_t *d = sorted_unique(j, t, c, n);
        free(t);
        return d;
    }
    if (k == K_LSR && e->i[1] > e->i[0] - 10) return range_vals(j, 0, 1ull << (e->i[0] - e->i[1]), n);
    if ((k == K_XT && !e->i[1]) || (k == K_LD && !e->i[1] && e->i[0] == 1)) return range_vals(j, 0, 256, n);
    if (k == K_CSEL) {
        int na, nb;
        uint64_t one_a, one_b, *a, *b;
        if (e->x[0]->k != K_C) a = domain(j, e->x[0], &na);
        else one_a = e->x[0]->v, a = &one_a, na = 1;
        if (e->x[1]->k != K_C) b = domain(j, e->x[1], &nb);
        else one_b = e->x[1]->v, b = &one_b, nb = 1;
        if (!a || !b || na + nb > 256) return NULL;
        uint64_t *t = malloc(sizeof *t * (size_t)(na + nb));
        memcpy(t, a, sizeof *t * (size_t)na);
        memcpy(t + na, b, sizeof *t * (size_t)nb);
        uint64_t *d = sorted_unique(j, t, na + nb, n);
        free(t);
        return d;
    }
    if (k == K_ZX || k == K_LO) {
        int dn;
        uint64_t *d = domain(j, e->x[0], &dn);
        if (!d || k == K_ZX) {
            *n = dn;
            return d;
        }
        uint64_t *t = malloc(sizeof *t * (size_t)(dn ? dn : 1));
        for (int i = 0; i < dn; i++) t[i] = d[i] & M32;
        uint64_t *r = sorted_unique(j, t, dn, n);
        free(t);
        return r;
    }
    if (k == K_LSL) {
        int dn;
        uint64_t *d = domain(j, e->x[0], &dn);
        if (!d) return NULL;
        uint64_t *t = malloc(sizeof *t * (size_t)(dn ? dn : 1));
        for (int i = 0; i < dn; i++) t[i] = (d[i] << e->i[1]) & mask((int)e->i[0]);
        uint64_t *r = sorted_unique(j, t, dn, n);
        free(t);
        return r;
    }
    if (k == K_ONEOF) {
        uint64_t *d = aalloc(&j->ar, sizeof *d * (size_t)(e->nvals ? e->nvals : 1));
        memcpy(d, e->vals, sizeof *d * (size_t)e->nvals);
        *n = e->nvals;
        return d;
    }
    if (k == K_BFI) {
        int sz = (int)e->i[0], immr = (int)e->i[1], imms = (int)e->i[2], dn;
        uint64_t one, *dom;
        if (e->x[0]->k == K_C) one = e->x[0]->v, dom = &one, dn = 1;
        else dom = domain(j, e->x[0], &dn);
        int width = imms >= immr ? imms - immr + 1 : imms + 1, at = imms >= immr ? immr : 0;
        if (!dom || width > 4 || ((long)dn << width) > 256) return NULL;
        uint64_t *t = malloc(sizeof *t * (size_t)(((long)dn << width) + 1));
        int c = 0;
        for (int x = 0; x < dn; x++)
            for (int i = 0; i < (1 << width); i++) t[c++] = bfi_val(sz, immr, imms, dom[x], (uint64_t)i << at);
        uint64_t *r = sorted_unique(j, t, c, n);
        free(t);
        return r;
    }
    return NULL;
}

static int cmp_cand_len(const void *a, const void *b) {   // stable via index tiebreak below
    const Cand *x = a, *y = b;
    return (x->n > y->n) - (x->n < y->n);
}

// _solve: targets as a sorted set, or NULL (None).
static USet *solve(J *j, Ex *t, St *s, int masks) {
    uint64_t v;
    if (!ev(j, t, NULL, 0, &v)) {
        USet *r = aalloc(&j->ar, sizeof *r);
        r->v = aalloc(&j->ar, sizeof *r->v);
        r->v[0] = v, r->n = 1;
        return r;
    }
    Cands c = {0};
    bounds(j, s, &c);
    if (masks) {
        int limit = MAX_COUNT, found = 0;
        for (int i = 0; i < c.n; i++)
            if (c.v[i].n > 1 && (!found || c.v[i].n < limit)) limit = c.v[i].n, found = 1;
        ExList subs = {0};
        indices(t, &subs);
        for (int i = 0; i < subs.n; i++) {
            int dn;
            uint64_t *d = domain(j, subs.v[i], &dn);
            if (d && dn <= limit) cands_add(&c, subs.v[i], d, dn);
        }
        free(subs.v);
    }
    // sorted(cands, key=len) is stable: a merge sort keeps equal lengths in order
    for (int i = 1; i < c.n; i++) {   // insertion sort (stable), the lists are short
        Cand x = c.v[i];
        int k = i - 1;
        while (k >= 0 && cmp_cand_len(&c.v[k], &x) > 0) c.v[k + 1] = c.v[k], k--;
        c.v[k + 1] = x;
    }
    Cand *uniq = malloc(sizeof *uniq * (size_t)(c.n ? c.n : 1));
    int nu = 0;
    for (int i = 0; i < c.n; i++) {
        int dup = 0;
        for (int q = 0; q < nu && !dup; q++) dup = ex_eq(uniq[q].e, c.v[i].e);
        if (!dup) uniq[nu++] = c.v[i];
    }
    free(c.v);
    USet *result = NULL;
    uint64_t *outv = NULL;
    int nout = 0, capout = 0;
    for (int k = 1; k <= 3 && !result; k++) {
        int lim = k == 1 ? nu : (nu < MAX_CANDS ? nu : MAX_CANDS);
        if (lim < k) continue;
        int idx[3] = {0, 1, 2};
        for (;;) {   // itertools.combinations(range(lim), k), lexicographic
            long size = 1;
            for (int q = 0; q < k; q++) size *= uniq[idx[q]].n;
            if (size <= MAX_COUNT) {
                nout = 0;
                int pos[3] = {0, 0, 0}, broke = 0, gave_up = 0;
                for (long it = 0; it < size; it++) {   // itertools.product: last index fastest
                    if (it) {
                        for (int q = k - 1; q >= 0; q--) {
                            if (++pos[q] < uniq[idx[q]].n) break;
                            pos[q] = 0;
                        }
                    }
                    spend(j, 1);
                    Bind env[3];
                    for (int q = 0; q < k; q++) env[q] = (Bind){uniq[idx[q]].e, uniq[idx[q]].d[pos[q]]};
                    int bad = 0;
                    for (int r = 0; r < s->nconds && !bad; r++) bad = violated(j, &s->conds[r], env, k);
                    if (bad) continue;
                    uint64_t val;
                    if (ev(j, t, env, k, &val)) {
                        if (nout) gave_up = 1;   // fixes t for some values only
                        broke = 1;
                        break;
                    }
                    int dup = 0;
                    for (int q = 0; q < nout && !dup; q++) dup = outv[q] == val;
                    if (!dup) {
                        if (nout == capout) outv = realloc(outv, sizeof *outv * (size_t)(capout = capout ? capout * 2 : 16));
                        outv[nout++] = val;
                    }
                }
                if (gave_up) {
                    free(outv), free(uniq);
                    return NULL;
                }
                if (!broke && nout) {
                    result = aalloc(&j->ar, sizeof *result);
                    int rn;
                    result->v = sorted_unique(j, outv, nout, &rn);
                    result->n = rn;
                    break;
                }
            }
            // next combination
            int q = k - 1;
            while (q >= 0 && idx[q] == lim - k + q) q--;
            if (q < 0) break;
            idx[q]++;
            for (int r = q + 1; r < k; r++) idx[r] = idx[r - 1] + 1;
        }
    }
    free(outv), free(uniq);
    return result;
}

// ---------------------------------------------------------------- paths

typedef struct {
    uint64_t start, last;
    int taken;   // -1 None
} Seg;

static Ex *run_path(J *j, const Seg *path, int n, int rn, const Facts *facts, int do_spend, St *st) {
    if (do_spend) {
        long s = 1;
        for (int i = 0; i < n; i++) s += (long)((path[i].last - path[i].start) >> 2);
        spend(j, s);
    }
    st_init(j, st);
    if (facts) {
        int any = 0;
        for (int r = 0; r < 31; r++) any |= facts->f[r].t != F_NONE;
        if (any) init_facts(j, st, facts);
    }
    for (int i = 0; i < n - 1; i++) {
        for (uint64_t a = path[i].start; a < path[i].last; a += 4) step(j, st, (uint32_t)word(j->m, a), a);
        uint32_t w = (uint32_t)word(j->m, path[i].last);
        uint64_t t;
        if (path[i].taken >= 0) edge(j, st, w, path[i].taken);
        else if (!branch_target(w, path[i].last, &t) && !is_br(w)) step(j, st, w, path[i].last);
    }
    for (uint64_t a = path[n - 1].start; a < path[n - 1].last; a += 4) step(j, st, (uint32_t)word(j->m, a), a);
    return st_get(j, st, rn, 64, 0);
}

static USet *uset_union(J *j, USet *a, USet *b) {
    if (!a) return b;
    uint64_t *t = malloc(sizeof *t * (size_t)(a->n + b->n + 1));
    memcpy(t, a->v, sizeof *t * (size_t)a->n);
    memcpy(t + a->n, b->v, sizeof *t * (size_t)b->n);
    USet *r = aalloc(&j->ar, sizeof *r);
    r->v = sorted_unique(j, t, a->n + b->n, &r->n);
    free(t);
    return r;
}

typedef struct {
    J *j;
    Cfg *cfg;
    Facts **facts;   // per block, or NULL entries; whole NULL for {}
    int rn;
    int budget;
} Explore;

static USet *explore(Explore *x, Seg *path, int n, int depth) {
    J *j = x->j;
    if (--x->budget < 0) return NULL;
    St st;
    const Facts *f = x->facts ? x->facts[block_of(x->cfg, path[0].start)] : NULL;
    Ex *t = run_path(j, path, n, x->rn, f, 1, &st);
    USet *r = solve(j, t, &st, 0);
    if (r) {
        st_free(&st);
        return r;
    }
    int bi = block_of(x->cfg, path[0].start);
    int has_preds = depth < MAX_DEPTH && !x->cfg->unknown[bi] && !x->cfg->ispad[bi] && x->cfg->preds[bi].n;
    if (has_preds) {
        USet *out = NULL;
        int ok = 1;
        Seg *np = malloc(sizeof *np * (size_t)(n + 1));
        memcpy(np + 1, path, sizeof *path * (size_t)n);
        for (int p = 0; p < x->cfg->preds[bi].n; p++) {
            Pred pr = x->cfg->preds[bi].v[p];
            np[0] = (Seg){x->cfg->leaders[block_of(x->cfg, pr.src)], pr.src, pr.taken};
            USet *q = explore(x, np, n + 1, depth + 1);
            if (!q) {
                ok = 0;
                break;
            }
            out = uset_union(j, out, q);
        }
        free(np);
        if (ok) {
            st_free(&st);
            if (!out) {   // no predecessors gave nothing: an empty set
                out = aalloc(&j->ar, sizeof *out);
                out->v = NULL, out->n = 0;
            }
            return out;
        }
    }
    r = solve(j, t, &st, 1);
    st_free(&st);
    return r;
}

static USet *explore_br(J *j, Cfg *cfg, Facts **facts, uint64_t br) {
    Explore x = {j, cfg, facts, bits((uint32_t)word(j->m, br), 5, 5), MAX_PATHS};
    Seg path = {cfg->leaders[block_of(cfg, br)], br, -1};
    USet *out = explore(&x, &path, 1, 0);
    if (!out || !out->n) return NULL;
    for (int i = 0; i < out->n; i++)
        if ((out->v[i] & 3) || !module_in_text(j->m, out->v[i])) return NULL;
    return out;
}

// ---------------------------------------------------------------- per-function resolution

static int is_computed(J *j, uint64_t br, uint64_t entry);

static USet **round_(J *j, uint64_t entry, uint64_t end, const uint64_t *brs, int nbrs, const Tables *tables,
                     const FnPads *pads) {
    Cfg cfg;
    cfg_build(j, &cfg, entry, end, tables, pads);
    USet **out = calloc((size_t)(nbrs ? nbrs : 1), sizeof *out);
    int facts_done = 0;
    Facts **facts = NULL;
    for (int i = 0; i < nbrs; i++) {
        USet *r = explore_br(j, &cfg, NULL, brs[i]);
        if (!r) {
            if (!facts_done) facts = facts_analysis(j, &cfg), facts_done = 1;
            if (facts) r = explore_br(j, &cfg, facts, brs[i]);
        }
        out[i] = r;
    }
    free(facts);
    cfg_free(&cfg);
    return out;
}

static int subset(const USet *a, const USet *b) {   // a <= b (b may be NULL: set())
    int k = 0;
    for (int i = 0; i < a->n; i++) {
        while (b && k < b->n && b->v[k] < a->v[i]) k++;
        if (!b || k >= b->n || b->v[k] != a->v[i]) return 0;
    }
    return 1;
}

static TEntry *tables_get(Tables *t, uint64_t br) {
    for (int i = 0; i < t->n; i++)
        if (t->e[i].br == br) return &t->e[i];
    return NULL;
}

static void tables_put(Tables *t, uint64_t br, const USet *v) {   // tables[br] = v (keeps the key's position)
    TEntry *e = tables_get(t, br);
    if (!e) {
        if (t->n == t->cap) t->e = realloc(t->e, sizeof *t->e * (size_t)(t->cap = t->cap ? t->cap * 2 : 8));
        e = &t->e[t->n++];
        e->br = br;
    }
    e->none = 0;
    e->t = *v;
}

static void tables_del(Tables *t, uint64_t br) {
    for (int i = 0; i < t->n; i++)
        if (t->e[i].br == br) {
            memmove(&t->e[i], &t->e[i + 1], sizeof *t->e * (size_t)(t->n - i - 1));
            t->n--;
            return;
        }
}

static USet **resolve_all(J *j, uint64_t entry, uint64_t end, const uint64_t *brs, int nbrs, const FnPads *pads) {
    Tables tables = {0};
    USet **result = calloc((size_t)(nbrs ? nbrs : 1), sizeof *result);
    for (int round = 0; round < (nbrs ? MAX_ROUNDS : 0); round++) {
        int grown = 0;
        USet **nw = round_(j, entry, end, brs, nbrs, &tables, pads);
        for (int i = 0; i < nbrs; i++) {
            if (!nw[i]) continue;
            TEntry *e = tables_get(&tables, brs[i]);
            if (!subset(nw[i], e ? &e->t : NULL)) {
                USet *u = uset_union(j, e ? &e->t : NULL, nw[i]);
                tables_put(&tables, brs[i], u);
                grown = 1;
            }
        }
        free(nw);
        if (!grown) break;
    }
    char *dead = calloc((size_t)(nbrs ? nbrs : 1), 1);
    for (int round = 0; round < (nbrs ? MAX_ROUNDS : 0); round++) {
        Tables full = {0};
        full.e = malloc(sizeof *full.e * (size_t)nbrs);
        for (int i = 0; i < nbrs; i++) {
            TEntry *e = tables_get(&tables, brs[i]);
            full.e[full.n++] = e ? *e : (TEntry){brs[i], 1, {NULL, 0}};
        }
        USet **nw = round_(j, entry, end, brs, nbrs, &full, pads);
        int nbad = 0;
        int *bad = malloc(sizeof *bad * (size_t)nbrs);
        for (int i = 0; i < nbrs; i++) {
            int fnone = full.e[i].none;
            if ((!nw[i] && !fnone) || (nw[i] && !dead[i] && !subset(nw[i], fnone ? NULL : &full.e[i].t))) bad[nbad++] = i;
        }
        if (!nbad) {
            for (int i = 0; i < nbrs; i++) result[i] = !full.e[i].none ? nw[i] : NULL;
            free(nw), free(bad), free(full.e);
            break;
        }
        for (int q = 0; q < nbad; q++) {
            int i = bad[q];
            if (!nw[i]) {
                tables_del(&tables, brs[i]);
                dead[i] = 1;
            } else {
                TEntry *e = tables_get(&tables, brs[i]);
                tables_put(&tables, brs[i], uset_union(j, e ? &e->t : NULL, nw[i]));
            }
        }
        free(nw), free(bad), free(full.e);
    }
    free(dead), free(tables.e);
    return result;
}

// ---------------------------------------------------------------- is_computed

static int refers(const Module *m, const Ex *e) {
    int has_addr = 0, has_var = 0, sp = 0, cap = 256;
    const Ex **stack = malloc(sizeof *stack * (size_t)cap);
    stack[sp++] = e;
    while (sp) {
        const Ex *x = stack[--sp];
        if (sp + 3 >= cap) stack = realloc(stack, sizeof *stack * (size_t)(cap *= 2));
        if (x->k == K_C) {
            has_addr |= module_in_image(m, x->v);
        } else if (x->k == K_R || x->k == K_U || x->k == K_V || x->k == K_VW || x->k == K_LD) {
            has_var = 1;
            if (x->k == K_LD) {
                has_addr = 1;
                stack[sp++] = x->x[0];
            }
        } else {
            for (int n = 0; n < 3; n++)
                if (x->x[n]) stack[sp++] = x->x[n];
        }
    }
    free(stack);
    return has_addr && has_var;
}

static int is_computed(J *j, uint64_t br, uint64_t entry) {
    uint32_t w = (uint32_t)word(j->m, br);
    if (!is_br(w)) return 0;
    uint64_t s = br;
    while (s > entry && br - s < 4 * MAX_BLOCK && !ends_block((uint32_t)word(j->m, s - 4))) s -= 4;
    Seg path = {s, br, -1};
    St st;
    Ex *t = run_path(j, &path, 1, bits(w, 5, 5), NULL, 0, &st);
    st_free(&st);
    if (t->k == K_C) return module_in_text(j->m, t->v);
    if (t->k == K_ADD || t->k == K_SUB) return refers(j->m, t);
    return 0;
}

// ---------------------------------------------------------------- module indexes

static uint64_t uleb(const uint8_t *img, size_t *o) {
    uint64_t v = 0;
    int sh = 0;
    for (;;) {
        uint8_t b = img[(*o)++];
        if (sh < 64) v |= (uint64_t)(b & 0x7F) << sh;
        sh += 7;
        if (!(b & 0x80)) return v;
    }
}

static int64_t sleb(const uint8_t *img, size_t *o) {
    size_t o0 = *o;
    uint64_t v = uleb(img, o);
    int n = 7 * (int)(*o - o0);
    if (n < 64 && ((v >> (n - 1)) & 1)) return (int64_t)(v - (1ull << n));
    return (int64_t)v;
}

static int64_t enc(const uint8_t *img, size_t *o, int e) {
    if (e == 0xFF) return 0;
    int fmt = e & 0x0F;
    size_t at = *o;
    int64_t v;
    if (fmt == 0x01) {
        v = (int64_t)uleb(img, o);
    } else if (fmt == 0x09) {
        v = sleb(img, o);
    } else {
        int n, sgn;
        switch (fmt) {
        case 0x00: n = 8, sgn = 0; break;
        case 0x02: n = 2, sgn = 0; break;
        case 0x03: n = 4, sgn = 0; break;
        case 0x04: n = 8, sgn = 0; break;
        case 0x0A: n = 2, sgn = 1; break;
        case 0x0B: n = 4, sgn = 1; break;
        case 0x0C: n = 8, sgn = 1; break;
        default:
            fprintf(stderr, "jumptables: DWARF pointer encoding %#x (the Python raises KeyError)\n", e);
            abort();
        }
        uint64_t u = 0;
        for (int i = 0; i < n; i++) u |= (uint64_t)img[*o + (size_t)i] << (8 * i);
        if (sgn && n < 8) u = (uint64_t)sext(u, 8 * n);
        v = (int64_t)u;
        *o += (size_t)n;
    }
    if ((e & 0x70) == 0x10) v += (int64_t)at;
    return v;
}

typedef struct {
    uint64_t pad, lo, hi;
    long seq;
} PadRange;

typedef struct {
    PadRange *v;
    long n, cap;
} PadList;

static void lsda(const uint8_t *img, size_t o, int64_t func, uint64_t base, PadList *pads) {
    int lp_enc = img[o];
    o++;
    int64_t lpstart = enc(img, &o, lp_enc);
    if (lp_enc == 0xFF) lpstart = func;
    int tt_enc = img[o++];
    if (tt_enc != 0xFF) uleb(img, &o);
    int cs_enc = img[o];
    o++;
    uint64_t n = uleb(img, &o);
    size_t stop = o + n;
    while (o < stop) {
        int64_t s = enc(img, &o, cs_enc & 0x0F), ln = enc(img, &o, cs_enc & 0x0F), lp = enc(img, &o, cs_enc & 0x0F);
        uleb(img, &o);
        if (lp) {
            if (pads->n == pads->cap) pads->v = realloc(pads->v, sizeof *pads->v * (size_t)(pads->cap = pads->cap ? pads->cap * 2 : 256));
            pads->v[pads->n] = (PadRange){base + (uint64_t)(lpstart + lp), base + (uint64_t)(func + s), base + (uint64_t)(func + s + ln), pads->n};
            pads->n++;
        }
    }
}

static int cmp_pad(const void *a, const void *b) {
    const PadRange *x = a, *y = b;
    if (x->pad != y->pad) return x->pad < y->pad ? -1 : 1;
    return (x->seq > y->seq) - (x->seq < y->seq);
}

static void landing_pads(JtModule *jm) {
    const Module *m = jm->m;
    const uint8_t *img = m->image;
    size_t len = m->nso.size, hdr = m->nso.eh_start;
    PadList pads = {0};
    if (hdr && hdr < len) {
        size_t o = hdr + 4;
        o = (size_t)enc(img, &o, img[hdr + 1]);
        // cies: offset -> (R, L)
        size_t *cie_off = NULL;
        int *cie_r = NULL, *cie_l = NULL, ncie = 0, capcie = 0;
        while (o + 8 <= len) {
            uint64_t length = img[o] | img[o + 1] << 8 | img[o + 2] << 16 | (uint64_t)img[o + 3] << 24;
            if (length == 0 || length == 0xFFFFFFFF) break;
            size_t nxt = o + 4 + length;
            uint64_t cid = img[o + 4] | img[o + 5] << 8 | img[o + 6] << 16 | (uint64_t)img[o + 7] << 24;
            if (cid == 0) {
                size_t p = o + 9;
                const char *aug = (const char *)img + p;
                size_t al = strlen(aug);
                p += al + 1;
                uleb(img, &p);
                sleb(img, &p);
                if (img[o + 8] == 1) p += 1;
                else uleb(img, &p);
                int R = 0, L = -1;
                if (aug[0] == 'z') {
                    uleb(img, &p);
                    for (size_t q = 1; q < al; q++) {
                        char ch = aug[q];
                        if (ch == 'P') {
                            int e2 = img[p];
                            p++;
                            enc(img, &p, e2);
                        } else if (ch == 'L' || ch == 'R') {
                            if (ch == 'L') L = img[p];
                            else R = img[p];
                            p++;
                        }
                    }
                }
                if (ncie == capcie) {
                    capcie = capcie ? capcie * 2 : 64;
                    cie_off = realloc(cie_off, sizeof *cie_off * (size_t)capcie);
                    cie_r = realloc(cie_r, sizeof *cie_r * (size_t)capcie);
                    cie_l = realloc(cie_l, sizeof *cie_l * (size_t)capcie);
                }
                cie_off[ncie] = o, cie_r[ncie] = R, cie_l[ncie] = L, ncie++;
            } else {
                size_t want = o + 4 - cid;
                int ci = -1;
                for (int q = ncie - 1; q >= 0 && ci < 0; q--)   // later CIEs at the same offset replace (dict)
                    if (cie_off[q] == want) ci = q;
                if (ci >= 0 && cie_l[ci] >= 0) {
                    size_t p = o + 8;
                    int64_t start = enc(img, &p, cie_r[ci]);
                    enc(img, &p, cie_r[ci] & 0x0F);
                    uleb(img, &p);
                    int64_t l = enc(img, &p, cie_l[ci]);
                    if (l) lsda(img, (size_t)l, start, m->base, &pads);
                }
            }
            o = nxt;
        }
        free(cie_off), free(cie_r), free(cie_l);
    }
    // {pad: [ranges]}: grouped by pad, ranges in file order
    qsort(pads.v, (size_t)pads.n, sizeof *pads.v, cmp_pad);
    jm->pad = malloc(sizeof *jm->pad * (size_t)(pads.n + 1));
    jm->pad_off = malloc(sizeof *jm->pad_off * (size_t)(pads.n + 2));
    jm->ranges = malloc(sizeof *jm->ranges * (size_t)(pads.n + 1));
    int np = 0;
    for (long i = 0; i < pads.n; i++) {
        if (!np || jm->pad[np - 1] != pads.v[i].pad) jm->pad_off[np] = (int)i, jm->pad[np++] = pads.v[i].pad;
        jm->ranges[i][0] = pads.v[i].lo, jm->ranges[i][1] = pads.v[i].hi;
    }
    jm->pad_off[np] = (int)pads.n;
    jm->npad = np;
    free(pads.v);
}

typedef struct {
    uint64_t dst, src;
} DS;

static int cmp_ds(const void *a, const void *b) {   // by target; ties by source (the stable argsort's order)
    const DS *x = a, *y = b;
    if (x->dst != y->dst) return x->dst < y->dst ? -1 : 1;
    return (x->src > y->src) - (x->src < y->src);
}

JtModule *jt_module(const Module *m) {
    JtModule *jm = calloc(1, sizeof *jm);
    jm->m = m;
    size_t cap = 1 << 16, n = 0;
    DS *v = malloc(sizeof *v * cap);
    for (size_t i = 0; i < m->nwords; i++) {
        uint32_t w = m->words[i];
        uint64_t pc = m->lo + 4 * i;
        int64_t off;
        if ((w & 0xFC000000) == 0x14000000) off = (int64_t)((w & 0x3FFFFFF) ^ 0x2000000) - 0x2000000;
        else if ((w & 0xFF000010) == 0x54000000 || (w & 0x7E000000) == 0x34000000) off = (int64_t)(((w >> 5) & 0x7FFFF) ^ 0x40000) - 0x40000;
        else if ((w & 0x7E000000) == 0x36000000) off = (int64_t)(((w >> 5) & 0x3FFF) ^ 0x2000) - 0x2000;
        else continue;
        if (n == cap) v = realloc(v, sizeof *v * (cap *= 2));
        v[n++] = (DS){pc + (uint64_t)(4 * off), pc};
    }
    qsort(v, n, sizeof *v, cmp_ds);
    jm->dst = malloc(sizeof *jm->dst * (n ? n : 1));
    jm->src = malloc(sizeof *jm->src * (n ? n : 1));
    for (size_t i = 0; i < n; i++) jm->dst[i] = v[i].dst, jm->src[i] = v[i].src;
    jm->nbr = n;
    free(v);
    landing_pads(jm);
    return jm;
}

void jt_module_free(JtModule *jm) {
    if (!jm) return;
    free(jm->dst), free(jm->src), free(jm->pad), free(jm->pad_off), free(jm->ranges);
    free(jm);
}

// ---------------------------------------------------------------- interface

int jt_function(JtModule *jm, uint64_t entry, uint64_t end, JtBr **out) {
    J j;
    memset(&j, 0, sizeof j);
    j.jm = jm, j.m = jm->m;
    int nall = 0, cap = 8;
    JtBr *res = malloc(sizeof *res * (size_t)cap);
    uint64_t *brs = malloc(sizeof *brs * (size_t)cap);
    int nbrs = 0;
    for (uint64_t a = entry; a < end; a += 4) {
        if (!is_br((uint32_t)word(jm->m, a))) continue;
        if (nall == cap) {
            cap *= 2;
            res = realloc(res, sizeof *res * (size_t)cap);
            brs = realloc(brs, sizeof *brs * (size_t)cap);
        }
        res[nall] = (JtBr){a, is_computed(&j, a, entry), NULL, 0};
        if (res[nall].computed) brs[nbrs++] = a;
        nall++;
    }
    if (nbrs) {
        // the function's pads
        FnPads pads = {0};
        pads.pad = malloc(sizeof *pads.pad * (size_t)(jm->npad + 1));
        pads.ranges = malloc(sizeof *pads.ranges * (size_t)(jm->npad + 1));
        pads.nranges = malloc(sizeof *pads.nranges * (size_t)(jm->npad + 1));
        Range *rbuf = malloc(sizeof *rbuf * (size_t)(jm->pad_off[jm->npad] + 1));
        int rb = 0;
        for (int i = 0; i < jm->npad; i++) {
            if (!(entry <= jm->pad[i] && jm->pad[i] < end)) continue;
            pads.pad[pads.n] = jm->pad[i];
            pads.ranges[pads.n] = &rbuf[rb];
            pads.nranges[pads.n] = jm->pad_off[i + 1] - jm->pad_off[i];
            for (int q = jm->pad_off[i]; q < jm->pad_off[i + 1]; q++) rbuf[rb++] = (Range){jm->ranges[q][0], jm->ranges[q][1]};
            pads.n++;
        }
        j.budget = MAX_STEPS;
        USet **r = NULL;
        if (!setjmp(j.exhausted)) r = resolve_all(&j, entry, end, brs, nbrs, &pads);
        // exhausted: every table unresolved (the allocations inside resolve_all leak into the arena or the heap; the
        // heap ones are small and rare: past the budget)
        int bi = 0;
        for (int i = 0; i < nall; i++) {
            if (!res[i].computed) continue;
            USet *t = r ? r[bi] : NULL;
            bi++;
            if (t && t->n && t->v[0] >= entry && t->v[t->n - 1] < end) {
                res[i].targets = malloc(sizeof *res[i].targets * (size_t)t->n);
                memcpy(res[i].targets, t->v, sizeof *t->v * (size_t)t->n);
                res[i].ntargets = t->n;
            }
        }
        free(r), free(pads.pad), free(pads.ranges), free(pads.nranges), free(rbuf);
    }
    free(brs);
    afree(&j.ar);
    *out = res;
    return nall;
}

void jt_brs_free(JtBr *b, int n) {
    for (int i = 0; i < n; i++) free(b[i].targets);
    free(b);
}
