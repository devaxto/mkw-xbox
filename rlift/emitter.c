// C port of recomp/gen.py's Emitter, setjmp_owners(), chunk_text() and table_text(). The Python is the reference: its
// comments say why each piece of the C it writes exists; the text built here must match it byte for byte.
#include "emitter.h"
#include "flags.h"
#include "lifter.h"
#include "loops.h"
#include "regs.h"
#include "strbuf.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MUSTTAIL "__attribute__((musttail)) return"

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static int in_sorted(const uint64_t *v, long n, uint64_t x) {
    long lo = 0, hi = n;
    while (lo < hi) {
        long mid = (lo + hi) / 2;
        if (v[mid] < x) lo = mid + 1;
        else hi = mid;
    }
    return lo < n && v[lo] == x;
}

// ---------------------------------------------------------------- setjmp_owners

static int setjmp_name(const char *s) {
    return !strcmp(s, "setjmp") || !strcmp(s, "_setjmp") || !strcmp(s, "__setjmp") || !strcmp(s, "sigsetjmp");
}

static int64_t sext(uint64_t v, int n) { return (v >> (n - 1)) & 1 ? (int64_t)(v - (1ull << n)) : (int64_t)v; }

static void setjmp_owners(Emitter *e) {
    const Module *m = e->m;
    const Nso *n = &m->nso;
    // GOT slots of imported setjmp names
    uint64_t *slots = malloc(sizeof *slots * (n->nrelocs + 1));
    size_t ns = 0;
    for (size_t i = 0; i < n->nrelocs; i++) {
        const NsoReloc *r = &n->relocs[i];
        if ((r->type == R_AARCH64_JUMP_SLOT || r->type == R_AARCH64_GLOB_DAT) && r->sym && r->sym < n->nsyms &&
            setjmp_name(n->syms[r->sym].name))
            slots[ns++] = m->base + r->off;
    }
    // a later relocation of the same slot replaces an earlier one in the Python's dict: recheck every slot
    size_t nk = 0;
    for (size_t i = 0; i < ns; i++) {
        uint64_t s = slots[i];
        const char *last = NULL;
        for (size_t q = 0; q < n->nrelocs; q++) {
            const NsoReloc *r = &n->relocs[q];
            if ((r->type == R_AARCH64_JUMP_SLOT || r->type == R_AARCH64_GLOB_DAT) && r->sym && m->base + r->off == s)
                last = r->sym < n->nsyms ? n->syms[r->sym].name : "";
        }
        if (last && setjmp_name(last)) slots[nk++] = s;
    }
    ns = nk;
    uint64_t *targets = malloc(sizeof *targets * 64);
    size_t nt = 0, capt = 64;
    const uint32_t *w = m->words;
    for (size_t i = 0; i + 3 < m->nwords; i++) {
        if ((w[i] & 0x9F00001F) == 0x90000010 && (w[i + 1] & 0xFFC003FF) == 0xF9400211 &&
            (w[i + 2] & 0xFFC003FF) == 0x91000210 && w[i + 3] == 0xD61F0220) {
            uint64_t pc = m->lo + 4 * i;
            uint64_t imm = ((uint64_t)((w[i] >> 5) & 0x7FFFF) << 2) | ((w[i] >> 29) & 3);
            uint64_t page = (pc & ~0xFFFull) + (uint64_t)(sext(imm, 21) * 4096);
            uint64_t got = page + (((w[i + 1] >> 10) & 0xFFF) << 3);
            for (size_t q = 0; q < ns; q++)
                if (slots[q] == got) {
                    if (nt == capt) targets = realloc(targets, sizeof *targets * (capt *= 2));
                    targets[nt++] = pc;
                    break;
                }
        }
    }
    for (size_t i = 0; i < n->nsyms; i++)
        if (n->syms[i].shndx && (n->syms[i].info & 0xF) == 2 && setjmp_name(n->syms[i].name)) {
            if (nt == capt) targets = realloc(targets, sizeof *targets * (capt *= 2));
            targets[nt++] = m->base + n->syms[i].value;
        }
    free(slots);
    e->sj_owners = NULL, e->nsj = 0;
    if (!nt) {
        free(targets);
        return;
    }
    qsort(targets, nt, sizeof *targets, cmp_u64);
    uint64_t *own = malloc(sizeof *own * 64);
    size_t no = 0, capo = 64;
    for (size_t i = 0; i < m->nwords; i++) {
        if ((w[i] & 0xFC000000) != 0x94000000) continue;
        uint64_t pc = m->lo + 4 * i, t = pc + (uint64_t)(4 * sext(w[i] & 0x03FFFFFF, 26));
        if (!in_sorted(targets, (long)nt, t)) continue;
        // searchsorted(starts, site, 'right') - 1
        long lo = 0, hi = e->nstarts;
        while (lo < hi) {
            long mid = (lo + hi) / 2;
            if (e->starts[mid] <= pc) lo = mid + 1;
            else hi = mid;
        }
        if (lo - 1 >= 0) {
            if (no == capo) own = realloc(own, sizeof *own * (capo *= 2));
            own[no++] = e->starts[lo - 1];
        }
    }
    free(targets);
    qsort(own, no, sizeof *own, cmp_u64);
    size_t k = 0;
    for (size_t i = 0; i < no; i++)
        if (!k || own[i] != own[k - 1]) own[k++] = own[i];
    e->sj_owners = own, e->nsj = (int)k;
}

void emitter_init(Emitter *e, const Module *m, JtModule *jm, const ModPatches *p, const uint64_t *starts, long nstarts) {
    memset(e, 0, sizeof *e);
    e->m = m, e->jm = jm, e->patches = p, e->starts = starts, e->nstarts = nstarts;
    e->reg_locals = REG_LOCALS, e->kept = CALLEE_SAVED_MASK, e->loop_analysis = 1;
    setjmp_owners(e);
}

void emitter_free(Emitter *e) { free(e->sj_owners); }

// ---------------------------------------------------------------- one function

// regs.ESCAPE: \brt_(?:svc|brk|udf)\(c\b
static int escape(const char *s) {
    for (const char *p = strstr(s, "rt_"); p; p = strstr(p + 1, "rt_")) {
        if (p > s && is_word(p[-1])) continue;
        const char *q = p + 3;
        if (strncmp(q, "svc(c", 5) && strncmp(q, "brk(c", 5) && strncmp(q, "udf(c", 5)) continue;
        if (!is_word(q[5])) return 1;
    }
    return 0;
}

typedef struct {
    int i;      // instruction index, or -1 (a label)
    char *s;
} Line;

typedef struct {
    Line *v;
    int n, cap;
} Lines;

static void emit(Lines *l, int i, char *s) {
    if (l->n == l->cap) l->v = realloc(l->v, sizeof *l->v * (size_t)(l->cap = l->cap ? l->cap * 2 : 64));
    l->v[l->n++] = (Line){i, s};
}

static char *fmt(const char *f, ...) __attribute__((format(printf, 1, 2)));
static char *fmt(const char *f, ...) {
    va_list ap, cp;
    va_start(ap, f);
    va_copy(cp, ap);
    int n = vsnprintf(NULL, 0, f, cp);
    va_end(cp);
    char *s = malloc((size_t)n + 1);
    vsnprintf(s, (size_t)n + 1, f, ap);
    va_end(ap);
    return s;
}

typedef struct {
    uint64_t *v;
    long n, cap;
} Refs;

static void ref_add(Refs *r, uint64_t a) {
    if (r->n == r->cap) r->v = realloc(r->v, sizeof *r->v * (size_t)(r->cap = r->cap ? r->cap * 2 : 256));
    r->v[r->n++] = a;
}

#define HX "0x%llxull"
#define U(x) ((unsigned long long)(x))

typedef struct {
    Emitter *e;
    uint64_t entry, end;
    int n;
    Insn *insns;
    char *table_all;   // per instruction: br with an unresolved computed table
    uint64_t **tbl;    // per instruction: resolved table targets (sorted) or NULL
    int *ntbl;
    const char *spill, *reload, *reload_call;
    FlagPlan fp;
    int have_fp;
    Refs *refs;
} Fn;

static char *publish(Fn *f, int i) { return f->have_fp && f->fp.used ? flags_publish(&f->fp, i) : strdup(""); }

static char *fx(Fn *f, int i, const char *code) {
    if (f->have_fp && f->fp.used) {
        char *r = flags_rewrite(&f->fp, i, code);
        if (!r) {
            snprintf(f->e->err, sizeof f->e->err, "flag access left after the rewrite: %s", code);
            return strdup(code);
        }
        return r;
    }
    return strdup(code);
}

static int is_start(const Emitter *e, uint64_t t) { return in_sorted(e->starts, e->nstarts, t); }

static char *jump(Fn *f, uint64_t t, int i) {
    if (f->entry <= t && t < f->end) return fmt("goto L_%llx;", U(t));
    char *p = publish(f, i), *r;
    if (is_start(f->e, t)) {
        ref_add(f->refs, t);
        r = fmt("%s%s%s f_%llx(c);", p, f->spill, MUSTTAIL, U(t));
    } else {
        f->e->st.external_branches++;
        r = fmt("%s%sc->pc = " HX "; %s rt_dispatch(c);", p, f->spill, U(t), MUSTTAIL);
    }
    free(p);
    return r;
}

static char *call(Fn *f, uint64_t t, uint64_t a) {
    if (is_start(f->e, t)) {
        ref_add(f->refs, t);
        return fmt("c->x[30] = " HX "; %sf_%llx(c);%s", U(a + 4), f->spill, U(t), f->reload_call);
    }
    f->e->st.external_calls++;
    return fmt("c->x[30] = " HX "; %sc->pc = " HX "; rt_dispatch(c);%s", U(a + 4), f->spill, U(t), f->reload_call);
}

static char *op_text(Fn *f, int i, const char *code) {
    char *c = fx(f, i, code);
    if (!escape(c)) return c;
    char *r = fmt("%s%s%s", f->spill, c, f->reload);
    free(c);
    return r;
}

static Insn *replacements(Fn *f, const SiteAt *s, uint64_t a) {
    (void)f;
    Insn *r = calloc((size_t)s->nwords, sizeof *r);
    for (int k = 0; k < s->nwords; k++) lift(s->words[k], a, &r[k]);
    return r;
}

static void free_insns(Insn *v, int n) {
    for (int k = 0; k < n; k++) insn_free(&v[k]);
    free(v);
}

static char *patch(Fn *f, int i, const Insn *ins, uint64_t a, const SiteAt *s) {
    if (ins->kind != INSN_OP && ins->kind != INSN_BL) {
        snprintf(f->e->err, sizeof f->e->err, "%#llx: patched instruction is a %s", U(a), INSN_KIND_NAMES[ins->kind]);
        return strdup("");
    }
    Insn *rep = replacements(f, s, a);
    Sb b = {0};
    sb_printf(&b, "    if (rt_patch_on[%d]) { ", s->set);
    for (int j = 0; j < s->nwords; j++) {
        char *t;
        if (rep[j].kind == INSN_OP) t = op_text(f, i, rep[j].code);
        else if (rep[j].kind == INSN_BL && j == s->nwords - 1) t = call(f, rep[j].target, a);
        else {
            snprintf(f->e->err, sizeof f->e->err, "%#llx: replacement word %08x is a %s", U(a), s->words[j], INSN_KIND_NAMES[rep[j].kind]);
            t = strdup("");
        }
        if (j) sb_cat(&b, " ");
        sb_cat(&b, t);
        free(t);
    }
    char *orig = ins->kind == INSN_OP ? op_text(f, i, ins->code) : call(f, ins->target, a);
    sb_printf(&b, " } else { %s }", orig);
    free(orig);
    free_insns(rep, s->nwords);
    f->e->uses_patches = 1;
    f->e->st.patched_sites++;
    return sb_take(&b);
}

// Flag effect of a patched site (patched_effect): both alternatives must have the same one.
static int patched_effect(Fn *f, const Insn *ins, uint64_t a, const SiteAt *s, Effect *out) {
    Effect alts[2];
    Insn *rep = replacements(f, s, a);
    for (int alt = 0; alt < 2; alt++) {
        const Insn *words = alt ? rep : ins;
        int nw = alt ? s->nwords : 1, cnt = 0;
        Effect got = {0, FK_NONE};
        for (int k = 0; k < nw; k++) {
            if (words[k].kind != INSN_OP) continue;
            Effect e;
            if (flags_effect(words[k].code ? words[k].code : "", &e)) {
                snprintf(f->e->err, sizeof f->e->err, "several flag definitions in one instruction: %s", words[k].code);
                free_insns(rep, s->nwords);
                return -1;
            }
            if (e.reads || e.kind) got = e, cnt++;
        }
        if (cnt > 1) {
            snprintf(f->e->err, sizeof f->e->err, "%#llx: several flag-using words in one alternative", U(a));
            free_insns(rep, s->nwords);
            return -1;
        }
        alts[alt] = got;
    }
    free_insns(rep, s->nwords);
    if (alts[0].kind != alts[1].kind) {
        snprintf(f->e->err, sizeof f->e->err, "%#llx: the alternatives write different flags (%s, %s)", U(a),
                 alts[0].kind ? FK_NAMES[alts[0].kind] : "None", alts[1].kind ? FK_NAMES[alts[1].kind] : "None");
        return -1;
    }
    if ((alts[0].kind || alts[0].reads || alts[1].reads) && ins->kind == INSN_BL) {
        snprintf(f->e->err, sizeof f->e->err, "%#llx: a patched call that uses flags", U(a));
        return -1;
    }
    out->reads = alts[0].reads || alts[1].reads;
    out->kind = alts[0].kind;
    return 0;
}

static int terminator(InsnKind k) { return k == INSN_B || k == INSN_BR || k == INSN_RET || k == INSN_TRAP; }

// Emitter.function(entry, end): appends the function's lines (joined by '\n') to out.
static int function(Emitter *e, uint64_t entry, uint64_t end, Sb *out, Refs *refs) {
    const Module *m = e->m;
    Fn f;
    memset(&f, 0, sizeof f);
    f.e = e, f.entry = entry, f.end = end, f.refs = refs;
    int n = f.n = (int)((end - entry) / 4);
    f.insns = calloc((size_t)n + 1, sizeof *f.insns);
    for (int i = 0; i < n; i++) lift(module_word(m, entry + 4ull * (unsigned)i), entry + 4ull * (unsigned)i, &f.insns[i]);
    Insn *insns = f.insns;

    // scan(): labels and jump tables
    char *label = calloc((size_t)n + 1, 1);
    f.table_all = calloc((size_t)n + 1, 1);
    f.tbl = calloc((size_t)n + 1, sizeof *f.tbl);
    f.ntbl = calloc((size_t)n + 1, sizeof *f.ntbl);
    JtBr *brs = NULL;
    int nbrs = 0, any_br = 0;
    for (int i = 0; i < n; i++) any_br |= insns[i].kind == INSN_BR;
    if (any_br) nbrs = jt_function(e->jm, entry, end, &brs);
    int all = 0;
    for (int i = 0; i < n; i++) {
        Insn *in = &insns[i];
        uint64_t a = entry + 4ull * (unsigned)i;
        if (in->kind == INSN_B || in->kind == INSN_BCOND) {
            if (entry <= in->target && in->target < end) label[(in->target - entry) / 4] = 1;
        } else if (in->kind == INSN_BR) {
            const JtBr *jb = NULL;
            for (int q = 0; q < nbrs; q++)
                if (brs[q].pc == a) jb = &brs[q];
            if (jb && jb->targets) {
                f.tbl[i] = jb->targets, f.ntbl[i] = jb->ntargets;
                for (int q = 0; q < jb->ntargets; q++) label[(jb->targets[q] - entry) / 4] = 1;
                e->st.jump_tables++;
                e->st.jump_table_targets += jb->ntargets;
            } else if (jb && jb->computed) {
                f.table_all[i] = 1, all = 1;
                e->st.all_label_fallbacks++;
            } else {
                e->st.br_dispatch++;
            }
        } else if (in->kind == INSN_TRAP) {
            e->st.traps++;
            if (!strncmp(in->code, "rt_udf", 6) && strstr(in->code, "/*")) e->st.unsupported++;
        }
    }
    int sj_owner = in_sorted(e->sj_owners, e->nsj, entry);
    int all_labels = all || sj_owner;
    if (sj_owner) e->st.setjmp_owners++;
    if (all_labels)
        for (int i = 0; i < n; i++) label[i] = 1;
    int local = !all_labels;
    f.spill = local ? REG_SPILL : "", f.reload = local ? REG_RELOAD : "", f.reload_call = local ? REG_RELOAD_CALL : "";

    // flow()
    Graph succ = {0};
    if (local) {
        succ.n = n + 1;
        succ.off = malloc(sizeof *succ.off * (size_t)(n + 2));
        int cap = 2 * n + 16, cnt = 0;
        succ.idx = malloc(sizeof *succ.idx * (size_t)cap);
#define SADD(x) do { if (cnt == cap) succ.idx = realloc(succ.idx, sizeof *succ.idx * (size_t)(cap *= 2)); succ.idx[cnt++] = (x); } while (0)
        for (int i = 0; i < n; i++) {
            succ.off[i] = cnt;
            Insn *in = &insns[i];
            switch (in->kind) {
            case INSN_OP: case INSN_BL: case INSN_BLR: SADD(i + 1); break;
            case INSN_B:
                if (entry <= in->target && in->target < end) SADD((int)((in->target - entry) / 4));
                break;
            case INSN_BCOND:
                if (entry <= in->target && in->target < end) SADD((int)((in->target - entry) / 4));
                SADD(i + 1);
                break;
            case INSN_BR:
                if (f.tbl[i])
                    for (int q = 0; q < f.ntbl[i]; q++)
                        if (entry <= f.tbl[i][q] && f.tbl[i][q] < end) SADD((int)((f.tbl[i][q] - entry) / 4));
                break;
            default: break;
            }
        }
        succ.off[n] = cnt;
        succ.off[n + 1] = cnt;
#undef SADD
    }

    // flag_plan()
    if (local) {
        Effect *eff = calloc((size_t)n + 1, sizeof *eff);
        char *is_call = calloc((size_t)n + 1, 1), *is_exit = calloc((size_t)n + 1, 1);
        is_exit[n] = 1;
        for (int i = 0; i < n; i++) {
            Insn *in = &insns[i];
            uint64_t a = entry + 4ull * (unsigned)i;
            if (in->kind == INSN_BL || in->kind == INSN_BLR) is_call[i] = 1;
            else if ((in->kind == INSN_B || in->kind == INSN_BCOND) && !(entry <= in->target && in->target < end)) is_exit[i] = 1;
            else if (in->kind == INSN_BR) is_exit[i] = 1;
            const SiteAt *s = site_at(e->patches, a);
            if (s) {
                if (patched_effect(&f, in, a, s, &eff[i])) goto fail;
                Insn *rep = replacements(&f, s, a);
                for (int k = 0; k < s->nwords; k++)
                    if (rep[k].kind == INSN_BL) is_call[i] = 1;
                free_insns(rep, s->nwords);
            } else {
                const char *code = in->kind == INSN_BCOND ? in->cond : in->code;
                if (flags_effect(code ? code : "", &eff[i])) {
                    snprintf(e->err, sizeof e->err, "several flag definitions in one instruction: %s", code);
                    goto fail;
                }
            }
        }
        flags_plan(&f.fp, eff, n + 1, &succ, is_call, is_exit);
        f.have_fp = 1;
        free(eff), free(is_call), free(is_exit);
        if (f.fp.used) {
            e->st.local_flag_functions++;
            for (int i = 0; i <= n; i++) {
                if (f.fp.reader[i] && f.fp.reader[i] != FK_NZ) e->st.flag_reads_direct++;
                if (f.fp.reader[i] == FK_NZ) e->st.flag_reads_packed++;
                if (f.fp.exit[i]) e->st.flag_publishing_exits++;
            }
            e->st.flag_entry_functions += f.fp.entry;
            e->st.flag_entry_reads += f.fp.entry_read;
            e->st.flag_reads_after_call += f.fp.after_call;
        }
    }

    Lines head = {0}, body = {0};
    char redispatch[64 + 32];
    if (all_labels) {
        char fb[32];
        snprintf(fb, sizeof fb, "fb_%llx", U(entry));
        snprintf(redispatch, sizeof redispatch, "%s %s(c);", MUSTTAIL, fb);
        Sb cases = {0};
        for (int i = 0; i < n; i++) {
            uint64_t t = entry + 4ull * (unsigned)i;
            sb_printf(&cases, "%scase " HX ": goto L_%llx;", i ? " " : "", U(t), U(t));
        }
        char *enter = sj_owner ? fmt("rt_sj_owner(c, %s, " HX ", " HX ");", fb, U(entry), U(end)) : strdup(redispatch);
        emit(&head, -1, fmt("static void %s(Cpu *c);", fb));
        emit(&head, -1, fmt("void f_%llx(Cpu *c) {", U(entry)));
        emit(&head, -1, fmt("    FN_ENTER(" HX ");", U(entry)));
        emit(&head, -1, fmt("    c->pc = " HX ";", U(entry)));
        emit(&head, -1, fmt("    %s", enter));
        emit(&head, -1, strdup("}"));
        emit(&head, -1, fmt("static void %s(Cpu *c) {", fb));
        emit(&head, -1, fmt("    switch (c->pc) { %s default: break; }", cases.s ? cases.s : ""));
        emit(&head, -1, fmt("    %s rt_dispatch(c);", MUSTTAIL));
        free(enter), free(cases.s);
    } else {
        snprintf(redispatch, sizeof redispatch, "%s rt_dispatch(c);", MUSTTAIL);
        emit(&head, -1, fmt("void f_%llx(Cpu *c) {", U(entry)));
        emit(&head, -1, fmt("    FN_ENTER(" HX ");", U(entry)));
        if (f.fp.used) {
            char *d = flags_decl(&f.fp);
            emit(&head, -1, fmt("    %s", d));
            free(d);
        }
    }

    // spans: none of the ported tables has one (patches.c refuses them)
    // calls up to each instruction
    int *calls = calloc((size_t)n + 1, sizeof *calls);
    for (int i = 0; i < n; i++)
        calls[i + 1] = calls[i] + (insns[i].kind == INSN_BL || insns[i].kind == INSN_BLR || insns[i].kind == INSN_TRAP);
    LoopOp *ops = NULL;
    Graph preds = {0};
    char *blocked = NULL, *opaque = NULL;
    char **texts = NULL;

    InsnKind k = INSN_OP;
    for (int i = 0; i < n; i++) {
        Insn *in = &insns[i];
        uint64_t a = entry + 4ull * (unsigned)i;
        if (label[i]) emit(&body, -1, fmt("L_%llx:;", U(a)));
        k = in->kind;
        const SiteAt *s = site_at(e->patches, a);
        if (s) {
            emit(&body, i, patch(&f, i, in, a, s));
        } else if (k == INSN_OP) {
            char *t = op_text(&f, i, in->code);
            emit(&body, i, fmt("    %s", t));
            free(t);
        } else if (k == INSN_TRAP) {
            char *t = fx(&f, i, in->code);
            emit(&body, i, fmt("    %s%s", f.spill, t));
            free(t);
        } else if (k == INSN_B || k == INSN_BCOND) {
            char *j = jump(&f, in->target, i);
            uint64_t sh;
            if (spin_head(e->patches, a, &sh) && sh == in->target && entry <= in->target && in->target < end) {
                char *t = fmt("rt_spin_gate(c, " HX "); %s", U(in->target), j);
                free(j), j = t;
                e->st.spin_gates++;
            } else if (entry <= in->target && in->target <= a && calls[i] == calls[(in->target - entry) / 4]) {
                int need = 1;
                if (e->loop_analysis && local) {
                    if (!ops) {
                        texts = malloc(sizeof *texts * (size_t)(n + 1));
                        ops = malloc(sizeof *ops * (size_t)(n + 1));
                        blocked = calloc((size_t)n + 1, 1);
                        opaque = calloc((size_t)n + 1, 1);
                        for (int q = 0; q < n; q++) {
                            Insn *x = &insns[q];
                            uint64_t qa = entry + 4ull * (unsigned)q;
                            texts[q] = (x->kind == INSN_OP || x->kind == INSN_TRAP) ? x->code : (x->cond ? x->cond : "");
                            if (x->kind == INSN_OP) loops_decode(module_word(m, qa), qa, &ops[q]);
                            else ops[q] = loops_other();
                            blocked[q] = x->kind == INSN_BLR || x->kind == INSN_TRAP || (x->kind == INSN_BL && !is_start(e, x->target)) ||
                                         (x->kind == INSN_OP && escape(x->code));
                            opaque[q] = site_at(e->patches, qa) || (x->kind == INSN_BL && is_start(e, x->target));
                        }
                        texts[n] = "";
                        ops[n] = loops_other();
                        graph_predecessors(&succ, &preds);
                    }
                    need = loops_needs_barrier(ops, texts, &succ, &preds, (int)((in->target - entry) / 4), i, blocked, opaque, m->lo, m->hi);
                }
                if (need) {
                    char *t = fmt("__asm__ volatile(\"\" ::: \"memory\"); %s", j);
                    free(j), j = t;
                    e->st.loop_barriers++;
                } else {
                    e->st.loop_barriers_dropped++;
                }
            }
            if (k == INSN_B) {
                emit(&body, i, fmt("    %s", j));
            } else {
                char *c = fx(&f, i, in->cond);
                emit(&body, i, fmt("    if (%s) { %s }", c, j));
                free(c);
            }
            free(j);
        } else if (k == INSN_BL) {
            char *t = call(&f, in->target, a);
            emit(&body, i, fmt("    %s", t));
            free(t);
        } else if (k == INSN_BLR) {
            emit(&body, i, fmt("    c->pc = %s; c->x[30] = " HX "; %srt_dispatch(c);%s", in->target_reg, U(a + 4), f.spill, f.reload_call));
        } else if (k == INSN_BR) {
            if (f.table_all[i]) {
                emit(&body, i, fmt("    c->pc = %s; %s", in->target_reg, redispatch));
            } else if (f.tbl[i]) {
                Sb cases = {0};
                for (int q = 0; q < f.ntbl[i]; q++)
                    sb_printf(&cases, "%scase " HX ": goto L_%llx;", q ? " " : "", U(f.tbl[i][q]), U(f.tbl[i][q]));
                emit(&body, i, fmt("    switch (%s) { %s default: break; }", in->target_reg, cases.s));
                free(cases.s);
                char *p = publish(&f, i);
                emit(&body, i, fmt("    %s%sc->pc = %s; %s", p, f.spill, in->target_reg, redispatch));
                free(p);
            } else {
                char *p = publish(&f, i);
                emit(&body, i, fmt("    %s%sc->pc = %s; %s rt_dispatch(c);", p, f.spill, in->target_reg, MUSTTAIL));
                free(p);
            }
        } else if (k == INSN_RET) {
            emit(&body, i, fmt("    %sreturn;", f.spill));
        } else {
            snprintf(e->err, sizeof e->err, "%#llx: unknown instruction kind %s", U(a), INSN_KIND_NAMES[k]);
        }
    }
    if (!terminator(k)) {
        if (end < m->hi) {
            char *j = jump(&f, end, n);
            emit(&body, n, fmt("    %s", j));
            free(j);
        } else {
            emit(&body, n, fmt("    %srt_udf(c, " HX ");", f.spill, U(end)));
        }
    }

    Lines fin = {0};
    for (int q = 0; q < head.n; q++) emit(&fin, -1, head.v[q].s);
    if (local) {
        Sb *tx = calloc((size_t)n + 1, sizeof *tx);
        for (int q = 0; q < body.n; q++)
            if (body.v[q].i >= 0) sb_cat(&tx[body.v[q].i], body.v[q].s);
        char **tt = malloc(sizeof *tt * (size_t)(n + 1));
        for (int q = 0; q <= n; q++) tt[q] = sb_take(&tx[q]);
        char *clean = calloc((size_t)n + 1, 1);
        for (int q = 0; q < n; q++) {
            uint64_t qa = entry + 4ull * (unsigned)q;
            clean[q] = !site_at(e->patches, qa) && (insns[q].kind == INSN_BL || insns[q].kind == INSN_BLR ||
                                                    (insns[q].kind == INSN_OP && strstr(tt[q], REG_RELOAD)));
        }
        RegPlan rp;
        regs_plan(&rp, tt, n + 1, &succ, clean, e->reg_locals, e->kept, NULL);
        if (rp.local) {
            char *d = regs_decl(&rp);
            emit(&fin, -1, fmt("    %s", d));
            free(d);
        }
        e->st.local_reg_functions += rp.local != 0;
        for (int q = 0; q <= n; q++) e->st.reg_spills += __builtin_popcount(rp.spill[q]);
        for (int q = 0; q < body.n; q++) {
            if (body.v[q].i < 0) {
                emit(&fin, -1, body.v[q].s);
            } else {
                emit(&fin, -1, regs_resolve(&rp, body.v[q].i, body.v[q].s));
                free(body.v[q].s);
            }
        }
        regs_plan_free(&rp);
        for (int q = 0; q <= n; q++) free(tt[q]);
        free(tt), free(tx), free(clean);
    } else {
        for (int q = 0; q < body.n; q++) emit(&fin, -1, body.v[q].s);
    }
    emit(&fin, -1, strdup("}"));
    for (int q = 0; q < fin.n; q++) {
        if (q) sb_cat(out, "\n");
        sb_cat(out, fin.v[q].s);
        free(fin.v[q].s);
    }
    free(fin.v), free(head.v), free(body.v);
    e->st.functions++;
    e->st.instructions += n;
    free(calls), free(ops), free(blocked), free(opaque), free(texts);
    free(preds.off), free(preds.idx);
    free(label), free(f.table_all), free(f.tbl), free(f.ntbl);
    if (brs) jt_brs_free(brs, nbrs);
    free(succ.off), free(succ.idx);
    if (f.have_fp) flags_plan_free(&f.fp);
    for (int i = 0; i < n; i++) insn_free(&insns[i]);
    free(insns);
    return e->err[0] ? -1 : 0;
fail:
    for (int i = 0; i < n; i++) insn_free(&insns[i]);
    free(insns), free(label), free(f.table_all), free(f.tbl), free(f.ntbl), free(succ.off), free(succ.idx);
    if (brs) jt_brs_free(brs, nbrs);
    return -1;
}

static void header(Sb *b, const char *what) {
    sb_printf(b, "// MKW_RECOMP_%s: %s, generated by recomp/gen.py from game code. Do not edit or commit.\n", GENERATED_MARKER_TAIL,
              what);
}

char *chunk_text(Emitter *e, const char *name, int number, const uint64_t *entries, const uint64_t *ends, int nfns) {
    Sb body = {0};
    Refs refs = {0};
    e->uses_patches = 0;
    e->err[0] = 0;
    for (int i = 0; i < nfns; i++) {
        if (i) sb_cat(&body, "\n\n");
        if (function(e, entries[i], ends[i], &body, &refs)) {
            free(body.s), free(refs.v);
            return NULL;
        }
    }
    qsort(refs.v, (size_t)refs.n, sizeof *refs.v, cmp_u64);
    Sb b = {0};
    char what[96];
    snprintf(what, sizeof what, "%s chunk %04d", name, number);
    header(&b, what);
    sb_cat(&b, "#include \"cpu.h\"\n#include \"simd.h\"\n\n");
    for (long i = 0; i < refs.n; i++)
        if (!i || refs.v[i] != refs.v[i - 1]) sb_printf(&b, "void f_%llx(Cpu *c);\n", U(refs.v[i]));
    if (e->uses_patches) sb_cat(&b, "extern uint8_t rt_patch_on[];\n");
    sb_cat(&b, "\n");
    if (body.s) sb_cat(&b, body.s);
    sb_cat(&b, "\n");
    free(body.s), free(refs.v);
    return sb_take(&b);
}

char *table_text(const char *name, const uint64_t *addrs, long n) {
    Sb b = {0};
    char what[96];
    snprintf(what, sizeof what, "%s function table", name);
    header(&b, what);
    sb_cat(&b, "#include \"cpu.h\"\n\n");
    for (long i = 0; i < n; i++) sb_printf(&b, "void f_%llx(Cpu *c);\n", U(addrs[i]));
    sb_printf(&b, "\nconst uint64_t %s_fn_addrs[] = {\n", name);
    for (long i = 0; i < n; i++) sb_printf(&b, "%s" HX, i ? ",\n" : "", U(addrs[i]));
    sb_printf(&b, "\n};\nconst GuestFn %s_fn_ptrs[] = {\n", name);
    for (long i = 0; i < n; i++) sb_printf(&b, "%sf_%llx", i ? ",\n" : "", U(addrs[i]));
    sb_printf(&b, "\n};\nconst uint64_t %s_fn_count = %ld;\n", name, n);
    return sb_take(&b);
}
