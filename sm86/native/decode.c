/* SM86 decoder written by hand, checked using black-box instruction queries on the PC.
 * Encoding constants here describe instruction forms, never a corpus of game words.
 * Keep this allocation-free so the native translator can call it on the build workers.
 */
#include "decode.h"
#include <stdio.h>
#include <string.h>

typedef struct {
    uint64_t lo, hi;
    struct sm86_insn *o;
} Context;
static uint64_t bits(Context *c, unsigned p, unsigned n) {
    uint64_t v = p >= 64 ? c->hi >> (p - 64) : c->lo >> p;
    if (p < 64 && p + n > 64)
        v |= c->hi << (64 - p);
    return v & ((UINT64_C(1) << n) - 1);
}
static struct sm86_field *field(Context *c, const char *name, uint64_t v, unsigned n) {
    struct sm86_field *f = &c->o->fields[c->o->count++];
    snprintf(f->name, sizeof(f->name), "%s", name);
    f->value[0] = v;
    f->width[0] = n;
    f->slots = 1;
    return f;
}
static void raw(Context *c, const char *name, unsigned p, unsigned n) { field(c, name, bits(c, p, n), n); }
static void enumeration(Context *c, const char *name, uint64_t v, unsigned n, const char *names) {
    struct sm86_field *f = field(c, name, v, n);
    const char *p = names;
    for (uint64_t i = 0; i < v; i++) {
        p = strchr(p, '|');
        if (!p)
            return;
        p++;
    }
    const char *end = strchr(p, '|');
    size_t len = end ? (size_t)(end - p) : strlen(p);
    if (len >= sizeof(f->symbol))
        len = sizeof(f->symbol) - 1;
    memcpy(f->symbol, p, len);
    f->symbol[len] = 0;
}
static void en(Context *c, const char *name, unsigned p, unsigned n, const char *names) {
    enumeration(c, name, bits(c, p, n), n, names);
}
static void reg(Context *c, const char *name, unsigned p, int u) {
    struct sm86_field *f = field(c, name, bits(c, p, u ? 6 : 8), u ? 6 : 8);
    if (f->value[0] == (u ? 63 : 255))
        snprintf(f->symbol, sizeof(f->symbol), "%sZ", u ? "UR" : "R");
    else
        snprintf(f->symbol, sizeof(f->symbol), "%s%u", u ? "UR" : "R", (unsigned)f->value[0]);
}
static void pred(Context *c, const char *name, unsigned p, int u) {
    struct sm86_field *f = field(c, name, bits(c, p, 3), 3);
    if (u && f->value[0] == 7)
        strcpy(f->symbol, "UPT");
    else
        snprintf(f->symbol, sizeof(f->symbol), "%s%u", u ? "UP" : "P", (unsigned)f->value[0]);
}
static void modifier(Context *c, const char *operand, const char *suffix, unsigned p) {
    char name[80];
    snprintf(name, sizeof(name), "%s@%s", operand, suffix);
    raw(c, name, p, 1);
}
static void pp(Context *c, int u) {
    pred(c, u ? "UPp" : "Pp", 87, u);
    raw(c, u ? "UPp@not" : "Pp@not", 90, 1);
}
static void outputs(Context *c, int u, int second) {
    pred(c, u ? "UPu" : "Pu", 81, u);
    if (second)
        pred(c, u ? "UPv" : "Pv", 84, u);
}
static void bank(Context *c, const char *slot, int bytes) {
    char name[80];
    snprintf(name, sizeof(name), "ConstBankAddress%d(S%s_bank,S%s_addr)", bytes ? 1 : 2, slot, slot);
    struct sm86_field *f = field(c, name, bits(c, 54, 5), 5);
    f->slots = 2;
    f->value[1] = bits(c, bytes ? 32 : 40, bytes ? 16 : 14);
    f->width[1] = bytes ? 16 : 14;
}
static void identity(Context *c, const char *op, const char *cls) {
    snprintf(c->o->mnemonic, sizeof(c->o->mnemonic), "%s", op);
    snprintf(c->o->cls, sizeof(c->o->cls), "%s", cls);
}
/* The low opcode selects a family; bits 9..11 select the source in bits 32..63.
 * Forms with c in that position put b in bits 64..71 instead. */
static const char *source(Context *c, int mode, const char *slot, int u) {
    const char *name;
    if (mode == 4 || mode == 2) {
        name = !strcmp(slot, "b") ? "Sb" : "Sc";
        raw(c, name, 32, 32);
    } else if (mode == 5 || mode == 3) {
        name = !strcmp(slot, "b") ? "Sb" : "Sc";
        bank(c, slot, 0);
    } else {
        int uniform = u || mode == 6 || mode == 7;
        name = !strcmp(slot, "b") ? (uniform ? "URb" : "Rb") : (uniform ? "URc" : "Rc");
        reg(c, name, 32, uniform);
    }
    return name;
}
static void operands(Context *c, int mode, int u, int three, int floating, int negate, int invert) {
    const char *a = u ? "URa" : "Ra";
    reg(c, u ? "URd" : "Rd", 16, u);
    reg(c, a, 24, u);
    if (floating)
        modifier(c, a, "absolute", 73);
    if (floating || negate || invert)
        modifier(c, a, invert ? "invert" : "negate", 72);
    int swapped = mode == 2 || mode == 3 || mode == 7;
    const char *s = source(c, mode, swapped ? "c" : "b", u);
    if (mode != 2 && mode != 4) {
        if (floating)
            modifier(c, s, "absolute", 62);
        if (floating || negate || invert)
            modifier(c, s, invert ? "invert" : "negate", 63);
    }
    if (three) {
        const char *other = swapped ? (u ? "URb" : "Rb") : (u ? "URc" : "Rc");
        reg(c, other, 64, u);
        if (floating)
            modifier(c, other, "absolute", 74);
        if (floating || negate || invert)
            modifier(c, other, invert ? "invert" : "negate", 75);
    }
}
static const char *form(int mode) {
    switch (mode) {
    case 1:
        return "RRR_RRR";
    case 2:
        return "RRI_RRI";
    case 3:
        return "RRC_RRC";
    case 4:
        return "RIR_RIR";
    case 5:
        return "RCR_RCR";
    case 6:
        return "RUR_RUR";
    case 7:
        return "RRU_RRU";
    default:
        return "";
    }
}
static void alu_class(Context *c, const char *op, const char *stem, int mode, int u, const char *imm) {
    char cls[128];
    const char *f = form(mode);
    if (u)
        f = mode == 4 ? imm : "URURUR_URURUR";
    else if (mode == 4 && imm)
        f = imm;
    snprintf(cls, sizeof(cls), "%s__%s", stem, f);
    identity(c, op, cls);
}
static const char *rounding = "RN|RM|RP|RZ";
static const char *fcmp = "F|LT|EQ|LE|GT|NE|GE|NUM|NAN|LTU|EQU|LEU|GTU|NEU|GEU|T";
static const char *icmp = "F|LT|EQ|LE|GT|NE|GE|T";
static const char *bop = "AND|OR|XOR";

int sm86_decode(uint64_t lo, uint64_t hi, struct sm86_insn *out) {
    memset(out, 0, sizeof(*out));
    Context ctx = {lo, hi, out}, *c = &ctx;
    unsigned opcode = lo & 0xfff, base = opcode & 0x1ff, mode = (opcode >> 9) & 7;
    if (mode == 0)
        return 0;
    int u = 0;
    /* Uniform ALU families use the upper half of the low opcode byte. */
    if (base == 0x82 || base == 0x83 || base == 0x87 || base == 0x8c || base == 0x90 || base == 0x91 || base == 0x92 ||
        base == 0x99 || base == 0x9c || base == 0xa4 || base == 0xa5 || base == 0xb9 || base == 0xbb || base == 0xbd ||
        base == 0xbe || base == 0xbf || base == 0x1c3)
        u = 1;
    pred(c, u ? "UPg" : "Pg", 12, u);
    raw(c, u ? "UPg@not" : "Pg@not", 15, 1);
    char stem[100];
    switch (base) {
    case 0x2:
    case 0x82:
        identity(c, u ? "UMOV" : "MOV",
                 u           ? (mode == 4 ? "umov__UI" : "umov__UR")
                 : mode == 1 ? "mov__RR"
                 : mode == 4 ? "mov__RI"
                 : mode == 5 ? "mov__RC"
                             : "mov__RU");
        reg(c, u ? "URd" : "Rd", 16, u);
        source(c, mode, "b", u);
        break;
    case 0x20:
    case 0x21:
    case 0x23: {
        const char *op = base == 0x20 ? "FMUL" : base == 0x21 ? "FADD" : "FFMA";
        if (base == 0x23)
            alu_class(c, op, "ffma", mode, 0, NULL);
        else {
            const char *f = base == 0x21 ? (mode == 1   ? "RRR_RR"
                                            : mode == 2 ? "RRI_RI"
                                            : mode == 3 ? "RRC_RC"
                                                        : "RRU_RU")
                                         : (mode == 1   ? "RRR_RR"
                                            : mode == 4 ? "RIR_RI"
                                            : mode == 5 ? "RCR_RC"
                                                        : "RUR_RU");
            snprintf(stem, sizeof(stem), "%s__%s", base == 0x21 ? "fadd" : "fmul", f);
            identity(c, op, stem);
        }
        if (base == 0x23 || base == 0x20)
            enumeration(c, "fmz", bits(c, 76, 1) | (bits(c, 80, 1) << 1), 2, "nofmz|FMZ|FTZ");
        else
            en(c, "ftz", 80, 1, "noftz|FTZ");
        en(c, "rnd", 78, 2, rounding);
        en(c, "sat", 77, 1, "nosat|SAT");
        if (base == 0x20)
            en(c, "scale", 84, 3, "INVALID0|D8|D4|D2|noscale|M2|M4|M8");
        if (base == 0x21) {
            reg(c, "Rd", 16, 0);
            reg(c, "Ra", 24, 0);
            modifier(c, "Ra", "absolute", 73);
            modifier(c, "Ra", "negate", 72);
            const char *s = source(c, mode, "c", 0);
            if (mode != 2) {
                modifier(c, s, "absolute", 62);
                modifier(c, s, "negate", 63);
            }
        } else
            operands(c, mode, 0, base == 0x23, 1, 0, 0);
        break;
    }
    case 0x7:
    case 0x8:
    case 0x9:
    case 0xa:
    case 0xb:
    case 0xc:
    case 0x8c:
    case 0x17:
    case 0x87: {
        const char *op = base == 0x7    ? "SEL"
                         : base == 0x8  ? "FSEL"
                         : base == 0x9  ? "FMNMX"
                         : base == 0xa  ? "FSET"
                         : base == 0xb  ? "FSETP"
                         : base == 0x17 ? "IMNMX"
                         : base == 0x87 ? "USEL"
                         : u            ? "UISETP"
                                        : "ISETP";
        int fp = base >= 0x8 && base <= 0xb, setp = base == 0xb || base == 0xc || base == 0x8c;
        const char *name = base == 0x7    ? "sel"
                           : base == 0x8  ? "fsel"
                           : base == 0x9  ? "fmnmx"
                           : base == 0xa  ? "fset"
                           : base == 0xb  ? "fsetp"
                           : base == 0x17 ? "imnmx"
                           : base == 0x87 ? "usel"
                           : u            ? "uisetp"
                                          : "isetp";
        const char *imm = (base == 0x17 || base == 0xc) ? "RsIR_RIR"
                          : base == 0x7                 ? "RuIR_RIR"
                          : base == 0x87                ? "URuIUR_URIR"
                                                        : "URsIUR_URIR";
        alu_class(c, op, name, mode, u, mode == 4 ? (fp ? NULL : imm) : NULL);
        if (base == 0x87 && mode != 4)
            strcpy(out->cls, "usel__URURUR_UUU");
        if (base == 0xc) {
            size_t n = strlen(out->cls);
            snprintf(out->cls + n, sizeof(out->cls) - n, "_%s", bits(c, 72, 1) ? "EX" : "noEX");
        }
        if (setp)
            outputs(c, u, 1);
        else
            reg(c, u ? "URd" : "Rd", 16, u);
        reg(c, u ? "URa" : "Ra", 24, u);
        if (fp) {
            modifier(c, "Ra", "absolute", 73);
            modifier(c, "Ra", "negate", 72);
        }
        const char *s = source(c, mode, "b", u);
        if (fp && mode != 4) {
            modifier(c, s, "absolute", 62);
            modifier(c, s, "negate", 63);
        }
        pp(c, u);
        if (fp)
            en(c, "ftz", 80, 1, "noftz|FTZ");
        if (base == 0x9) {
            en(c, "nan", 81, 1, "nonan|NAN");
            en(c, "xorsign", 82, 1, "noxorsign|XORSIGN");
        }
        if (base == 0xa || base == 0xb) {
            en(c, "fcomp", 76, 4, fcmp);
            en(c, "bop", 74, 2, bop);
        }
        if (base == 0x17 || base == 0xc || base == 0x8c)
            en(c, "fmt", 73, 1, "U32|S32");
        if (base == 0xc || base == 0x8c) {
            en(c, "icmp", 76, 3, icmp);
            en(c, "bop", 74, 2, bop);
            if (bits(c, 72, 1)) {
                en(c, "ex", 72, 1, "noex|EX");
                pred(c, u ? "UPr" : "Pr", 68, u);
                raw(c, u ? "UPr@not" : "Pr@not", 71, 1);
            }
        }
        break;
    }
    case 0x10:
    case 0x90: {
        /* IADD3 has no operand-swapped forms: those opcode patterns can also occur in trailing data. */
        if (mode != 1 && mode != 4 && mode != 5 && mode != 6) {
            out->count = 0;
            return 0;
        }
        int x = bits(c, 74, 1);
        snprintf(stem, sizeof(stem), "%s%s%s", u ? "uiadd3" : "iadd3", x ? "_x" : "",
                 u           ? ""
                 : mode == 4 ? "_imm"
                             : "_noimm");
        alu_class(c, u ? "UIADD3" : "IADD3", stem, mode, u, u ? "URsIUR_RIR" : "RsIR_RIR");
        operands(c, mode, u, 1, 0, !x, x);
        outputs(c, u, 1);
        if (x) {
            en(c, "X", 74, 1, "|X");
            pp(c, u);
            pred(c, u ? "UPq" : "Pq", 77, u);
            raw(c, u ? "UPq@not" : "Pq@not", 80, 1);
        }
        break;
    }
    case 0x24:
    case 0x25:
    case 0x27:
    case 0xa4:
    case 0xa5: {
        int x = bits(c, 74, 1), wide = base == 0x25 || base == 0xa5, high = base == 0x27;
        snprintf(stem, sizeof(stem), "%simad%s%s", u ? "u" : "", wide ? "_wide" : high ? "_hi" : "", x ? "_x" : "");
        alu_class(c, u ? "UIMAD" : "IMAD", stem, mode, u, u ? "URsIUR_URIUR" : "RsIR_RIR");
        if (!u && mode == 2) {
            snprintf(out->cls, sizeof(out->cls), "%s__RRsI_RRI", stem);
        }
        reg(c, u ? "URd" : "Rd", 16, u);
        reg(c, u ? "URa" : "Ra", 24, u);
        int swap = mode == 2 || mode == 3 || mode == 7;
        const char *s = source(c, mode, swap ? "c" : "b", u);
        if (swap && mode != 2)
            modifier(c, s, x ? "invert" : "negate", 63);
        const char *other = swap ? (u ? "URb" : "Rb") : (u ? "URc" : "Rc");
        reg(c, other, 64, u);
        if (!swap)
            modifier(c, other, x ? "invert" : "negate", 75);
        en(c, "fmt", 73, 1, "U32|S32");
        if (wide || high)
            outputs(c, u, 0);
        if (x) {
            en(c, "X", 74, 1, "|X");
            pp(c, u);
        }
        break;
    }
    case 0x11:
    case 0x91: {
        int high = bits(c, 80, 1), sx = bits(c, 73, 1);
        snprintf(stem, sizeof(stem), "%slea_%s_%s%s", u ? "u" : "", high ? "hi" : "lo", mode == 4 ? "imm" : "noimm",
                 sx ? "_sx32" : "");
        alu_class(c, u ? "ULEA" : "LEA", stem, mode, u, u ? (high ? "RuIR_URIR" : "URuIUR_URIUR") : "RuIR_RIR");
        reg(c, u ? "URd" : "Rd", 16, u);
        reg(c, u ? "URa" : "Ra", 24, u);
        modifier(c, u ? "URa" : "Ra", "negate", 72);
        const char *s = source(c, mode, "b", u);
        if (mode != 4)
            modifier(c, s, "negate", 63);
        if (high && !sx)
            reg(c, u ? "URc" : "Rc", 64, u);
        outputs(c, u, 0);
        en(c, "hilo", 80, 1, "LO|HI");
        if (sx)
            en(c, "sx32", 73, 1, "|SX32");
        raw(c, "scaleU5", 75, 5);
        break;
    }
    case 0x12:
    case 0x92:
        alu_class(c, u ? "ULOP3" : "LOP3", u ? "ulop3_lut" : "lop3_lut", mode, u, u ? "URuIUR_URIR" : "RuIR_RIR");
        operands(c, mode, u, 1, 0, 0, 0);
        outputs(c, u, 0);
        pp(c, u);
        raw(c, "imm8", 72, 8);
        en(c, "pop", 80, 1, "POR|PAND");
        break;
    case 0x19:
    case 0x99:
        alu_class(c, u ? "USHF" : "SHF", u ? "ushf" : "shf", mode, u, u ? "URuIUR_URIR" : "RuIR_RIR");
        if (!u && mode == 2)
            strcpy(out->cls, "shf__RRuI_RRI");
        operands(c, mode, u, 1, 0, 0, 0);
        en(c, "dir", 76, 1, "L|R");
        en(c, "cw", 75, 1, "C|W");
        en(c, "fmt", 73, 2, "U64|S64|S32|U32");
        en(c, "hilo", 80, 1, "LO|HI");
        break;
    case 0x100:
    case 0xbd:
    case 0x109:
    case 0x108:
    case 0x13:
    case 0xbe:
    case 0xbf: {
        if (mode != 1 && mode != 5 && mode != 6) {
            out->count = 0;
            return 0;
        }
        const char *op = base == 0x100   ? "FLO"
                         : base == 0xbd  ? "UFLO"
                         : base == 0x109 ? "POPC"
                         : base == 0x108 ? "MUFU"
                         : base == 0x13  ? "IABS"
                         : base == 0xbf  ? "UPOPC"
                                         : "UBREV";
        const char *f = base == 0x108  ? (mode == 1   ? "RRR_RR"
                                          : mode == 5 ? "RCR_RC"
                                                      : "RUR_RU")
                        : base == 0x13 ? (mode == 1   ? "RRR_R"
                                          : mode == 5 ? "RCR_C"
                                                      : "RUR_UR")
                        : u            ? (base == 0xbe   ? "URURUR_URUR"
                                          : base == 0xbf ? "URURUR_URUUR"
                                                         : "URURUR_URURUR")
                        : mode == 1    ? "RRR_RRR"
                                       : "RUR_RUR";
        snprintf(stem, sizeof(stem), "%s__%s",
                 base == 0x100   ? "flo"
                 : base == 0xbd  ? "uflo"
                 : base == 0x109 ? "popc"
                 : base == 0x108 ? "mufu"
                 : base == 0x13  ? "iabs"
                 : base == 0xbf  ? "upopc"
                                 : "ubrev",
                 f);
        identity(c, op, stem);
        reg(c, u ? "URd" : "Rd", 16, u);
        const char *s = source(c, mode, "b", u);
        if (base == 0x100 || base == 0xbd) {
            outputs(c, u, 0);
            en(c, "fmt", 73, 1, "U32|S32");
            en(c, "sh", 74, 1, "nosh|SH");
        }
        if (base == 0x100 || base == 0xbd || base == 0x109 || base == 0xbf)
            modifier(c, s, "invert", 63);
        if (base == 0x108) {
            modifier(c, s, "absolute", 62);
            modifier(c, s, "negate", 63);
            en(c, "mufuop", 74, 4, "COS|SIN|EX2|LG2|RCP|RSQ|RCP64H|RSQ64H|SQRT|TANH");
        }
        break;
    }
    case 0x105:
    case 0x106:
    case 0x107:
    case 0x45: {
        int f2i = base == 0x105, i2f = base == 0x106, frnd = base == 0x107;
        unsigned sf = i2f ? bits(c, 84, 2) * 2 + bits(c, 74, 1) : bits(c, 84, 2);
        if (f2i)
            snprintf(stem, sizeof(stem), "f2i__%s_32b", mode == 1 ? "Rb" : mode == 5 ? "Cb" : "URb");
        else if (i2f)
            snprintf(stem, sizeof(stem), "i2f__%s_%db", mode == 1 ? "Rb" : "UR", (sf & 6) == 0 ? 8 : 16);
        else if (frnd)
            snprintf(stem, sizeof(stem), "frnd__f32_%s", mode == 1 ? "R" : mode == 5 ? "C" : "UR");
        else
            snprintf(stem, sizeof(stem), "i2fp__%s", mode == 1 ? "RRR" : mode == 5 ? "RCR" : "RUR");
        identity(c, f2i ? "F2I" : i2f ? "I2F" : frnd ? "FRND" : "I2FP", stem);
        reg(c, "Rd", 16, 0);
        const char *s = source(c, mode, "b", 0);
        if (f2i || frnd) {
            modifier(c, s, "absolute", 62);
            modifier(c, s, "negate", 63);
            en(c, "ftz", 80, 1, "noftz|FTZ");
        }
        en(c, "rnd", 78, 2, f2i || frnd ? "ROUND|FLOOR|CEIL|TRUNC" : rounding);
        if (f2i) {
            enumeration(c, "dstfmt", bits(c, 75, 2) * 2 + bits(c, 72, 1), 3, "U8|S8|U16|S16|U32|S32|U64|S64");
            en(c, "srcfmt", 84, 2, "INVALID|F16|F32|F64");
        } else if (i2f) {
            en(c, "dstfmt", 75, 2, "INVALID|F16|F32|F64");
            enumeration(c, "srcfmt", sf, 3, "U8|S8|U16|S16|U32|S32|U64|S64");
            en(c, (sf & 6) ? "hsel" : "bsel", 60, 2, (sf & 6) ? "H0|H1|INVALID2|INVALID3" : "B0|B1|B2|B3");
        } else if (frnd) {
            enumeration(c, "fmt", 10, 4, "||||||||||F32");
        } else {
            en(c, "dstfmt", 75, 3, "F16|INVALID|F32|F64");
            enumeration(c, "srcfmt", 4 + bits(c, 74, 1), 3, "U8|S8|U16|S16|U32|S32|U64|S64");
        }
        break;
    }
    case 0x16:
    case 0x1a:
        alu_class(c, base == 0x16 ? "PRMT" : "SGXT", base == 0x16 ? "prmt" : "sgxt", mode, 0, "RuIR_RIR");
        operands(c, mode, 0, base == 0x16, 0, 0, 0);
        if (base == 0x16)
            en(c, "pmode", 72, 3, "IDX|F4E|B4E|RC8|ECL|ECR|RC16");
        else {
            en(c, "cw", 75, 1, "C|W");
            en(c, "fmt", 73, 1, "U32|S32");
        }
        break;
    case 0x3:
    case 0x83:
    case 0x4:
        identity(c,
                 base == 0x4 ? "R2P"
                 : u         ? "UP2UR"
                             : "P2R",
                 base == 0x4 ? "r2p__RIR"
                 : u         ? "up2ur__Imm"
                             : "p2r__RsIR_RIR");
        if (base != 0x4)
            reg(c, u ? "URd" : "Rd", 16, u);
        reg(c, u ? "URa" : "Ra", 24, u);
        raw(c, "Sb", 32, 32);
        en(c, base == 0x4 ? "a_bsel" : "insert", 76, 2, "B0|B1|B2|B3");
        break;
    case 0x1c2:
    case 0x1c4:
        identity(c, base == 0x1c2 ? "R2UR" : "REDUX", base == 0x1c2 ? "r2ur__noOR" : "redux_");
        reg(c, "URd", 16, 1);
        reg(c, "Ra", 24, 0);
        if (base == 0x1c2)
            outputs(c, 0, 0);
        else {
            en(c, "op", 78, 3, "AND|OR|XOR|SUM|MIN|MAX|INVALID6|INVALID7");
            en(c, "sz", 73, 1, "U32|S32");
        }
        break;
    case 0x119:
    case 0x1c3:
    case 0x5: {
        identity(c,
                 base == 0x119   ? "S2R"
                 : base == 0x1c3 ? "S2UR"
                                 : "CS2R",
                 base == 0x119   ? "s2r_"
                 : base == 0x1c3 ? "s2ur_"
                                 : "cs2r_");
        reg(c, u ? "URd" : "Rd", 16, u);
        struct sm86_field *f = field(c, "SRa", bits(c, 72, 8), 8);
        const char *alias = NULL;
        switch (f->value[0]) {
        case 0:
            alias = "SR_LANEID";
            break;
        case 33:
            alias = "SR_TID.X";
            break;
        case 34:
            alias = "SR_TID.Y";
            break;
        case 35:
            alias = "SR_TID.Z";
            break;
        case 37:
            alias = "SR_CTAID.X";
            break;
        case 38:
            alias = "SR_CTAID.Y";
            break;
        case 39:
            alias = "SR_CTAID.Z";
            break;
        case 56:
            alias = "SR_EQMASK";
            break;
        case 57:
            alias = "SR_LTMASK";
            break;
        case 58:
            alias = "SR_LEMASK";
            break;
        case 59:
            alias = "SR_GTMASK";
            break;
        case 60:
            alias = "SR_GEMASK";
            break;
        case 255:
            alias = "SRZ";
            break;
        }
        snprintf(f->symbol, sizeof(f->symbol), "SR%u%s%s", (unsigned)f->value[0], alias ? "|" : "", alias ? alias : "");
        if (base == 0x5)
            en(c, "sz", 80, 1, "32|64");
        break;
    }
    case 0x6:
    case 0x86: {
        int vu = base == 0x86;
        identity(c, vu ? "VOTEU" : "VOTE", vu ? "voteu_" : "vote_");
        reg(c, vu ? "URd" : "Rd", 16, vu);
        outputs(c, vu, 0);
        pp(c, 0);
        en(c, "voteop", 72, 2, "ALL|ANY|EQ");
        break;
    }
    case 0x1a1:
        identity(c, "MATCH", "match__ALL");
        reg(c, "Rd", 16, 0);
        reg(c, "Ra", 24, 0);
        outputs(c, 0, 0);
        en(c, "op", 72, 1, "ALL|ANY");
        en(c, "sz", 73, 1, "U32|U64");
        break;
    case 0x189:
        identity(c, "SHFL", mode == 7 ? "shfl__RII" : mode == 4 ? "shfl__RIR" : "shfl__RRI");
        reg(c, "Rd", 16, 0);
        reg(c, "Ra", 24, 0);
        outputs(c, 0, 0);
        en(c, "shflmd", 58, 2, "IDX|UP|DOWN|BFLY");
        if (mode == 7 || mode == 4)
            raw(c, "Sb", 53, 5);
        else
            reg(c, "Rb", 32, 0);
        if (mode == 7 || mode == 2)
            raw(c, "Sc", 40, 13);
        else
            reg(c, "Rc", 64, 0);
        break;
    case 0x1c:
    case 0x9c: {
        int ur = u || bits(c, 67, 1);
        identity(c, u ? "UPLOP3" : "PLOP3",
                 u    ? "uplop3_lut_2out_"
                 : ur ? "plop3_lut_2out_uniform_"
                      : "plop3_lut_2out_");
        outputs(c, u, 1);
        pp(c, u);
        pred(c, u ? "UPq" : "Pq", 77, u);
        raw(c, u ? "UPq@not" : "Pq@not", 80, 1);
        pred(c, ur ? "UPr" : "Pr", 68, ur);
        raw(c, ur ? "UPr@not" : "Pr@not", 71, 1);
        field(c, "uimm8", bits(c, 64, 3) | (bits(c, 72, 5) << 3), 8);
        raw(c, "vimm8", 16, 8);
        break;
    }
    case 0x147:
    case 0x144:
    case 0x149:
    case 0x150:
    case 0x145:
    case 0x141:
    case 0x142:
    case 0x14d:
    case 0x15b:
    case 0x148:
    case 0x158:
        switch (base) {
        case 0x147:
            identity(c, "BRA", "bra_");
            break;
        case 0x144:
            identity(c, "CALL", "call_rel__RIR");
            break;
        case 0x149:
            identity(c, "BRX", "brx_");
            break;
        case 0x158:
            identity(c, "BRXU", "brxu_");
            break;
        case 0x150:
            identity(c, "RET", "ret__REL");
            break;
        case 0x145:
            identity(c, "BSSY", "bssy_");
            break;
        case 0x141:
            identity(c, "BSYNC", "bsync_");
            break;
        case 0x142:
            identity(c, "BREAK", "break_inst_");
            break;
        case 0x14d:
            identity(c, "EXIT", "exit_");
            break;
        case 0x15b:
            identity(c, "KILL", "kill_");
            break;
        default:
            identity(c, "WARPSYNC", "warpsync__RIR");
        }
        pp(c, 0);
        if (base == 0x147 || base == 0x149 || base == 0x158)
            en(c, "depth", 85, 2, "nodepth|INC|DEC");
        if (base == 0x144 || base == 0x150)
            en(c, "depth", 86, 1, base == 0x144 ? "INC|NOINC" : "DEC|NODEC");
        if (base == 0x150)
            en(c, "addr", 85, 1, "REL|ABS");
        if (base == 0x149 || base == 0x150)
            reg(c, "Ra", 24, 0);
        if (base == 0x158)
            reg(c, "URa", 24, 1);
        if (base == 0x147 || base == 0x144 || base == 0x149 || base == 0x150 || base == 0x145 || base == 0x158)
            raw(c,
                base == 0x147                    ? "sImm"
                : base == 0x158                  ? "UR_offset"
                : base == 0x149 || base == 0x150 ? "Ra_offset"
                                                 : "Sa",
                34, base == 0x145 ? 30 : 48);
        if (base == 0x14d)
            en(c, "mode", 84, 2, "noexit_mode|KEEPREFCOUNT|PREEMPTED");
        if (base == 0x148)
            raw(c, "Sb", 32, 32);
        break;
    case 0x118:
        identity(c, "NOP", "nop_");
        break;
    case 0x192:
        identity(c, "MEMBAR", "membar_");
        en(c, "sco", 76, 3, "CTA|SM|GPU|SYS|CLU|VC");
        break;
    case 0x11a:
        identity(c, "DEPBAR", "depbar__LE");
        break;
    case 0x1ab:
        identity(c, "ERRBAR", "errbar_");
        break;
    case 0x11d:
        identity(c, "BAR", "bar__SYNC_II_optionalCount_II");
        en(c, "barmode", 77, 3, "SYNC|ARV|RED");
        raw(c, "Sb", 54, 4);
        raw(c, "Sc", 42, 12);
        break;
    case 0x181:
    case 0x183:
    case 0x184:
    case 0x186:
    case 0x187:
    case 0x188:
    case 0x18e:
    case 0x1a8: {
        int load = base == 0x181 || base == 0x183 || base == 0x184,
            global = base == 0x181 || base == 0x186 || base == 0x18e || base == 0x1a8;
        int uniform = bits(c, 91, 1), rz = bits(c, 24, 8) == 255;
        const char *op = base == 0x181   ? "LDG"
                         : base == 0x183 ? "LDL"
                         : base == 0x184 ? "LDS"
                         : base == 0x186 ? "STG"
                         : base == 0x187 ? "STL"
                         : base == 0x188 ? "STS"
                         : base == 0x18e ? "RED"
                                         : "ATOMG";
        const char *name = base == 0x181   ? "ldg"
                           : base == 0x183 ? "ldl"
                           : base == 0x184 ? "lds"
                           : base == 0x186 ? "stg"
                           : base == 0x187 ? "stl"
                           : base == 0x188 ? "sts"
                           : base == 0x18e ? "red"
                                           : "atomg";
        if (uniform && global)
            snprintf(stem, sizeof(stem), "%s_uniform__%s", name, rz ? "RaRZ" : bits(c, 90, 1) ? "Ra64" : "Ra32");
        else if (uniform)
            snprintf(stem, sizeof(stem), "%s_uniform_", name);
        else
            snprintf(stem, sizeof(stem), "%s__%s", name,
                     base == 0x18e || base == 0x1a8 ? (rz ? "RaRZ" : "RaNonRZ")
                     : rz                           ? "uImmOffset"
                                                    : "sImmOffset");
        identity(c, op, stem);
        if (load || base == 0x1a8)
            reg(c, "Rd", 16, 0);
        reg(c, "Ra", 24, 0);
        raw(c, "Ra_offset", 40, 24);
        if (!load)
            reg(c, "Rb", 32, 0);
        if (uniform)
            reg(c, load ? "Ra_URb" : "Ra_URc", load ? 32 : 64, 1);
        if (base == 0x181 || base == 0x1a8)
            outputs(c, 0, 0);
        en(c, "sz", 73, base == 0x18e || base == 0x1a8 ? 4 : 3,
           base == 0x18e || base == 0x1a8 ? "32|S32|64|F32|F16x2|S64|F64" : "U8|S8|U16|S16|32|64|128");
        if (base == 0x18e || base == 0x1a8)
            en(c, "op", 87, base == 0x18e ? 3 : 4, "ADD|MIN|MAX|INC|DEC|AND|OR|XOR|EXCH|CAS");
        if ((base == 0x184 || base == 0x188) && !rz)
            en(c, "stride", 78, 2, "X1|X4|X8|X16");
        break;
    }
    case 0x182:
    case 0xb9:
    case 0xbb: {
        int ldc = base == 0x182, offset = base == 0xbb;
        identity(c, ldc ? "LDC" : "ULDC",
                 ldc      ? (bits(c, 24, 8) == 255 ? "ldc__RaRZ" : "ldc__RaNonRZ")
                 : offset ? "uldc_ur_offset_"
                          : "uldc_const__RCR");
        reg(c, ldc ? "Rd" : "URd", 16, !ldc);
        if (ldc || offset)
            reg(c, ldc ? "Ra" : "URa", 24, !ldc);
        en(c, "sz", 73, 3, "U8|S8|U16|S16|32|64|128");
        struct sm86_field *f = field(c,
                                     ldc      ? "ConstBankAddress0(Sa_bank,Ra_offset)"
                                     : offset ? "ConstBankAddress0(Sa_bank,Sa_offset)"
                                              : "ConstBankAddress0(Sa_bank,Sa_addr)",
                                     bits(c, 54, 5), 5);
        f->slots = 2;
        f->value[1] = bits(c, 38, 16);
        f->width[1] = 16;
        break;
    }
    case 0x121:
    case 0x122:
        identity(c, base == 0x121 ? "ALD" : "AST", base == 0x121 ? "ald__LOGICAL_RaRZ_default" : "ast__LOGICAL_RaRZ");
        if (base == 0x121) {
            reg(c, "Rd", 16, 0);
            en(c, "io", 79, 1, "I|O");
        } else
            reg(c, "Rc", 64, 0);
        reg(c, "Ra", 24, 0);
        reg(c, "Rb", 32, 0);
        raw(c, "Ra_offset", 40, 10);
        en(c, "sz", 74, 2, "32|64|96|128");
        break;
    case 0x123:
    case 0x127:
        identity(c, base == 0x123 ? "ISBERD" : "ISBEWR", base == 0x123 ? "isberd_" : "isbewr_");
        if (base == 0x123)
            reg(c, "Rd", 16, 0);
        else
            reg(c, "Rb", 32, 0);
        reg(c, "Ra", 24, 0);
        raw(c, "Ra_offset", 40, 16);
        en(c, "io", 79, 1, "I|O");
        en(c, "base", 76, 2, "MAP|PATCH|PRIM|ATTR");
        en(c, "skew", 78, 1, "noskew|SKEW");
        en(c, "sz", 74, 2, "U8|U16|32|64");
        break;
    case 0x126:
        identity(c, "IPA", mode == 2 ? "ipa_ur_" : "ipa_");
        reg(c, "Rd", 16, 0);
        outputs(c, 0, 0);
        en(c, "ipaop", 78, 2, "PASS|CONSTANT|MUL|SC");
        if (mode == 2) {
            reg(c, "URa", 24, 1);
            raw(c, "URa_offset", 64, 8);
        } else
            raw(c, "attr", 64, 8);
        break;
    case 0x3a:
    case 0x3b:
        identity(c, base == 0x3a ? "MOVM" : "LDSM", base == 0x3a ? "movm_" : "ldsm__sImmOffset");
        reg(c, "Rd", 16, 0);
        reg(c, "Ra", 24, 0);
        en(c, "sz", 75, 3, "16|32|64|128");
        en(c, "mode", 78, 2, base == 0x3a ? "MT88" : "M88|MT88");
        if (base == 0x3b) {
            en(c, "num", 72, 2, "1|2|4");
            raw(c, "Ra_offset", 40, 24);
        }
        break;
    case 0x22: {
        identity(c, "FSWZADD", "fswzadd_");
        reg(c, "Rd", 16, 0);
        reg(c, "Ra", 24, 0);
        reg(c, "Rc", 64, 0);
        en(c, "ftz", 80, 1, "noftz|FTZ");
        en(c, "rnd", 78, 2, rounding);
        struct sm86_field *f = field(c, "npCtrl", bits(c, 32, 8), 8);
        const char *pair[] = {"PP", "PN", "NP", "ZP"};
        for (int j = 0; j < 4; j++)
            memcpy(f->symbol + 2 * j, pair[(f->value[0] >> (2 * (3 - j))) & 3], 2);
        break;
    }
    case 0x3e:
        identity(c, "F2FP", "f2fp__RRR");
        reg(c, "Rd", 16, 0);
        reg(c, "Ra", 24, 0);
        reg(c, "Rb", 32, 0);
        en(c, "relu", 75, 1, "norelu|RELU");
        enumeration(c, "dstfmt", bits(c, 76, 1) | (bits(c, 86, 1) << 1), 2, "F16|BF16");
        en(c, "merge", 85, 1, "PACK_AB|MERGE");
        break;
    case 0x3c:
        identity(c, "HMMA", "hmma_x8_");
        reg(c, "Rd", 16, 0);
        reg(c, "Ra", 24, 0);
        reg(c, "Rb", 32, 0);
        reg(c, "Rc", 64, 0);
        modifier(c, "Ra", "negate", 72);
        modifier(c, "Rb", "negate", 63);
        enumeration(c, "size", bits(c, 75, 1) | (bits(c, 78, 1) << 1), 2, "1688|16816|16832");
        en(c, "dstfmt", 76, 1, "F16|F32");
        en(c, "srcfmt", 82, 2, "F16|BF16|TF32");
        break;
    case 0x30:
    case 0x34:
    case 0x40: {
        int add = base == 0x30, cmp = base == 0x34, imm = mode == 4, f32 = add && bits(c, 78, 1);
        identity(c,
                 add   ? "HADD2"
                 : cmp ? "HSETP2"
                       : "HMNMX2",
                 add ? (f32 ? (mode == 3 ? "hadd2_F32__RC" : "hadd2_F32__RR") : (mode == 3 ? "hadd2__RC" : "hadd2__RR"))
                 : cmp ? (mode == 3 ? "hsetp2__RC" : "hsetp2__RR")
                 : imm ? "hmnmx2__RIR"
                       : "hmnmx2__RRR");
        if (cmp)
            outputs(c, 0, 1);
        else
            reg(c, "Rd", 16, 0);
        reg(c, "Ra", 24, 0);
        modifier(c, "Ra", "negate", 72);
        if (!f32)
            modifier(c, "Ra", "absolute", 73);
        en(c, "iswzA", 74, 2, "H1_H0|F32|H0_H0|H1_H1");
        if (imm) {
            raw(c, "Sb", 48, 16);
            raw(c, "Sb1", 32, 16);
        } else {
            const char *s = source(c, mode, base == 0x40 ? "b" : "c", 0);
            modifier(c, s, "absolute", 62);
            modifier(c, s, "negate", 63);
            en(c, mode == 3 || base == 0x40 ? "iswzB" : "iswzB_as_C", 60, 2, "H1_H0|F32|H0_H0|H1_H1");
        }
        en(c, "ftz", 80, 1, "noftz|FTZ");
        if (add) {
            en(c, "ofmt", 78, 1, "F16_V2|F32");
            en(c, "sat", 77, 1, "nosat|SAT");
        } else if (cmp) {
            en(c, "cmp", 76, 4, fcmp);
            en(c, "h_and", 71, 1, "noh_and|H_AND");
            en(c, "bop", 69, 2, bop);
            pp(c, 0);
        } else {
            enumeration(c, "ofmt", bits(c, 78, 1) | (bits(c, 85, 1) << 1), 2, "F16_V2|F32|F16|F16");
            en(c, "nan", 81, 1, "nonan|NAN");
            en(c, "xorsign", 82, 1, "noxorsign|XORSIGN");
            pp(c, 0);
        }
        break;
    }
    case 0x160:
    case 0x163:
    case 0x166:
    case 0x169:
    case 0x16f: {
        if (mode != 5) {
            out->count = 0;
            return 0;
        }
        int tex = base == 0x160, tld = base == 0x166, tld4 = base == 0x163, tmml = base == 0x169, txq = base == 0x16f,
            scr = bits(c, 60, 1);
        const char *name = tex ? "tex" : tld ? "tld" : tld4 ? "tld4" : tmml ? "tmml" : "txq";
        snprintf(stem, sizeof(stem), "%s%s_", name, scr ? "_scr" : "");
        identity(c, tex ? "TEX" : tld ? "TLD" : tld4 ? "TLD4" : tmml ? "TMML" : "TXQ", stem);
        reg(c, "Rd", 16, 0);
        reg(c, "Rd2", 64, 0);
        reg(c, "Ra", 24, 0);
        if (!txq)
            reg(c, "Rb", 32, 0);
        raw(c, "bank5", 54, 5);
        raw(c, "tsPtrIdx", 40, 14);
        raw(c, "wmsk", 72, 4);
        if (!txq)
            en(c, "paramA", 61, 3, "1D|2D|3D|CUBE|ARRAY_1D|ARRAY_2D|INVALID6|ARRAY_CUBE");
        else
            en(c, "query", 62, 2, "TEX_HEADER_DIMENSION|TEX_TYPE|SAMP_POS|FILTER");
        if (tex || tld || tld4) {
            outputs(c, 0, 0);
            if (scr)
                en(c, "scr", 60, 1, "noscr|SCR");
            en(c, "f16rm", 79, 2, "nof16rm|F16.RN|F16.RZ|INVALID3");
            if (tld4) {
                en(c, "comp", 87, 2, "R|G|B|A");
                en(c, "toff", 76, 2, "notoff|AOFFI|PTP");
            } else {
                en(c, "lodlc", 87, 3, "nolodlc|LZ|LB|LL|LC|LB.LC|LC.FDV|INVALID7");
                en(c, "aoffi", 76, 1, "noaoffi|AOFFI");
            }
            en(c, tld ? "ms" : "dc", 78, 1, tld ? "noms|MS" : "nodc|DC");
        }
        break;
    }
    case 0x197:
    case 0x19b:
    case 0x193:
    case 0x19f: {
        int load = base == 0x197, atomic = base == 0x193, red = base == 0x19f;
        identity(c,
                 load     ? "SULD"
                 : atomic ? "SUATOM"
                 : red    ? "SURED"
                          : "SUST",
                 load     ? "suld_p_imm_"
                 : atomic ? "suatom_imm_"
                 : red    ? "sured_imm_"
                          : "sust_p_imm_");
        if (load || atomic) {
            reg(c, "Rd", 16, 0);
            outputs(c, 0, 0);
        }
        if (!load)
            reg(c, "Rb", 32, 0);
        reg(c, "Ra", 24, 0);
        raw(c, "bank5", 54, 5);
        raw(c, "tsPtrIdx", 40, 14);
        en(c, "dim", 61, 3, "1D|BUFFER_1D|1D_ARRAY|2D|2D_ARRAY|3D");
        en(c, "clamp", 59, 2, "IGN|TRAP|CLAMP|ZERO");
        if (atomic || red) {
            en(c, "op", 87, red ? 3 : 4, "ADD|MIN|MAX|INC|DEC|AND|OR|XOR|EXCH|CAS");
            en(c, "sz", 73, 3, "32|S32|64|F32|F16x2|S64|F64");
        } else
            en(c, "rgba", 72, 4, "|R|G|RG|B|RB|GB|RGB|A|RA|GA|RGA|BA|RBA|GBA|RGBA");
        break;
    }
    default:
        out->count = 0;
        return 0;
    }
    return 1;
}
