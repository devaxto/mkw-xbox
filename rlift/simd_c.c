// C port of recomp/simd_c.py (adapted there from LAS Recomp tools/simd_c.py @ da35b83, MIT, Copyright (c) 2026
// Peiikai): FP / AdvSIMD / crypto / CRC32 lowered to C over the Cpu struct and runtime/simd.h. The comments there say
// why; the text built here must match it byte for byte (rlift/check.py --stages lift).
#include "lift_util.h"

#include <stdio.h>
#include <string.h>

#define F(...) lx_fmt(x, __VA_ARGS__)
#define UNS(...) lx_unsupported(x, __VA_ARGS__)
#define X(r) lx_X(x, r)
#define XS(r) lx_XS(x, r)
#define W(r) lx_W(x, r)

static const char *const VU[] = {"vu8", "vu16", "vu32", "vu64"};
static const char *const VSN[] = {"vs8", "vs16", "vs32", "vs64"};
static const char *const UT[] = {"uint8_t", "uint16_t", "uint32_t", "uint64_t"};
static const char *const COND_UPPER[] = {"EQ", "NE", "CS", "CC", "MI", "PL", "VS", "VC",
                                         "HI", "LS", "GE", "LT", "GT", "LE", "AL", "NV"};

// FT[sz]: (F, VT, VU, T, SF, SU, SET)
typedef struct {
    const char *f, *vt, *vu, *t, *sf, *su, *set, *fup;
} Ft;
static const Ft FT[2] = {{"s", "vf32", "vu32", "float", "VSF32", "VS32", "FP_SETS", "S"},
                         {"d", "vf64", "vu64", "double", "VSF64", "VS64", "FP_SETD", "D"}};

static void out(Lx *x, const char *code) { x->out->kind = INSN_OP, x->out->code = lx_keep(code); }

static const char *lop(Lx *x, const char *name, int u) { return F("LOP_%s%s", name, u ? " | LOP_U" : ""); }
static const char *VR(Lx *x, const char *T, int n) { return F("VREG(%s, %d)", T, n); }
static const char *VQ(Lx *x, const char *T, int Q, int n) { return Q ? F("VREG(%s, %d)", T, n) : F("VQ(%s, 0, %d)", T, n); }
static const char *VWr(Lx *x, const char *T, int Q, int d, const char *e) { return F("VW(%s, %d, %d, %s);", T, Q, d, e); }
static const char *condx(Lx *x, int c) { return c < 14 ? F("COND_%s(c)", COND_UPPER[c]) : "1"; }

static const char *gen(Lx *x, const char *op, int sz, int ne, int d, int szd, int offd, int keep, int n, int szn,
                       int offn, int m, int szm, int offm, int bidx, uint64_t bimm) {
    return F("sl_gen(c, %s, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d, %s);", op, sz, ne, d, szd, offd, keep,
             n, szn, offn, m, szm, offm, bidx, lx_hx(x, bimm));
}

static const char *same(Lx *x, const char *op, int sz, int ne, int d, int n, int m, uint64_t bimm, int bidx) {
    return gen(x, op, sz, ne, d, sz, 0, 0, n, sz, 0, m, sz, 0, bidx, bimm);
}
#define SAME2(op, sz, ne, d, n) same(x, op, sz, ne, d, n, -1, 0, -1)
#define SAME3(op, sz, ne, d, n, m) same(x, op, sz, ne, d, n, m, 0, -1)

static int lanes(int Q, int sz) { return (8 << Q) >> sz; }

static const char *shuf(Lx *x, const char *a, const char *b, const int *idx, int cnt) {
    LxBuf s = {0};
    lx_cat(x, &s, F("SHUF(%s, %s", a, b));
    for (int i = 0; i < cnt; i++) lx_cat(x, &s, F(", %d", idx[i]));
    lx_cat(x, &s, ")");
    return s.s;
}

static const char *u128(Lx *x, unsigned __int128 v) {
    uint64_t lo = (uint64_t)v, hi = (uint64_t)(v >> 64);
    return hi ? F("((u128)%s << 64 | %s)", lx_hx(x, hi), lx_hx(x, lo)) : lx_hx(x, lo);
}

static int bit_length(uint64_t v) {
    int n = 0;
    while (v) n++, v >>= 1;
    return n;
}

static uint64_t vfp_expand_imm(int imm8, int N) {
    int E = N == 32 ? 8 : 11, Fb = N - E - 1;
    uint64_t sign = imm8 >> 7, b6 = (imm8 >> 6) & 1;
    uint64_t exp = ((b6 ^ 1) << (E - 1)) | ((b6 ? (1ull << (E - 3)) - 1 : 0) << 2) | ((imm8 >> 4) & 3);
    uint64_t frac = (uint64_t)(imm8 & 15) << (Fb - 4);
    return (sign << (N - 1)) | (exp << Fb) | frac;
}

static uint64_t simd_expand_imm(int op, int cmode, uint64_t imm8) {
    int c = cmode >> 1;
    uint64_t imm = 0;
    switch (c) {
    case 0: return (imm8 << 32) | imm8;
    case 1: return ((imm8 << 8) << 32) | (imm8 << 8);
    case 2: return ((imm8 << 16) << 32) | (imm8 << 16);
    case 3: return ((imm8 << 24) << 32) | (imm8 << 24);
    case 4:
        for (int s = 0; s < 64; s += 16) imm += imm8 << s;
        return imm;
    case 5:
        for (int s = 0; s < 64; s += 16) imm += (imm8 << 8) << s;
        return imm;
    case 6: {
        uint64_t v = !(cmode & 1) ? ((imm8 << 8) | 0xFF) : ((imm8 << 16) | 0xFFFF);
        return (v << 32) | v;
    }
    }
    if (!(cmode & 1) && !op) {
        for (int s = 0; s < 64; s += 8) imm += imm8 << s;
        return imm;
    }
    if (!(cmode & 1) && op) {
        for (int i = 0; i < 8; i++)
            if ((imm8 >> i) & 1) imm |= 0xFFull << (8 * i);
        return imm;
    }
    if ((cmode & 1) && !op) {
        uint64_t v = vfp_expand_imm((int)imm8, 32);
        return (v << 32) | v;
    }
    return vfp_expand_imm((int)imm8, 64);
}

// ---------------------------------------------------------------- crypto

static const char *crypto_aes(Lx *x, uint32_t w) {
    if (BITS(w, 22, 2)) UNS("aes size");
    int opc = BITS(w, 12, 5);
    if (opc < 4 || opc > 7) UNS("aes opcode");
    return F("sv_aes(c, %d, %d, %d);", opc - 4, BITS(w, 0, 5), BITS(w, 5, 5));
}

static const char *crypto_sha3(Lx *x, uint32_t w) {
    if (BITS(w, 22, 2)) UNS("sha size");
    int opc = BITS(w, 12, 3), d = BITS(w, 0, 5), n = BITS(w, 5, 5), m = BITS(w, 16, 5);
    if (opc < 3) return F("sv_sha1hash(c, %d, %d, %d, %d);", opc, d, n, m);
    if (opc == 3) return F("sv_sha_misc(c, 0, %d, %d, %d);", d, n, m);
    if (opc == 4 || opc == 5) return F("sv_sha256hash(c, %d, %d, %d, %d);", opc == 4, d, n, m);
    if (opc == 6) return F("sv_sha_misc(c, 3, %d, %d, %d);", d, n, m);
    UNS("sha3 opcode");
}

static const char *crypto_sha2(Lx *x, uint32_t w) {
    if (BITS(w, 22, 2)) UNS("sha size");
    int opc = BITS(w, 12, 5), d = BITS(w, 0, 5), n = BITS(w, 5, 5);
    int op = opc == 0 ? 4 : opc == 1 ? 1 : opc == 2 ? 2 : -1;
    if (op < 0) UNS("sha2 opcode");
    return F("sv_sha_misc(c, %d, %d, %d, 0);", op, d, n);
}

// ---------------------------------------------------------------- copy / permute / table

static void imm5_split(Lx *x, int imm5, int *sz, int *idx) {
    if (!(imm5 & 15)) UNS("copy imm5");
    *sz = bit_length((uint64_t)(imm5 & -imm5)) - 1;
    *idx = imm5 >> (*sz + 1);
}

static const char *const PTR[] = {"uint8_t", "sa16", "sa32", "sa64"};

static const char *scalar_copy(Lx *x, uint32_t w) {
    if (BITS(w, 29, 1) || BITS(w, 11, 4)) UNS("scalar copy");
    int sz, idx;
    imm5_split(x, BITS(w, 16, 5), &sz, &idx);
    if (sz > 3) UNS("scalar dup size");
    return F("c->v[%d] = ((%s *)&c->v[%d])[%d];", BITS(w, 0, 5), PTR[sz], BITS(w, 5, 5), idx);
}

static const char *copy(Lx *x, uint32_t w) {
    int Q = BITS(w, 30, 1), op = BITS(w, 29, 1), imm4 = BITS(w, 11, 4), d = BITS(w, 0, 5), n = BITS(w, 5, 5);
    int sz, idx;
    imm5_split(x, BITS(w, 16, 5), &sz, &idx);
    if (sz > 3) UNS("copy size");
    const char *P = PTR[sz];
    if (op) {
        if (!Q) UNS("ins elem Q");
        return F("((%s *)&c->v[%d])[%d] = ((%s *)&c->v[%d])[%d];", P, d, idx, P, n, imm4 >> sz);
    }
    if (imm4 == 0) {
        if (sz == 3 && !Q) UNS("dup 1d");
        int nl = 16 >> sz, ix[16];
        for (int i = 0; i < nl; i++) ix[i] = idx;
        return VWr(x, VU[sz], Q, d, shuf(x, VR(x, VU[sz], n), VR(x, VU[sz], n), ix, nl));
    }
    if (imm4 == 1) {
        if (sz == 3 && !Q) UNS("dup 1d");
        return VWr(x, VU[sz], Q, d, F("(%s){} + (%s)%s", VU[sz], UT[sz], X(n)));
    }
    if (imm4 == 3) {
        if (!Q) UNS("ins Q");
        return F("((%s *)&c->v[%d])[%d] = (%s)%s;", P, d, idx, UT[sz], X(n));
    }
    if (imm4 == 5) {
        if (sz >= 2 + Q) UNS("smov size");
        static const char *const st[] = {"int8_t", "int16_t", "int32_t"};
        return lx_set_reg(x, Q, d, F("(uint64_t)(int64_t)(%s)((%s *)&c->v[%d])[%d]", st[sz], P, n, idx), 0);
    }
    if (imm4 == 7) {
        if ((Q && sz != 3) || (!Q && sz == 3)) UNS("umov size");
        return lx_set_reg(x, Q, d, F("((%s *)&c->v[%d])[%d]", P, n, idx), 0);
    }
    UNS("copy imm4");
}

static const char *permute(Lx *x, uint32_t w) {
    int Q = BITS(w, 30, 1), sz = BITS(w, 22, 2), m = BITS(w, 16, 5), opc = BITS(w, 12, 3), n = BITS(w, 5, 5),
        d = BITS(w, 0, 5);
    if (opc == 0 || opc == 4 || (sz == 3 && !Q)) UNS("permute");
    int ne = lanes(Q, sz), NL = 16 >> sz, part = opc >> 2, kind = opc & 3, idx[16], k = 0;
    for (int i = 0; i < ne; i++) {
        if (kind == 1) {
            int j = 2 * i + part;
            idx[k++] = j < ne ? j : NL + j - ne;
        } else if (kind == 2) {
            int p = i & ~1;
            idx[k++] = !(i & 1) ? p + part : NL + p + part;
        } else {
            int base = part * ne / 2;
            idx[k++] = !(i & 1) ? base + i / 2 : NL + base + i / 2;
        }
    }
    while (k < NL) idx[k++] = 0;
    return VWr(x, VU[sz], Q, d, shuf(x, VR(x, VU[sz], n), VR(x, VU[sz], m), idx, NL));
}

static const char *ext(Lx *x, uint32_t w) {
    int Q = BITS(w, 30, 1), m = BITS(w, 16, 5), imm4 = BITS(w, 11, 4), n = BITS(w, 5, 5), d = BITS(w, 0, 5);
    if (BITS(w, 22, 2) || (!Q && imm4 >= 8)) UNS("ext");
    int idx[16];
    if (Q) {
        for (int i = 0; i < 16; i++) idx[i] = imm4 + i;
    } else {
        for (int i = 0; i < 8; i++) idx[i] = imm4 + i < 8 ? imm4 + i : 16 + imm4 + i - 8;
        for (int i = 8; i < 16; i++) idx[i] = 0;
    }
    return VWr(x, "vu8", Q, d, shuf(x, VR(x, "vu8", n), VR(x, "vu8", m), idx, 16));
}

static const char *tbl(Lx *x, uint32_t w) {
    if (BITS(w, 22, 2)) UNS("tbl op2");
    return F("sv_tbl(c, %d, %d, %d, %d, %d, %d);", BITS(w, 30, 1), BITS(w, 13, 2), BITS(w, 12, 1), BITS(w, 0, 5),
             BITS(w, 5, 5), BITS(w, 16, 5));
}

// ---------------------------------------------------------------- three same

static void pair_idx(int Q, int sz, int *ev, int *od, int *cnt) {
    int ne = lanes(Q, sz), NL = 16 >> sz, src[32];
    for (int i = 0; i < ne; i++) src[i] = i, src[ne + i] = NL + i;
    for (int k = 0; k < ne; k++) ev[k] = src[2 * k], od[k] = src[2 * k + 1];
    for (int k = ne; k < NL; k++) ev[k] = od[k] = ne % NL;
    *cnt = NL;
}

static const char *three_same_fp(Lx *x, uint32_t w, int scalar);

static const char *three_same_scalar(Lx *x, int U, int sz, int opc, int d, int n, int m) {
    if (opc == 1 || opc == 5) {
        const char *op = opc == 1 ? (U ? "UQADD" : "SQADD") : (U ? "UQSUB" : "SQSUB");
        return SAME3(lop(x, op, 0), sz, 1, d, n, m);
    }
    if (opc == 9 || opc == 11) return SAME3(lop(x, opc == 9 ? "QSHL" : "QRSHL", U), sz, 1, d, n, m);
    if (opc == 22) {
        if (sz != 1 && sz != 2) UNS("sqdmulh size");
        return SAME3(lop(x, U ? "SQRDMULH" : "SQDMULH", 0), sz, 1, d, n, m);
    }
    if (sz != 3) UNS("scalar 3same size");
    const char *a = F("VS64(%d)", n), *b = F("VS64(%d)", m);
    const char *sa = F("(int64_t)VS64(%d)", n), *sb = F("(int64_t)VS64(%d)", m);
    const char *xa = U ? a : sa, *yb = U ? b : sb;
    if (opc == 6) return F("c->v[%d] = (%s > %s) ? ~0ull : 0;", d, xa, yb);
    if (opc == 7) return F("c->v[%d] = (%s >= %s) ? ~0ull : 0;", d, xa, yb);
    if (opc == 8 || opc == 10) return SAME3(lop(x, opc == 8 ? "SHL" : "RSHL", U), 3, 1, d, n, m);
    if (opc == 16) return F("c->v[%d] = (uint64_t)(%s %s %s);", d, a, U ? "-" : "+", b);
    if (opc == 17)
        return U ? F("c->v[%d] = (%s == %s) ? ~0ull : 0;", d, a, b) : F("c->v[%d] = (%s & %s) ? ~0ull : 0;", d, a, b);
    UNS("scalar 3same opcode");
}

static const char *three_same(Lx *x, uint32_t w, int scalar) {
    int Q = BITS(w, 30, 1), U = BITS(w, 29, 1), sz = BITS(w, 22, 2), m = BITS(w, 16, 5), opc = BITS(w, 11, 5),
        n = BITS(w, 5, 5), d = BITS(w, 0, 5);
    if (opc >= 24) return three_same_fp(x, w, scalar);
    if (scalar) return three_same_scalar(x, U, sz, opc, d, n, m);
    if (sz == 3 && !Q && opc != 3) UNS("3same 1d");
    int ne = lanes(Q, sz);
    const char *T = VU[sz], *S = VSN[sz];
    const char *a = VR(x, T, n), *b = VR(x, T, m), *o = VR(x, T, d), *sa = VR(x, S, n), *sb = VR(x, S, m);
    const char *xa = U ? a : sa, *yb = U ? b : sb;
    if ((opc == 0 || opc == 2 || opc == 4 || opc == 14 || opc == 15 || opc == 12 || opc == 13) && sz == 3)
        UNS("3same size");
    if (opc == 0) return SAME3(lop(x, "HADD", U), sz, ne, d, n, m);
    if (opc == 1) return VWr(x, T, Q, d, F("(%s)__builtin_elementwise_add_sat(%s, %s)", T, xa, yb));
    if (opc == 2) return SAME3(lop(x, "RHADD", U), sz, ne, d, n, m);
    if (opc == 3) {
        const char *a64 = VR(x, "vu64", n), *b64 = VR(x, "vu64", m), *o64 = VR(x, "vu64", d), *e;
        if (!U) {
            if (sz == 0) e = F("%s & %s", a64, b64);
            else if (sz == 1) e = F("%s & ~%s", a64, b64);
            else if (sz == 2) e = F("%s | %s", a64, b64);
            else e = F("%s | ~%s", a64, b64);
        } else {
            if (sz == 0) e = F("%s ^ %s", a64, b64);
            else if (sz == 1) e = F("(%s & %s) | (~%s & %s)", o64, a64, o64, b64);
            else if (sz == 2) e = F("(%s & ~%s) | (%s & %s)", o64, b64, a64, b64);
            else e = F("(%s & %s) | (%s & ~%s)", o64, b64, a64, b64);
        }
        return VWr(x, "vu64", Q, d, e);
    }
    if (opc == 4) return SAME3(lop(x, "HSUB", U), sz, ne, d, n, m);
    if (opc == 5) return VWr(x, T, Q, d, F("(%s)__builtin_elementwise_sub_sat(%s, %s)", T, xa, yb));
    if (opc == 6) return VWr(x, T, Q, d, F("(%s)(%s > %s)", T, xa, yb));
    if (opc == 7) return VWr(x, T, Q, d, F("(%s)(%s >= %s)", T, xa, yb));
    if (opc >= 8 && opc <= 11) {
        static const char *const nm[] = {"SHL", "QSHL", "RSHL", "QRSHL"};
        return SAME3(lop(x, nm[opc - 8], U), sz, ne, d, n, m);
    }
    if (opc == 12) return VWr(x, T, Q, d, F("(%s)__builtin_elementwise_max(%s, %s)", T, xa, yb));
    if (opc == 13) return VWr(x, T, Q, d, F("(%s)__builtin_elementwise_min(%s, %s)", T, xa, yb));
    if (opc == 14 || opc == 15) {
        const char *e = F("(%s)__builtin_elementwise_max(%s, %s) - (%s)__builtin_elementwise_min(%s, %s)", T, xa, yb, T, xa, yb);
        return VWr(x, T, Q, d, opc == 15 ? F("%s + (%s)", o, e) : e);
    }
    if (opc == 16) return VWr(x, T, Q, d, F("%s %s %s", a, U ? "-" : "+", b));
    if (opc == 17) return VWr(x, T, Q, d, U ? F("(%s)(%s == %s)", T, a, b) : F("(%s)((%s & %s) != 0)", T, a, b));
    if (sz == 3 && opc != 23) UNS("3same size");
    if (opc == 18) return VWr(x, T, Q, d, F("%s %s %s * %s", o, U ? "-" : "+", a, b));
    if (opc == 19) {
        if (U) {
            if (sz) UNS("pmul size");
            return SAME3(lop(x, "PMUL", 0), 0, ne, d, n, m);
        }
        return VWr(x, T, Q, d, F("%s * %s", a, b));
    }
    if (opc == 20 || opc == 21 || opc == 23) {
        if (opc == 23 && U) UNS("addp U");
        int ev[16], od[16], cnt;
        pair_idx(Q, sz, ev, od, &cnt);
        const char *A = (U || opc == 23) ? a : sa, *B = (U || opc == 23) ? b : sb;
        const char *L = shuf(x, A, B, ev, cnt), *R = shuf(x, A, B, od, cnt);
        if (opc == 23) return VWr(x, T, Q, d, F("(%s)(%s + %s)", T, L, R));
        return VWr(x, T, Q, d, F("(%s)__builtin_elementwise_%s(%s, %s)", T, opc == 20 ? "max" : "min", L, R));
    }
    if (opc == 22) {
        if (sz != 1 && sz != 2) UNS("sqdmulh size");
        return SAME3(lop(x, U ? "SQRDMULH" : "SQDMULH", 0), sz, ne, d, n, m);
    }
    UNS("3same opcode");
}

// FOP3 / FPAIRV / FCMP3 of simd_c.py, keyed by (U, a, opcode).
static const char *fop3(int U, int a, int opc) {
    if (!U && !a && opc == 24) return "FOP_MAXNM";
    if (!U && !a && opc == 26) return "FOP_ADD";
    if (!U && !a && opc == 27) return "FOP_MULX";
    if (!U && !a && opc == 30) return "FOP_MAX";
    if (!U && !a && opc == 31) return "FOP_RECPS";
    if (!U && a && opc == 24) return "FOP_MINNM";
    if (!U && a && opc == 26) return "FOP_SUB";
    if (!U && a && opc == 30) return "FOP_MIN";
    if (!U && a && opc == 31) return "FOP_RSQRTS";
    if (U && !a && opc == 27) return "FOP_MUL";
    if (U && !a && opc == 31) return "FOP_DIV";
    if (U && a && opc == 26) return "FOP_ABD";
    return NULL;
}
static const char *fpairv(int U, int a, int opc) {
    if (U && !a && opc == 24) return "FOP_MAXNM";
    if (U && a && opc == 24) return "FOP_MINNM";
    if (U && !a && opc == 26) return "FOP_ADD";
    if (U && !a && opc == 30) return "FOP_MAX";
    if (U && a && opc == 30) return "FOP_MIN";
    return NULL;
}
static int fcmp3(int U, int a, int opc) {
    if (!U && !a && opc == 28) return 0;
    if (U && !a && opc == 28) return 1;
    if (U && a && opc == 28) return 2;
    if (U && !a && opc == 29) return 3;
    if (U && a && opc == 29) return 4;
    return -1;
}

static const char *three_same_fp(Lx *x, uint32_t w, int scalar) {
    int Q = BITS(w, 30, 1), U = BITS(w, 29, 1), a_ = BITS(w, 23, 1), sz = BITS(w, 22, 1), m = BITS(w, 16, 5),
        opc = BITS(w, 11, 5), n = BITS(w, 5, 5), d = BITS(w, 0, 5);
    if (!scalar && sz && !Q) UNS("fp 2d Q");
    const Ft *t = &FT[sz];
    int cop = fcmp3(U, a_, opc);
    if (cop >= 0) {
        if (scalar)
            return F("c->v[%d] = (%s)vcmp_%s(c, %d, (%s){%s(%d)}, (%s){%s(%d)})[0];", d, UT[2 + sz], t->f, cop, t->vt,
                     t->sf, n, t->vt, t->sf, m);
        return VWr(x, t->vu, Q, d, F("vcmp_%s(c, %d, %s, %s)", t->f, cop, VQ(x, t->vt, Q, n), VQ(x, t->vt, Q, m)));
    }
    if (scalar) {
        if (!((!U && !a_ && opc == 27) || (!U && !a_ && opc == 31) || (!U && a_ && opc == 31) || (U && a_ && opc == 26)))
            UNS("scalar fp 3same");
        const char *fop = fop3(U, a_, opc);
        const char *xa = (!strcmp(fop, "FOP_RECPS") || !strcmp(fop, "FOP_RSQRTS")) ? F("neg_%s(%s(%d))", t->f, t->sf, n)
                                                                                   : F("%s(%d)", t->sf, n);
        return F("%s(%d, op_%s(c, %s, %s, %s(%d), 0));", t->set, d, t->f, fop, xa, t->sf, m);
    }
    const char *A = VQ(x, t->vt, Q, n), *B = VQ(x, t->vt, Q, m);
    const char *pv = fpairv(U, a_, opc);
    if (pv) {
        int ev[16], od[16], cnt;
        pair_idx(Q, 2 + sz, ev, od, &cnt);
        return F("SV_FOP_%s(%s, %d, %d, %s, %s, (%s){});", t->fup, pv, Q, d, shuf(x, A, B, ev, cnt),
                 shuf(x, A, B, od, cnt), t->vt);
    }
    if (U == 0 && opc == 25)
        return F("SV_FOP_%s(FOP_MADD, %d, %d, %s, %s, %s);", t->fup, Q, d, VQ(x, t->vt, Q, d),
                 a_ ? F("vneg_%s(%s)", t->f, A) : A, B);
    const char *fop = fop3(U, a_, opc);
    if (!fop) UNS("fp 3same opcode");
    if (!strcmp(fop, "FOP_RECPS") || !strcmp(fop, "FOP_RSQRTS")) A = F("vneg_%s(%s)", t->f, A);
    return F("SV_FOP_%s(%s, %d, %d, %s, %s, (%s){});", t->fup, fop, Q, d, A, B, t->vt);
}

// ---------------------------------------------------------------- three different

static const char *three_diff(Lx *x, uint32_t w, int scalar) {
    int Q = BITS(w, 30, 1), U = BITS(w, 29, 1), sz = BITS(w, 22, 2), m = BITS(w, 16, 5), opc = BITS(w, 12, 4),
        n = BITS(w, 5, 5), d = BITS(w, 0, 5);
    if (scalar) {
        if (U || (opc != 9 && opc != 11 && opc != 13) || (sz != 1 && sz != 2)) UNS("scalar 3diff");
        const char *op = opc == 9 ? "SQDMLAL" : opc == 11 ? "SQDMLSL" : "SQDMULL";
        return gen(x, lop(x, op, 0), sz, 1, d, sz + 1, 0, 0, n, sz, 0, m, sz, 0, -1, 0);
    }
    if (opc == 14) {
        if (U) UNS("pmull U");
        if (sz == 3) return F("sl_pmull64(c, %d, %d, %d, %d);", Q, d, n, m);
        if (sz) UNS("pmull size");
    }
    if (sz == 3 || opc == 15) UNS("3diff size");
    int ne = 8 >> sz, off = Q * ne;
    if (opc == 4 || opc == 6) {
        static const char *const nm[] = {"ADDHN", "RADDHN", "SUBHN", "RSUBHN"};
        return gen(x, lop(x, nm[(opc == 6) * 2 + U], 0), sz, ne, d, sz, off, Q, n, sz + 1, 0, m, sz + 1, 0, -1, 0);
    }
    if (opc == 1 || opc == 3)
        return gen(x, lop(x, opc == 1 ? "ADDW" : "SUBW", U), sz, ne, d, sz + 1, 0, 0, n, sz + 1, 0, m, sz, off, -1, 0);
    const char *op;
    switch (opc) {
    case 0: op = "ADDL"; break;
    case 2: op = "SUBL"; break;
    case 5: op = "ABAL"; break;
    case 7: op = "ABDL"; break;
    case 8: op = "MLAL"; break;
    case 10: op = "MLSL"; break;
    case 12: op = "MULL"; break;
    case 9: op = "SQDMLAL"; break;
    case 11: op = "SQDMLSL"; break;
    case 13: op = "SQDMULL"; break;
    default: op = "PMULL"; break;   // 14
    }
    int sqd = !strncmp(op, "SQD", 3), pm = !strncmp(op, "PM", 2);
    if (sqd && (U || (sz != 1 && sz != 2))) UNS("sqdmull");
    return gen(x, lop(x, op, (sqd || pm) ? 0 : U), sz, ne, d, sz + 1, 0, 0, n, sz, off, m, sz, off, -1, 0);
}

// ---------------------------------------------------------------- two-register misc

static const char *misc2_fp(Lx *x, uint32_t w, int scalar) {
    int Q = BITS(w, 30, 1), U = BITS(w, 29, 1), a_ = BITS(w, 23, 1), sz = BITS(w, 22, 1), opc = BITS(w, 12, 5),
        n = BITS(w, 5, 5), d = BITS(w, 0, 5);
    const Ft *t = &FT[sz];
    if (opc == 22 || opc == 23) {
        if (a_) UNS("fcvtn a");
        if (opc == 22 && U) {
            if (!sz) UNS("fcvtxn size");
            if (scalar) return F("FP_SETS(%d, simd_d2s_odd(c, VSF64(%d)));", d, n);
            return F("sv_fcvtn(c, 1, %d, 1, %d, %d);", Q, d, n);
        }
        if (scalar || U) UNS("fcvtn/l");
        if (opc == 22) return F("sv_fcvtn(c, %d, %d, 0, %d, %d);", sz, Q, d, n);
        return F("sv_fcvtl(c, %d, %d, %d, %d);", sz, Q, d, n);
    }
    if (!scalar && sz && !Q) UNS("fp misc 2d Q");
    const char *xv = VQ(x, t->vt, Q, n);
    if (opc >= 12 && opc <= 15) {
        if (!a_) UNS("fp16 misc");
        if (opc == 15) {
            if (scalar) UNS("scalar fabs");
            const char *mask = !sz ? "0x80000000u" : "0x8000000000000000ull";
            return VWr(x, t->vu, Q, d, U ? F("%s ^ %s", VR(x, t->vu, n), mask) : F("%s & ~%s", VR(x, t->vu, n), mask));
        }
        int op, swap;
        if (opc == 12 && !U) op = 2, swap = 0;
        else if (opc == 12 && U) op = 1, swap = 0;
        else if (opc == 13 && !U) op = 0, swap = 0;
        else if (opc == 13 && U) op = 1, swap = 1;
        else if (opc == 14 && !U) op = 2, swap = 1;
        else UNS("fcm zero");
        const char *a, *b;
        if (scalar) {
            a = F("(%s){%s(%d)}", t->vt, t->sf, n), b = F("(%s){}", t->vt);
            if (swap) { const char *s = a; a = b; b = s; }
            return F("c->v[%d] = (%s)vcmp_%s(c, %d, %s, %s)[0];", d, UT[2 + sz], t->f, op, a, b);
        }
        a = xv, b = F("(%s){}", t->vt);
        if (swap) { const char *s = a; a = b; b = s; }
        return VWr(x, t->vu, Q, d, F("vcmp_%s(c, %d, %s, %s)", t->f, op, a, b));
    }
    if (opc == 31) {
        if (!a_) UNS("fp misc 11111");
        if (U) {
            if (scalar) UNS("scalar fsqrt");
            return F("SV_FOP_%s(FOP_SQRT, %d, %d, %s, %s, (%s){});", t->fup, Q, d, xv, xv, t->vt);
        }
        if (!scalar) UNS("vector frecpx");
        return F("%s(%d, recpx_%s(c, %s(%d)));", t->set, d, t->f, t->sf, n);
    }
    if (opc == 24 || opc == 25) {
        if (scalar) UNS("scalar frint");
        int k = opc & 1, rm = -1;
        if (!U && !a_ && !k) rm = 0;
        else if (!U && !a_ && k) rm = 2;
        else if (!U && a_ && !k) rm = 1;
        else if (!U && a_ && k) rm = 3;
        else if (U && !a_ && !k) rm = 4;
        else if (U && !a_ && k) rm = 5;
        else if (U && a_ && k) rm = 6;
        if (rm < 0) UNS("frint");
        return VWr(x, t->vt, Q, d, F("vfrint_%s(c, %s, %d)", t->f, xv, rm));
    }
    if (opc == 26 || opc == 27 || (opc == 28 && !a_)) {
        int rm = opc == 26 ? a_ : opc == 27 ? 2 + a_ : 4;
        if (scalar) return F("c->v[%d] = (%s)toint_%s(c, %s(%d), %d, 0, %d, %d);", d, UT[2 + sz], t->f, t->sf, n, rm, 32 << sz, U);
        return VWr(x, t->vu, Q, d, F("vtoint_%s(c, %s, %d, 0, %d)", t->f, xv, rm, U));
    }
    if (opc == 28) {
        if (scalar || sz) UNS("urecpe");
        return SAME2(lop(x, U ? "URSQRTE" : "URECPE", 0), 2, lanes(Q, 2), d, n);
    }
    if (opc == 29) {
        if (!a_) {
            if (scalar) return F("%s(%d, fromint_%s(c, %s(%d), %d, %d, 0));", t->set, d, t->f, t->su, n, 32 << sz, U);
            return VWr(x, t->vt, Q, d, F("vfromint_%s(c, %s, 0, %d)", t->f, VR(x, t->vu, n), U));
        }
        if (scalar) return F("%s(%d, %s_%s(c, %s(%d)));", t->set, d, U ? "rsqrte" : "recpe", t->f, t->sf, n);
        return VWr(x, t->vt, Q, d, F("v%s_%s(c, %s)", U ? "rsqrte" : "recpe", t->f, xv));
    }
    UNS("fp misc opcode");
}

static const char *misc2_scalar(Lx *x, int U, int sz, int opc, int d, int n) {
    if (opc == 3) return SAME2(lop(x, U ? "USQADD" : "SUQADD", 0), sz, 1, d, n);
    if (opc == 7) return SAME2(lop(x, U ? "SQNEG" : "SQABS", 0), sz, 1, d, n);
    if (opc == 18 || opc == 20) {
        if (sz == 3 || (opc == 18 && !U)) UNS("scalar xtn");
        const char *op = opc == 18 ? "SQXTUN" : U ? "UQXTN" : "SQXTN";
        return gen(x, lop(x, op, 0), sz, 1, d, sz, 0, 0, n, sz + 1, 0, -1, 0, 0, -1, 0);
    }
    if (sz != 3) UNS("scalar misc size");
    const char *a = F("VS64(%d)", n), *sa = F("(int64_t)VS64(%d)", n);
    if (opc == 8) return F("c->v[%d] = (%s %s 0) ? ~0ull : 0;", d, sa, U ? ">=" : ">");
    if (opc == 9) return F("c->v[%d] = (%s %s 0) ? ~0ull : 0;", d, sa, U ? "<=" : "==");
    if (opc == 10 && !U) return F("c->v[%d] = (%s < 0) ? ~0ull : 0;", d, sa);
    if (opc == 11)
        return U ? F("c->v[%d] = (uint64_t)-%s;", d, a) : F("c->v[%d] = (%s < 0) ? (uint64_t)-%s : %s;", d, sa, a, a);
    UNS("scalar misc opcode");
}

static const char *misc2(Lx *x, uint32_t w, int scalar) {
    int Q = BITS(w, 30, 1), U = BITS(w, 29, 1), sz = BITS(w, 22, 2), opc = BITS(w, 12, 5), n = BITS(w, 5, 5),
        d = BITS(w, 0, 5);
    if (opc >= 24 || opc == 22 || opc == 23 || (opc >= 12 && opc <= 15)) return misc2_fp(x, w, scalar);
    if (scalar) return misc2_scalar(x, U, sz, opc, d, n);
    int ne = lanes(Q, sz);
    const char *T = VU[sz], *S = VSN[sz];
    if (opc == 0 || (opc == 1 && !U)) {
        int gsz = (!U && opc == 0) ? 3 : (U && opc == 0) ? 2 : (!U && opc == 1) ? 1 : -1;   // REV64, REV32, REV16
        if (gsz < 0 || sz >= gsz) UNS("rev");
        int es = 1 << sz, gb = 1 << gsz, idx[16];
        for (int i = 0; i < 16; i++) {
            int g = i / gb * gb, o = i % gb, e = o / es, b = o % es;
            idx[i] = g + (gb / es - 1 - e) * es + b;
        }
        return VWr(x, "vu8", Q, d, shuf(x, VR(x, "vu8", n), VR(x, "vu8", n), idx, 16));
    }
    if (sz == 3 && !Q && opc != 18 && opc != 20 && opc != 19) UNS("misc 1d");
    if (opc == 2 || opc == 6) {
        if (sz == 3) UNS("addlp size");
        return F("sl_addlp(c, %d, %d, %d, %d, %d, %d);", U, opc == 6, Q, sz, d, n);
    }
    if (opc == 3) return SAME2(lop(x, U ? "USQADD" : "SUQADD", 0), sz, ne, d, n);
    if (opc == 4) {
        if (sz == 3) UNS("clz size");
        return SAME2(lop(x, U ? "CLZ" : "CLS", 0), sz, ne, d, n);
    }
    if (opc == 5) {
        if (!U) {
            if (sz) UNS("cnt size");
            return SAME2(lop(x, "CNT", 0), 0, ne, d, n);
        }
        if (sz == 0) return VWr(x, "vu64", Q, d, F("~%s", VR(x, "vu64", n)));
        if (sz == 1) return SAME2(lop(x, "RBIT", 0), 0, lanes(Q, 0), d, n);
        UNS("not/rbit size");
    }
    if (opc == 7) return SAME2(lop(x, U ? "SQNEG" : "SQABS", 0), sz, ne, d, n);
    const char *a = VR(x, T, n), *sa = VR(x, S, n);
    if (opc == 8) return VWr(x, T, Q, d, F("(%s)(%s %s 0)", T, sa, U ? ">=" : ">"));
    if (opc == 9) return VWr(x, T, Q, d, F("(%s)(%s %s 0)", T, sa, U ? "<=" : "=="));
    if (opc == 10 && !U) return VWr(x, T, Q, d, F("(%s)(%s < 0)", T, sa));
    if (opc == 11) {
        if (U) return VWr(x, T, Q, d, F("-%s", a));
        int sh = (8 << sz) - 1;
        return VWr(x, T, Q, d, F("((%s)%s ^ (%s)(%s >> %d)) - (%s)(%s >> %d)", T, sa, T, sa, sh, T, sa, sh));
    }
    if (opc == 18 || opc == 20) {
        if (sz == 3) UNS("xtn size");
        const char *op = opc == 18 ? (U ? "SQXTUN" : "XTN") : (U ? "UQXTN" : "SQXTN");
        ne = 8 >> sz;
        return gen(x, lop(x, op, 0), sz, ne, d, sz, Q * ne, Q, n, sz + 1, 0, -1, 0, 0, -1, 0);
    }
    if (opc == 19 && U) {
        if (sz == 3) UNS("shll size");
        ne = 8 >> sz;
        return gen(x, lop(x, "SHLL", 0), sz, ne, d, sz + 1, 0, 0, n, sz, Q * ne, -1, 0, 0, -1, 0);
    }
    UNS("misc2 opcode");
}

static const char *fp16_misc2(Lx *x, uint32_t w) {
    int Q = BITS(w, 30, 1), U = BITS(w, 29, 1), opc = BITS(w, 12, 5), n = BITS(w, 5, 5), d = BITS(w, 0, 5);
    if (opc != 15) UNS("fp16 misc");
    const char *v = VQ(x, "vu16", Q, n);
    return VWr(x, "vu16", Q, d, U ? F("%s ^ (uint16_t)0x8000", v) : F("%s & (uint16_t)0x7fff", v));
}

// ---------------------------------------------------------------- across lanes / pairwise

static const char *across(Lx *x, uint32_t w) {
    int Q = BITS(w, 30, 1), U = BITS(w, 29, 1), sz = BITS(w, 22, 2), opc = BITS(w, 12, 5), n = BITS(w, 5, 5),
        d = BITS(w, 0, 5);
    if (opc == 12 || opc == 15) {
        if (!U) UNS("fp16 across");
        if (!Q || (sz & 1)) UNS("fp across size");
        const char *fop = opc == 12 ? (sz >> 1 ? "FOP_MINNM" : "FOP_MAXNM") : (sz >> 1 ? "FOP_MIN" : "FOP_MAX");
        return F("sv_fred_s(c, %s, %d, %d);", fop, d, n);
    }
    int op = opc == 3 ? 1 : opc == 10 ? 2 : opc == 26 ? 3 : opc == 27 ? 0 : -1;
    if (op < 0 || (op == 0 && U) || sz == 3 || (sz == 2 && !Q)) UNS("across");
    return F("sl_across(c, %d, %d, %d, %d, %d, %d);", op, U, Q, sz, d, n);
}

static const char *scalar_pairwise(Lx *x, uint32_t w) {
    int U = BITS(w, 29, 1), sz = BITS(w, 22, 2), opc = BITS(w, 12, 5), n = BITS(w, 5, 5), d = BITS(w, 0, 5);
    if (!U) {
        if (opc == 27 && sz == 3) return F("c->v[%d] = (uint64_t)(VS64(%d) + VHI64(%d));", d, n, n);
        UNS("scalar pairwise");
    }
    int hi = sz >> 1;
    const char *fop = NULL;
    if (opc == 12) fop = hi ? "FOP_MINNM" : "FOP_MAXNM";
    else if (opc == 13 && !hi) fop = "FOP_ADD";
    else if (opc == 15) fop = hi ? "FOP_MIN" : "FOP_MAX";
    if (!fop) UNS("scalar fp pairwise");
    const Ft *t = &FT[sz & 1];
    return F("%s(%d, pair_%s(c, %s, %s[0], %s[1]));", t->set, d, t->f, fop, VR(x, t->vt, n), VR(x, t->vt, n));
}

// ---------------------------------------------------------------- modified immediate

static const char *modimm(Lx *x, uint32_t w) {
    int Q = BITS(w, 30, 1), op = BITS(w, 29, 1), cmode = BITS(w, 12, 4), o2 = BITS(w, 11, 1), d = BITS(w, 0, 5);
    uint64_t imm8 = ((uint64_t)BITS(w, 16, 3) << 5) | BITS(w, 5, 5);
    if (o2) UNS("fmov half imm");
    if (cmode == 15 && op && !Q) UNS("fmov 1d");
    uint64_t imm = simd_expand_imm(op, cmode, imm8);
    if (cmode < 12 && (cmode & 1)) {   // ORR / BIC
        if (op) return VWr(x, "vu64", Q, d, F("%s & %s", VR(x, "vu64", d), lx_hx(x, ~imm)));
        return VWr(x, "vu64", Q, d, F("%s | %s", VR(x, "vu64", d), lx_hx(x, imm)));
    }
    if (op && !(cmode == 14 || cmode == 15)) imm = ~imm;   // MVNI
    unsigned __int128 v = Q ? ((unsigned __int128)imm << 64 | imm) : imm;
    return F("c->v[%d] = %s;", d, u128(x, v));
}

// ---------------------------------------------------------------- shift by immediate

static const char *shift_imm(Lx *x, uint32_t w, int scalar) {
    int Q = BITS(w, 30, 1), U = BITS(w, 29, 1), immh = BITS(w, 19, 4), immb = BITS(w, 16, 3), opc = BITS(w, 11, 5),
        n = BITS(w, 5, 5), d = BITS(w, 0, 5);
    if (!immh) UNS("shift immh");
    int sz = bit_length((uint64_t)immh) - 1, es = 8 << sz, ih = (immh << 3) | immb;
    int rsh = 2 * es - ih, lsh = ih - es;
    if (scalar) Q = 1;
    int ne = scalar ? 1 : lanes(Q, sz);
    int narrow = opc >= 16 && opc <= 19;
    if (opc == 28 || opc == 31) {
        if (sz < 2) UNS("fp16 fixed");
        if (sz == 3 && !Q) UNS("fixed 1d");
        const Ft *t = &FT[sz - 2];
        int fb = rsh;
        if (opc == 28) {
            if (scalar) return F("%s(%d, fromint_%s(c, %s(%d), %d, %d, %d));", t->set, d, t->f, t->su, n, es, U, fb);
            return VWr(x, t->vt, Q, d, F("vfromint_%s(c, %s, %d, %d)", t->f, VR(x, t->vu, n), fb, U));
        }
        if (scalar) return F("c->v[%d] = (%s)toint_%s(c, %s(%d), 3, %d, %d, %d);", d, UT[sz], t->f, t->sf, n, fb, es, U);
        return VWr(x, t->vu, Q, d, F("vtoint_%s(c, %s, 3, %d, %d)", t->f, VQ(x, t->vt, Q, n), fb, U));
    }
    if (narrow) {
        if (sz == 3) UNS("narrow shift size");
        ne = scalar ? 1 : 8 >> sz;
        const char *nm;
        int u = 0;
        switch (opc * 2 + U) {
        case 32: nm = "SHRN"; break;
        case 34: nm = "RSHRN"; break;
        case 33: nm = "QSHRUN"; break;
        case 35: nm = "QRSHRUN"; break;
        case 36: nm = "QSHRN"; break;
        case 37: nm = "QSHRN", u = 1; break;
        case 38: nm = "QRSHRN"; break;
        default: nm = "QRSHRN", u = 1; break;   // 39
        }
        if (scalar && (!strcmp(nm, "SHRN") || !strcmp(nm, "RSHRN"))) UNS("scalar shrn");
        int part = scalar ? 0 : Q;
        return gen(x, lop(x, nm, u), sz, ne, d, sz, part * ne, part, n, sz + 1, 0, -1, 0, 0, -1, (uint64_t)rsh);
    }
    if (opc == 20) {
        if (scalar || sz == 3) UNS("sshll");
        ne = 8 >> sz;
        return gen(x, lop(x, "SHLLI", U), sz, ne, d, sz + 1, 0, 0, n, sz, Q * ne, -1, 0, 0, -1, (uint64_t)lsh);
    }
    if (sz == 3 && !Q) UNS("shift 1d");
    if (scalar && sz != 3 && opc != 12 && opc != 14) UNS("scalar shift size");
    const char *T = VU[sz], *S = VSN[sz];
    if (opc == 0 || opc == 2) {
        const char *e;
        if (U) e = rsh >= es ? F("(%s){}", T) : F("(%s >> %d)", VR(x, T, n), rsh);
        else e = F("(%s)(%s >> %d)", T, VR(x, S, n), rsh < es - 1 ? rsh : es - 1);
        if (opc == 2) e = F("%s + %s", VR(x, T, d), e);
        return scalar ? F("c->v[%d] = (uint64_t)((%s)[0]);", d, e) : VWr(x, T, Q, d, e);
    }
    if (opc == 4 || opc == 6) return same(x, lop(x, opc == 4 ? "RSHRI" : "RSRAI", U), sz, ne, d, n, -1, (uint64_t)rsh, -1);
    if (opc == 8) {
        if (!U) UNS("sri U");
        return same(x, lop(x, "SRI", 0), sz, ne, d, n, -1, (uint64_t)rsh, -1);
    }
    if (opc == 10) {
        if (U) return same(x, lop(x, "SLI", 0), sz, ne, d, n, -1, (uint64_t)lsh, -1);
        const char *e = F("%s << %d", VR(x, T, n), lsh);
        return scalar ? F("c->v[%d] = (uint64_t)((%s)[0]);", d, e) : VWr(x, T, Q, d, e);
    }
    if (opc == 12) {
        if (!U) UNS("sqshlu U");
        return same(x, lop(x, "QSHLUI", 0), sz, ne, d, n, -1, (uint64_t)lsh, -1);
    }
    if (opc == 14) return same(x, lop(x, "QSHLI", U), sz, ne, d, n, -1, (uint64_t)lsh, -1);
    UNS("shift imm opcode");
}

// ---------------------------------------------------------------- indexed element

static const char *indexed(Lx *x, uint32_t w, int scalar) {
    int Q = BITS(w, 30, 1), U = BITS(w, 29, 1), sz = BITS(w, 22, 2), L = BITS(w, 21, 1), M = BITS(w, 20, 1),
        rm = BITS(w, 16, 4), opc = BITS(w, 12, 4), H = BITS(w, 11, 1), n = BITS(w, 5, 5), d = BITS(w, 0, 5);
    int fp = (opc == 1 || opc == 5 || opc == 9) && !(U && opc != 9);
    if (fp) {
        if (sz < 2) UNS("fp16 indexed");
        int fsz = sz & 1, idx;
        if (fsz) {
            if (L) UNS("indexed L");
            idx = H;
        } else {
            idx = (H << 1) | L;
        }
        int m = (M << 4) | rm;
        if (!scalar && fsz && !Q) UNS("indexed 2d Q");
        const Ft *t = &FT[fsz];
        if (scalar) {
            const char *el = F("%s[%d]", VR(x, t->vt, m), idx);
            if (opc == 9) return F("%s(%d, op_%s(c, %s, %s(%d), %s, 0));", t->set, d, t->f, U ? "FOP_MULX" : "FOP_MUL", t->sf, n, el);
            const char *xa = opc == 1 ? F("%s(%d)", t->sf, n) : F("neg_%s(%s(%d))", t->f, t->sf, n);
            return F("%s(%d, op_%s(c, FOP_MADD, %s(%d), %s, %s));", t->set, d, t->f, t->sf, d, xa, el);
        }
        const char *el = F("vsplat_%s(%s, %d, %d)", t->f, VR(x, t->vt, m), idx, Q);
        if (opc == 9)
            return F("SV_FOP_%s(%s, %d, %d, %s, %s, (%s){});", t->fup, U ? "FOP_MULX" : "FOP_MUL", Q, d,
                     VQ(x, t->vt, Q, n), el, t->vt);
        const char *xa = opc == 1 ? VQ(x, t->vt, Q, n) : F("vneg_%s(%s)", t->f, VQ(x, t->vt, Q, n));
        return F("SV_FOP_%s(FOP_MADD, %d, %d, %s, %s, %s);", t->fup, Q, d, VQ(x, t->vt, Q, d), xa, el);
    }
    int idx, m;
    if (sz == 1) idx = (H << 2) | (L << 1) | M, m = rm;
    else if (sz == 2) idx = (H << 1) | L, m = (M << 4) | rm;
    else UNS("indexed size");
    const char *T = VU[sz];
    if (scalar) {
        const char *op = NULL;
        if (!U && opc == 3) op = "SQDMLAL";
        else if (!U && opc == 7) op = "SQDMLSL";
        else if (!U && opc == 11) op = "SQDMULL";
        else if (!U && opc == 12) op = "SQDMULH";
        else if (!U && opc == 13) op = "SQRDMULH";
        if (!op) UNS("scalar indexed");
        if (opc == 12 || opc == 13) return gen(x, lop(x, op, 0), sz, 1, d, sz, 0, 0, n, sz, 0, m, sz, 0, idx, 0);
        return gen(x, lop(x, op, 0), sz, 1, d, sz + 1, 0, 0, n, sz, 0, m, sz, 0, idx, 0);
    }
    int ne = lanes(Q, sz), ix[16], cnt = 16 >> sz;
    for (int i = 0; i < cnt; i++) ix[i] = idx;
    const char *el = shuf(x, VR(x, T, m), VR(x, T, m), ix, cnt);
    if (!U && opc == 8) return VWr(x, T, Q, d, F("%s * %s", VR(x, T, n), el));
    if (U && (opc == 0 || opc == 4)) return VWr(x, T, Q, d, F("%s %s %s * %s", VR(x, T, d), opc == 0 ? "+" : "-", VR(x, T, n), el));
    if (!U && (opc == 12 || opc == 13)) return same(x, lop(x, opc == 12 ? "SQDMULH" : "SQRDMULH", 0), sz, ne, d, n, m, 0, idx);
    const char *lng = opc == 2 ? "MLAL" : opc == 6 ? "MLSL" : opc == 10 ? "MULL" : opc == 3 ? "SQDMLAL" : opc == 7 ? "SQDMLSL"
                      : opc == 11 ? "SQDMULL" : NULL;
    int sq = lng && !strncmp(lng, "SQ", 2);
    if (!lng || (U && sq)) UNS("indexed opcode");
    ne = 8 >> sz;
    return gen(x, lop(x, lng, sq ? 0 : U), sz, ne, d, sz + 1, 0, 0, n, sz, Q * ne, m, sz, 0, idx, 0);
}

// ---------------------------------------------------------------- scalar FP

static int ftype(Lx *x, uint32_t w) {
    int t = BITS(w, 22, 2);
    if (t > 1) UNS("fp type");
    return t;
}

static const char *fp_dp3(Lx *x, uint32_t w) {
    int t = ftype(x, w), o1 = BITS(w, 21, 1), o0 = BITS(w, 15, 1);
    return F("fp_fma_%s(c, %d, %d, %d, %d, %d, %d);", FT[t].f, o1, o1 ^ o0, BITS(w, 0, 5), BITS(w, 5, 5), BITS(w, 16, 5),
             BITS(w, 10, 5));
}

static const char *fp_dp2(Lx *x, uint32_t w) {
    int t = ftype(x, w), opc = BITS(w, 12, 4);
    static const char *const fops[] = {"FOP_MUL", "FOP_DIV", "FOP_ADD", "FOP_SUB", "FOP_MAX",
                                       "FOP_MIN", "FOP_MAXNM", "FOP_MINNM", "FOP_NMUL"};
    if (opc > 8) UNS("fp dp2");
    return F("fp_op_%s(c, %s, %d, %d, %d);", FT[t].f, fops[opc], BITS(w, 0, 5), BITS(w, 5, 5), BITS(w, 16, 5));
}

static const char *fp_dp1(Lx *x, uint32_t w) {
    int t = BITS(w, 22, 2), opc = BITS(w, 15, 6), d = BITS(w, 0, 5), n = BITS(w, 5, 5);
    if (t == 3) {
        if (opc == 4) return F("FP_SETS(%d, simd_h2s(c, VS16(%d)));", d, n);
        if (opc == 5) return F("FP_SETD(%d, simd_h2d(c, VS16(%d)));", d, n);
        UNS("fp16 dp1");
    }
    if (t == 2) UNS("fp type");
    const Ft *f = &FT[t];
    const char *sign = !t ? "0x80000000u" : "0x8000000000000000ull";
    if (opc == 0) return F("c->v[%d] = %s(%d);", d, f->su, n);
    if (opc == 1) return F("c->v[%d] = %s(%d) & ~%s;", d, f->su, n, sign);
    if (opc == 2) return F("c->v[%d] = %s(%d) ^ %s;", d, f->su, n, sign);
    if (opc == 3) return F("fp_op_%s(c, FOP_SQRT, %d, %d, %d);", f->f, d, n, n);
    if (opc == 4 || opc == 5 || opc == 7) {
        int to = opc == 4 ? 0 : opc == 5 ? 1 : 3;
        if (to == t) UNS("fcvt same");
        if (to == 3) return F("c->v[%d] = %s(c, %s(%d));", d, !t ? "simd_s2h" : "simd_dd2h", f->sf, n);
        return to ? F("FP_SETD(%d, simd_s2d(c, VSF32(%d)));", d, n) : F("FP_SETS(%d, simd_d2s(c, VSF64(%d)));", d, n);
    }
    int rm = opc == 8 ? 0 : opc == 9 ? 1 : opc == 10 ? 2 : opc == 11 ? 3 : opc == 12 ? 4 : opc == 14 ? 5 : opc == 15 ? 6 : -1;
    if (rm < 0) UNS("fp dp1 opcode");
    return F("%s(%d, frint_%s(c, %s(%d), %d));", f->set, d, f->f, f->sf, n, rm);
}

static const char *fp_cmp(Lx *x, uint32_t w) {
    int t = ftype(x, w);
    if (BITS(w, 14, 2) || BITS(w, 0, 3)) UNS("fcmp op");
    const Ft *f = &FT[t];
    int n = BITS(w, 5, 5), m = BITS(w, 16, 5), zero = BITS(w, 3, 1);
    return F("c->nzcv = cmp_%s(c, %s(%d), %s);", f->f, f->sf, n, zero ? "0" : F("%s(%d)", f->sf, m));
}

static const char *fp_ccmp(Lx *x, uint32_t w) {
    const Ft *f = &FT[ftype(x, w)];
    int n = BITS(w, 5, 5), m = BITS(w, 16, 5), cnd = BITS(w, 12, 4), nzcv = BITS(w, 0, 4);
    return F("c->nzcv = %s ? cmp_%s(c, %s(%d), %s(%d)) : %s;", condx(x, cnd), f->f, f->sf, n, f->sf, m,
             lx_hx(x, (uint64_t)nzcv << 28));
}

static const char *fp_csel(Lx *x, uint32_t w) {
    const char *su = FT[ftype(x, w)].su;
    return F("c->v[%d] = %s ? %s(%d) : %s(%d);", BITS(w, 0, 5), condx(x, BITS(w, 12, 4)), su, BITS(w, 5, 5), su,
             BITS(w, 16, 5));
}

static const char *fp_imm(Lx *x, uint32_t w) {
    int t = ftype(x, w);
    if (BITS(w, 5, 5)) UNS("fmov imm5");
    return F("c->v[%d] = %s;", BITS(w, 0, 5), lx_hx(x, vfp_expand_imm(BITS(w, 13, 8), 32 << t)));
}

static const char *fp_fixed(Lx *x, uint32_t w) {
    int sf = BITS(w, 31, 1), t = BITS(w, 22, 2), rmode = BITS(w, 19, 2), opc = BITS(w, 16, 3), scale = BITS(w, 10, 6),
        n = BITS(w, 5, 5), d = BITS(w, 0, 5);
    if (t > 1) UNS("fixed type");
    if (!sf && scale < 32) UNS("fixed scale");
    const Ft *f = &FT[t];
    int fb = 64 - scale, ib = sf ? 64 : 32;
    if (rmode == 0 && (opc == 2 || opc == 3))
        return F("%s(%d, fromint_%s(c, %s, %d, %d, %d));", f->set, d, f->f, sf ? X(n) : W(n), ib, opc & 1, fb);
    if (rmode == 3 && (opc == 0 || opc == 1))
        return lx_set_reg(x, sf, d, F("toint_%s(c, %s(%d), 3, %d, %d, %d)", f->f, f->sf, n, fb, ib, opc), 0);
    UNS("fixed opcode");
}

static const char *fp_int(Lx *x, uint32_t w) {
    int sf = BITS(w, 31, 1), t = BITS(w, 22, 2), rmode = BITS(w, 19, 2), opc = BITS(w, 16, 3), n = BITS(w, 5, 5),
        d = BITS(w, 0, 5);
    if (opc == 6 || opc == 7) {
        if (t == 2 && sf && rmode == 1)
            return opc == 6 ? lx_set_reg(x, 1, d, F("VHI64(%d)", n), 0) : F("VHI64(%d) = %s;", d, X(n));
        if (rmode || t != sf || t > 1) UNS("fmov general");
        if (opc == 6) return lx_set_reg(x, sf, d, sf ? F("VS64(%d)", n) : F("VS32(%d)", n), 0);
        return F("c->v[%d] = %s;", d, sf ? X(n) : W(n));
    }
    if (t > 1) UNS("fp int type");
    const Ft *f = &FT[t];
    int ib = sf ? 64 : 32, rm;
    if (opc == 2 || opc == 3) {
        if (rmode) UNS("cvtf rmode");
        return F("%s(%d, fromint_%s(c, %s, %d, %d, 0));", f->set, d, f->f, sf ? X(n) : W(n), ib, opc & 1);
    }
    if (opc == 4 || opc == 5) {
        if (rmode) UNS("fcvta rmode");
        rm = 4;
    } else {
        rm = rmode;
    }
    return lx_set_reg(x, sf, d, F("toint_%s(c, %s(%d), %d, 0, %d, %d)", f->f, f->sf, n, rm, ib, opc & 1), 0);
}

// ---------------------------------------------------------------- data processing entry

static const char *dp(Lx *x, uint32_t w) {
    int op0 = BITS(w, 28, 4), op1 = BITS(w, 23, 2), op2 = BITS(w, 19, 4), op3 = BITS(w, 10, 9);
    if (op0 == 4 && !(op1 & 2) && (op2 & 7) == 5 && (op3 & 0x183) == 2) return crypto_aes(x, w);
    if (op0 == 5 && !(op1 & 2) && !(op2 & 4) && (op3 & 0x23) == 0) return crypto_sha3(x, w);
    if (op0 == 5 && !(op1 & 2) && (op2 & 7) == 5 && (op3 & 0x183) == 2) return crypto_sha2(x, w);
    if ((op0 & 0xD) == 5) {   // AdvSIMD scalar
        if (op1 == 0 && !(op2 & 0xC) && (op3 & 0x21) == 1) return scalar_copy(x, w);
        if (!(op1 & 2) && (op2 & 7) == 4 && (op3 & 0x183) == 2) return misc2(x, w, 1);
        if (!(op1 & 2) && (op2 & 7) == 6 && (op3 & 0x183) == 2) return scalar_pairwise(x, w);
        if (!(op1 & 2) && (op2 & 4) && (op3 & 3) == 0) return three_diff(x, w, 1);
        if (!(op1 & 2) && (op2 & 4) && (op3 & 1)) return three_same(x, w, 1);
        if (op1 == 2 && (op3 & 1)) return shift_imm(x, w, 1);
        if ((op1 & 2) && !(op3 & 1)) return indexed(x, w, 1);
        UNS("simd scalar %08x", w);
    }
    if ((op0 & 0xB) == 0 && !(op1 & 2) && !(op2 & 4) && (op3 & 0x23) == 0) return tbl(x, w);
    if ((op0 & 0xB) == 0 && !(op1 & 2) && !(op2 & 4) && (op3 & 0x23) == 2) return permute(x, w);
    if ((op0 & 0xB) == 2 && !(op1 & 2) && !(op2 & 4) && (op3 & 0x21) == 0) return ext(x, w);
    if ((op0 & 0x9) == 0) {   // AdvSIMD vector
        if (op1 == 0 && !(op2 & 0xC) && (op3 & 0x21) == 1) return copy(x, w);
        if (!(op1 & 2) && (op2 & 4) && (op3 & 1)) return three_same(x, w, 0);
        if (!(op1 & 2) && (op2 & 4) && (op3 & 3) == 0) return three_diff(x, w, 0);
        if (!(op1 & 2) && (op2 & 7) == 4 && (op3 & 0x183) == 2) return misc2(x, w, 0);
        if (op1 == 1 && op2 == 15 && (op3 & 0x183) == 2) return fp16_misc2(x, w);
        if (!(op1 & 2) && (op2 & 7) == 6 && (op3 & 0x183) == 2) return across(x, w);
        if (op1 == 2 && op2 == 0 && (op3 & 1)) return modimm(x, w);
        if (op1 == 2 && op2 && (op3 & 1)) return shift_imm(x, w, 0);
        if ((op1 & 2) && !(op3 & 1)) return indexed(x, w, 0);
        UNS("simd vector %08x", w);
    }
    if ((op0 & 5) == 1) {   // scalar FP
        if (BITS(w, 29, 1) || (BITS(w, 31, 1) && ((op1 & 2) || ((op2 & 4) && (op3 & 0x3F))))) UNS("fp M/S");
        if (op1 & 2) return fp_dp3(x, w);
        if (!(op2 & 4)) return fp_fixed(x, w);
        if ((op3 & 0x3F) == 0) return fp_int(x, w);
        if ((op3 & 0x1F) == 0x10) return fp_dp1(x, w);
        if ((op3 & 0xF) == 8) return fp_cmp(x, w);
        if ((op3 & 7) == 4) return fp_imm(x, w);
        if ((op3 & 3) == 1) return fp_ccmp(x, w);
        if ((op3 & 3) == 2) return fp_dp2(x, w);
        if ((op3 & 3) == 3) return fp_csel(x, w);
        UNS("fp op3");
    }
    UNS("fp/simd %08x", w);
}

void simd_c_dp(Lx *x, uint32_t w, uint64_t pc) {
    (void)pc;
    out(x, dp(x, w));
}

// ---------------------------------------------------------------- loads / stores

static const char *ldst_pair(Lx *x, uint32_t w) {
    int opc = BITS(w, 30, 2), mode = BITS(w, 23, 2), L = BITS(w, 22, 1), rt2 = BITS(w, 10, 5), rn = BITS(w, 5, 5),
        rt = BITS(w, 0, 5);
    int64_t imm7 = lx_sext(BITS(w, 15, 7), 7);
    if (opc == 3) UNS("pair opc 3");
    int scale = 2 + opc;
    int64_t off = imm7 * (1 << scale);
    const char *base = XS(rn);
    int post = mode == 1, wb = mode == 1 || mode == 3;
    const char *ea = post ? base : off >= 0 ? F("%s + %lld", base, (long long)off) : F("%s - %lld", base, (long long)-off);
    const char *ld = scale == 2 ? "LD32" : scale == 3 ? "LD64" : "LD128";
    const char *st = scale == 2 ? "ST32" : scale == 3 ? "ST64" : "ST128";
    int sz = 1 << scale;
    LxBuf b = {0};
    lx_cat(x, &b, F("{ uint64_t ea = %s;", ea));
    if (L) {
        lx_cat(x, &b, F(" u128 a = %s(ea), b = %s(ea + %d);", ld, ld, sz));
        lx_cat(x, &b, F(" c->v[%d] = a; c->v[%d] = b;", rt, rt2));
    } else {
        const char *v1, *v2;
        if (scale == 4) v1 = F("c->v[%d]", rt), v2 = F("c->v[%d]", rt2);
        else {
            const char *cast = scale == 2 ? "VS32" : "VS64";
            v1 = F("%s(%d)", cast, rt), v2 = F("%s(%d)", cast, rt2);
        }
        lx_cat(x, &b, F(" %s(ea, %s); %s(ea + %d, %s);", st, v1, st, sz, v2));
    }
    if (wb) {
        const char *dst = rn == 31 ? "c->sp" : F("c->x[%d]", rn);
        if (!post) lx_cat(x, &b, F(" %s = ea;", dst));
        else lx_cat(x, &b, off >= 0 ? F(" %s = ea + %lld;", dst, (long long)off) : F(" %s = ea - %lld;", dst, (long long)-off));
    }
    lx_cat(x, &b, " }");
    return b.s;
}

static const char *extend_expr(Lx *x, int r, int option, int shift) {
    const char *base = X(r), *e;
    switch (option) {
    case 0: e = F("(uint64_t)(uint8_t)%s", base); break;
    case 1: e = F("(uint64_t)(uint16_t)%s", base); break;
    case 2: e = F("(uint64_t)(uint32_t)%s", base); break;
    case 4: e = F("(uint64_t)(int64_t)(int8_t)%s", base); break;
    case 5: e = F("(uint64_t)(int64_t)(int16_t)%s", base); break;
    case 6: e = F("(uint64_t)(int64_t)(int32_t)%s", base); break;
    default: e = base; break;
    }
    return shift ? F("(%s << %d)", e, shift) : e;
}

static const char *ldst_reg(Lx *x, uint32_t w) {
    int size = BITS(w, 30, 2), opc = BITS(w, 22, 2), rn = BITS(w, 5, 5), rt = BITS(w, 0, 5), scale;
    if (opc & 2) {
        if (size) UNS("ldst simd size");
        scale = 4;
    } else {
        scale = size;
    }
    int L = opc & 1;
    const char *base = XS(rn), *ea, *wb = NULL;
    if (BITS(w, 24, 2) == 1) {
        ea = F("%s + %s", base, lx_hx(x, (uint64_t)BITS(w, 10, 12) << scale));
    } else if (BITS(w, 24, 2) == 0) {
        int kind = BITS(w, 10, 2);
        if (BITS(w, 21, 1)) {
            if (kind != 2) UNS("ldst simd reg kind");
            int rm = BITS(w, 16, 5), option = BITS(w, 13, 3), S = BITS(w, 12, 1);
            if (option != 2 && option != 3 && option != 6 && option != 7) UNS("ldst simd reg option");
            ea = F("%s + %s", base, extend_expr(x, rm, option, S ? scale : 0));
        } else {
            int64_t imm9 = lx_sext(BITS(w, 12, 9), 9);
            const char *si = imm9 >= 0 ? F("+ %lld", (long long)imm9) : F("- %lld", (long long)-imm9);
            if (kind == 0) ea = F("%s %s", base, si);
            else if (kind == 1) ea = base, wb = F("%s %s", base, si);
            else if (kind == 3) ea = F("%s %s", base, si), wb = "ea";
            else UNS("ldst simd unprivileged");
        }
    } else {
        UNS("ldst simd");
    }
    static const char *const lds[] = {"LD8", "LD16", "LD32", "LD64", "LD128"};
    static const char *const sts[] = {"ST8", "ST16", "ST32", "ST64", "ST128"};
    LxBuf b = {0};
    lx_cat(x, &b, F("{ uint64_t ea = %s;", ea));
    if (L) {
        lx_cat(x, &b, F(" c->v[%d] = %s(ea);", rt, lds[scale]));
    } else {
        const char *src = scale == 4 ? F("c->v[%d]", rt) : F("VS%d(%d)", 8 << scale, rt);
        lx_cat(x, &b, F(" %s(ea, %s);", sts[scale], src));
    }
    if (wb) lx_cat(x, &b, F(" %s = %s;", rn == 31 ? "c->sp" : F("c->x[%d]", rn), wb));
    lx_cat(x, &b, " }");
    return b.s;
}

static const char *ldst_struct(Lx *x, uint32_t w) {
    int Q = BITS(w, 30, 1), L = BITS(w, 22, 1), post = BITS(w, 23, 1), rm = BITS(w, 16, 5), rn = BITS(w, 5, 5),
        rt = BITS(w, 0, 5), sz = BITS(w, 10, 2);
    if (!post && rm) UNS("ldst struct rm");
    const char *base = XS(rn), *acc;
    int total;
    if (BITS(w, 24, 1) == 0) {   // multiple structures
        if (BITS(w, 21, 1)) UNS("ldst multiple bit21");
        int opc = BITS(w, 12, 4), selem, rpt;
        switch (opc) {
        case 0: selem = 4, rpt = 1; break;
        case 2: selem = 1, rpt = 4; break;
        case 4: selem = 3, rpt = 1; break;
        case 6: selem = 1, rpt = 3; break;
        case 7: selem = 1, rpt = 1; break;
        case 8: selem = 2, rpt = 1; break;
        case 10: selem = 1, rpt = 2; break;
        default: UNS("ldst multiple opcode");
        }
        if (sz == 3 && !Q && selem > 1) UNS("ldst multiple 1d");
        total = (8 << Q) * selem * rpt;
        if (selem == 1) {
            int step = Q ? 16 : 8;
            LxBuf b = {0};
            for (int i = 0; i < rpt; i++) {
                int r = (rt + i) % 32;
                if (i) lx_cat(x, &b, " ");
                if (L) lx_cat(x, &b, F("c->v[%d] = %s(ea + %d);", r, Q ? "LD128" : "LD64", i * step));
                else lx_cat(x, &b, Q ? F("ST128(ea + %d, c->v[%d]);", i * step, r) : F("ST64(ea + %d, VS64(%d));", i * step, r));
            }
            acc = b.s;
        } else {
            acc = F("sl_%s(c, %d, %d, %d, %d, %d, ea);", L ? "ldm" : "stm", Q, sz, selem, rpt, rt);
        }
    } else {   // single structure
        int opc = BITS(w, 13, 3), S = BITS(w, 12, 1), R = BITS(w, 21, 1);
        int scale = opc >> 1, selem = (((opc & 1) << 1) | R) + 1, idx;
        if (scale == 3) {
            if (!L || S) UNS("ldnr");
            total = selem << sz;
            acc = F("sl_ldr(c, %d, %d, %d, %d, ea);", Q, sz, selem, rt);
        } else {
            if (scale == 0) {
                idx = (Q << 3) | (S << 2) | sz;
            } else if (scale == 1) {
                if (sz & 1) UNS("ld1 h size");
                idx = (Q << 2) | (S << 1) | (sz >> 1);
            } else {
                if (sz & 2) UNS("ld1 s size");
                if (sz & 1) {
                    if (S) UNS("ld1 d S");
                    idx = Q, scale = 3;
                } else {
                    idx = (Q << 1) | S;
                }
            }
            total = selem << scale;
            acc = F("sl_%s(c, %d, %d, %d, %d, ea);", L ? "lds" : "sts", scale, selem, idx, rt);
        }
    }
    LxBuf b = {0};
    lx_cat(x, &b, F("{ uint64_t ea = %s; %s", base, acc));
    if (post) {
        const char *dst = rn == 31 ? "c->sp" : F("c->x[%d]", rn);
        lx_cat(x, &b, rm == 31 ? F(" %s = ea + %d;", dst, total) : F(" %s = ea + %s;", dst, X(rm)));
    }
    lx_cat(x, &b, " }");
    return b.s;
}

void simd_c_ldst(Lx *x, uint32_t w, uint64_t pc) {
    int rt = BITS(w, 0, 5);
    if (BITS(w, 27, 3) == 3 && BITS(w, 24, 2) == 0) {   // literal
        int opc = BITS(w, 30, 2);
        if (opc == 3) UNS("ldr literal opc");
        uint64_t addr = pc + (uint64_t)(lx_sext(BITS(w, 5, 19), 19) * 4);
        static const char *const ld[] = {"LD32", "LD64", "LD128"};
        return out(x, F("c->v[%d] = %s(%s);", rt, ld[opc], lx_hx(x, addr)));
    }
    if (BITS(w, 31, 1) == 0 && (BITS(w, 24, 6) == 0x0C || BITS(w, 24, 6) == 0x0D)) return out(x, ldst_struct(x, w));
    if (BITS(w, 27, 3) == 5) return out(x, ldst_pair(x, w));
    if (BITS(w, 27, 3) == 7) return out(x, ldst_reg(x, w));
    UNS("ldst simd %08x", w);
}

// ---------------------------------------------------------------- CRC32

void simd_c_crc(Lx *x, uint32_t w) {
    int sf = BITS(w, 31, 1), rm = BITS(w, 16, 5), C = BITS(w, 12, 1), sz = BITS(w, 10, 2), rn = BITS(w, 5, 5),
        rd = BITS(w, 0, 5);
    if ((sz == 3) != (sf != 0)) UNS("crc size");
    const char *val = sz == 3 ? X(rm) : W(rm);
    out(x, lx_set_reg(x, 0, rd, F("%s(%s, %s, %d)", C ? "CRC32C" : "CRC32", W(rn), val, 1 << sz), 0));
}
