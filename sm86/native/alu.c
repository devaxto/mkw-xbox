/* glsl/alu.py and core.py's arithmetic dispatch. Preserve expression spelling and evaluation order. */
#include "builder.h"
#include "constants.h"
#include <stdio.h>
#include <stdlib.h>
static const char *bop(const char *s) { return EQ(s, "AND") ? "&&" : EQ(s, "OR") ? "||" : "!="; }
static const char *icmp(const char *s) {
    return EQ(s, "LT")   ? "<"
           : EQ(s, "EQ") ? "=="
           : EQ(s, "LE") ? "<="
           : EQ(s, "GT") ? ">"
           : EQ(s, "NE") ? "!="
           : EQ(s, "GE") ? ">="
                         : NULL;
}
static const char *rounding(const char *s, const char *fallback) {
    if (EQ(s, "ROUND") || EQ(s, "RN"))
        return "roundEven";
    if (EQ(s, "FLOOR") || EQ(s, "RM"))
        return "floor";
    if (EQ(s, "CEIL") || EQ(s, "RP"))
        return "ceil";
    if (EQ(s, "TRUNC") || EQ(s, "RZ"))
        return "trunc";
    return fallback;
}
static const char *field_pred(StBuilder *b, const StInsn *i, const char *name, int uniform, int optional) {
    long long v = optional ? D(name, 7) : V(name), n = optional ? D(F("%s@not", name), 0) : V(F("%s@not", name));
    return st_pred(b, v, n, uniform);
}
static const char *setp(StBuilder *b, const StInsn *i) {
    int u = EQ(i->op, "UISETP");
    const char *pre = u ? "U" : "", *test = NULL;
    if (EQ(i->op, "FSETP")) {
        const char *x = st_src_cmp(b, i, 'a'), *y = st_src_cmp(b, i, 'b');
        test = st_fcmp(b, S("fcomp"), x, y);
    } else {
        const char *cmp = icmp(S("icmp")), *x = st_src(b, i, 'a'), *y = st_src(b, i, 'b');
        if (EQ(S("fmt"), "S32")) {
            x = F("int(%s)", x);
            y = F("int(%s)", y);
        }
        if (cmp)
            test = F("((%s) %s (%s))", x, cmp, y);
        if (test && EQ(S("ex"), "EX"))
            test = F("((%s) == (%s) ? %s : %s)", x, y, field_pred(b, i, F("%sPr", pre), u, 0), test);
    }
    if (!test)
        st_fail(b->c, "%s: compare %s", i->cls, *S("fcomp") ? S("fcomp") : S("icmp"));
    if (H("X"))
        st_fail(b->c, "%s.X", i->cls);
    const char *op = bop(S("bop")), *acc = field_pred(b, i, F("%sPp", pre), u, 0);
    StLines out = {0};
    long long pu = V(F("%sPu", pre)), pv = V(F("%sPv", pre));
    if (pu != 7)
        st_line(b->c, &out, F("%s%lld = %s %s %s;", u ? "up" : "p", pu, test, op, acc));
    if (pv != 7)
        st_line(b->c, &out, F("%s%lld = (!%s) %s %s;", u ? "up" : "p", pv, test, op, acc));
    return st_join(b->c, &out, " ");
}
static const char *half2(StBuilder *b, const StInsn *i, char slot, const char *swz) {
    const char *v;
    if (H(F("S%c1", slot)))
        v = F("vec2(unpackHalf2x16(0x%llxu).x, unpackHalf2x16(0x%llxu).x)", V(F("S%c", slot)) & 65535,
              V(F("S%c1", slot)) & 65535);
    else {
        const char *x = st_src(b, i, slot);
        if (EQ(swz, "H1_H0"))
            v = F("unpackHalf2x16(%s)", x);
        else if (EQ(swz, "H0_H0"))
            v = F("unpackHalf2x16(%s).xx", x);
        else if (EQ(swz, "H1_H1"))
            v = F("unpackHalf2x16(%s).yy", x);
        else if (EQ(swz, "F32"))
            v = F("vec2(uintBitsToFloat(%s))", x);
        else
            st_fail(b->c, "%s: swizzle %s", i->op, swz);
    }
    const char *name = st_operand(b, i, slot);
    if (D(F("%s@absolute", name), 0))
        v = F("abs(%s)", v);
    return D(F("%s@negate", name), 0) ? F("(-%s)", v) : v;
}
static const char *iadd3(StBuilder *b, const StInsn *i) {
    int u = H("URd");
    const char *pre = u ? "U" : "";
    long long pu = D(F("%sPu", pre), 7), pv = D(F("%sPv", pre), 7);
    StLines terms = {0};
    for (char s = 'a'; s <= 'c'; s++)
        st_line(b->c, &terms, F("uint64_t(%s)", st_neg_u(b, i, s)));
    if (H("X") && EQ(S("X"), "X")) {
        for (char q = 'p'; q <= 'q'; q++)
            st_line(b->c, &terms, F("uint64_t(%s ? 1u : 0u)", field_pred(b, i, F("%sP%c", pre, q), u, 1)));
    }
    if (pu == 7 && pv == 7) {
        StLines plain = {0};
        for (char s = 'a'; s <= 'c'; s++)
            st_line(b->c, &plain, F("(%s)", st_neg_u(b, i, s)));
        for (size_t k = 3; k < terms.n; k++)
            st_line(b->c, &plain, st_replace(b->c, terms.v[k], "uint64_t(", "uint("));
        return st_dst(b, i, F("(%s)", st_join(b->c, &plain, " + ")));
    }
    StLines out = {0};
    st_line(b->c, &out, F("uint64_t s3 = %s;", st_join(b->c, &terms, " + ")));
    st_line(b->c, &out, st_dst(b, i, "uint(s3)"));
    if (pu != 7)
        st_line(b->c, &out, F("%s%lld = ((s3 >> 32) & 1ul) != 0ul;", u ? "up" : "p", pu));
    if (pv != 7)
        st_line(b->c, &out, F("%s%lld = ((s3 >> 33) & 1ul) != 0ul;", u ? "up" : "p", pv));
    return F("{ %s }", st_join(b->c, &out, " "));
}
static const char *imad(StBuilder *b, const StInsn *i) {
    int u = H("URd");
    const char *pre = u ? "U" : "";
    if (D(F("%sPu", pre), 7) != 7)
        st_fail(b->c, "%s: carry out", i->cls);
    const char *x = st_src(b, i, 'a'), *y = st_src(b, i, 'b');
    int hi = strstr(i->cls, "imad_hi_") != NULL, wide = strstr(i->cls, "imad_wide_") != NULL;
    if (!hi && !wide) {
        const char *e = F("(%s * %s + %s)", x, y, st_neg_u(b, i, 'c'));
        if (EQ(S("X"), "X"))
            e = F("(%s + (%s ? 1u : 0u))", e, field_pred(b, i, F("%sPp", pre), u, 1));
        return st_dst(b, i, e);
    }
    if (EQ(S("X"), "X"))
        st_fail(b->c, "%s: .X", i->cls);
    const char *prod = EQ(S("fmt"), "S32") ? F("uint64_t(int64_t(int(%s)) * int64_t(int(%s)))", x, y)
                                           : F("(uint64_t(%s) * uint64_t(%s))", x, y);
    if (hi)
        return st_dst(b, i, F("(uint(%s >> 32) + %s)", prod, st_neg_u(b, i, 'c')));
    const char *high = st_src_hi(b, i, 'c'), *low = st_src(b, i, 'c'),
               *z = F("((uint64_t(%s) << 32) | uint64_t(%s))", high, low), *name = st_operand(b, i, 'c');
    if (D(F("%s@negate", name), 0))
        z = F("(0ul - %s)", z);
    long long n = V(F("%sRd", pre));
    if (n == (u ? 63 : 255))
        return "";
    if (u)
        b->uregs[n] = b->uregs[n + 1] = 1;
    else
        b->regs[n] = b->regs[n + 1] = 1;
    return F("{ uint64_t w = %s + %s; %s%lld = uint(w); %s%lld = uint(w >> 32); }", prod, z, u ? "ur" : "r", n,
             u ? "ur" : "r", n + 1);
}
static const char *shf(StBuilder *b, const StInsn *i, int u) {
    const char *fmt = S("fmt");
    int wide = EQ(fmt, "U64") || EQ(fmt, "S64"), lim = wide ? 64 : 32, clamp = EQ(S("cw"), "C"), arith = fmt[0] == 'S';
    const char *y = st_src(b, i, 'b'), *amt = clamp ? F("min(%s, %du)", y, lim) : F("(%s & %du)", y, lim - 1),
               *z = st_src(b, i, 'c'), *x = st_src(b, i, 'a');
    const char *v = F("((uint64_t(%s) << 32) | uint64_t(%s))", z, x), *sh = EQ(S("dir"), "L") ? "<<" : ">>";
    if (wide && clamp && arith && EQ(sh, ">>"))
        v = F("uint64_t(int64_t(%s) >> min(%s, 63u))", v, y);
    else if (wide && clamp) {
        const char *shifted = arith ? F("uint64_t(int64_t(%s) %s %s)", v, sh, y) : F("(%s %s %s)", v, sh, y);
        v = F("(%s >= 64u ? 0ul : %s)", y, shifted);
    } else
        v = arith ? F("uint64_t(int64_t(%s) %s %s)", v, sh, amt) : F("(%s %s %s)", v, sh, amt);
    const char *e = EQ(S("hilo"), "HI") ? F("uint(%s >> 32)", v) : F("uint(%s)", v);
    if (u) {
        long long n = V("URd");
        if (n == 63)
            return "";
        b->uregs[n] = 1;
        return F("ur%lld = %s;", n, e);
    }
    return st_dst(b, i, e);
}
static const char *lea(StBuilder *b, const StInsn *i) {
    long long s = V("scaleU5");
    if (EQ(i->op, "ULEA") && D("UPu", 7) != 7)
        st_fail(b->c, "ULEA with carry");
    if (D("Pu", 7) != 7) {
        if (EQ(S("hilo"), "HI"))
            st_fail(b->c, "%s HI with carry out", i->cls);
        const char *x = st_neg_u(b, i, 'a'), *y = st_neg_u(b, i, 'b'), *dst = st_dst(b, i, "uint(s3)");
        return F("{ uint64_t s3 = uint64_t(%s << %lldu) + uint64_t(%s); %s p%lld = (s3 >> 32) != 0ul; }", x, s, y, dst,
                 V("Pu"));
    }
    const char *x = st_neg_u(b, i, 'a'), *y = st_neg_u(b, i, 'b');
    if (EQ(S("hilo"), "HI")) {
        const char *z = H("sx32") && EQ(S("sx32"), "SX32") ? F("uint(int(%s) >> 31)", x) : st_src(b, i, 'c');
        const char *hi = F("uint(((uint64_t(%s) << 32) | uint64_t(%s)) << %lldu >> 32)", z, x, s);
        return st_dst(b, i, F("(%s + %s)", hi, y));
    }
    return st_dst(b, i, F("((%s << %lldu) + %s)", x, s, y));
}
static const char *lop3(StBuilder *b, const StInsn *i, int u) {
    const char *x = st_src(b, i, 'a'), *y = st_src(b, i, 'b'), *z = st_src(b, i, 'c'),
               *form = st_lop3_forms[V("imm8") & 255], *e;
    if (!form) {
        b->uses_lop3 = 1;
        e = F("lop3(%s, %s, %s, %lldu)", x, y, z, V("imm8"));
    } else {
        e = st_replace(b->c, form, "{a}", F("(%s)", x));
        e = st_replace(b->c, e, "{b}", F("(%s)", y));
        e = st_replace(b->c, e, "{c}", F("(%s)", z));
    }
    const char *pre = u ? "U" : "";
    long long pu = D(F("%sPu", pre), 7);
    if (pu != 7) {
        const char *pop = S("pop"), *op = EQ(pop, "PAND")   ? "&&"
                                          : EQ(pop, "POR")  ? "||"
                                          : EQ(pop, "PXOR") ? "!="
                                                            : NULL;
        if (!op)
            st_fail(b->c, "%s: pop %s", i->cls, pop);
        const char *p = field_pred(b, i, F("%sPp", pre), u, 0), *tmp = F("lr%zu", i->pc);
        const char *res = F("uint %s = %s; %s%lld = (%s != 0u) %s %s;", tmp, e, u ? "up" : "p", pu, tmp, op, p);
        long long n = V(u ? "URd" : "Rd");
        if (n != (u ? 63 : 255)) {
            if (u)
                b->uregs[n] = 1;
            else
                b->regs[n] = 1;
            res = F("%s %s%lld = %s;", res, u ? "ur" : "r", n, tmp);
        }
        return F("{ %s }", res);
    }
    if (u) {
        long long n = V("URd");
        if (n == 63)
            return "";
        b->uregs[n] = 1;
        return F("ur%lld = %s;", n, e);
    }
    return st_dst(b, i, e);
}
static const char *plop3(StBuilder *b, const StInsn *i, int u) {
    const char *pre = u ? "U" : "", *ins[3];
    ins[0] = field_pred(b, i, F("%sPp", pre), u, 0);
    ins[1] = field_pred(b, i, F("%sPq", pre), u, 0);
    const char *r = H("UPr") ? "UPr" : "Pr";
    ins[2] = field_pred(b, i, r, EQ(r, "UPr"), 0);
    StLines out = {0};
    for (int t = 0; t < 2; t++) {
        long long d = V(F("%sP%c", pre, t ? 'v' : 'u')), lut = V(t ? "vimm8" : "uimm8");
        if (d == 7)
            continue;
        StLines terms = {0};
        for (int bit = 0; bit < 8; bit++)
            if (lut >> bit & 1) {
                StLines lits = {0};
                for (int k = 0; k < 3; k++)
                    st_line(b->c, &lits, bit >> (2 - k) & 1 ? ins[k] : F("!(%s)", ins[k]));
                st_line(b->c, &terms, F("(%s)", st_join(b->c, &lits, " && ")));
            }
        st_line(b->c, &out, F("%s%lld = %s;", u ? "up" : "p", d, terms.n ? st_join(b->c, &terms, " || ") : "false"));
    }
    return st_join(b->c, &out, " ");
}
const char *st_alu(StBuilder *b, const StInsn *i) {
    const char *op = i->op;
    if (EQ(op, "FSETP") || EQ(op, "ISETP") || EQ(op, "UISETP"))
        return setp(b, i);
    if (EQ(op, "IADD3") || EQ(op, "UIADD3"))
        return iadd3(b, i);
    if (EQ(op, "IMAD") || EQ(op, "UIMAD"))
        return imad(b, i);
    if (EQ(op, "SHF") || EQ(op, "USHF"))
        return shf(b, i, EQ(op, "USHF"));
    if (EQ(op, "LEA") || EQ(op, "ULEA"))
        return lea(b, i);
    if (EQ(op, "LOP3") || EQ(op, "ULOP3"))
        return lop3(b, i, EQ(op, "ULOP3"));
    if (EQ(op, "PLOP3") || EQ(op, "UPLOP3"))
        return plop3(b, i, EQ(op, "UPLOP3"));
    if (EQ(op, "MOV"))
        return st_dst(b, i, st_src(b, i, 'b'));
    if (EQ(op, "UMOV")) {
        long long n = V("URd");
        if (n == 63)
            return "";
        b->uregs[n] = 1;
        return F("ur%lld = %s;", n, st_src(b, i, 'b'));
    }
    if (EQ(op, "FADD")) {
        const char *x = st_src_f(b, i, 'a'), *z = st_src_f(b, i, 'c');
        return st_dst_f(b, i, F("(%s + %s)", x, z));
    }
    if (EQ(op, "FFMA")) {
        const char *x = st_src_f(b, i, 'a'), *y = st_src_f(b, i, 'b'), *z = st_src_f(b, i, 'c');
        return st_dst_f(b, i, F("fma(%s, %s, %s)", x, y, z));
    }
    if (EQ(op, "FMUL")) {
        const char *scale = S("scale"), *tail = EQ(scale, "D2")   ? " * 0.5"
                                                : EQ(scale, "D4") ? " * 0.25"
                                                : EQ(scale, "D8") ? " * 0.125"
                                                : EQ(scale, "M2") ? " * 2.0"
                                                : EQ(scale, "M4") ? " * 4.0"
                                                : EQ(scale, "M8") ? " * 8.0"
                                                                  : "";
        if (!*tail && H("Ra") && H("Rb") && !D("Ra@negate", 0) && !D("Ra@absolute", 0) && !D("Rb@negate", 0) &&
            !D("Rb@absolute", 0)) {
            StFold a = b->fold[V("Ra")], d = b->fold[V("Rb")];
            if (a.kind == 3 && d.kind == 2)
                return st_dst_f(b, i, a.text);
            if (d.kind == 3 && a.kind == 2)
                return st_dst_f(b, i, d.text);
        }
        const char *x = st_src_f(b, i, 'a'), *y = st_src_f(b, i, 'b');
        return st_dst_f(b, i, F("(%s * %s%s)", x, y, tail));
    }
    if (EQ(op, "MUFU")) {
        const char *fn = S("mufuop"), *name = EQ(fn, "COS")    ? "cos"
                                              : EQ(fn, "SIN")  ? "sin"
                                              : EQ(fn, "EX2")  ? "exp2"
                                              : EQ(fn, "LG2")  ? "log2"
                                              : EQ(fn, "RCP")  ? "RCP"
                                              : EQ(fn, "RSQ")  ? "inversesqrt"
                                              : EQ(fn, "SQRT") ? "sqrt"
                                                               : NULL;
        if (!name)
            st_fail(b->c, "MUFU.%s", fn);
        const char *x = st_src_f(b, i, 'b');
        if (EQ(fn, "COS") || EQ(fn, "SIN"))
            x = F("(%s * 6.2831853071795864)", x);
        int w = EQ(fn, "RCP") && H("Rb") && b->fold[V("Rb")].kind == 1 && EQ(x, F("uintBitsToFloat(r%lld)", V("Rb")));
        const char *out = st_dst_f(b, i, EQ(fn, "RCP") ? F("(1.0 / %s)", x) : F("%s(%s)", name, x));
        if (w && V("Rd") != 255 && !b->predicated && !EQ(S("sat"), "SAT")) {
            b->fold[V("Rd")] = (StFold){2, NULL};
            b->fold_new[V("Rd")] = 1;
        }
        return out;
    }
    if (EQ(op, "FMNMX")) {
        const char *p = field_pred(b, i, "Pp", 0, 0), *x = st_src_f(b, i, 'a'), *y = st_src_f(b, i, 'b');
        b->uses_nminmax = 1;
        return st_dst_f(b, i, F("(%s ? nmin(%s, %s) : nmax(%s, %s))", p, x, y, x, y));
    }
    if (EQ(op, "FSEL") || EQ(op, "SEL") || EQ(op, "USEL")) {
        int fp = EQ(op, "FSEL"), u = EQ(op, "USEL");
        const char *p = field_pred(b, i, u ? "UPp" : "Pp", u, 0), *x = fp ? st_src_f(b, i, 'a') : st_src(b, i, 'a'),
                   *y = fp ? st_src_f(b, i, 'b') : st_src(b, i, 'b');
        const char *e = F("(%s ? %s : %s)", p, x, y);
        return fp ? st_dst_f(b, i, e) : st_dst(b, i, e);
    }
    if (EQ(op, "IMNMX")) {
        const char *x = st_src(b, i, 'a'), *y = st_src(b, i, 'b');
        if (EQ(S("fmt"), "S32")) {
            x = F("int(%s)", x);
            y = F("int(%s)", y);
        }
        return st_dst(b, i, F("uint(%s ? min(%s, %s) : max(%s, %s))", field_pred(b, i, "Pp", 0, 0), x, y, x, y));
    }
    if (EQ(op, "R2UR")) {
        if (D("Pu", 7) != 7)
            st_fail(b->c, "R2UR with predicate");
        return st_dst(b, i, st_src(b, i, 'a'));
    }
    if (EQ(op, "UBREV"))
        return st_dst(b, i, F("bitfieldReverse(%s)", st_src(b, i, 'b')));
    if (EQ(op, "POPC") || EQ(op, "UPOPC"))
        return st_dst(b, i, F("uint(bitCount(%s))", EQ(op, "POPC") ? st_neg_u(b, i, 'b') : st_src(b, i, 'b')));
    if (EQ(op, "IABS")) {
        const char *tmp = F("ab%zu", i->pc), *d = st_dst(b, i, F("(%s * (uint(int(%s) >> 31) | 1u))", tmp, tmp));
        return *d ? F("{ uint %s = %s; %s }", tmp, st_src(b, i, 'b'), d) : "";
    }
    if (EQ(op, "FLO") || EQ(op, "UFLO")) {
        if (EQ(op, "UFLO") && D("UPu", 7) != 7)
            st_fail(b->c, "UFLO with predicate");
        if (D("Pu", 7) != 7)
            st_fail(b->c, "FLO with predicate");
        const char *v = st_src(b, i, 'b'), *name = st_operand(b, i, 'b');
        if (D(F("%s@invert", name), 0))
            v = F("(~%s)", v);
        const char *e = EQ(S("fmt"), "S32") ? F("uint(findMSB(int(%s)))", v) : F("uint(findMSB(%s))", v);
        if (EQ(S("sh"), "SH"))
            e = F("(%s == 0xffffffffu ? 0xffffffffu : 31u - %s)", e, e);
        return st_dst(b, i, e);
    }
    if (EQ(op, "SGXT")) {
        const char *bits = st_src(b, i, 'b'), *x = st_src(b, i, 'a');
        return st_dst(b, i,
                      EQ(S("fmt"), "U32") ? F("bitfieldExtract(%s, 0, int(min(%s, 32u)))", x, bits)
                                          : F("uint(bitfieldExtract(int(%s), 0, int(min(%s, 32u))))", x, bits));
    }
    if (EQ(op, "PRMT")) {
        if (*S("pmode") && !EQ(S("pmode"), "IDX"))
            st_fail(b->c, "PRMT.%s", S("pmode"));
        b->uses_prmt = 1;
        const char *x = st_src(b, i, 'a'), *y = st_src(b, i, 'b'), *z = st_src(b, i, 'c');
        return st_dst(b, i, F("prmt(%s, %s, %s)", x, y, z));
    }
    if (EQ(op, "P2R") || EQ(op, "UP2UR")) {
        int u = EQ(op, "UP2UR");
        if (*S("insert") && !EQ(S("insert"), "B0"))
            st_fail(b->c, "%s.%s", op, S("insert"));
        long long m = V("Sb") & 255;
        StLines bits = {0};
        for (int n = 0; n < 7; n++)
            st_line(b->c, &bits, F("(%s%d ? %du : 0u)", u ? "up" : "p", n, 1 << n));
        return st_dst(
            b, i,
            F("(((%s) & %lldu) | (%s & %lldu))", st_join(b->c, &bits, " | "), m, st_src(b, i, 'a'), ~m & 0xffffffffLL));
    }
    if (EQ(op, "R2P")) {
        if (!EQ(i->cls, "r2p__RIR"))
            st_fail(b->c, "%s: mask not an immediate", i->cls);
        long long m = V("Sb") & 127;
        const char *sel = S("a_bsel");
        int sn = *sel ? atoi(sel + 1) : 0;
        if (!m)
            return "";
        StLines out = {0};
        st_line(b->c, &out, F("{ uint pr = %s >> %du;", st_src(b, i, 'a'), 8 * sn));
        for (int n = 0; n < 7; n++)
            if (m >> n & 1)
                st_line(b->c, &out, F("p%d = (pr & %du) != 0u;", n, 1 << n));
        return F("%s }", st_join(b->c, &out, " "));
    }
    if (EQ(op, "F2FP")) {
        if (!EQ(S("merge"), "PACK_AB") || EQ(S("relu"), "RELU"))
            st_fail(b->c, "F2FP.%s", S("merge"));
        const char *x = st_src_f(b, i, 'a'), *y = st_src_f(b, i, 'b');
        if (EQ(S("dstfmt"), "F16"))
            return st_dst(b, i, F("packHalf2x16(vec2(%s, %s))", y, x));
        if (EQ(S("dstfmt"), "BF16"))
            return st_dst(b, i, F("((floatBitsToUint(%s) & 0xffff0000u) | (floatBitsToUint(%s) >> 16))", x, y));
        st_fail(b->c, "F2FP.%s", S("dstfmt"));
    }
    if (EQ(op, "I2F")) {
        const char *src = S("srcfmt"), *dst = S("dstfmt");
        if (!EQ(dst, "F32"))
            st_fail(b->c, "I2F.%s", dst);
        const char *v = st_src(b, i, 'b');
        int w = EQ(src, "U8") || EQ(src, "S8")     ? 8
                : EQ(src, "U16") || EQ(src, "S16") ? 16
                : EQ(src, "U32") || EQ(src, "S32") ? 32
                                                   : 0;
        if (!w)
            st_fail(b->c, "I2F.%s", src);
        const char *sel = *S("bsel") ? S("bsel") : *S("hsel") ? S("hsel") : "B0";
        int sn = w < 32 ? atoi(sel + 1) : 0;
        if (w < 32)
            v = F("bitfieldExtract(%s, %d, %d)", src[0] == 'S' ? F("int(%s)", v) : v, sn * w, w);
        else if (src[0] == 'S')
            v = F("int(%s)", v);
        return st_dst_f(b, i, F("float(%s)", v));
    }
    if (EQ(op, "I2FP")) {
        const char *src = S("srcfmt");
        if ((!EQ(src, "S32") && !EQ(src, "U32")) || !EQ(S("dstfmt"), "F32"))
            st_fail(b->c, "I2FP.%s.%s", S("dstfmt"), src);
        const char *v = st_src(b, i, 'b');
        return st_dst_f(b, i, EQ(src, "S32") ? F("float(int(%s))", v) : F("float(%s)", v));
    }
    if (EQ(op, "F2I")) {
        const char *x = F("%s(%s)", rounding(S("rnd"), "trunc"), st_src_f(b, i, 'b')), *dst = S("dstfmt"),
                   *type = dst[0] == 'S' ? "int" : "uint", *lo = NULL, *hi = NULL;
        /* alu.py:f2i formats six fixed Python floats. Literal spellings avoid host locale and %g differences. */
        if (EQ(dst, "S32")) {
            lo = "-2147483648.0";
            hi = "2147483647.0";
        } else if (EQ(dst, "U32")) {
            lo = "0.0";
            hi = "4294967295.0";
        } else if (EQ(dst, "S16")) {
            lo = "-32768.0";
            hi = "32767.0";
        } else if (EQ(dst, "U16")) {
            lo = "0.0";
            hi = "65535.0";
        } else if (EQ(dst, "S8")) {
            lo = "-128.0";
            hi = "127.0";
        } else if (EQ(dst, "U8")) {
            lo = "0.0";
            hi = "255.0";
        } else
            st_fail(b->c, "F2I.%s", dst);
        return st_dst(b, i, F("uint(%s(clamp(%s, %s, %s)))", type, x, lo, hi));
    }
    if (EQ(op, "FRND")) {
        if (!EQ(S("fmt"), "F32"))
            st_fail(b->c, "FRND.%s", S("fmt"));
        return st_dst_f(b, i, F("%s(%s)", rounding(S("rnd"), "roundEven"), st_src_f(b, i, 'b')));
    }
    if (EQ(op, "FSET")) {
        const char *x = st_src_cmp(b, i, 'a'), *y = st_src_cmp(b, i, 'b'), *cmp = st_fcmp(b, S("fcomp"), x, y);
        if (!cmp)
            st_fail(b->c, "FSET.%s", S("fcomp"));
        const char *test = F("(%s %s %s)", cmp, bop(S("bop")), field_pred(b, i, "Pp", 0, 0));
        return st_dst(b, i, F("(%s ? 0x3f800000u : 0u)", test));
    }
    if (EQ(op, "CS2R")) {
        if (!EQ(S("SRa"), "SRZ") && !EQ(S("SRa"), "SR255"))
            st_fail(b->c, "CS2R %s", S("SRa"));
        long long n = V("Rd");
        if (n == 255)
            return "";
        int k = EQ(S("sz"), "64") || EQ(S("sz"), "_64") ? 2 : 1;
        StLines out = {0};
        for (int j = 0; j < k; j++) {
            b->regs[n + j] = 1;
            st_line(b->c, &out, F("r%lld = 0u;", n + j));
        }
        return st_join(b->c, &out, " ");
    }
    if (EQ(op, "HADD2")) {
        if (strstr(i->cls, "32i"))
            st_fail(b->c, "%s", i->cls);
        const char *x = half2(b, i, 'a', S("iswzA")),
                   *z = half2(b, i, 'c', *S("iswzB_as_C") ? S("iswzB_as_C") : S("iswzB")), *e = F("(%s + %s)", x, z);
        if (EQ(S("sat"), "SAT")) {
            b->uses_nminmax = 1;
            e = F("nclamp(%s, vec2(0.0), vec2(1.0))", e);
        }
        return st_dst(b, i, EQ(S("ofmt"), "F32") ? F("floatBitsToUint((%s).x)", e) : F("packHalf2x16(%s)", e));
    }
    if (EQ(op, "HMNMX2")) {
        if (!EQ(S("ofmt"), "F16_V2") || EQ(S("nan"), "NAN") || EQ(S("xorsign"), "XORSIGN"))
            st_fail(b->c, "HMNMX2.%s.%s.%s", S("ofmt"), S("nan"), S("xorsign"));
        b->uses_nminmax = 1;
        const char *p = field_pred(b, i, "Pp", 0, 0), *x = half2(b, i, 'a', S("iswzA")),
                   *y = half2(b, i, 'b', S("iswzB"));
        return F("{ vec2 ma = %s, mb = %s; vec2 mr = (%s) ? vec2(nmin(ma.x, mb.x), nmin(ma.y, mb.y)) : vec2(nmax(ma.x, "
                 "mb.x), nmax(ma.y, mb.y)); %s }",
                 x, y, p, st_dst(b, i, "packHalf2x16(mr)"));
    }
    if (EQ(op, "HSETP2")) {
        if (!st_fcmp(b, S("cmp"), "", ""))
            st_fail(b->c, "HSETP2.%s", S("cmp"));
        const char *x = half2(b, i, 'a', S("iswzA")),
                   *z = half2(b, i, 'c', *S("iswzB_as_C") ? S("iswzB_as_C") : S("iswzB")), *bo = bop(S("bop")),
                   *acc = field_pred(b, i, "Pp", 0, 0);
        StLines out = {0};
        st_line(b->c, &out, F("vec2 ha = %s, hc = %s;", x, z));
        if (EQ(S("ftz"), "FTZ"))
            st_line(b->c, &out,
                    "ha = mix(ha, vec2(0.0), lessThan(abs(ha), vec2(6.103515625e-05))); hc = mix(hc, vec2(0.0), "
                    "lessThan(abs(hc), vec2(6.103515625e-05)));");
        st_line(
            b->c, &out,
            F("bool h0 = %s, h1 = %s;", st_fcmp(b, S("cmp"), "ha.x", "hc.x"), st_fcmp(b, S("cmp"), "ha.y", "hc.y")));
        if (EQ(S("h_and"), "H_AND"))
            st_line(b->c, &out, "h0 = h0 && h1; h1 = !h0;");
        if (V("Pu") != 7)
            st_line(b->c, &out, F("p%lld = h0 %s %s;", V("Pu"), bo, acc));
        if (V("Pv") != 7)
            st_line(b->c, &out, F("p%lld = h1 %s %s;", V("Pv"), bo, acc));
        return F("{ %s }", st_join(b->c, &out, " "));
    }
    return NULL;
}
