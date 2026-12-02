/* core.Builder operands. Evaluate source helpers in Python's left-to-right order at call sites. */
#include "builder.h"
#include <stdio.h>
void st_builder_init(StBuilder *b, StContext *c, const StProgram *p) {
    memset(b, 0, sizeof(*b));
    b->c = c;
    b->p = p;
    b->stage = p->stage;
    for (int k = 0; k < 128; k++)
        b->ur_ssbo[k] = b->ur_derived[k] = -1;
    for (int k = 0; k < 512; k++)
        b->reg_ssbo[k] = -1;
}
StEntry *st_map_find(StMap *m, int a, int b) {
    for (size_t j = 0; j < m->n; j++)
        if (m->v[j].a == a && m->v[j].b == b)
            return &m->v[j];
    return NULL;
}
StEntry *st_map_set(StContext *c, StMap *m, int a, int b, const char *s, int number) {
    StEntry *e = st_map_find(m, a, b);
    if (!e) {
        if (m->n == m->capacity) {
            size_t cap = m->capacity ? m->capacity * 2 : 16;
            StEntry *p = st_alloc(c, cap * sizeof(*p));
            if (m->n)
                memcpy(p, m->v, m->n * sizeof(*p));
            m->v = p;
            m->capacity = cap;
        }
        e = &m->v[m->n++];
        e->a = a;
        e->b = b;
    }
    e->text = s;
    e->number = number;
    return e;
}
void st_map_delete(StMap *m, int a, int b) {
    for (size_t k = 0; k < m->n; k++)
        if (m->v[k].a == a && m->v[k].b == b) {
            memmove(m->v + k, m->v + k + 1, (m->n - k - 1) * sizeof(*m->v));
            m->n--;
            return;
        }
}
char *st_join(StContext *c, const StLines *v, const char *sep) {
    StString out = {0};
    for (size_t j = 0; j < v->n; j++) {
        if (j)
            st_append(c, &out, sep);
        st_append(c, &out, v->v[j]);
    }
    return st_string_finish(c, &out);
}
char *st_replace(StContext *c, const char *s, const char *from, const char *to) {
    StString out = {0};
    const char *p;
    size_t n = strlen(from);
    if (!n)
        return st_str(c, s);
    while ((p = strstr(s, from))) {
        st_append(c, &out, st_nstr(c, s, (size_t)(p - s)));
        st_append(c, &out, to);
        s = p + n;
    }
    st_append(c, &out, s);
    return st_string_finish(c, &out);
}
const char *st_reg(StBuilder *b, long long n) { return n == 255 ? "0u" : F("r%lld", n); }
const char *st_pred(StBuilder *b, long long n, long long neg, int u) {
    const char *p = n == 7 ? "true" : F("%s%lld", u ? "up" : "p", n);
    return neg ? F("!%s", p) : p;
}
const char *st_const(StBuilder *b, int bank, int byte, int spec) {
    if (bank == 0 && byte == 0x644 && EQ(b->stage, "vs") && !(b->task || b->mesh))
        return "uint(gl_BaseInstance)";
    if (bank < 0 || bank >= 32)
        st_fail(b->c, "constant bank out of range");
    b->cbufs[bank] = 1;
    const char *word = F("cb%d.d[%d][%d]", bank, byte >> 4, (byte >> 2) & 3);
    if (!spec || !b->specialize)
        return word;
    StEntry *e = st_map_find(&b->spec, bank, byte);
    if (!e)
        e = st_map_set(b->c, &b->spec, bank, byte, NULL, (int)b->spec.n);
    return F("(SCU%d ? SCV%d : %s)", e->number, e->number, word);
}
const char *st_src(StBuilder *b, const StInsn *i, char slot) {
    const char *key = F("R%c", slot);
    if (H(key)) {
        long long n = V(key);
        if (n != 255)
            b->regs[n] = 1;
        return st_reg(b, n);
    }
    key = F("UR%c", slot);
    if (H(key)) {
        long long n = V(key);
        if (n == 63)
            return "0u";
        b->uregs[n] = 1;
        return F("ur%lld", n);
    }
    key = F("S%c", slot);
    if (H(key))
        return F("0x%llxu", V(key) & 0xffffffffLL);
    key = F("S%c_bank", slot);
    for (size_t k = 0; k < i->count; k++) {
        const StField *f = &i->fields[k];
        if (!strncmp(f->name, "ConstBankAddress", 16) && strstr(f->name, key))
            return st_const(b, (int)f->value[0], (int)f->value[1] * 4, 1);
    }
    st_fail(b->c, "%s: operand %c", i->cls, slot);
}
const char *st_src_hi(StBuilder *b, const StInsn *i, char slot) {
    const char *key = F("R%c", slot);
    if (H(key)) {
        long long n = V(key);
        if (n != 255)
            b->regs[n + 1] = 1;
        return st_reg(b, n == 255 ? n : n + 1);
    }
    key = F("UR%c", slot);
    if (H(key)) {
        long long n = V(key);
        if (n == 63)
            return "0u";
        b->uregs[n + 1] = 1;
        return F("ur%lld", n + 1);
    }
    key = F("S%c_bank", slot);
    for (size_t k = 0; k < i->count; k++) {
        const StField *f = &i->fields[k];
        if (!strncmp(f->name, "ConstBankAddress", 16) && strstr(f->name, key))
            return st_const(b, (int)f->value[0], (int)f->value[1] * 4 + 4, 1);
    }
    st_fail(b->c, "%s: 64-bit operand %c", i->cls, slot);
}
const char *st_operand(StBuilder *b, const StInsn *i, char slot) {
    const char *k = F("R%c", slot);
    if (H(k))
        return k;
    k = F("UR%c", slot);
    if (H(k))
        return k;
    return F("S%c", slot);
}
const char *st_src_f(StBuilder *b, const StInsn *i, char slot) {
    const char *e = F("uintBitsToFloat(%s)", st_src(b, i, slot)), *name = st_operand(b, i, slot);
    if (D(F("%s@absolute", name), 0))
        e = F("abs(%s)", e);
    if (D(F("%s@negate", name), 0))
        e = F("(-%s)", e);
    return e;
}
const char *st_src_cmp(StBuilder *b, const StInsn *i, char slot) {
    const char *e = st_src_f(b, i, slot);
    return EQ(S("ftz"), "FTZ") ? F("(abs(%s) < 1.17549435e-38 ? 0.0 : %s)", e, e) : e;
}
const char *st_neg_u(StBuilder *b, const StInsn *i, char slot) {
    const char *e = st_src(b, i, slot), *name = st_operand(b, i, slot);
    if (D(F("%s@invert", name), 0))
        return F("(~%s)", e);
    return D(F("%s@negate", name), 0) ? F("(0u - %s)", e) : e;
}
const char *st_dst(StBuilder *b, const StInsn *i, const char *e) {
    if (H("URd")) {
        long long n = V("URd");
        if (n == 63)
            return "";
        b->uregs[n] = 1;
        return F("ur%lld = %s;", n, e);
    }
    long long n = V("Rd");
    if (n == 255)
        return "";
    b->regs[n] = 1;
    b->fold[n] = (StFold){0};
    return F("r%lld = %s;", n, e);
}
const char *st_dst_f(StBuilder *b, const StInsn *i, const char *e) {
    if (EQ(S("sat"), "SAT")) {
        b->uses_nminmax = 1;
        e = F("nclamp(%s, 0.0, 1.0)", e);
    }
    return st_dst(b, i, F("floatBitsToUint(%s)", e));
}
const char *st_multi_load(StBuilder *b, const int *regs, const char **values, size_t n) {
    StLines tmp = {0}, out = {0};
    for (size_t j = 0; j < n; j++) {
        st_line(b->c, &tmp, F("lw%zu = %s", j, values[j]));
        st_line(b->c, &out, n < 2 ? F("r%d = %s;", regs[j], values[j]) : F("r%d = lw%zu;", regs[j], j));
    }
    if (n < 2)
        return st_join(b->c, &out, " ");
    return F("{ uint %s; %s }", st_join(b->c, &tmp, ", "), st_join(b->c, &out, " "));
}
const char *st_fcmp(StBuilder *b, const char *op, const char *a, const char *v) {
    if (EQ(op, "LT"))
        return F("((%s) < (%s))", a, v);
    if (EQ(op, "EQ"))
        return F("((%s) == (%s))", a, v);
    if (EQ(op, "LE"))
        return F("((%s) <= (%s))", a, v);
    if (EQ(op, "GT"))
        return F("((%s) > (%s))", a, v);
    if (EQ(op, "GE"))
        return F("((%s) >= (%s))", a, v);
    if (EQ(op, "NE"))
        return F("((%s) < (%s) || (%s) > (%s))", a, v, a, v);
    if (EQ(op, "NEU"))
        return F("((%s) != (%s))", a, v);
    if (EQ(op, "LTU"))
        return F("!((%s) >= (%s))", a, v);
    if (EQ(op, "LEU"))
        return F("!((%s) > (%s))", a, v);
    if (EQ(op, "GTU"))
        return F("!((%s) <= (%s))", a, v);
    if (EQ(op, "GEU"))
        return F("!((%s) < (%s))", a, v);
    if (EQ(op, "EQU"))
        return F("!((%s) < (%s) || (%s) > (%s))", a, v, a, v);
    return NULL;
}
const char *st_insn(StBuilder *b, const StInsn *i) {
    const char *s = st_thread(b, i);
    if (s)
        return s;
    s = st_alu(b, i);
    if (s)
        return s;
    s = st_memory(b, i);
    if (s)
        return s;
    return st_texture(b, i);
}
void st_mark_modes(StBuilder *b) {
    int writes = 0, task = 1;
    for (size_t k = 0; k < b->p->count; k++) {
        const StInsn *i = &b->p->insns[k];
        if (EQ(i->op, "ISBEWR")) {
            writes++;
            if (!EQ(S("base"), "ATTR") || EQ(S("skew"), "SKEW"))
                task = 0;
        }
        if (EQ(S("skew"), "SKEW"))
            b->mesh = 1;
        if (EQ(b->stage, "cs") && EQ(i->op, "BAR"))
            b->zombie = 1;
    }
    b->task = EQ(b->stage, "vs") && writes && task;
}
void st_clear_writes(StBuilder *b, const char *stmt) {
    for (const char *p = stmt; *p; p++)
        if (*p == 'r' &&
            (p == stmt || !((*(p - 1) >= 'a' && *(p - 1) <= 'z') || (*(p - 1) >= 'A' && *(p - 1) <= 'Z') ||
                            (*(p - 1) >= '0' && *(p - 1) <= '9') || *(p - 1) == '_')) &&
            p[1] >= '0' && p[1] <= '9') {
            const char *end = p + 1;
            unsigned n = 0;
            while (*end >= '0' && *end <= '9') {
                n = n * 10 + (unsigned)(*end - '0');
                end++;
            }
            if (n < 512 && !strncmp(end, " = ", 3) && !b->fold_new[n])
                b->fold[n] = (StFold){0};
        }
}
