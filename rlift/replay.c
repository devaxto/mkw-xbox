// `rlift replay FILE`: replays the flag and register plans recorded from a Python emission (check.py --stages plans)
// through flags.c and regs.c and reports the first difference. Record format (strings escaped \\ \n \0):
//   X code / = reads kind                                  flags.effect
//   P n / e reads kind (n) / s succ.. (n) / c calls.. / x exits.. / = entry entry_read after_call used /
//   r kinds.. / k packs.. / q exits..                      flags.plan, then its calls:
//   D / > decl      W i code / > out|!ERR      U i / > out
//   G n nlocals kept hasweight / t text (n) / s succ.. (n) / l clean.. / [w weights..] / = local / p spills..
//                                                          regs.plan, then its calls:
//   d / > decl      v i text / > out
#include "flags.h"
#include "regs.h"
#include "strbuf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *line_buf;
static size_t line_cap;
static long lineno;

static char *next_line(FILE *f) {
    ssize_t n = getline(&line_buf, &line_cap, f);
    if (n < 0) return NULL;
    lineno++;
    if (n && line_buf[n - 1] == '\n') line_buf[--n] = 0;
    return line_buf;
}

// Unescapes in place; \0 becomes \x01 (regs.h's marker byte).
static char *unesc(const char *s) {
    char *t = malloc(strlen(s) + 1), *o = t;
    for (; *s; s++) {
        if (*s == '\\' && s[1]) {
            s++;
            *o++ = *s == 'n' ? '\n' : *s == '0' ? '\x01' : *s;
        } else {
            *o++ = *s;
        }
    }
    *o = 0;
    return t;
}

static FlagKind kind_named(const char *s) {
    for (int k = 0; k < 8; k++)
        if (!strcmp(FK_NAMES[k], s)) return (FlagKind)k;
    fprintf(stderr, "line %ld: unknown kind %s\n", lineno, s);
    exit(2);
}

static int fail(const char *what, const char *want, const char *got) {
    printf("DIFFERS at line %ld (%s)\n  python %s\n  native %s\n", lineno, what, want, got);
    return 1;
}

static int ints(const char *s, int **out) {   // space-separated ints after the tag
    int n = 0, cap = 8, *v = malloc(sizeof *v * (size_t)cap);
    const char *p = s;
    while (*p) {
        while (*p == ' ') p++;
        if (!*p) break;
        char *e;
        long x = strtol(p, &e, 10);
        if (e == p) break;
        if (n == cap) v = realloc(v, sizeof *v * (size_t)(cap *= 2));
        v[n++] = (int)x;
        p = e;
    }
    *out = v;
    return n;
}

static void read_graph(FILE *f, int n, Graph *g) {
    g->n = n;
    g->off = malloc(sizeof *g->off * (size_t)(n + 1));
    int cap = 16, cnt = 0;
    g->idx = malloc(sizeof *g->idx * (size_t)cap);
    for (int i = 0; i < n; i++) {
        char *l = next_line(f);
        int *v, k = ints(l + 1, &v);
        g->off[i] = cnt;
        for (int j = 0; j < k; j++) {
            if (cnt == cap) g->idx = realloc(g->idx, sizeof *g->idx * (size_t)(cap *= 2));
            g->idx[cnt++] = v[j];
        }
        free(v);
    }
    g->off[n] = cnt;
}

int replay(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return fprintf(stderr, "%s: cannot open\n", path), 2;
    long effects = 0, fplans = 0, rplans = 0, calls = 0;
    FlagPlan fp = {0};
    RegPlan rp = {0};
    int have_fp = 0, have_rp = 0;
    char *l;
    while ((l = next_line(f))) {
        char tag = l[0];
        if (tag == 'X') {
            char *code = unesc(l + 2);
            Effect e;
            int err = flags_effect(code, &e);
            l = next_line(f);
            char got[64];
            snprintf(got, sizeof got, "= %d %s", e.reads, FK_NAMES[e.kind]);
            if (err || strcmp(got, l)) return fail("effect", l, err ? "FlagError" : got);
            free(code);
            effects++;
        } else if (tag == 'P') {
            if (have_fp) flags_plan_free(&fp);
            int n = atoi(l + 2);
            Effect *ef = malloc(sizeof *ef * (size_t)n);
            char rk[16];
            for (int i = 0; i < n; i++) {
                l = next_line(f);
                sscanf(l + 2, "%d %15s", &ef[i].reads, rk);
                ef[i].kind = kind_named(rk);
            }
            Graph g;
            read_graph(f, n, &g);
            char *is_call = calloc((size_t)n, 1), *is_exit = calloc((size_t)n, 1);
            int *v, k = ints(next_line(f) + 1, &v);
            for (int j = 0; j < k; j++) is_call[v[j]] = 1;
            free(v);
            k = ints(next_line(f) + 1, &v);
            for (int j = 0; j < k; j++) is_exit[v[j]] = 1;
            free(v);
            flags_plan(&fp, ef, n, &g, is_call, is_exit);
            have_fp = 1;
            char got[128];
            l = next_line(f);
            snprintf(got, sizeof got, "= %d %d %d %d", fp.entry, fp.entry_read, fp.after_call, fp.used);
            if (strcmp(got, l)) return fail("flag plan header", l, got);
            Sb r = {0}, pk = {0}, q = {0};
            sb_cat(&r, "r"), sb_cat(&pk, "k"), sb_cat(&q, "q");
            for (int i = 0; i < n; i++) {
                sb_printf(&r, " %s", FK_NAMES[fp.reader[i]]);
                sb_printf(&pk, " %d", fp.pack[i]);
                sb_printf(&q, " %s", FK_NAMES[fp.exit[i]]);
            }
            char *want[3] = {NULL, NULL, NULL}, *got3[3] = {sb_take(&r), sb_take(&pk), sb_take(&q)};
            for (int j = 0; j < 3; j++) {
                want[j] = strdup(next_line(f));
                if (strcmp(want[j], got3[j])) return fail("flag plan", want[j], got3[j]);
            }
            for (int j = 0; j < 3; j++) free(want[j]), free(got3[j]);
            free(ef), free(g.off), free(g.idx), free(is_call), free(is_exit);
            fplans++;
        } else if (tag == 'D' || tag == 'W' || tag == 'U') {
            char *got;
            if (tag == 'D') {
                got = flags_decl(&fp);
            } else if (tag == 'U') {
                got = flags_publish(&fp, atoi(l + 2));
            } else {
                int i = atoi(l + 2);
                char *code = unesc(strchr(l + 2, ' ') + 1);
                got = flags_rewrite(&fp, i, code);
                free(code);
                if (!got) got = strdup("!ERR");
            }
            l = next_line(f);
            char *want = unesc(l + 2);
            if (strcmp(want, got)) return fail(tag == 'D' ? "flags decl" : tag == 'U' ? "publish" : "rewrite", want, got);
            free(want), free(got);
            calls++;
        } else if (tag == 'G') {
            if (have_rp) regs_plan_free(&rp);
            int n, nloc, hasw;
            unsigned kept;
            sscanf(l + 2, "%d %d %u %d", &n, &nloc, &kept, &hasw);
            char **texts = malloc(sizeof *texts * (size_t)(n ? n : 1));
            for (int i = 0; i < n; i++) texts[i] = unesc(next_line(f) + 2);
            Graph g;
            read_graph(f, n, &g);
            char *clean = calloc((size_t)(n ? n : 1), 1);
            int *v, k = ints(next_line(f) + 1, &v);
            for (int j = 0; j < k; j++) clean[v[j]] = 1;
            free(v);
            int *weight = NULL;
            if (hasw) ints(next_line(f) + 1, &weight);
            regs_plan(&rp, texts, n, &g, clean, nloc, kept, weight);
            have_rp = 1;
            char got[64];
            snprintf(got, sizeof got, "= %u", rp.local);
            l = next_line(f);
            if (strcmp(got, l)) return fail("register locals", l, got);
            Sb ps = {0};
            sb_cat(&ps, "p");
            for (int i = 0; i < n; i++) sb_printf(&ps, " %u", rp.spill[i]);
            char *pgot = sb_take(&ps);
            l = next_line(f);
            if (strcmp(pgot, l)) return fail("register spills", l, pgot);
            free(pgot);
            for (int i = 0; i < n; i++) free(texts[i]);
            free(texts), free(g.off), free(g.idx), free(clean), free(weight);
            rplans++;
        } else if (tag == 'd' || tag == 'v') {
            char *got;
            if (tag == 'd') {
                got = regs_decl(&rp);
            } else {
                int i = atoi(l + 2);
                char *text = unesc(strchr(l + 2, ' ') + 1);
                got = regs_resolve(&rp, i, text);
                free(text);
            }
            l = next_line(f);
            char *want = unesc(l + 2);
            if (strcmp(want, got)) return fail(tag == 'd' ? "regs decl" : "resolve", want, got);
            free(want), free(got);
            calls++;
        } else {
            fprintf(stderr, "line %ld: unknown record %c\n", lineno, tag);
            return 2;
        }
    }
    printf("same: %ld effects, %ld flag plans, %ld register plans, %ld method calls\n", effects, fplans, rplans, calls);
    return 0;
}
