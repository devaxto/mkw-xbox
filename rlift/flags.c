// C port of recomp/flags.py. Its regular expressions become scanners with the same matches:
//   KIND_DEF  \b(subs|adds|logic)(32|64)\(c,      CARRY_DEF \b(adcs|sbcs)(32|64)\(c,
//   CARRY_USE \b(adc|sbc)(32|64)\(c,              COND      COND_([A-Z]{2})\(c\)
#include "flags.h"
#include "strbuf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *const FK_NAMES[] = {"-", "sub32", "sub64", "add32", "add64", "logic32", "logic64", "nz"};

// Matches word (at a word boundary) + "32"|"64" + "(c, " at p. Returns the match length, size in *size.
static int match_call(const char *s, const char *p, const char *word, int *size) {
    if (p > s && is_word(p[-1])) return 0;
    size_t wl = strlen(word);
    if (strncmp(p, word, wl)) return 0;
    const char *q = p + wl;
    if (!strncmp(q, "32", 2)) *size = 32;
    else if (!strncmp(q, "64", 2)) *size = 64;
    else return 0;
    if (strncmp(q + 2, "(c, ", 4)) return 0;
    return (int)(wl + 6);
}

// The alternatives of one regex, in order (Python tries them left to right at each position).
static const char *const KIND_WORDS[] = {"subs", "adds", "logic", NULL};
static const char *const CDEF_WORDS[] = {"adcs", "sbcs", NULL};
static const char *const CUSE_WORDS[] = {"adc", "sbc", NULL};

// First match of one of words at or after s+from: position, length, which word and size.
static const char *find_call(const char *s, const char *from, const char *const *words, int *len, int *which, int *size) {
    for (const char *p = from; *p; p++)
        for (int k = 0; words[k]; k++) {
            int l = match_call(s, p, words[k], size);
            if (l) {
                *len = l, *which = k;
                return p;
            }
        }
    return NULL;
}

// COND_XX(c): position of the next match, the two letters in cc.
static const char *find_cond(const char *from, char cc[3]) {
    for (const char *p = strstr(from, "COND_"); p; p = strstr(p + 1, "COND_")) {
        char a = p[5], b = a ? p[6] : 0;
        if (a >= 'A' && a <= 'Z' && b >= 'A' && b <= 'Z' && !strncmp(p + 7, "(c)", 3)) {
            cc[0] = a, cc[1] = b, cc[2] = 0;
            return p;
        }
    }
    return NULL;
}

static FlagKind kind_of(int which, int size) {   // which: 0 subs, 1 adds, 2 logic
    static const FlagKind k[3][2] = {{FK_SUB32, FK_SUB64}, {FK_ADD32, FK_ADD64}, {FK_LOGIC32, FK_LOGIC64}};
    return k[which][size == 64];
}

int flags_effect(const char *code, Effect *e) {
    char cc[3];
    int len, which, size;
    e->reads = find_cond(code, cc) || find_call(code, code, CUSE_WORDS, &len, &which, &size) ||
               find_call(code, code, CDEF_WORDS, &len, &which, &size) || strstr(code, "(c->nzcv)");
    if (strstr(code, "c->nzcv = ") || find_call(code, code, CDEF_WORDS, &len, &which, &size)) {
        e->kind = FK_NZ;
        return 0;
    }
    const char *p = find_call(code, code, KIND_WORDS, &len, &which, &size);
    if (!p) {
        e->kind = FK_NONE;
        return 0;
    }
    int len2, which2, size2;
    if (find_call(code, p + len, KIND_WORDS, &len2, &which2, &size2)) return -1;   // several definitions
    e->kind = kind_of(which, size);
    return 0;
}

// ---------------------------------------------------------------- plan

// A small set of definition indices (ENTRY = -1, CALL = -2), kept sorted.
typedef struct {
    int *v, n, cap;
} Set;

enum { ENTRY = -1, CALL = -2 };

static int set_has(const Set *s, int x) {
    for (int i = 0; i < s->n; i++)
        if (s->v[i] == x) return 1;
    return 0;
}

static void set_add(Set *s, int x) {
    int i = 0;
    while (i < s->n && s->v[i] < x) i++;
    if (i < s->n && s->v[i] == x) return;
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 4;
        s->v = realloc(s->v, (size_t)s->cap * sizeof *s->v);
    }
    memmove(s->v + i + 1, s->v + i, (size_t)(s->n - i) * sizeof *s->v);
    s->v[i] = x;
    s->n++;
}

// reach[s] |= out; returns whether it grew.
static int set_union(Set *dst, const Set *src) {
    int grew = 0;
    for (int i = 0; i < src->n; i++)
        if (!set_has(dst, src->v[i])) set_add(dst, src->v[i]), grew = 1;
    return grew;
}

// flags.py use(r): the kind a read of the definitions r (CALL already removed) uses.
static FlagKind use(FlagPlan *p, const Effect *effects, const Set *r) {
    FlagKind first = FK_NONE;
    int kinds = 0;
    unsigned seen = 0;
    for (int i = 0; i < r->n; i++) {
        FlagKind k = r->v[i] == ENTRY ? FK_NZ : effects[r->v[i]].kind;
        if (!(seen & (1u << k))) seen |= 1u << k, kinds++, first = k;
        if (r->v[i] == ENTRY) p->entry = 1;
    }
    if (kinds == 1) return first;
    for (int i = 0; i < r->n; i++)
        if (r->v[i] != ENTRY) p->pack[r->v[i]] = 1;
    return FK_NZ;   // several kinds, or none (unreachable)
}

void flags_plan(FlagPlan *p, const Effect *effects, int n, const Graph *succ, const char *is_call, const char *is_exit) {
    memset(p, 0, sizeof *p);
    p->n = n;
    p->reader = calloc((size_t)n, sizeof *p->reader);
    p->pack = calloc((size_t)n, 1);
    p->exit = calloc((size_t)n, sizeof *p->exit);
    int any = 0;
    for (int i = 0; i < n; i++) any |= effects[i].reads || effects[i].kind;
    if (!any) return;
    p->used = 1;
    Set *reach = calloc((size_t)n, sizeof *reach);
    int *work = malloc(sizeof *work * (size_t)(n + 1)), nw = 0, cap = n + 1;
    char *queued = calloc((size_t)n, 1);
    set_add(&reach[0], ENTRY);
    work[nw++] = 0;
    Set own = {0}, callset = {0};
    set_add(&callset, CALL);
    while (nw) {
        int i = work[--nw];
        queued[i] = 0;
        const Set *out;
        if (effects[i].kind) {
            own.n = 0;
            set_add(&own, i);
            out = &own;
        } else {
            out = is_call[i] ? &callset : &reach[i];
        }
        for (int k = succ->off[i]; k < succ->off[i + 1]; k++) {
            int s = succ->idx[k];
            // Python pushes s again whenever it grew; a node already waiting needs no second entry, the result
            // (the least fixpoint) is the same.
            if (set_union(&reach[s], out) && !queued[s]) {
                if (nw == cap) work = realloc(work, sizeof *work * (size_t)(cap *= 2));
                work[nw++] = s, queued[s] = 1;
            }
        }
    }
    Set r = {0};
    for (int i = 0; i < n; i++) {
        if (!effects[i].reads) continue;
        p->after_call += set_has(&reach[i], CALL);
        r.n = 0;
        for (int k = 0; k < reach[i].n; k++)
            if (reach[i].v[k] != CALL) set_add(&r, reach[i].v[k]);
        p->reader[i] = use(p, effects, &r);
        p->entry_read |= set_has(&reach[i], ENTRY);
    }
    for (int i = 0; i < n; i++) {
        if (!is_exit[i]) continue;
        r.n = 0;
        for (int k = 0; k < reach[i].n; k++)
            if (reach[i].v[k] != CALL) set_add(&r, reach[i].v[k]);
        if (r.n && !(r.n == 1 && r.v[0] == ENTRY)) p->exit[i] = use(p, effects, &r);
    }
    for (int i = 0; i < n; i++) free(reach[i].v);
    free(reach), free(work), free(queued), free(own.v), free(callset.v), free(r.v);
}

void flags_plan_free(FlagPlan *p) {
    free(p->reader), free(p->pack), free(p->exit);
    memset(p, 0, sizeof *p);
}

char *flags_decl(const FlagPlan *p) { return strdup(p->entry ? "Flags F = {.nz = c->nzcv};" : "Flags F = {0};"); }

char *flags_publish(const FlagPlan *p, int i) {
    if (!p->exit[i]) return strdup("");
    Sb b = {0};
    sb_printf(&b, "c->nzcv = fnz_%s(&F); ", FK_NAMES[p->exit[i]]);
    return sb_take(&b);
}

static const char *const KIND_BASE[] = {"sub", "add", "logic"};

char *flags_rewrite(const FlagPlan *p, int i, const char *code0) {
    FlagKind rk = p->reader[i];
    Effect e;
    if (flags_effect(code0, &e)) return NULL;
    char *code = strdup(code0), *t;
    int len, which, size;
    Sb b = {0};
    if (rk) {
        const char *rn = FK_NAMES[rk];
        char cc[3];
        const char *s = code, *m;
        while ((m = find_cond(s, cc))) {   // COND.sub
            sb_catn(&b, s, (size_t)(m - s));
            sb_printf(&b, "fc_%s(&F, CC_%s)", rn, cc);
            s = m + 10;
        }
        sb_cat(&b, s);
        free(code), code = sb_take(&b);
        s = code;
        while ((m = find_call(code, s, CDEF_WORDS, &len, &which, &size))) {   // CARRY_DEF.sub
            sb_catn(&b, s, (size_t)(m - s));
            sb_printf(&b, "%s%df(&F, fc_%s(&F, CC_CS), ", CDEF_WORDS[which], size, rn);
            s = m + len;
        }
        sb_cat(&b, s);
        free(code), code = sb_take(&b);
        s = code;
        while ((m = find_call(code, s, CUSE_WORDS, &len, &which, &size))) {   // CARRY_USE.sub
            sb_catn(&b, s, (size_t)(m - s));
            sb_printf(&b, "%s%df(fc_%s(&F, CC_CS), ", CUSE_WORDS[which], size, rn);
            s = m + len;
        }
        sb_cat(&b, s);
        free(code), code = sb_take(&b);
        char rep[64];
        snprintf(rep, sizeof rep, "(fnz_%s(&F))", rn);
        t = str_replace(code, "(c->nzcv)", rep);
        free(code), code = t;
    }
    if (e.kind == FK_NZ) {
        t = str_replace(code, "c->nzcv = ", "F.nz = ");
        free(code), code = t;
        // \(void\)(subs|adds)(32|64)\(c,  ->  F.nz = nz_{sub|add}{size}(
        const char *s = code, *m;
        for (;;) {
            m = strstr(s, "(void)");
            int l = 0, sz = 0, w = -1;
            while (m) {
                for (int k = 0; k < 2 && !l; k++) {
                    int sz2;
                    const char *q = m + 6, *word = KIND_WORDS[k];
                    size_t wl = strlen(word);
                    if (!strncmp(q, word, wl) && (!strncmp(q + wl, "32", 2) || !strncmp(q + wl, "64", 2)) &&
                        !strncmp(q + wl + 2, "(c, ", 4)) {
                        sz2 = q[wl] == '3' ? 32 : 64;
                        l = (int)(6 + wl + 6), sz = sz2, w = k;
                    }
                }
                if (l) break;
                m = strstr(m + 1, "(void)");
            }
            if (!m) break;
            sb_catn(&b, s, (size_t)(m - s));
            sb_printf(&b, "F.nz = nz_%s%d(", KIND_BASE[w], sz);
            s = m + l;
        }
        sb_cat(&b, s);
        free(code), code = sb_take(&b);
    } else if (e.kind) {
        const char *s = code, *m;
        while ((m = find_call(code, s, KIND_WORDS, &len, &which, &size))) {   // KIND_DEF.sub
            sb_catn(&b, s, (size_t)(m - s));
            sb_printf(&b, "f%s%d(&F, ", KIND_BASE[which], size);
            s = m + len;
        }
        sb_cat(&b, s);
        if (p->pack[i]) sb_printf(&b, " F.nz = fnz_%s(&F);", FK_NAMES[e.kind]);
        free(code), code = sb_take(&b);
    }
    char cc[3];
    if (strstr(code, "c->nzcv") || find_cond(code, cc) || find_call(code, code, KIND_WORDS, &len, &which, &size) ||
        find_call(code, code, CUSE_WORDS, &len, &which, &size)) {
        free(code);
        return NULL;   // flag access left after the rewrite
    }
    return code;
}
