/* Memory and attribute GLSL, ported from glsl/mem.py; tracking is per program and linear in instruction order. */
#include "builder.h"
static const StField *bank_field(StBuilder *b, const StInsn *i) {
    for (size_t k = 0; k < i->count; k++)
        if (!strncmp(i->fields[k].name, "ConstBankAddress", 16))
            return &i->fields[k];
    st_fail(b->c, "%s: no constant bank operand", i->cls);
}
static int sub_bits(const char *sz) {
    return EQ(sz, "U8") || EQ(sz, "S8") ? 8 : EQ(sz, "U16") || EQ(sz, "S16") ? 16 : 0;
}
static int word_count(const char *sz) { return EQ(sz, "32") ? 1 : EQ(sz, "64") ? 2 : EQ(sz, "128") ? 4 : 0; }
static const char *ureg(StBuilder *b, long long n) {
    if (n == 63)
        return "0u";
    b->uregs[n] = 1;
    return F("ur%lld", n);
}
static const char *cb_word(StBuilder *b, int bank, const char *base, int off) {
    if (off & 3) {
        const char *a = F("(%s + %du)", base, off);
        return F("cb%d.d[%s >> 4][(%s >> 2) & 3u]", bank, a, a);
    }
    b->cbufs_w[bank] = 1;
    return F("cb%dw_at(uint(int(%s) >> 2) + %du)", bank, base, off >> 2);
}
static int perspective(StBuilder *b, int attr) {
    unsigned byte = (b->p->sph[6 + (attr >> 2)] >> ((attr & 3) * 8)) & 255;
    for (int k = 0; k < 4; k++) {
        int t = (byte >> (k * 2)) & 3;
        if (t)
            return t == 2;
    }
    return 0;
}
static void fold_set(StBuilder *b, const StInsn *i, int kind, const char *text) {
    long long n = V("Rd");
    if (n != 255 && !b->predicated && !EQ(S("sat"), "SAT")) {
        b->fold[n] = (StFold){kind, text};
        b->fold_new[n] = 1;
    }
}
static const char *ipa(StBuilder *b, const StInsn *i) {
    if (!H("attr")) {
        if (!H("URa") || (*S("ipaop") && !EQ(S("ipaop"), "PASS")) || !b->p->has_sph)
            st_fail(b->c, "%s: attribute address in a register", i->cls);
        b->ipa_dyn = 1;
        long long off = V("URa_offset") * 4, ua = V("URa");
        if (ua != 63)
            b->uregs[ua] = 1;
        const char *addr = ua != 63 ? F("(ur%lld + 0x%llxu)", ua, off) : F("0x%llxu", off);
        return st_dst_f(b, i, F("ipa_dyn(%s)", addr));
    }
    long long addr = V("attr") * 4;
    int persp = 0;
    const char *v, *plain = NULL;
    if (addr >= 0x70 && addr < 0x80)
        v = F("gl_FragCoord[%lld]", (addr - 0x70) >> 2);
    else if (addr >= 0x80 && addr < 0x280) {
        int attr = (int)(addr - 0x80) / 16, comp = (int)((addr - 0x80) >> 2) & 3;
        b->in_attrs[attr] = 1;
        v = plain = F("in_attr%d[%d]", attr, comp);
        persp = b->p->has_sph && perspective(b, attr);
        if (persp)
            v = F("(%s * gl_FragCoord.w)", v);
    } else if (addr == 0x2e0 || addr == 0x2e4)
        v = F("gl_PointCoord[%lld]", (addr - 0x2e0) >> 2);
    else if (addr == 0x3fc)
        v = "uintBitsToFloat(gl_FrontFacing ? 0xffffffffu : 0u)";
    else
        st_fail(b->c, "IPA a[0x%llx] (system value)", addr);
    const char *op = S("ipaop");
    if (EQ(op, "MUL") && addr >= 0x80 && addr < 0x280 && persp && b->fold[V("Rb")].kind == 2)
        return st_dst_f(b, i, plain);
    if (EQ(op, "MUL"))
        v = F("(%s * %s)", v, st_src_f(b, i, 'b'));
    else if (EQ(op, "CONSTANT") && addr >= 0x80 && addr < 0x280)
        v = F("in_attr%lld[%lld]", (addr - 0x80) / 16, ((addr - 0x80) >> 2) & 3);
    else if (*op && !EQ(op, "PASS") && !EQ(op, "CONSTANT"))
        st_fail(b->c, "IPA.%s", op);
    const char *out = st_dst_f(b, i, v);
    if ((!*op || EQ(op, "PASS")) && addr == 0x7c)
        fold_set(b, i, 1, NULL);
    else if ((!*op || EQ(op, "PASS")) && addr >= 0x80 && addr < 0x280 && persp)
        fold_set(b, i, 3, plain);
    return out;
}
static const char *uldc(StBuilder *b, const StInsn *i) {
    int size = EQ(S("sz"), "64") ? 2 : !*S("sz") || EQ(S("sz"), "32") ? 1 : 0;
    if (!size)
        st_fail(b->c, "ULDC.%s", S("sz"));
    long long n = V("URd");
    if (n == 63)
        return "";
    const StField *f = bank_field(b, i);
    int bank = (int)f->value[0], addr = (int)f->value[1];
    for (int k = 0; k < size; k++)
        b->ur_ssbo[n + k] = b->ur_derived[n + k] = -1;
    if (H("URa") && V("URa") != 63) {
        b->cbufs[bank] = 1;
        StLines loads = {0}, stores = {0};
        for (int k = 0; k < size; k++) {
            b->uregs[n + k] = 1;
            st_line(b->c, &loads, F("lw%d = %s", k, cb_word(b, bank, ureg(b, V("URa")), addr + 4 * k)));
            st_line(b->c, &stores, F("ur%lld = lw%d;", n + k, k));
        }
        return F("{ uint %s; %s }", st_join(b->c, &loads, ", "), st_join(b->c, &stores, " "));
    }
    StLines out = {0};
    for (int k = 0; k < size; k++) {
        b->uregs[n + k] = 1;
        st_line(b->c, &out, F("ur%lld = %s;", n + k, st_const(b, bank, addr + 4 * k, !(size == 2 && bank == 0))));
    }
    if (size == 2 && bank == 0)
        b->ur_ssbo[n] = addr;
    return st_join(b->c, &out, " ");
}
int st_global_addr(StBuilder *b, const StInsn *i, int *slot, const char **rel) {
    const char *key = H("Ra_URb") ? "Ra_URb" : H("Ra_URc") ? "Ra_URc" : NULL;
    int base = key ? (int)V(key) : -1;
    unsigned off = (unsigned)st_sv(b->c, i, "Ra_offset");
    int ra = (int)D("Ra", 255);
    size_t len = strlen(i->cls);
    int ra32 = len >= 4 && EQ(i->cls + len - 4, "Ra32");
    if (base >= 0 && b->ur_ssbo[base] >= 0) {
        *slot = b->ur_ssbo[base];
        *rel = ra32 && ra != 255 ? F("(%s + 0x%xu)", st_src(b, i, 'a'), off) : F("0x%xu", off);
    } else if (base >= 0 && b->ur_derived[base] >= 0) {
        *slot = b->ur_derived[base];
        b->uregs[base] = 1;
        const char *extra = ra32 && ra != 255 ? F("%s + ", st_src(b, i, 'a')) : "";
        *rel = F("(%sur%d - %s + 0x%xu)", extra, base, st_const(b, 0, *slot, 0), off);
    } else if (base < 0 && (strstr(i->cls, "sImmOffset") || strstr(i->cls, "RaNonRZ")) && b->reg_ssbo[ra] >= 0) {
        *slot = b->reg_ssbo[ra];
        b->regs[ra] = 1;
        *rel = F("(r%d - %s + 0x%xu)", ra, st_const(b, 0, *slot, 0), off);
    } else
        return 0;
    st_map_set(b->c, &b->ssbos, *slot, 0, NULL, 0);
    return 1;
}
static const char *global_search(StBuilder *b, const StInsn *i) {
    int words = word_count(S("sz"));
    if (!words)
        st_fail(b->c, "%s.%s: base not a traced storage buffer", i->op, S("sz"));
    long long ra = V("Ra");
    unsigned off = (unsigned)st_sv(b->c, i, "Ra_offset");
    b->regs[ra] = b->regs[ra + 1] = 1;
    const char *addr = F("uint gc, gl = uaddCarry(r%lld, 0x%xu, gc), gh = r%lld + gc;", ra, off, ra + 1);
    long long n = V(EQ(i->op, "LDG") ? "Rd" : "Rb");
    StLines out = {0}, tmp = {0};
    if (EQ(i->op, "LDG")) {
        b->gsearch_load = 1;
        if (n == 255)
            return "";
        for (int k = 0; k < words; k++) {
            b->regs[n + k] = 1;
            st_line(b->c, &tmp, F("gw%d = gld(gl, gh, %du)", k, k));
            st_line(b->c, &out, F("r%lld = gw%d;", n + k, k));
        }
        return F("{ %s uint %s; %s }", addr, st_join(b->c, &tmp, ", "), st_join(b->c, &out, " "));
    }
    b->gsearch_store = 1;
    for (int k = 0; k < words; k++) {
        if (n != 255)
            b->regs[n + k] = 1;
        st_line(b->c, &out, F("gst(gl, gh, %du, %s);", k, st_reg(b, n != 255 ? n + k : 255)));
    }
    return F("{ %s %s }", addr, st_join(b->c, &out, " "));
}
static const char *global_mem(StBuilder *b, const StInsn *i) {
    int slot;
    const char *rel;
    int load = EQ(i->op, "LDG");
    if (!st_global_addr(b, i, &slot, &rel)) {
        if ((!strstr(i->cls, "sImmOffset") && !strstr(i->cls, "RaNonRZ")) || V("Ra") == 255)
            st_fail(b->c, "%s: base not a traced storage buffer", i->cls);
        return global_search(b, i);
    }
    if (!load)
        st_map_set(b->c, &b->ssbos_written, slot, 0, NULL, 0);
    const char *sz = S("sz");
    int sub = sub_bits(sz), words = word_count(sz);
    if (!words && sub)
        words = 1;
    if (!words)
        st_fail(b->c, "%s.%s", i->op, sz);
    if (sub && !load) {
        const char *sh = F("(((%s) & 3u) * 8u)", rel);
        long long n = V("Rb");
        if (n != 255)
            b->regs[n] = 1;
        const char *mask = F("(0x%xu << %s)", (1u << sub) - 1, sh), *w = F("sb%x.d[(%s) >> 2]", slot, rel);
        return F("atomicAnd(%s, ~%s); atomicOr(%s, (%s << %s) & %s);", w, mask, w, st_reg(b, n), sh, mask);
    }
    if (sub) {
        long long n = V("Rd");
        if (n == 255)
            return "";
        b->regs[n] = 1;
        const char *w = F("sb%x.d[%s >> 2]", slot, rel), *sh = F("((%s & 3u) * 8u)", rel),
                   *e = sz[0] == 'S' ? F("uint(bitfieldExtract(int(%s), int(%s), %d))", w, sh, sub)
                                     : F("bitfieldExtract(%s, int(%s), %d)", w, sh, sub);
        return F("r%lld = %s;", n, e);
    }
    long long n = V(load ? "Rd" : "Rb");
    int regs[4];
    const char *values[4];
    size_t nr = 0;
    StLines out = {0};
    for (int k = 0; k < words; k++) {
        const char *w = F("sb%x.d[(%s >> 2) + %du]", slot, rel, k);
        if (load) {
            if (n + k != 255) {
                b->regs[n + k] = 1;
                regs[nr] = (int)n + k;
                values[nr++] = w;
            }
        } else {
            if (n != 255)
                b->regs[n + k] = 1;
            st_line(b->c, &out, F("%s = %s;", w, st_reg(b, n != 255 ? n + k : 255)));
        }
    }
    return load ? st_multi_load(b, regs, values, nr) : st_join(b->c, &out, " ");
}
void st_track_ssbo(StBuilder *b, const StInsn *i) {
    if (H("URd") && !EQ(i->op, "ULDC")) {
        int n = (int)V("URd"), src = -1;
        if (EQ(i->op, "UIADD3") || EQ(i->op, "ULEA") || EQ(i->op, "UMOV") || EQ(i->op, "UIMAD")) {
            const char *names[] = {"URa", "URb", "URc"};
            for (int k = 0; k < 3; k++)
                if (H(names[k])) {
                    int r = (int)V(names[k]);
                    if (b->ur_ssbo[r] >= 0 || b->ur_derived[r] >= 0) {
                        src = b->ur_ssbo[r] >= 0 ? b->ur_ssbo[r] : b->ur_derived[r];
                        break;
                    }
                }
        }
        b->ur_ssbo[n] = b->ur_derived[n] = -1;
        if (src >= 0 && n != 63)
            b->ur_derived[n] = src;
        return;
    }
    if (!H("Rd") || EQ(i->op, "STG"))
        return;
    int n = (int)V("Rd");
    if (n == 255)
        return;
    int slot = -1;
    for (size_t k = 0; k < i->count; k++) {
        const StField *f = &i->fields[k];
        if (!strncmp(f->name, "ConstBankAddress", 16) && f->value[0] == 0 && !(f->value[1] & 1) &&
            f->value[1] * 4 >= 16)
            slot = (int)f->value[1] * 4;
    }
    if (slot < 0 &&
        (EQ(i->op, "IADD3") || EQ(i->op, "LEA") || EQ(i->op, "IMAD") || EQ(i->op, "MOV") || EQ(i->op, "SEL"))) {
        const char *names[] = {"Ra", "Rb", "Rc"};
        for (int k = 0; k < 3; k++)
            if (H(names[k]) && b->reg_ssbo[V(names[k])] >= 0) {
                slot = b->reg_ssbo[V(names[k])];
                break;
            }
    }
    b->reg_ssbo[n] = -1;
    int wide = 0, quad = 0;
    const char *keys[] = {"sz", "wide", "fmt"};
    for (int k = 0; k < 3; k++) {
        const char *s = S(keys[k]);
        if (EQ(s, "128"))
            quad = 1;
        if (EQ(s, "64") || EQ(s, "128") || EQ(s, "WIDE") || EQ(s, "U64") || EQ(s, "S64"))
            wide = 1;
    }
    for (int k = 1; k < (quad ? 4 : wide ? 2 : 1); k++)
        b->reg_ssbo[n + k] = -1;
    if (slot >= 0)
        b->reg_ssbo[n] = slot;
}
static const char *ldc(StBuilder *b, const StInsn *i) {
    const char *sz = S("sz");
    int sub = sub_bits(sz), words = EQ(sz, "32") ? 1 : EQ(sz, "64") ? 2 : sub ? 1 : 0;
    if (!words)
        st_fail(b->c, "LDC.%s", sz);
    const StField *f = bank_field(b, i);
    int bank = (int)f->value[0], off = (int)f->value[1];
    b->cbufs[bank] = 1;
    const char *addr = F("(%s + %du)", st_src(b, i, 'a'), off);
    long long n = V("Rd");
    if (sub) {
        if (n == 255)
            return "";
        b->regs[n] = 1;
        const char *w = F("cb%d.d[%s >> 4][(%s >> 2) & 3u]", bank, addr, addr), *sh = F("int((%s & 3u) * 8u)", addr);
        const char *e = sz[0] == 'S' ? F("uint(bitfieldExtract(int(%s), %s, %d))", w, sh, sub)
                                     : F("bitfieldExtract(%s, %s, %d)", w, sh, sub);
        return F("r%lld = %s;", n, e);
    }
    int regs[2];
    const char *values[2];
    size_t nr = 0;
    for (int k = 0; k < words; k++)
        if (n + k != 255) {
            b->regs[n + k] = 1;
            regs[nr] = (int)n + k;
            values[nr++] = cb_word(b, bank, st_src(b, i, 'a'), off + 4 * k);
        }
    return st_multi_load(b, regs, values, nr);
}
static const char *shared_local(StBuilder *b, const StInsn *i, int shared) {
    int load = EQ(i->op, "LDS") || EQ(i->op, "LDL");
    const char *sz = S("sz");
    int sub = shared ? sub_bits(sz) : 0, words = word_count(sz);
    if (!words && sub && load)
        words = 1;
    if (!words)
        st_fail(b->c, "%s.%s", i->op, sz);
    long long off = shared                   ? (long long)(unsigned)st_sv(b->c, i, "Ra_offset")
                    : strstr(i->cls, "sImm") ? st_sv(b->c, i, "Ra_offset")
                                             : V("Ra_offset");
    const char *addr = NULL;
    if (shared) {
        b->uses_shared = 1;
        const char *s = S("stride");
        int stride = EQ(s, "X4") ? 4 : EQ(s, "X8") ? 8 : EQ(s, "X16") ? 16 : 1;
        addr = F("(%s * %du + 0x%llxu", st_src(b, i, 'a'), stride, off);
        if (H("Ra_URb"))
            addr = F("%s + %s", addr, ureg(b, V("Ra_URb")));
        addr = F("%s)", addr);
    } else {
        int extent = (int)off + 4 * words;
        if (extent < 4)
            extent = 4;
        if (b->lmem_bytes < extent)
            b->lmem_bytes = extent;
    }
    long long n = V(load ? "Rd" : "Rb");
    if (sub) {
        if (n == 255)
            return "";
        b->regs[n] = 1;
        const char *w = F("SMEM(%s >> 2)", addr), *sh = F("int((%s & 3u) * 8u)", addr);
        const char *e = sz[0] == 'S' ? F("uint(bitfieldExtract(int(%s), %s, %d))", w, sh, sub)
                                     : F("bitfieldExtract(%s, %s, %d)", w, sh, sub);
        return F("r%lld = %s;", n, e);
    }
    int regs[4];
    const char *values[4];
    size_t nr = 0;
    StLines out = {0};
    for (int k = 0; k < words; k++) {
        const char *w;
        if (shared)
            w = F("SMEM((%s >> 2) + %du)", addr, k);
        else if (V("Ra") == 255) {
            long long q = off / 4;
            if (off < 0 && off % 4)
                q--;
            w = F("lmem[%lld]", q + k);
        } else
            w = F("lmem[min(((%s + 0x%llxu) >> 2) + %du, LMEM_WORDS - 1u)]", st_src(b, i, 'a'), off & 0xffffffffLL, k);
        if (load) {
            if (n != 255) {
                b->regs[n + k] = 1;
                regs[nr] = (int)n + k;
                values[nr++] = w;
            }
        } else {
            if (n != 255)
                b->regs[n + k] = 1;
            st_line(b->c, &out, F("%s = %s;", w, st_reg(b, n != 255 ? n + k : 255)));
        }
    }
    return load ? st_multi_load(b, regs, values, nr) : st_join(b->c, &out, " ");
}
static const char *attr_word(StBuilder *b, int addr, int out) {
    if (addr >= 0x70 && addr < 0x80) {
        if (!out)
            st_fail(b->c, "ALD of the position");
        return F("gl_Position[%d]", (addr - 0x70) >> 2);
    }
    if (addr >= 0x80 && addr < 0x280) {
        int g = (addr - 0x80) / 16, k = ((addr - 0x80) >> 2) & 3;
        if (out)
            b->out_attrs[g] = 1;
        else
            b->in_attrs[g] = 1;
        return F("%s%d[%d]", out ? "out_attr" : "in_attr", g, k);
    }
    if (addr == 0x6c && out)
        return "gl_PointSize";
    if (addr == 0x5c && out)
        return "";
    if (addr >= 0x2c0 && addr < 0x2e0 && out) {
        int k = (addr - 0x2c0) >> 2;
        if (b->clip < k + 1)
            b->clip = k + 1;
        return F("gl_ClipDistance[%d]", k);
    }
    if (addr == 0x2f8 && !out)
        return "intBitsToFloat(gl_InstanceIndex - gl_BaseInstance)";
    if (addr == 0x2fc && !out)
        return "intBitsToFloat(gl_VertexIndex)";
    st_fail(b->c, "%s a[0x%x]", out ? "AST" : "ALD", addr);
}
static const char *attr_mem(StBuilder *b, const StInsn *i) {
    if (V("Ra") != 255 || (EQ(i->op, "ALD") && EQ(S("io"), "O")))
        st_fail(b->c, "%s indexed or of outputs", i->op);
    int n = word_count(S("sz"));
    if (EQ(S("sz"), "96"))
        n = 3;
    if (!n)
        st_fail(b->c, "%s.%s", i->op, S("sz"));
    int out = EQ(i->op, "AST"), base = (int)V("Ra_offset");
    StLines lines = {0};
    for (int k = 0; k < n; k++) {
        const char *target = attr_word(b, base + 4 * k, out);
        if (out && !*target)
            continue;
        if (out) {
            long long r = V("Rb") == 255 ? 255 : V("Rb") + k;
            if (r != 255)
                b->regs[r] = 1;
            st_line(b->c, &lines, F("%s = uintBitsToFloat(%s);", target, st_reg(b, r)));
        } else if (V("Rd") != 255) {
            long long d = V("Rd") + k;
            b->regs[d] = 1;
            st_line(b->c, &lines, F("r%lld = floatBitsToUint(%s);", d, target));
        }
    }
    return st_join(b->c, &lines, " ");
}
const char *st_memory(StBuilder *b, const StInsn *i) {
    if (EQ(i->op, "IPA"))
        return ipa(b, i);
    if (EQ(i->op, "ULDC"))
        return uldc(b, i);
    if (EQ(i->op, "LDC"))
        return ldc(b, i);
    if (EQ(i->op, "LDG") || EQ(i->op, "STG"))
        return global_mem(b, i);
    if (EQ(i->op, "LDS") || EQ(i->op, "STS"))
        return shared_local(b, i, 1);
    if (EQ(i->op, "LDL") || EQ(i->op, "STL"))
        return shared_local(b, i, 0);
    if (EQ(i->op, "ALD") || EQ(i->op, "AST"))
        return attr_mem(b, i);
    if (EQ(i->op, "ATOMG") || EQ(i->op, "RED")) {
        const char *op = S("op"), *sz = S("sz"),
                   *fn = EQ(op, "ADD")    ? "atomicAdd"
                         : EQ(op, "MIN")  ? "atomicMin"
                         : EQ(op, "MAX")  ? "atomicMax"
                         : EQ(op, "AND")  ? "atomicAnd"
                         : EQ(op, "OR")   ? "atomicOr"
                         : EQ(op, "XOR")  ? "atomicXor"
                         : EQ(op, "EXCH") ? "atomicExchange"
                                          : NULL;
        if (!fn || (!EQ(sz, "U32") && !EQ(sz, "32") && !EQ(sz, "S32")) ||
            (EQ(sz, "S32") && (EQ(op, "MIN") || EQ(op, "MAX"))))
            st_fail(b->c, "%s.%s.%s", i->op, op, sz);
        if (H("Pu") && V("Pu") != 7)
            st_fail(b->c, "%s with predicate out", i->op);
        int slot;
        const char *rel;
        if (!st_global_addr(b, i, &slot, &rel))
            st_fail(b->c, "%s: base not a traced storage buffer", i->cls);
        st_map_set(b->c, &b->ssbos_written, slot, 0, NULL, 0);
        const char *e = F("%s(sb%x.d[%s >> 2], %s)", fn, slot, rel, st_src(b, i, 'b'));
        return EQ(i->op, "RED") ? F("%s;", e) : st_dst(b, i, e);
    }
    return NULL;
}
static int compare_entry(const void *a, const void *d) {
    const StEntry *x = a, *y = d;
    return x->a < y->a ? -1 : x->a > y->a ? 1 : x->b < y->b ? -1 : x->b > y->b ? 1 : 0;
}
StMap st_map_sorted(StBuilder *b, const StMap *m) {
    StMap out = *m;
    out.v = st_alloc(b->c, m->n * sizeof(*out.v));
    if (m->n)
        memcpy(out.v, m->v, m->n * sizeof(*out.v));
    extern void qsort(void *, size_t, size_t, int (*)(const void *, const void *));
    qsort(out.v, out.n, sizeof(*out.v), compare_entry);
    return out;
}
StLines st_memory_functions(StBuilder *b) {
    StLines out = {0};
    if (b->gsearch_load || b->gsearch_store) {
        if (!b->ssbos.n)
            st_fail(b->c, "global access with no storage buffer to search");
        StMap slots = st_map_sorted(b, &b->ssbos);
        if (b->gsearch_store)
            for (size_t k = 0; k < slots.n; k++)
                st_map_set(b->c, &b->ssbos_written, slots.v[k].a, 0, NULL, 0);
        st_line(b->c, &out, "uint gfind(uint lo, uint hi, out int s) {");
        st_line(b->c, &out, "    uint w = 0xffffffffu, r, b; s = -1;");
        for (size_t k = 0; k < slots.n; k++) {
            int o = slots.v[k].a;
            const char *lo = st_const(b, 0, o, 0), *hi = st_const(b, 0, o + 4, 0);
            st_line(b->c, &out,
                    F("    r = usubBorrow(lo, %s, b); if (hi - %s - b == 0u && r < uint(sb%x.d.length()) * 4u && r < "
                      "w) { w = r; s = %zu; }",
                      lo, hi, o, k));
        }
        st_line(b->c, &out, "    return w;");
        st_line(b->c, &out, "}");
        if (b->gsearch_load) {
            st_line(b->c, &out, "uint gld(uint lo, uint hi, uint k) {");
            st_line(b->c, &out, "    int s; uint w = gfind(lo, hi, s), v = 0u;");
            StLines pick = {0};
            for (size_t k = 0; k < slots.n; k++)
                st_line(b->c, &pick, F("if (s == %zu) v = sb%x.d[(w >> 2) + k];", k, slots.v[k].a));
            st_line(b->c, &out, F("    %s", st_join(b->c, &pick, " else ")));
            st_line(b->c, &out, "    return v;");
            st_line(b->c, &out, "}");
        }
        if (b->gsearch_store) {
            st_line(b->c, &out, "void gst(uint lo, uint hi, uint k, uint v) {");
            st_line(b->c, &out, "    int s; uint w = gfind(lo, hi, s);");
            StLines pick = {0};
            for (size_t k = 0; k < slots.n; k++)
                st_line(b->c, &pick, F("if (s == %zu) sb%x.d[(w >> 2) + k] = v;", k, slots.v[k].a));
            st_line(b->c, &out, F("    %s", st_join(b->c, &pick, " else ")));
            st_line(b->c, &out, "}");
        }
    }
    if (b->ipa_dyn) {
        st_line(b->c, &out, "float ipa_dyn(uint a) {");
        st_line(b->c, &out, "    switch (a) {");
        for (int k = 0; k < 4; k++)
            st_line(b->c, &out, F("    case 0x%xu: return gl_FragCoord[%d];", 0x70 + 4 * k, k));
        for (int a = 0; a < 32; a++) {
            unsigned byte = (b->p->sph[6 + a / 4] >> ((a & 3) * 8)) & 255;
            if (!byte)
                continue;
            b->in_attrs[a] = 1;
            const char *w = perspective(b, a) ? " * gl_FragCoord.w" : "";
            for (int k = 0; k < 4; k++)
                st_line(b->c, &out, F("    case 0x%xu: return in_attr%d[%d]%s;", 0x80 + 16 * a + 4 * k, a, k, w));
        }
        st_line(b->c, &out, "    }");
        st_line(b->c, &out, "    return 0.0;");
        st_line(b->c, &out, "}");
    }
    return out;
}
