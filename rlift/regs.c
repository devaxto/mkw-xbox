// C port of recomp/regs.py. Its regular expressions become scanners with the same matches:
//   REG    c->x\[(\d+)\]|c->sp\b            WRITE  c->(?:x\[(\d+)\]|(sp))\s*=(?!=)
#include "regs.h"
#include "strbuf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// A REG match at p: register in *r, length returned (0 if none).
static int match_reg(const char *p, int *r) {
    if (strncmp(p, "c->", 3)) return 0;
    const char *q = p + 3;
    if (q[0] == 'x' && q[1] == '[' && q[2] >= '0' && q[2] <= '9') {
        int v = 0;
        const char *e = q + 2;
        while (*e >= '0' && *e <= '9') v = v * 10 + (*e++ - '0');
        if (*e != ']') return 0;
        *r = v;
        return (int)(e + 1 - p);
    }
    if (q[0] == 's' && q[1] == 'p' && !is_word(q[2])) {
        *r = REG_SP;
        return 5;
    }
    return 0;
}

// A WRITE match at p: register written, or -1.
static int match_write(const char *p) {
    if (strncmp(p, "c->", 3)) return -1;
    const char *q = p + 3;
    int r;
    if (q[0] == 'x' && q[1] == '[' && q[2] >= '0' && q[2] <= '9') {
        int v = 0;
        q += 2;
        while (*q >= '0' && *q <= '9') v = v * 10 + (*q++ - '0');
        if (*q != ']') return -1;
        q++;
        r = v;
    } else if (q[0] == 's' && q[1] == 'p') {
        q += 2;
        r = REG_SP;
    } else {
        return -1;
    }
    while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r' || *q == '\f' || *q == '\v') q++;
    return q[0] == '=' && q[1] != '=' ? r : -1;
}

void regs_count(const char *text, int weight, long counts[32]) {
    for (const char *p = strstr(text, "c->"); p; p = strstr(p, "c->")) {
        int r, l = match_reg(p, &r);
        if (l) {
            if (r < 32) counts[r] += weight;
            p += l;
        } else {
            p++;
        }
    }
}

static uint32_t written(const char *text) {
    uint32_t m = 0;
    for (const char *p = strstr(text, "c->"); p; p = strstr(p + 1, "c->")) {
        int r = match_write(p);
        if (r >= 0 && r < 32) m |= 1u << r;
    }
    return m;
}

static void name(Sb *b, int r) {
    if (r == REG_SP) sb_cat(b, "sp_");
    else sb_printf(b, "x%d", r);
}

static void cpu(Sb *b, int r) {
    if (r == REG_SP) sb_cat(b, "c->sp");
    else sb_printf(b, "c->x[%d]", r);
}

void regs_plan(RegPlan *p, char *const *texts, int n, const Graph *succ, const char *clean, int n_locals,
               uint32_t kept, const int *weight) {
    memset(p, 0, sizeof *p);
    p->n = n;
    p->kept = kept;
    long uses[32] = {0};
    int used[32] = {0};
    for (int i = 0; i < n; i++) {
        long c[32] = {0};
        regs_count(texts[i], 1, c);
        for (int r = 0; r < 32; r++)
            if (c[r]) uses[r] += c[r] * (weight ? weight[i] : 1), used[r] = 1;
    }
    // sorted by (-count, register), the first n_locals of those used at all
    for (int k = 0; k < n_locals; k++) {
        int best = -1;
        for (int r = 0; r < 32; r++)
            if (used[r] && !(p->local & (1u << r)) && (best < 0 || uses[r] > uses[best])) best = r;
        if (best < 0) break;
        p->local |= 1u << best;
    }
    uint32_t *writes = malloc(sizeof *writes * (size_t)(n ? n : 1)), *dirty = calloc((size_t)(n ? n : 1), sizeof *dirty);
    char *seen = calloc((size_t)(n ? n : 1), 1), *queued = calloc((size_t)(n ? n : 1), 1);
    for (int i = 0; i < n; i++) writes[i] = written(texts[i]) & p->local;
    int *work = malloc(sizeof *work * (size_t)(n + 1)), nw = 0, cap = n + 1;
    if (n) seen[0] = 1, work[nw++] = 0, queued[0] = 1;
    while (nw) {
        int i = work[--nw];
        queued[i] = 0;
        uint32_t out = clean[i] ? 0 : dirty[i] | writes[i];
        for (int k = succ->off[i]; k < succ->off[i + 1]; k++) {
            int s = succ->idx[k];
            if (!seen[s] || (out & ~dirty[s])) {
                seen[s] = 1;
                dirty[s] |= out;
                if (!queued[s]) {
                    if (nw == cap) work = realloc(work, sizeof *work * (size_t)(cap *= 2));
                    work[nw++] = s, queued[s] = 1;
                }
            }
        }
    }
    uint32_t every = 0;
    for (int i = 0; i < n; i++) every |= writes[i];
    p->spill = calloc((size_t)(n ? n : 1), sizeof *p->spill);
    for (int i = 0; i < n; i++) {
        if (!seen[i]) dirty[i] = every;
        if (strstr(texts[i], REG_SPILL)) p->spill[i] = dirty[i] | writes[i];
    }
    Sb a = {0}, b = {0};
    for (int r = 0; r < 32; r++) {
        if (!(p->local & (1u << r))) continue;
        Sb *t[2] = {&a, (kept & (1u << r)) ? NULL : &b};
        for (int k = 0; k < 2; k++) {
            if (!t[k]) continue;
            sb_cat(t[k], " ");
            name(t[k], r);
            sb_cat(t[k], " = ");
            cpu(t[k], r);
            sb_cat(t[k], ";");
        }
    }
    p->reload = sb_take(&a);
    p->reload_call = sb_take(&b);
    free(writes), free(dirty), free(seen), free(queued), free(work);
}

void regs_plan_free(RegPlan *p) {
    free(p->spill), free(p->reload), free(p->reload_call);
    memset(p, 0, sizeof *p);
}

char *regs_decl(const RegPlan *p) {
    Sb b = {0};
    for (int r = 0; r < 32; r++) {
        if (!(p->local & (1u << r))) continue;
        sb_cat(&b, b.n ? ", " : "uint64_t ");
        name(&b, r);
        sb_cat(&b, " = ");
        cpu(&b, r);
    }
    if (b.n) sb_cat(&b, ";");
    return sb_take(&b);
}

char *regs_resolve(const RegPlan *p, int i, const char *text) {
    Sb b = {0};
    const char *s = text;
    for (const char *q = strstr(s, "c->"); q; q = strstr(q, "c->")) {
        int r, l = match_reg(q, &r);
        if (!l) {
            q++;
            continue;
        }
        sb_catn(&b, s, (size_t)(q - s));
        if (r < 32 && (p->local & (1u << r))) name(&b, r);
        else sb_catn(&b, q, (size_t)l);
        s = q = q + l;
    }
    sb_cat(&b, s);
    char *t = sb_take(&b);
    if (!strchr(t, '\x01')) return t;
    Sb sp = {0};
    for (int r = 0; r < 32; r++)
        if (p->spill[i] & (1u << r)) {
            cpu(&sp, r);
            sb_cat(&sp, " = ");
            name(&sp, r);
            sb_cat(&sp, "; ");
        }
    char *spill = sb_take(&sp);
    char *u = str_replace(t, REG_SPILL, spill);
    free(t);
    t = str_replace(u, REG_RELOAD, p->reload);
    free(u);
    u = str_replace(t, REG_RELOAD_CALL, p->reload_call);
    free(t), free(spill);
    return u;
}
