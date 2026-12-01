// C port of recomp/lifter.py (simd='c'), adapted there from LAS Recomp tools/lifter.py @ da35b83 (MIT, Copyright (c)
// 2026 Peiikai). The comments there say why; the C text built here must match it byte for byte.
#include "lifter.h"
#include "lift_util.h"

#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *const INSN_KIND_NAMES[] = {"op", "b", "bcond", "bl", "blr", "br", "ret", "trap", "pending"};

static const char *const COND_UPPER[] = {"EQ", "NE", "CS", "CC", "MI", "PL", "VS", "VC",
                                         "HI", "LS", "GE", "LT", "GT", "LE", "AL", "NV"};

// ---------------------------------------------------------------- helpers (lifter.py's module functions)

static uint64_t ones(int n) { return n >= 64 ? ~0ull : (1ull << n) - 1; }

static uint64_t ror(uint64_t v, int r, int size) {
    r %= size;
    return r ? ((v >> r) | (v << (size - r))) & ones(size) : v;
}

static uint64_t replicate(uint64_t v, int esize, int size) {
    uint64_t out = 0;
    for (int i = 0; i < size; i += esize) out |= v << i;
    return out;
}

static int bit_length(uint64_t x) {
    int n = 0;
    while (x) n++, x >>= 1;
    return n;
}

static void decode_bit_masks(Lx *x, int N, int imms, int immr, int size, int immediate, uint64_t *wmask,
                             uint64_t *tmask) {
    int v = (N << 6) | (~imms & 0x3F);
    if (v == 0) lx_unsupported(x, "reserved bitmask");
    int length = bit_length((uint64_t)v) - 1;
    if (length < 1) lx_unsupported(x, "reserved bitmask");
    int levels = (int)ones(length);
    if (immediate && (imms & levels) == levels) lx_unsupported(x, "reserved bitmask");
    int S = imms & levels, R = immr & levels;
    int diff = (S - R) & 0x3F;
    int esize = 1 << length;
    int d = diff & levels;
    uint64_t welem = ones(S + 1), telem = ones(d + 1);
    *wmask = replicate(ror(welem, R, esize), esize, size);
    *tmask = replicate(telem, esize, size);
}

const char *lx_X(Lx *x, int r) { return r == 31 ? "0ull" : lx_fmt(x, "c->x[%d]", r); }
const char *lx_XS(Lx *x, int r) { return r == 31 ? "c->sp" : lx_fmt(x, "c->x[%d]", r); }
const char *lx_W(Lx *x, int r) { return r == 31 ? "0u" : lx_fmt(x, "(uint32_t)c->x[%d]", r); }
static const char *WS(Lx *x, int r) { return r == 31 ? "(uint32_t)c->sp" : lx_fmt(x, "(uint32_t)c->x[%d]", r); }
#define X(r) lx_X(x, r)
#define XS(r) lx_XS(x, r)
#define W(r) lx_W(x, r)
#define F(...) lx_fmt(x, __VA_ARGS__)

static const char *R(Lx *x, int sf, int r, int sp) {
    if (sf) return sp ? XS(r) : X(r);
    return sp ? WS(x, r) : W(r);
}

const char *lx_set_reg(Lx *x, int sf, int r, const char *expr, int sp) {
    if (r == 31 && !sp) return F("(void)(%s);", expr);
    const char *dst = r == 31 ? "c->sp" : F("c->x[%d]", r);
    if (sf) return F("%s = (uint64_t)(%s);", dst, expr);
    return F("%s = (uint32_t)(%s);", dst, expr);
}
#define SET(sf, r, e) lx_set_reg(x, sf, r, e, 0)
#define SETSP(sf, r, e) lx_set_reg(x, sf, r, e, 1)

static const char *shift_expr(Lx *x, int sf, const char *val, int typ, int amt) {
    if (amt == 0 && typ != 3) return val;
    if (typ == 0) return F("(%s << %d)", val, amt);
    if (typ == 1) return F("(%s >> %d)", val, amt);
    if (typ == 2)
        return sf ? F("(uint64_t)((int64_t)%s >> %d)", val, amt) : F("(uint32_t)((int32_t)%s >> %d)", val, amt);
    return F("ROR%d(%s, %d)", sf ? 64 : 32, val, amt);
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
    default: e = base; break;   // 3, 7
    }
    return shift ? F("(%s << %d)", e, shift) : e;
}

static const char *cond_expr(Lx *x, int cond) { return cond < 14 ? F("COND_%s(c)", COND_UPPER[cond]) : "1"; }

static void op(Lx *x, const char *code) { x->out->kind = INSN_OP, x->out->code = lx_keep(code); }

// ---------------------------------------------------------------- data processing (imm)

static void dp_imm(Lx *x, uint32_t w, uint64_t pc) {
    int o = BITS(w, 23, 3), sf = BITS(w, 31, 1), rd = BITS(w, 0, 5), rn = BITS(w, 5, 5);
    if (o == 0 || o == 1) {
        int64_t imm = lx_sext(((uint64_t)BITS(w, 5, 19) << 2) | BITS(w, 29, 2), 21);
        uint64_t val = BITS(w, 31, 1) ? (pc & ~0xFFFull) + (uint64_t)(imm * 4096) : pc + (uint64_t)imm;
        return op(x, SET(1, rd, lx_hx(x, val)));
    }
    if (o == 2) {
        int opc = BITS(w, 30, 1), S = BITS(w, 29, 1), sh = BITS(w, 22, 1);
        uint64_t imm = (uint64_t)BITS(w, 10, 12) << (sh ? 12 : 0);
        const char *a = R(x, sf, rn, 1);
        if (S)
            return op(x, SET(sf, rd, F("%s%s(c, %s, %s)", opc ? "subs" : "adds", sf ? "64" : "32", a, lx_hx(x, imm))));
        return op(x, SETSP(sf, rd, F("%s %s %s", a, opc ? "-" : "+", lx_hx(x, imm))));
    }
    if (o == 4) {
        int opc = BITS(w, 29, 2), N = BITS(w, 22, 1);
        if (!sf && N) lx_unsupported(x, "logical imm N=1 32-bit");
        int size = sf ? 64 : 32;
        uint64_t imm, t;
        decode_bit_masks(x, N, BITS(w, 10, 6), BITS(w, 16, 6), size, 1, &imm, &t);
        const char *a = R(x, sf, rn, 0);
        if (opc == 0) return op(x, SETSP(sf, rd, F("%s & %s", a, lx_hx(x, imm))));
        if (opc == 1) return op(x, SETSP(sf, rd, F("%s | %s", a, lx_hx(x, imm))));
        if (opc == 2) return op(x, SETSP(sf, rd, F("%s ^ %s", a, lx_hx(x, imm))));
        return op(x, SET(sf, rd, F("logic%d(c, %s & %s)", size, a, lx_hx(x, imm))));
    }
    if (o == 5) {
        int opc = BITS(w, 29, 2), hw = BITS(w, 21, 2);
        if (!sf && hw > 1) lx_unsupported(x, "movw hw");
        uint64_t imm = (uint64_t)BITS(w, 5, 16) << (hw * 16);
        if (opc == 0) return op(x, SET(sf, rd, lx_hx(x, ~imm & ones(sf ? 64 : 32))));
        if (opc == 2) return op(x, SET(sf, rd, lx_hx(x, imm)));
        if (opc == 3) {
            uint64_t mask = ~(0xFFFFull << (hw * 16));
            return op(x, SET(sf, rd, F("(%s & %s) | %s", X(rd), lx_hx(x, mask), lx_hx(x, imm))));
        }
        lx_unsupported(x, "movw opc");
    }
    if (o == 6) {
        int opc = BITS(w, 29, 2), N = BITS(w, 22, 1), immr = BITS(w, 16, 6), imms = BITS(w, 10, 6);
        int size = sf ? 64 : 32;
        if (N != sf) lx_unsupported(x, "bitfield N");
        uint64_t wmask, tmask;
        decode_bit_masks(x, N, imms, immr, size, 0, &wmask, &tmask);
        const char *src = R(x, sf, rn, 0);
        const char *rot = immr ? F("ROR%d(%s, %d)", size, src, immr) : src;
        if (opc == 2) return op(x, SET(sf, rd, F("%s & %s", rot, lx_hx(x, wmask & tmask))));
        if (opc == 0) {
            const char *top = F("(uint%d_t)(-(int%d_t)((%s >> %d) & 1))", size, size, src, imms);
            return op(x, SET(sf, rd, F("(%s & %s) | (%s & %s)", top, lx_hx(x, ~tmask & ones(size)), rot,
                                       lx_hx(x, wmask & tmask))));
        }
        if (opc == 1) {
            const char *dst = R(x, sf, rd, 0);
            const char *bot = F("((%s & %s) | (%s & %s))", dst, lx_hx(x, ~wmask & ones(size)), rot, lx_hx(x, wmask));
            return op(x, SET(sf, rd, F("(%s & %s) | (%s & %s)", dst, lx_hx(x, ~tmask & ones(size)), bot,
                                       lx_hx(x, tmask))));
        }
        lx_unsupported(x, "bitfield opc");
    }
    if (o == 7) {
        int rm = BITS(w, 16, 5), lsb = BITS(w, 10, 6), size = sf ? 64 : 32;
        if (lsb == 0) return op(x, SET(sf, rd, R(x, sf, rm, 0)));
        return op(x, SET(sf, rd, F("(%s >> %d) | ((uint%d_t)%s << %d)", R(x, sf, rm, 0), lsb, size, R(x, sf, rn, 0),
                                   size - lsb)));
    }
    lx_unsupported(x, "dp_imm %08x", w);
}

// ---------------------------------------------------------------- branches / system

static void branch(Lx *x, InsnKind kind, uint64_t target, const char *cond) {
    x->out->kind = kind;
    x->out->target = target;
    if (cond) x->out->cond = lx_keep(cond);
}

static void system_(Lx *x, uint32_t w, uint64_t pc) {
    (void)pc;
    int L = BITS(w, 21, 1), op0 = BITS(w, 19, 2), op1 = BITS(w, 16, 3), crn = BITS(w, 12, 4), crm = BITS(w, 8, 4),
        op2 = BITS(w, 5, 3), rt = BITS(w, 0, 5);
    if (op0 == 0 && !L) {
        if (crn == 2 && op1 == 3 && rt == 31) return op(x, "/* hint */");
        if (crn == 3 && op1 == 3 && rt == 31) {
            if (op2 == 2) return op(x, "c->excl_addr = ~0ull;");
            return op(x, "__atomic_thread_fence(__ATOMIC_SEQ_CST);");
        }
        lx_unsupported(x, "pstate/system %08x", w);
    }
    if (op0 == 1) {
        if (!L && op1 == 3 && crn == 7 && crm == 4 && op2 == 1)
            return op(x, F("memset((void*)RT_GUEST_WRITE_PTR(%s & ~63ull, 64), 0, 64);", X(rt)));
        return op(x, "/* cache maintenance */");
    }
#define KEY(a, b, c_, d, e) (op0 == (a) && op1 == (b) && crn == (c_) && crm == (d) && op2 == (e))
    if (L) {
        const char *src = NULL;
        if (KEY(3, 3, 13, 0, 3)) src = "c->tpidrro";
        else if (KEY(3, 3, 13, 0, 2)) src = "c->tpidr";
        else if (KEY(3, 3, 14, 0, 0)) src = "RT_TICK_HZ";
        else if (KEY(3, 3, 14, 0, 1) || KEY(3, 3, 14, 0, 2)) src = "rt_ticks()";
        else if (KEY(3, 3, 4, 2, 0)) src = "c->nzcv";
        else if (KEY(3, 3, 4, 4, 0)) src = "c->fpcr";
        else if (KEY(3, 3, 4, 4, 1)) src = "c->fpsr";
        else if (KEY(3, 3, 0, 0, 7)) src = "4ull";
        else if (KEY(3, 3, 0, 0, 1)) src = "0x8444c004ull";
        if (!src) lx_unsupported(x, "mrs (%d, %d, %d, %d, %d)", op0, op1, crn, crm, op2);
        return op(x, SET(1, rt, src));
    }
    const char *v = X(rt);
    if (KEY(3, 3, 13, 0, 2)) return op(x, F("c->tpidr = %s;", v));
    if (KEY(3, 3, 4, 2, 0)) return op(x, F("c->nzcv = %s & 0xf0000000ull;", v));
    if (KEY(3, 3, 4, 4, 0)) return op(x, F("c->fpcr = %s & 0x7c00000ull; rt_fpcr_sync(c);", v));
    if (KEY(3, 3, 4, 4, 1)) return op(x, F("c->fpsr = %s & 0xf800009full;", v));
#undef KEY
    lx_unsupported(x, "msr (%d, %d, %d, %d, %d)", op0, op1, crn, crm, op2);
}

static void branch_sys(Lx *x, uint32_t w, uint64_t pc) {
    if (BITS(w, 26, 5) == 5) {   // B / BL
        uint64_t t = pc + (uint64_t)(lx_sext(BITS(w, 0, 26), 26) * 4);
        return branch(x, BITS(w, 31, 1) ? INSN_BL : INSN_B, t, NULL);
    }
    if (BITS(w, 25, 7) == 0x2A && !BITS(w, 4, 1)) {   // B.cond
        uint64_t t = pc + (uint64_t)(lx_sext(BITS(w, 5, 19), 19) * 4);
        int cond = BITS(w, 0, 4);
        if (cond >= 14) return branch(x, INSN_B, t, NULL);
        return branch(x, INSN_BCOND, t, F("COND_%s(c)", COND_UPPER[cond]));
    }
    if (BITS(w, 25, 6) == 0x1A) {   // CBZ/CBNZ
        int sf = BITS(w, 31, 1), nz = BITS(w, 24, 1), rt = BITS(w, 0, 5);
        uint64_t t = pc + (uint64_t)(lx_sext(BITS(w, 5, 19), 19) * 4);
        return branch(x, INSN_BCOND, t, F("%s %s 0", R(x, sf, rt, 0), nz ? "!=" : "=="));
    }
    if (BITS(w, 25, 6) == 0x1B) {   // TBZ/TBNZ
        int b = (BITS(w, 31, 1) << 5) | BITS(w, 19, 5), nz = BITS(w, 24, 1), rt = BITS(w, 0, 5);
        uint64_t t = pc + (uint64_t)(lx_sext(BITS(w, 5, 14), 14) * 4);
        return branch(x, INSN_BCOND, t, F("((%s >> %d) & 1) %s 0", X(rt), b, nz ? "!=" : "=="));
    }
    if (BITS(w, 25, 7) == 0x6B) {   // branch register
        int opc = BITS(w, 21, 4), rn = BITS(w, 5, 5);
        if (opc == 2 && (BITS(w, 10, 6) == 2 || BITS(w, 10, 6) == 3) && rn == 31 && BITS(w, 0, 5) == 31 &&
            BITS(w, 16, 5) == 31)
            return branch(x, INSN_RET, 0, NULL);
        if (BITS(w, 16, 5) != 31 || BITS(w, 10, 6) || BITS(w, 0, 5)) lx_unsupported(x, "branch reg variant");
        if (opc == 0 || opc == 1) {
            x->out->kind = opc ? INSN_BLR : INSN_BR;
            x->out->target_reg = lx_keep(X(rn));
            return;
        }
        if (opc == 2) return branch(x, INSN_RET, 0, NULL);
        lx_unsupported(x, "branch reg opc");
    }
    if (BITS(w, 24, 8) == 0xD4) {   // exception generation
        int opc = BITS(w, 21, 3), ll = BITS(w, 0, 5), imm = BITS(w, 5, 16);
        if (opc == 0 && ll == 1) return op(x, F("rt_svc(c, %d, %s);", imm, lx_hx(x, pc)));
        if (opc == 1 && ll == 0) {
            x->out->kind = INSN_TRAP;
            x->out->code = lx_keep(F("rt_brk(c, %d, %s);", imm, lx_hx(x, pc)));
            return;
        }
        lx_unsupported(x, "exception");
    }
    if (BITS(w, 22, 10) == 0x354) return system_(x, w, pc);
    lx_unsupported(x, "branch_sys %08x", w);
}

// ---------------------------------------------------------------- loads / stores

static void cas(Lx *x, int size, int rs, int rt, const char *addr) {
    const char *t = F("uint%d_t", 8 << size);
    op(x, F("{ %s e = (%s)%s; __atomic_compare_exchange_n((%s *)RT_GUEST_WRITE_PTR(%s, sizeof(%s)), &e, (%s)%s, 0, "
            "__ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); %s }",
            t, t, X(rs), t, addr, t, t, X(rt), SET(size == 3, rs, "e")));
}

static void casp(Lx *x, int sz, int rs, int rt, const char *addr) {
    if ((rs & 1) || (rt & 1)) lx_unsupported(x, "casp odd register");
    const char *t, *e, *v, *lo, *hi;
    if (sz) {
        t = "__uint128_t";
        e = F("((%s)%s << 64) | %s", t, X(rs + 1), X(rs));
        v = F("((%s)%s << 64) | %s", t, X(rt + 1), X(rt));
        lo = SET(1, rs, "(uint64_t)e"), hi = SET(1, rs + 1, "(uint64_t)(e >> 64)");
    } else {
        t = "uint64_t";
        e = F("(uint64_t)%s | ((uint64_t)%s << 32)", W(rs), W(rs + 1));
        v = F("(uint64_t)%s | ((uint64_t)%s << 32)", W(rt), W(rt + 1));
        lo = SET(0, rs, "e"), hi = SET(0, rs + 1, "e >> 32");
    }
    op(x, F("{ %s e = %s; __atomic_compare_exchange_n((%s *)RT_GUEST_WRITE_PTR(%s, sizeof(%s)), &e, %s, 0, "
            "__ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); %s %s }",
            t, e, t, addr, t, v, lo, hi));
}

static void excl_pair(Lx *x, int sz, int L, int rs, int rt2, int rt, const char *addr) {
    if (L) {
        if (sz)
            return op(x, F("{ __uint128_t p = ldxp128(c, %s); %s %s }", addr, SET(1, rt, "(uint64_t)p"),
                           SET(1, rt2, "(uint64_t)(p >> 64)")));
        return op(x, F("{ uint64_t p = ldx64(c, %s); %s %s }", addr, SET(0, rt, "p"), SET(0, rt2, "p >> 32")));
    }
    const char *st = sz ? F("stxp128(c, %s, %s, %s)", addr, X(rt), X(rt2))
                        : F("stx64(c, %s, (uint64_t)%s | ((uint64_t)%s << 32))", addr, W(rt), W(rt2));
    op(x, F("{ uint32_t st = %s; %s }", st, SET(0, rs, "st")));
}

static void ldst_excl(Lx *x, uint32_t w) {
    int size = BITS(w, 30, 2), o2 = BITS(w, 23, 1), L = BITS(w, 22, 1), o1 = BITS(w, 21, 1), rs = BITS(w, 16, 5),
        rn = BITS(w, 5, 5), rt = BITS(w, 0, 5);
    int nbits = 8 << size;
    const char *addr = XS(rn);
    if (o1) {
        if (o2) return cas(x, size, rs, rt, addr);
        if (BITS(w, 31, 1)) return excl_pair(x, BITS(w, 30, 1), L, rs, BITS(w, 10, 5), rt, addr);
        return casp(x, BITS(w, 30, 1), rs, rt, addr);
    }
    if (o2 == 0) {
        if (L) return op(x, SET(1, rt, F("ldx%d(c, %s)", nbits, addr)));
        return op(x, F("{ uint32_t st = stx%d(c, %s, %s); %s }", nbits, addr, X(rt), SET(0, rs, "st")));
    }
    if (L) return op(x, SET(1, rt, F("lda%d(%s)", nbits, addr)));
    op(x, F("stl%d(%s, %s);", nbits, addr, X(rt)));
}

static void atomic(Lx *x, uint32_t w) {
    int size = BITS(w, 30, 2), A = BITS(w, 23, 1), Rr = BITS(w, 22, 1), rs = BITS(w, 16, 5), o3 = BITS(w, 15, 1),
        opc = BITS(w, 12, 3), rn = BITS(w, 5, 5), rt = BITS(w, 0, 5);
    int nbits = 8 << size;
    const char *t = F("uint%d_t", nbits);
    const char *p = F("(%s *)RT_GUEST_WRITE_PTR(%s, sizeof(%s))", t, XS(rn), t), *v = F("(%s)%s", t, X(rs));
    static const char *const orders[] = {"__ATOMIC_RELAXED", "__ATOMIC_RELEASE", "__ATOMIC_ACQUIRE", "__ATOMIC_ACQ_REL"};
    const char *order = orders[A << 1 | Rr], *expr;
    if (o3) {
        if (opc == 4 && rs == 31 && A && !Rr) {
            const char *read = F("(%s *)RT_GUEST_READ_PTR(%s, sizeof(%s))", t, XS(rn), t);
            return op(x, SET(size == 3, rt, F("__atomic_load_n(%s, __ATOMIC_ACQUIRE)", read)));
        }
        if (opc) lx_unsupported(x, "ldapr");
        expr = F("__atomic_exchange_n(%s, %s, %s)", p, v, order);
    } else if (opc < 4) {
        static const char *const fns[] = {"add", "and", "xor", "or"};
        const char *operand = opc == 1 ? F("(%s)~%s", t, X(rs)) : v;
        expr = F("__atomic_fetch_%s(%s, %s, %s)", fns[opc], p, operand, order);
    } else {
        static const char *const fns[] = {"smax", "smin", "umax", "umin"};
        expr = F("atomic_%s%d(%s, %s)", fns[opc - 4], nbits, XS(rn), v);
    }
    op(x, SET(size == 3, rt, expr));
}

static void ldst_pair(Lx *x, uint32_t w) {
    int opc = BITS(w, 30, 2), mode = BITS(w, 23, 2), L = BITS(w, 22, 1);
    int64_t imm7 = lx_sext(BITS(w, 15, 7), 7);
    int rt2 = BITS(w, 10, 5), rn = BITS(w, 5, 5), rt = BITS(w, 0, 5);
    if (opc == 3) lx_unsupported(x, "pair opc 3");
    int scale = opc == 2 ? 3 : 2;
    int64_t off = imm7 * (1 << scale);
    const char *base = XS(rn);
    int post = mode == 1, wb = mode == 1 || mode == 3;
    const char *ea = post ? base : off >= 0 ? F("%s + %lld", base, (long long)off) : F("%s - %lld", base, (long long)-off);
    LxBuf b = {0};
    lx_cat(x, &b, "{ ");
    lx_cat(x, &b, F("uint64_t ea = %s;", ea));
    if (L) {
        if (opc == 2) lx_cat(x, &b, " uint64_t a = LD64(ea), b = LD64(ea + 8);");
        else if (opc == 1) lx_cat(x, &b, " uint64_t a = (int64_t)(int32_t)LD32(ea), b = (int64_t)(int32_t)LD32(ea + 4);");
        else lx_cat(x, &b, " uint64_t a = LD32(ea), b = LD32(ea + 4);");
    } else if (opc == 2) {
        lx_cat(x, &b, F(" ST64(ea, %s); ST64(ea + 8, %s);", X(rt), X(rt2)));
    } else {
        lx_cat(x, &b, F(" ST32(ea, %s); ST32(ea + 4, %s);", W(rt), W(rt2)));
    }
    if (wb) {
        const char *dst = rn == 31 ? "c->sp" : F("c->x[%d]", rn);
        if (!post) lx_cat(x, &b, F(" %s = ea;", dst));
        else lx_cat(x, &b, off >= 0 ? F(" %s = ea + %lld;", dst, (long long)off) : F(" %s = ea - %lld;", dst, (long long)-off));
    }
    if (L) {
        lx_cat(x, &b, F(" %s", SET(1, rt, "a")));
        lx_cat(x, &b, F(" %s", SET(1, rt2, "b")));
    }
    lx_cat(x, &b, " }");
    op(x, b.s);
}

static void ldst_reg(Lx *x, uint32_t w) {
    int size = BITS(w, 30, 2), opc = BITS(w, 22, 2), rn = BITS(w, 5, 5), rt = BITS(w, 0, 5);
    const char *base = XS(rn), *ea, *wb = NULL;
    if (BITS(w, 24, 2) == 1) {
        ea = F("%s + %s", base, lx_hx(x, (uint64_t)BITS(w, 10, 12) << size));
    } else {
        int kind = BITS(w, 10, 2);
        if (BITS(w, 21, 1)) {
            if (kind == 0) return atomic(x, w);
            if (kind != 2) lx_unsupported(x, "ldst reg pac");
            int rm = BITS(w, 16, 5), option = BITS(w, 13, 3), S = BITS(w, 12, 1);
            if (option != 2 && option != 3 && option != 6 && option != 7) lx_unsupported(x, "ldst reg option");
            ea = F("%s + %s", base, extend_expr(x, rm, option, S ? size : 0));
        } else {
            int64_t imm9 = lx_sext(BITS(w, 12, 9), 9);
            const char *sign_imm = imm9 >= 0 ? F("+ %lld", (long long)imm9) : F("- %lld", (long long)-imm9);
            if (kind == 0 || kind == 2) {
                ea = F("%s %s", base, sign_imm);
            } else if (kind == 1) {
                ea = base;
                wb = F("%s %s", base, sign_imm);
            } else {
                ea = F("%s %s", base, sign_imm);
                wb = "ea";
            }
        }
    }
    int nbits = 8 << size;
    const char *part, *load = NULL;
    if (opc == 0) {
        part = F("ST%d(ea, %s);", nbits, size == 3 ? X(rt) : W(rt));
    } else if (opc == 1) {
        part = F("uint64_t v = LD%d(ea);", nbits);
        load = SET(1, rt, "v");
    } else if (size == 3) {
        return op(x, "/* prfm */");
    } else if (size == 2 && opc == 3) {
        lx_unsupported(x, "ldst size2 opc3");
    } else {
        part = F("uint64_t v = (uint64_t)(int64_t)(int%d_t)LD%d(ea);", nbits, nbits);
        load = SET(opc == 2 ? 1 : 0, rt, "v");
    }
    LxBuf b = {0};
    lx_cat(x, &b, F("{ uint64_t ea = %s; %s", ea, part));
    if (wb) lx_cat(x, &b, F(" %s = %s;", rn == 31 ? "c->sp" : F("c->x[%d]", rn), wb));
    if (load) lx_cat(x, &b, F(" %s", load));
    lx_cat(x, &b, " }");
    op(x, b.s);
}

static void ldst(Lx *x, uint32_t w, uint64_t pc) {
    if (BITS(w, 26, 1)) return simd_c_ldst(x, w, pc);
    if (BITS(w, 24, 6) == 0x08) return ldst_excl(x, w);
    if (BITS(w, 27, 3) == 3 && BITS(w, 24, 2) == 0) {   // literal
        int opc = BITS(w, 30, 2), rt = BITS(w, 0, 5);
        uint64_t addr = pc + (uint64_t)(lx_sext(BITS(w, 5, 19), 19) * 4);
        if (opc == 0) return op(x, SET(0, rt, F("LD32(%s)", lx_hx(x, addr))));
        if (opc == 1) return op(x, SET(1, rt, F("LD64(%s)", lx_hx(x, addr))));
        if (opc == 2) return op(x, SET(1, rt, F("(int64_t)(int32_t)LD32(%s)", lx_hx(x, addr))));
        return op(x, "/* prfm */");
    }
    if (BITS(w, 27, 3) == 5) return ldst_pair(x, w);
    if (BITS(w, 27, 3) == 7) return ldst_reg(x, w);
    if ((w & 0xFFE00000) == 0xD9200000 && BITS(w, 10, 2)) {   // STG: no MTE, only the base writeback remains
        int mode = BITS(w, 10, 2), rn = BITS(w, 5, 5);
        if (mode == 2) return op(x, "/* stg */");
        int64_t off = lx_sext(BITS(w, 12, 9), 9) * 16;
        const char *dst = rn == 31 ? "c->sp" : F("c->x[%d]", rn);
        return op(x, F("%s = %s + %s; /* stg */", dst, XS(rn), lx_hx(x, (uint64_t)off)));
    }
    lx_unsupported(x, "ldst %08x", w);
}

// ---------------------------------------------------------------- data processing (reg)

static void dp_reg(Lx *x, uint32_t w) {
    int sf = BITS(w, 31, 1), rd = BITS(w, 0, 5), rn = BITS(w, 5, 5), rm = BITS(w, 16, 5);
    int size = sf ? 64 : 32;
    if (!BITS(w, 28, 1)) {
        if (BITS(w, 24, 4) == 0xA) {   // logical shifted
            int opc = BITS(w, 29, 2), sh = BITS(w, 22, 2), N = BITS(w, 21, 1), amt = BITS(w, 10, 6);
            if (!sf && amt >= 32) lx_unsupported(x, "logical shift amount");
            const char *b = shift_expr(x, sf, R(x, sf, rm, 0), sh, amt);
            if (N) b = F("(uint%d_t)~%s", size, b);
            const char *a = R(x, sf, rn, 0);
            const char *expr = F("%s %s %s", a, opc == 1 ? "|" : opc == 2 ? "^" : "&", b);
            if (opc == 3) return op(x, SET(sf, rd, F("logic%d(c, (uint%d_t)(%s))", size, size, expr)));
            return op(x, SET(sf, rd, expr));
        }
        if (BITS(w, 24, 4) == 0xB) {   // add/sub shifted or extended
            int opv = BITS(w, 30, 1), S = BITS(w, 29, 1), sp_ok;
            const char *a, *b;
            if (BITS(w, 21, 1) == 0) {
                int sh = BITS(w, 22, 2), amt = BITS(w, 10, 6);
                if (sh == 3) lx_unsupported(x, "add shift ror");
                a = R(x, sf, rn, 0);
                b = shift_expr(x, sf, R(x, sf, rm, 0), sh, amt);
                sp_ok = 0;
            } else {
                if (BITS(w, 22, 2)) lx_unsupported(x, "add ext opt");
                int option = BITS(w, 13, 3), amt = BITS(w, 10, 3);
                a = R(x, sf, rn, 1);
                b = extend_expr(x, rm, option, amt);
                if (!sf) b = F("(uint32_t)(%s)", b);
                sp_ok = !S;
            }
            if (S) return op(x, SET(sf, rd, F("%s%d(c, %s, (uint%d_t)(%s))", opv ? "subs" : "adds", size, a, size, b)));
            return op(x, lx_set_reg(x, sf, rd, F("%s %s %s", a, opv ? "-" : "+", b), sp_ok));
        }
        lx_unsupported(x, "dp_reg %08x", w);
    }
    int op2 = BITS(w, 21, 4);
    if (BITS(w, 24, 4) == 0xB) {   // 3-source
        int op54 = BITS(w, 29, 2), op31 = BITS(w, 21, 3), o0 = BITS(w, 15, 1), ra = BITS(w, 10, 5);
        if (op54) lx_unsupported(x, "dp3 op54");
        const char *sgn = o0 ? "-" : "+";
        if (op31 == 0) return op(x, SET(sf, rd, F("%s %s %s * %s", R(x, sf, ra, 0), sgn, R(x, sf, rn, 0), R(x, sf, rm, 0))));
        if (op31 == 1)
            return op(x, SET(1, rd, F("%s %s (uint64_t)((int64_t)(int32_t)%s * (int64_t)(int32_t)%s)", X(ra), sgn, W(rn), W(rm))));
        if (op31 == 5) return op(x, SET(1, rd, F("%s %s (uint64_t)%s * (uint64_t)%s", X(ra), sgn, W(rn), W(rm))));
        if (op31 == 2)
            return op(x, SET(1, rd, F("(uint64_t)(((__int128)(int64_t)%s * (__int128)(int64_t)%s) >> 64)", X(rn), X(rm))));
        if (op31 == 6) return op(x, SET(1, rd, F("(uint64_t)(((unsigned __int128)%s * %s) >> 64)", X(rn), X(rm))));
        lx_unsupported(x, "dp3");
    }
    if (op2 == 0) {   // add/sub with carry
        int opv = BITS(w, 30, 1), S = BITS(w, 29, 1);
        return op(x, SET(sf, rd, F("%s%s%d(c, %s, %s)", opv ? "sbc" : "adc", S ? "s" : "", size, R(x, sf, rn, 0), R(x, sf, rm, 0))));
    }
    if (op2 == 2) {   // conditional compare
        int opv = BITS(w, 30, 1), imm_form = BITS(w, 11, 1), cond = BITS(w, 12, 4), nzcv = BITS(w, 0, 4);
        const char *b = imm_form ? lx_hx(x, (uint64_t)rm) : R(x, sf, rm, 0);
        return op(x, F("if (%s) (void)%s%d(c, %s, %s); else c->nzcv = %s;", cond_expr(x, cond), opv ? "subs" : "adds",
                       size, R(x, sf, rn, 0), b, lx_hx(x, (uint64_t)nzcv << 28)));
    }
    if (op2 == 4) {   // conditional select
        int opv = BITS(w, 30, 1), o2 = BITS(w, 10, 2), cond = BITS(w, 12, 4);
        const char *b = R(x, sf, rm, 0), *alt;
        if (opv == 0 && o2 == 0) alt = b;
        else if (opv == 0 && o2 == 1) alt = F("%s + 1", b);
        else if (opv == 1 && o2 == 0) alt = F("~%s", b);
        else if (opv == 1 && o2 == 1) alt = F("-%s", b);
        else lx_unsupported(x, "csel variant");
        return op(x, SET(sf, rd, F("(%s) ? %s : (uint%d_t)(%s)", cond_expr(x, cond), R(x, sf, rn, 0), size, alt)));
    }
    if (op2 == 6) {
        int opcode = BITS(w, 10, 6);
        if (BITS(w, 30, 1)) {   // 1-source
            if (BITS(w, 16, 5) == 1 && sf && opcode <= 0x11) return op(x, "/* pac */");
            if (BITS(w, 16, 5)) lx_unsupported(x, "dp1 opcode2");
            const char *a = R(x, sf, rn, 0), *expr = NULL;
            switch (opcode) {
            case 0: expr = F("rbit%d(%s)", size, a); break;
            case 1: expr = F("rev16_%d(%s)", size, a); break;
            case 2: expr = sf ? F("rev32_64(%s)", a) : F("__builtin_bswap32(%s)", a); break;
            case 3: expr = sf ? F("__builtin_bswap64(%s)", a) : NULL; break;
            case 4: expr = F("clz%d(%s)", size, a); break;
            case 5: expr = F("cls%d(%s)", size, a); break;
            }
            if (!expr) lx_unsupported(x, "dp1");
            return op(x, SET(sf, rd, expr));
        }
        if (opcode >= 16 && opcode <= 23) return simd_c_crc(x, w);
        if (opcode == 12 && sf)
            return op(x, SET(1, rd, F("((uint64_t)rt_pacga(%s, %s) << 32)", R(x, 1, rn, 0), R(x, 1, rm, 1))));
        const char *a = R(x, sf, rn, 0), *b = R(x, sf, rm, 0), *expr = NULL;
        switch (opcode) {
        case 2: expr = F("udiv%d(%s, %s)", size, a, b); break;
        case 3: expr = F("sdiv%d(%s, %s)", size, a, b); break;
        case 8: expr = F("%s << (%s & %d)", a, b, size - 1); break;
        case 9: expr = F("%s >> (%s & %d)", a, b, size - 1); break;
        case 10: expr = F("(uint%d_t)((int%d_t)%s >> (%s & %d))", size, size, a, b, size - 1); break;
        case 11: expr = F("ROR%d(%s, %s & %d)", size, a, b, size - 1); break;
        }
        if (!expr) lx_unsupported(x, "dp2");
        return op(x, SET(sf, rd, expr));
    }
    lx_unsupported(x, "dp_reg %08x", w);
}

// ---------------------------------------------------------------- entry

void lift(uint32_t w, uint64_t pc, Insn *out) {
    Lx x = {0};
    memset(out, 0, sizeof *out);
    x.out = out;
    if (setjmp(x.unsupported)) {
        insn_free(out);
        out->kind = INSN_TRAP;
        out->code = lx_keep(lx_fmt(&x, "rt_udf(c, %s); /* %s */", lx_hx(&x, pc), x.msg));
        lx_reset(&x);
        return;
    }
    int op0 = BITS(w, 25, 4);
    if ((op0 & 0xE) == 0x8) dp_imm(&x, w, pc);
    else if ((op0 & 0xE) == 0xA) branch_sys(&x, w, pc);
    else if ((op0 & 0x5) == 0x4) ldst(&x, w, pc);
    else if ((op0 & 0x7) == 0x5) dp_reg(&x, w);
    else if ((op0 & 0x7) == 0x7) simd_c_dp(&x, w, pc);
    else {
        out->kind = INSN_TRAP;
        out->code = lx_keep(lx_fmt(&x, "rt_udf(c, %s);", lx_hx(&x, pc)));
    }
    lx_reset(&x);
}

void insn_free(Insn *in) {
    free(in->code), free(in->target_reg), free(in->cond);
    in->code = in->target_reg = in->cond = NULL;
}
