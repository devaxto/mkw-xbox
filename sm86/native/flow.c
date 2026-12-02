/* C port of translate/frontend/flow.py. Its original MIT provenance remains in that module. */
#include "flow.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef struct {
    int present, target;
    const char *cond;
} Branch;
typedef struct {
    int jump, target;
    const char *flag;
} Goto;
typedef struct {
    StContext *c;
    int n;
    Branch *b;
    int *loop_end;
    unsigned char *targets, *consumed, *dead, *opened;
    StLines *before;
    const char **sets;
    Goto *gotos;
    int ng;
} FlowState;
void st_line(StContext *c, StLines *v, const char *s) {
    if (v->n == v->cap) {
        size_t cap = v->cap ? v->cap * 2 : 16;
        char **p = st_alloc(c, cap * sizeof(*p));
        if (v->n)
            memcpy(p, v->v, v->n * sizeof(*p));
        v->v = p;
        v->cap = cap;
    }
    v->v[v->n++] = (char *)s;
}
static int no_loop_between(FlowState *f, int a, int b) {
    for (int h = 0; h < f->n; h++)
        if (f->loop_end[h] >= 0) {
            int e = f->loop_end[h];
            if ((a < h && h < b) || (a < e && e < b))
                return 0;
        }
    return 1;
}
static int inside(const int *outs, int no, int t) {
    for (int j = 0; j < no; j++)
        if (outs[j] == t)
            return 1;
    return 0;
}
static int run(FlowState *f, int lo, int hi, int latch, int depth, const int *outs, int no) {
    if (depth > 64)
        return 0;
    int i = lo;
    while (i < hi) {
        int back = f->loop_end[i];
        if (back >= 0 && !f->opened[i]) {
            if (back >= hi || !f->b[back].cond)
                return 0;
            f->opened[i] = 1;
            f->consumed[back] = 1;
            st_line(f->c, &f->before[i], "    do {");
            if (!run(f, i, back, back, depth + 1, NULL, 0))
                return 0;
            st_line(f->c, &f->before[back + 1],
                    st_fmt(f->c, "    } while ((%s) && ++loops < LOOP_CAP);", f->b[back].cond));
            i = back + 1;
            continue;
        }
        if (!f->b[i].present) {
            i++;
            continue;
        }
        int t = f->b[i].target;
        const char *cond = f->b[i].cond;
        if (inside(outs, no, t))
            t = hi;
        if (t == hi + 1 && latch == hi)
            return 0;
        if (t == latch)
            t = hi;
        if (t > hi && t <= f->n && no_loop_between(f, i, t)) {
            const char *flag = st_fmt(f->c, "g%d", f->ng);
            f->gotos[f->ng++] = (Goto){i, t, flag};
            f->consumed[i] = 1;
            f->sets[i] = st_fmt(f->c, "%s = %s;", flag, cond && *cond ? cond : "true");
            i++;
            continue;
        }
        if (t <= i || t > hi)
            return 0;
        f->consumed[i] = 1;
        if (!cond) {
            for (int x = i + 1; x < t; x++)
                if (f->targets[x])
                    return 0;
            for (int x = i + 1; x < t; x++)
                f->dead[x] = 1;
            i = t;
            continue;
        }
        if (t == i + 1) {
            i++;
            continue;
        }
        int last = t - 1, join = -1;
        Branch other = f->b[last];
        int far = other.target;
        if (other.present && inside(outs, no, far))
            far = hi;
        if (last > i && other.present && !other.cond && (t == f->n || f->loop_end[t] < 0) && t < far && far <= hi)
            join = far;
        st_line(f->c, &f->before[i + 1], st_fmt(f->c, "    if (!(%s)) {", cond));
        if (join >= 0) {
            int *inner = st_alloc(f->c, (size_t)(no + 1) * sizeof(*inner)), ni = 0;
            if (join == hi) {
                if (no)
                    memcpy(inner, outs, (size_t)no * sizeof(*inner));
                ni = no;
            }
            if (!inside(inner, ni, other.target))
                inner[ni++] = other.target;
            if (!run(f, i + 1, last, -1, depth + 1, inner, ni))
                return 0;
            f->consumed[last] = 1;
            st_line(f->c, &f->before[t], "    } else {");
            if (!run(f, t, join, -1, depth + 1, inner, ni))
                return 0;
            st_line(f->c, &f->before[join], "    }");
            i = join;
        } else {
            if (!run(f, i + 1, t, -1, depth + 1, NULL, 0))
                return 0;
            st_line(f->c, &f->before[t], "    }");
            i = t;
        }
    }
    return 1;
}
static char *guard_text(FlowState *f, int k, int limit, int for_statement) {
    StString s = {0};
    for (int j = 0; j < f->ng; j++) {
        Goto g = f->gotos[j];
        if (g.jump < k && (for_statement ? k < g.target : limit <= g.target)) {
            if (s.size)
                st_append(f->c, &s, " || ");
            st_append(f->c, &s, g.flag);
        }
    }
    return st_string_finish(f->c, &s);
}
int st_structure_raw(StContext *c, const StFlow *in, StLines *out) {
    FlowState f = {.c = c, .n = (int)in->count};
    int n = f.n;
    if (in->count > 2147483646)
        return 0;
    f.b = st_alloc(c, (size_t)(n + 1) * sizeof(*f.b));
    for (size_t j = 0; j < in->branch_count; j++) {
        StBranch b = in->branches[j];
        if (b.at < 0 || b.at >= n || b.target < 0)
            return 0;
        f.b[b.at] = (Branch){1, b.target, b.condition};
    }
    Branch *snapshot = st_alloc(c, (size_t)(n + 1) * sizeof(*snapshot));
    memcpy(snapshot, f.b, (size_t)(n + 1) * sizeof(*snapshot));
    /* flow.py:125 iterates a sorted snapshot while reading the live next branch. */
    for (int k = 0; k < n; k++) {
        Branch old = snapshot[k], next = f.b[k + 1];
        if (old.present && old.cond && old.target == k + 2 && next.present && !next.cond && next.target <= k) {
            f.b[k + 1].cond = st_fmt(c, "!(%s)", old.cond);
            f.b[k].present = 0;
        }
    }
    f.loop_end = st_alloc(c, (size_t)(n + 1) * sizeof(int));
    for (int k = 0; k <= n; k++)
        f.loop_end[k] = -1;
    f.targets = st_alloc(c, (size_t)n + 1);
    f.consumed = st_alloc(c, (size_t)n + 1);
    f.dead = st_alloc(c, (size_t)n + 1);
    f.opened = st_alloc(c, (size_t)n + 1);
    f.before = st_alloc(c, (size_t)(n + 1) * sizeof(*f.before));
    f.sets = st_alloc(c, (size_t)(n + 1) * sizeof(*f.sets));
    f.gotos = st_alloc(c, (size_t)(n + 1) * sizeof(*f.gotos));
    for (int k = 0; k < n; k++)
        if (f.b[k].present) {
            int t = f.b[k].target;
            if (t <= n)
                f.targets[t] = 1;
            if (t <= k && f.loop_end[t] < k)
                f.loop_end[t] = k;
        }
    if (!run(&f, 0, n, -1, 0, NULL, 0))
        return 0;
    for (int k = 0; k < n; k++)
        if (f.b[k].present && !f.consumed[k])
            return 0;
    size_t nevents = 0;
    for (int k = 0; k <= n; k++)
        nevents += f.before[k].n;
    int *ends = st_alloc(c, nevents * sizeof(int)), *stack = st_alloc(c, nevents * sizeof(int));
    size_t event = 0, ns = 0;
    for (int k = 0; k <= n; k++)
        for (size_t j = 0; j < f.before[k].n; j++, event++) {
            const char *s = f.before[k].v[j];
            ends[event] = n + 1;
            if (!strncmp(s, "    if (", 8) || !strcmp(s, "    do {"))
                stack[ns++] = (int)event;
            else if (!strcmp(s, "    }") || !strncmp(s, "    } while", 11)) {
                if (!ns)
                    return 0;
                ends[stack[--ns]] = k;
            }
        }
    for (int j = 0; j < f.ng; j++)
        st_line(c, out, st_fmt(c, "    bool %s = false;", f.gotos[j].flag));
    event = 0;
    for (int k = 0; k < n; k++) {
        for (size_t j = 0; j < f.before[k].n; j++, event++) {
            const char *s = f.before[k].v[j];
            char *guard = guard_text(&f, k, ends[event], 0);
            size_t len = strlen(s);
            if (*guard && !strncmp(s, "    if (!(", 10) && len >= 4 && !strcmp(s + len - 4, ")) {"))
                s = st_fmt(c, "    if (!(%s || (%s))) {", guard, st_nstr(c, s + 10, len - 14));
            st_line(c, out, s);
            if (!strcmp(s, "    do {") && f.ng) {
                StString resets = {0};
                st_append(c, &resets, "        ");
                for (int g = 0; g < f.ng; g++)
                    st_append(c, &resets, st_fmt(c, "%s%s = false;", g ? " " : "", f.gotos[g].flag));
                st_line(c, out, st_string_finish(c, &resets));
            }
        }
        const char *stmt = f.sets[k] ? f.sets[k] : (!f.dead[k] && !f.consumed[k] ? in->statements[k] : "");
        if (*stmt) {
            char *guard = guard_text(&f, k, 0, 1);
            st_line(c, out,
                    *guard ? st_fmt(c, "        if (!(%s)) { %s }", guard, stmt) : st_fmt(c, "        %s", stmt));
        }
    }
    for (size_t j = 0; j < f.before[n].n; j++)
        st_line(c, out, f.before[n].v[j]);
    return 1;
}
static int duplicate(StContext *c, const StFlow *in, int joins, int falls, StFlow *out) {
    int n = (int)in->count;
    Branch *b = st_alloc(c, (size_t)(n + 1) * sizeof(*b));
    int *targets = st_alloc(c, (size_t)(n + 1) * sizeof(int));
    for (size_t j = 0; j < in->branch_count; j++) {
        StBranch x = in->branches[j];
        if (x.at < 0 || x.at >= n || x.target < 0)
            return 0;
        b[x.at] = (Branch){1, x.target, x.condition};
        if (x.target <= n)
            targets[x.target] = 1;
    }
    int *tails = st_alloc(c, (size_t)n * 3 * sizeof(int));
    for (int j = 0; j < n * 3; j++)
        tails[j] = -1;
    int nt = 0;
    for (size_t j = 0; j < in->branch_count; j++) {
        StBranch br = in->branches[j];
        int k = br.at, t = br.target;
        if (t <= k + 1 || t >= n || (joins && b[t - 1].present && !b[t - 1].cond))
            continue;
        int u = t, most = falls ? 32 : 16;
        while (u < n && !b[u].present && !(falls && u > t && targets[u]) && u - t <= most)
            u++;
        int dest = -1;
        if (b[u].present && !b[u].cond && b[u].target > u && u > t && u - t <= 16)
            dest = b[u].target;
        else if (falls && targets[u] && u > t && u - t <= most)
            dest = u;
        if (dest >= 0) {
            tails[3 * k] = t;
            tails[3 * k + 1] = u;
            tails[3 * k + 2] = dest;
            nt++;
        }
    }
    if (!nt)
        return 0;
    int *pos = st_alloc(c, (size_t)(n + 1) * sizeof(int));
    StLines stmts = {0};
    StBranch *jumps = st_alloc(c, (size_t)nt * sizeof(*jumps));
    int nj = 0;
    for (int k = 0; k < n; k++) {
        pos[k] = (int)stmts.n;
        st_line(c, &stmts, in->statements[k]);
        if (tails[3 * k] >= 0) {
            for (int j = tails[3 * k]; j < tails[3 * k + 1]; j++)
                st_line(c, &stmts, in->statements[j]);
            jumps[nj++] = (StBranch){(int)stmts.n, tails[3 * k + 2], NULL};
            st_line(c, &stmts, "");
        }
    }
    pos[n] = (int)stmts.n;
    out->statements = (const char **)stmts.v;
    out->count = stmts.n;
    out->branches = st_alloc(c, (in->branch_count + (size_t)nt) * sizeof(*out->branches));
    for (size_t j = 0; j < in->branch_count; j++) {
        StBranch br = in->branches[j];
        int k = br.at;
        if (tails[3 * k] >= 0) {
            if (br.condition)
                out->branches[out->branch_count++] = (StBranch){pos[k], pos[k + 1], st_fmt(c, "!(%s)", br.condition)};
        } else
            out->branches[out->branch_count++] =
                (StBranch){pos[k], br.target <= n ? pos[br.target] : pos[n], br.condition};
    }
    for (int j = 0; j < nj; j++)
        out->branches[out->branch_count++] =
            (StBranch){jumps[j].at, jumps[j].target <= n ? pos[jumps[j].target] : pos[n], NULL};
    return 1;
}
int st_structure(StContext *c, const StFlow *in, StLines *out) {
    StLines lines = {0};
    if (st_structure_raw(c, in, &lines) && st_flow_same(c, in, &lines)) {
        *out = lines;
        return 1;
    }
    for (int pass = 0; pass < 3; pass++) {
        StFlow copy = {0};
        if (duplicate(c, in, pass == 0, pass == 2, &copy)) {
            lines = (StLines){0};
            if (st_structure_raw(c, &copy, &lines)) {
                /* The simulator names the original branch and instruction before any tail copy. */
                /* Marker copies are built separately below: textual statements are not stable identities. */
                extern int st_flow_copy_same(StContext *, const StFlow *, int, int);
                if (st_flow_copy_same(c, in, pass == 0, pass == 2)) {
                    *out = lines;
                    return 1;
                }
            }
        }
    }
    return 0;
}
/* Used by the simulation stage to carry marker identities through exactly the same duplication. */
int st_flow_duplicate_markers(StContext *c, const StFlow *in, int joins, int falls, StFlow *out) {
    return duplicate(c, in, joins, falls, out);
}
