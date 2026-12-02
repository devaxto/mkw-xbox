/* glsl/subroutines.py and core.inline_single_call. Instruction identity is the original pc. */
#include "builder.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
int st_pc_index(const StProgram *p, int64_t pc) {
    for (size_t k = 0; k < p->count; k++)
        if ((int64_t)p->insns[k].pc == pc)
            return (int)k;
    return -1;
}
static int plain(const StInsn *i) {
    return st_vd(i, "Pg", 7) == 7 && !st_vd(i, "Pg@not", 0) && st_vd(i, "UPg", 7) == 7 && !st_vd(i, "UPg@not", 0);
}
void st_inline_single(StContext *c, StProgram *p) {
    int call = -1, ret = -1, nc = 0, nr = 0;
    for (size_t k = 0; k < p->count; k++) {
        if (EQ(p->insns[k].op, "CALL")) {
            call = (int)k;
            nc++;
        }
        if (EQ(p->insns[k].op, "RET")) {
            ret = (int)k;
            nr++;
        }
    }
    if (nc != 1 || nr != 1)
        return;
    StInsn ca = p->insns[call], re = p->insns[ret];
    if (st_vd(&ca, "Pg", 7) != 7 || st_vd(&ca, "Pg@not", 0) || st_vd(&re, "Pg", 7) != 7 || st_vd(&re, "Pg@not", 0))
        return;
    int t = st_pc_index(p, (int64_t)ca.pc + 16 + 4 * st_sv(c, &ca, "Sa"));
    if (t < 0 || !((call < t && t <= ret) || ret < call))
        return;
    if ((t <= call && call <= ret) || t == 0 || (!EQ(p->insns[t - 1].op, "EXIT") && !EQ(p->insns[t - 1].op, "BRA")) ||
        st_vd(&p->insns[t - 1], "Pg", 7) != 7)
        return;
    int64_t lo = (int64_t)p->insns[t].pc, hi = (int64_t)re.pc;
    for (size_t k = 0; k < p->count; k++) {
        StInsn *i = &p->insns[k];
        if (((int)k >= t && (int)k < ret) || (!EQ(i->op, "BRA") && !EQ(i->op, "CALL")))
            continue;
        int64_t dest = (int64_t)i->pc + 16 + 4 * st_sv(c, i, EQ(i->op, "BRA") ? "sImm" : "Sa");
        if (dest >= lo && dest <= hi && (int)k != call)
            return;
    }
    for (int k = t; k < ret; k++) {
        StInsn *i = &p->insns[k];
        if (EQ(i->op, "BRA")) {
            int64_t dest = (int64_t)i->pc + 16 + 4 * st_sv(c, i, "sImm");
            if (dest < lo || dest > hi)
                return;
        }
    }
    StInsn *rest = st_alloc(c, p->count * sizeof(*rest));
    size_t n = 0, at = 0;
    for (size_t k = 0; k < p->count; k++) {
        if (((int)k >= t && (int)k < ret) || (int)k == call || (int)k == ret)
            continue;
        if (k == (size_t)call + 1)
            at = n;
        rest[n++] = p->insns[k];
    }
    if ((size_t)call + 1 >= p->count)
        at = n;
    StInsn *out = st_alloc(c, p->count * sizeof(*out));
    size_t o = 0;
    for (size_t k = 0; k < at; k++)
        out[o++] = rest[k];
    for (int k = t; k < ret; k++)
        out[o++] = p->insns[k];
    for (size_t k = at; k < n; k++)
        out[o++] = rest[k];
    p->insns = out;
    p->count = o;
}
static int stop(const char *op) {
    return EQ(op, "BRX") || EQ(op, "BRXU") || EQ(op, "CALL") || EQ(op, "RET") || EQ(op, "EXIT") || EQ(op, "BSSY") ||
           EQ(op, "BSYNC") || EQ(op, "BREAK") || EQ(op, "WARPSYNC") || EQ(op, "BPT") || EQ(op, "KILL");
}
StCalls st_calls(StBuilder *b) {
    StCalls out = {0};
    int nc = 0, nr = 0;
    const StProgram *p = b->p;
    for (size_t k = 0; k < p->count; k++) {
        nc += EQ(p->insns[k].op, "CALL");
        nr += EQ(p->insns[k].op, "RET");
    }
    if (!nc || !nr)
        return out;
    out.v = st_alloc(b->c, (size_t)nc * sizeof(*out.v));
    for (size_t k = 0; k < p->count; k++) {
        const StInsn *i = &p->insns[k];
        if (!EQ(i->op, "CALL"))
            continue;
        int t = st_pc_index(p, (int64_t)i->pc + 16 + 4 * st_sv(b->c, i, "Sa"));
        if (t <= 0 || k == 0 || !plain(i))
            return (StCalls){0};
        const StInsn *before = &p->insns[t - 1];
        if ((!EQ(before->op, "EXIT") && !EQ(before->op, "BRA") && !EQ(before->op, "RET")) || !plain(before))
            return (StCalls){0};
        int r = t;
        while ((size_t)r < p->count && !stop(p->insns[r].op))
            r++;
        if ((size_t)r == p->count || !EQ(p->insns[r].op, "RET") || !plain(&p->insns[r]) ||
            !EQ(st_sym(b->c, &p->insns[r], "addr"), "REL"))
            return (StCalls){0};
        for (int j = t; j < r; j++)
            if (EQ(p->insns[j].op, "BRA")) {
                int dest = st_pc_index(p, (int64_t)p->insns[j].pc + 16 + 4 * st_sv(b->c, &p->insns[j], "sImm"));
                if (dest <= j || dest > r)
                    return (StCalls){0};
            }
        if (!EQ(p->insns[k - 1].cls, "mov__RI") || !plain(&p->insns[k - 1]))
            return (StCalls){0};
        out.v[out.n++] = (StCall){(int)k, t, r};
    }
    for (size_t k = 0; k < p->count; k++) {
        const StInsn *i = &p->insns[k];
        if (EQ(i->op, "RET")) {
            int found = 0;
            for (size_t j = 0; j < out.n; j++)
                if (out.v[j].ret == (int)k)
                    found = 1;
            if (!found)
                return (StCalls){0};
        }
        if (EQ(i->op, "BRA")) {
            int in = 0;
            for (size_t j = 0; j < out.n; j++)
                if (out.v[j].start <= (int)k && (int)k <= out.v[j].ret)
                    in = 1;
            if (!in) {
                int dest = st_pc_index(p, (int64_t)i->pc + 16 + 4 * st_sv(b->c, i, "sImm"));
                for (size_t j = 0; j < out.n; j++)
                    if (out.v[j].start <= dest && dest <= out.v[j].ret)
                        return (StCalls){0};
            }
        }
    }
    return out;
}
static int writes(const char *s, int r) {
    char name[40];
    snprintf(name, sizeof(name), "r%d = ", r);
    size_t len = strlen(name);
    for (const char *p = s; (p = strstr(p, name)); p++)
        if (p == s || !(isalnum((unsigned char)p[-1]) || p[-1] == '_'))
            return 1;
    (void)len;
    return 0;
}
int st_returns(StBuilder *b, const StLines *stmts, StCalls calls) {
    const StProgram *p = b->p;
    for (size_t j = 0; j < calls.n; j++) {
        StCall c = calls.v[j];
        const StInsn *ret = &p->insns[c.ret], *call = &p->insns[c.at], *back = &p->insns[c.at - 1];
        int join = c.start;
        for (int k = c.start; k < c.ret; k++)
            if (EQ(p->insns[k].op, "BRA")) {
                int dest = st_pc_index(p, (int64_t)p->insns[k].pc + 16 + 4 * st_sv(b->c, &p->insns[k], "sImm"));
                if (dest > join)
                    join = dest;
            }
        int reg = (int)st_v(b->c, ret, "Ra"), last = -1;
        for (int k = c.ret - 1; k >= c.start; k--)
            if (writes(stmts->v[k], reg)) {
                last = k;
                break;
            }
        if (last >= 0) {
            const StInsn *mov = &p->insns[last];
            if (!EQ(mov->cls, "mov__RR") || !plain(mov) || join > last)
                return 0;
            for (int k = last; k < c.ret; k++)
                if (EQ(p->insns[k].op, "BRA"))
                    return 0;
            reg = (int)st_v(b->c, mov, "Rb");
            for (int k = c.start; k < last; k++)
                if (writes(stmts->v[k], reg))
                    return 0;
        }
        uint32_t offset = (uint32_t)((int64_t)ret->pc + 16 + 4 * st_sv(b->c, ret, "Ra_offset"));
        if (st_v(b->c, back, "Rd") != reg || (uint32_t)(st_v(b->c, back, "Sb") + offset) != call->pc + 16)
            return 0;
    }
    return 1;
}
void st_splice(StBuilder *b, StFlow *f, StCalls calls) {
    size_t n = f->count;
    unsigned char *dead = st_alloc(b->c, n), *iscall = st_alloc(b->c, n);
    for (size_t j = 0; j < calls.n; j++) {
        iscall[calls.v[j].at] = 1;
        for (int k = calls.v[j].start; k <= calls.v[j].ret; k++)
            dead[k] = 1;
    }
    int *pos = st_alloc(b->c, (n + 1) * sizeof(int)), *copies = st_alloc(b->c, calls.n * sizeof(int));
    StLines s2 = {0};
    for (size_t k = 0; k < n; k++) {
        pos[k] = (int)s2.n;
        st_line(b->c, &s2, dead[k] || iscall[k] ? "" : f->statements[k]);
        for (size_t j = 0; j < calls.n; j++)
            if (calls.v[j].at == (int)k) {
                copies[j] = (int)s2.n;
                for (int x = calls.v[j].start; x < calls.v[j].ret; x++)
                    st_line(b->c, &s2, f->statements[x]);
            }
    }
    pos[n] = (int)s2.n;
    size_t capacity = f->branch_count;
    for (size_t j = 0; j < calls.n; j++)
        capacity += (size_t)(calls.v[j].ret - calls.v[j].start);
    StBranch *branches = st_alloc(b->c, capacity * sizeof(*branches));
    size_t nb = 0;
    for (size_t j = 0; j < f->branch_count; j++) {
        StBranch x = f->branches[j];
        if (!dead[x.at])
            branches[nb++] =
                (StBranch){pos[x.at], x.target >= 0 && (size_t)x.target <= n ? pos[x.target] : pos[n], x.condition};
    }
    for (size_t j = 0; j < calls.n; j++) {
        StCall ca = calls.v[j];
        for (int k = ca.start; k < ca.ret; k++)
            for (size_t z = 0; z < f->branch_count; z++)
                if (f->branches[z].at == k) {
                    StBranch x = f->branches[z];
                    branches[nb++] =
                        (StBranch){copies[j] + k - ca.start,
                                   x.target < ca.ret ? copies[j] + x.target - ca.start : pos[ca.at + 1], x.condition};
                }
    }
    f->statements = (const char **)s2.v;
    f->count = s2.n;
    f->branches = branches;
    f->branch_count = nb;
}
