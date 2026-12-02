// C port of recomp/loops.py. Its MEMORY regex is a scanner here (memory_text); register sets are bit masks with SP as
// bit 31, as in regs.c. Register values of the must-forward analysis: (r, off, w), 'C' or 'X' (V_TUPLE, V_C, V_X).
#include "loops.h"
#include "strbuf.h"

#include <stdlib.h>
#include <string.h>

#define M64 0xFFFFFFFFFFFFFFFFull

static int bits(uint32_t w, int lo, int n) { return (int)((w >> lo) & ((1u << n) - 1)); }
static int64_t sext(uint64_t v, int n) { return (v >> (n - 1)) & 1 ? (int64_t)(v - (1ull << n)) : (int64_t)v; }
static int gpr(int r) { return r == 31 ? -1 : r; }

static LoopOp mk(int kind) {
    LoopOp o;
    memset(&o, 0, sizeof o);
    o.kind = kind, o.rd = o.rn = o.rm = -1, o.w = 64;
    return o;
}

LoopOp loops_other(void) { return mk(OP_OTHER); }

static void ldst(uint32_t w, uint64_t pc, LoopOp *o) {
    int V = bits(w, 26, 1), rn = bits(w, 5, 5), rt = bits(w, 0, 5);
    if (bits(w, 24, 6) == 0x08) {
        *o = mk(OP_MEM);
        return;
    }
    if (bits(w, 27, 3) == 3 && bits(w, 24, 2) == 0) {   // LDR (literal)
        int opc = bits(w, 30, 2);
        if (!V && opc == 3) {
            *o = mk(OP_NONE);
            return;
        }
        static const int vs[3] = {4, 8, 16}, gs[4] = {4, 8, 4, 0};
        *o = mk(OP_LOAD);
        o->sizes[0] = V ? vs[opc] : gs[opc], o->nsizes = 1;
        if (!V && gpr(rt) >= 0) o->dests[o->ndests++] = rt;
        o->has_lit = 1, o->lit = pc + (uint64_t)(sext((uint64_t)bits(w, 5, 19), 19) * 4);
        return;
    }
    if (bits(w, 27, 3) == 5) {   // pairs
        int opc = bits(w, 30, 2), mode = bits(w, 23, 2), L = bits(w, 22, 1), size;
        if (V) {
            if (opc == 3) {
                *o = mk(OP_MEM);
                return;
            }
            size = 4 << opc;
        } else {
            if (opc == 3 || (opc == 1 && !L)) {
                *o = mk(OP_MEM);
                return;
            }
            size = opc == 2 ? 8 : 4;
        }
        uint64_t off = (uint64_t)(sext((uint64_t)bits(w, 15, 7), 7) * size);
        *o = mk(L ? OP_LOAD : OP_STORE);
        o->rn = rn, o->imm = off, o->sizes[0] = o->sizes[1] = size, o->nsizes = 2;
        if (!V && L) {
            if (gpr(rt) >= 0) o->dests[o->ndests++] = rt;
            if (gpr(bits(w, 10, 5)) >= 0) o->dests[o->ndests++] = bits(w, 10, 5);
        }
        if (mode == 1 || mode == 3) o->has_wb = 1, o->wb = off;
        o->pre = mode != 1;
        return;
    }
    if (bits(w, 27, 3) == 7) {   // single register
        int size = bits(w, 30, 2), opc = bits(w, 22, 2), nbytes, load;
        if (V) {
            nbytes = ((opc & 2) && size == 0) ? 16 : 1 << size;
            load = opc & 1;
            if ((opc & 2) && size != 0) {
                *o = mk(OP_MEM);
                return;
            }
        } else {
            if (size == 3 && opc >= 2) {
                *o = mk(OP_NONE);
                return;
            }
            if (size == 2 && opc == 3) {
                *o = mk(OP_MEM);
                return;
            }
            nbytes = 1 << size, load = opc != 0;
        }
        int kind = load ? OP_LOAD : OP_STORE;
        LoopOp t = mk(kind);
        t.rn = rn, t.sizes[0] = nbytes, t.nsizes = 1;
        if (!V && load && gpr(rt) >= 0) t.dests[t.ndests++] = rt;
        if (bits(w, 24, 2) == 1) {
            t.imm = (uint64_t)bits(w, 10, 12) << (nbytes == 16 ? 4 : size), t.pre = 1;
            *o = t;
            return;
        }
        if (bits(w, 24, 2) != 0) {
            *o = mk(OP_MEM);
            return;
        }
        int mode = bits(w, 10, 2);
        if (bits(w, 21, 1)) {
            int opt = bits(w, 13, 3);
            if (mode != 2 || !(opt == 2 || opt == 3 || opt == 6 || opt == 7)) {
                *o = mk(OP_MEM);
                return;
            }
            t.rm = bits(w, 16, 5), t.pre = 1;
            *o = t;
            return;
        }
        uint64_t imm9 = (uint64_t)sext((uint64_t)bits(w, 12, 9), 9);
        t.imm = imm9;
        if (mode == 0 || mode == 2) {
            t.pre = 1;
        } else {
            t.has_wb = 1, t.wb = imm9, t.pre = mode == 3;
        }
        *o = t;
        return;
    }
    if (bits(w, 31, 1) == 0 && (bits(w, 24, 6) == 0x0C || bits(w, 24, 6) == 0x0D) && V) {   // SIMD structures
        if (bits(w, 23, 1)) {
            *o = mk(OP_MEM);
            return;
        }
        *o = mk(bits(w, 22, 1) ? OP_LOAD : OP_STORE);
        o->rn = rn, o->sizes[0] = 64, o->nsizes = 1, o->pre = 1;
        return;
    }
    *o = mk(OP_MEM);
}

void loops_decode(uint32_t w, uint64_t pc, LoopOp *o) {
    if ((w & 0x1F800000) == 0x11000000) {
        int sf = bits(w, 31, 1), op = bits(w, 30, 1), S = bits(w, 29, 1);
        uint64_t imm = (uint64_t)bits(w, 10, 12) << (bits(w, 22, 1) ? 12 : 0);
        int rd = bits(w, 0, 5);
        if (S && rd == 31) rd = -1;
        *o = mk(OP_ADD);
        o->rd = rd, o->rn = bits(w, 5, 5), o->imm = op ? (uint64_t)(-(int64_t)imm) : imm, o->w = sf ? 64 : 32;
        return;
    }
    if ((w & 0x7F20FC00) == 0x2A000000 && bits(w, 5, 5) == 31) {
        *o = mk(OP_MOV);
        o->rd = gpr(bits(w, 0, 5)), o->rm = gpr(bits(w, 16, 5)), o->w = bits(w, 31, 1) ? 64 : 32;
        return;
    }
    if ((w & 0x9F200000) == 0x8B000000 && bits(w, 22, 2) != 3) {
        *o = mk(OP_ADDREG);
        o->rd = gpr(bits(w, 0, 5)), o->rn = gpr(bits(w, 5, 5)), o->rm = gpr(bits(w, 16, 5));
        return;
    }
    if (bits(w, 25, 1) != 0 || bits(w, 27, 1) != 1) {
        *o = mk(OP_OTHER);
        return;
    }
    ldst(w, pc, o);
}

static uint32_t op_writes(const LoopOp *o) {
    uint32_t m = 0;
    for (int i = 0; i < o->ndests; i++) m |= 1u << o->dests[i];
    if (o->has_wb) m |= 1u << o->rn;
    if ((o->kind == OP_ADD || o->kind == OP_MOV || o->kind == OP_ADDREG) && o->rd >= 0) m |= 1u << o->rd;
    return m;
}

// regs.written(text) (regs.c's scanner, repeated here to keep the files independent)
static uint32_t written(const char *text) {
    uint32_t m = 0;
    for (const char *p = strstr(text, "c->"); p; p = strstr(p + 1, "c->")) {
        const char *q = p + 3;
        int r;
        if (q[0] == 'x' && q[1] == '[' && q[2] >= '0' && q[2] <= '9') {
            int v = 0;
            q += 2;
            while (*q >= '0' && *q <= '9') v = v * 10 + (*q++ - '0');
            if (*q != ']') continue;
            q++;
            r = v;
        } else if (q[0] == 's' && q[1] == 'p') {
            q += 2;
            r = 31;
        } else {
            continue;
        }
        while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r' || *q == '\f' || *q == '\v') q++;
        if (q[0] == '=' && q[1] != '=' && r < 32) m |= 1u << r;
    }
    return m;
}

// loops.MEMORY.search(text)
static int memory_text(const char *t) {
    if (strstr(t, "RT_GUEST_") || strstr(t, "__atomic")) return 1;
    for (const char *p = t; *p; p++) {
        if (p > t && is_word(p[-1])) continue;   // every remaining alternative starts at \b
        if ((!strncmp(p, "LD", 2) || !strncmp(p, "ST", 2))) {
            const char *q = p + 2;
            static const char *const sz[] = {"8(", "16(", "32(", "64(", "128("};
            for (int i = 0; i < 5; i++)
                if (!strncmp(q, sz[i], strlen(sz[i]))) return 1;
        }
        if ((!strncmp(p, "ld", 2) || !strncmp(p, "st", 2)) && (p[2] == 'a' || p[2] == 'x')) return 1;
        if (!strncmp(p, "stl", 3) && p[3] >= '0' && p[3] <= '9') return 1;
        if (!strncmp(p, "lda", 3) && p[3] >= '0' && p[3] <= '9') return 1;
        if (!strncmp(p, "atomic_", 7)) return 1;
        if (!strncmp(p, "mem", 3)) {
            const char *q = p + 3;
            static const char *const fn[] = {"set", "cpy", "move"};
            for (int i = 0; i < 3; i++) {
                size_t l = strlen(fn[i]);
                if (!strncmp(q, fn[i], l) && !is_word(q[l])) return 1;
            }
        }
        if (!strncmp(p, "rt_", 3)) return 1;
    }
    return 0;
}

void graph_predecessors(const Graph *succ, Graph *preds) {
    int n = succ->n;
    preds->n = n;
    preds->off = calloc((size_t)n + 1, sizeof *preds->off);
    int total = succ->off[n];
    preds->idx = malloc(sizeof *preds->idx * (size_t)(total ? total : 1));
    int *cnt = calloc((size_t)n + 1, sizeof *cnt);
    for (int i = 0; i < n; i++)
        for (int k = succ->off[i]; k < succ->off[i + 1]; k++) cnt[succ->idx[k]]++;
    for (int i = 0; i < n; i++) preds->off[i + 1] = preds->off[i] + cnt[i];
    memset(cnt, 0, sizeof *cnt * (size_t)n);
    for (int i = 0; i < n; i++)   // in i order, as loops.predecessors appends
        for (int k = succ->off[i]; k < succ->off[i + 1]; k++) {
            int t = succ->idx[k];
            preds->idx[preds->off[t] + cnt[t]++] = i;
        }
    free(cnt);
}

enum { V_X, V_C, V_TUPLE };
typedef struct {
    int t, r, w;
    uint64_t off;
} Val;

static int val_eq(Val a, Val b) {
    if (a.t != b.t) return 0;
    return a.t != V_TUPLE || (a.r == b.r && a.off == b.off && a.w == b.w);
}

static Val form_add(Val v, uint64_t imm, int width) {
    if (v.t == V_C) return v;
    if (v.t == V_TUPLE) {
        if (width == 64) return v.w == 64 ? (Val){V_TUPLE, v.r, 64, v.off + imm} : (Val){V_X, 0, 0, 0};
        return (Val){V_TUPLE, v.r, 32, (v.off + imm) & 0xFFFFFFFFull};
    }
    return (Val){V_X, 0, 0, 0};
}

static const Val VX = {V_X, 0, 0, 0}, VC = {V_C, 0, 0, 0};

typedef struct {
    int i, rn, rm, has_index;
    Val base, index;
} Check;

int loops_needs_barrier(const LoopOp *ops, char *const *texts, const Graph *succ, const Graph *preds, int head,
                        int edge, const char *blocked, const char *opaque, uint64_t text_lo, uint64_t text_hi) {
    if (blocked[head] || blocked[edge]) return 0;
    int n = succ->n;
    char *back = calloc((size_t)n, 1), *body = calloc((size_t)n, 1);
    int *work = malloc(sizeof *work * (size_t)(n + 1)), nw = 0, result = -1;
    back[edge] = 1, work[nw++] = edge;
    while (nw) {
        int i = work[--nw];
        if (i == head) continue;
        for (int k = preds->off[i]; k < preds->off[i + 1]; k++) {
            int p = preds->idx[k];
            if (!back[p] && !blocked[p]) back[p] = 1, work[nw++] = p;
        }
    }
    if (!back[head]) {
        result = 0;
        goto done;
    }
    body[head] = 1, work[nw++] = head;
    while (nw) {
        int i = work[--nw];
        for (int k = succ->off[i]; k < succ->off[i + 1]; k++) {
            int s = succ->idx[k];
            if (back[s] && !body[s] && s != head) body[s] = 1, work[nw++] = s;
        }
    }
    if (!body[edge]) {
        result = 0;
        goto done;
    }
    uint32_t wr = 0;
    int widest = 0;
    for (int i = 0; i < n; i++) {
        if (!body[i]) continue;
        const LoopOp *op = &ops[i];
        if (opaque[i] || op->kind == OP_MEM) {
            result = 1;
            goto done;
        }
        if (op->kind == OP_OTHER) {
            if (memory_text(texts[i])) {
                result = 1;
                goto done;
            }
            wr |= written(texts[i]);
            continue;
        }
        if (written(texts[i]) != op_writes(op)) {
            result = 1;
            goto done;
        }
        wr |= op_writes(op);
        if (op->kind == OP_STORE)
            for (int s = 0; s < op->nsizes; s++)
                if (op->sizes[s] > widest) widest = op->sizes[s];
    }
    {
        Val **state = calloc((size_t)n, sizeof *state);
        Check *checks = NULL;
        int nchecks = 0, capchecks = 0, changed = 1, rounds = 0;
        state[head] = malloc(sizeof(Val) * 32);
        for (int r = 0; r < 32; r++) state[head][r] = (Val){V_TUPLE, r, 64, 0};
        Val s[32];
        while (changed) {
            changed = 0;
            if (++rounds > 50) {
                result = 1;
                break;
            }
            nchecks = 0;
            for (int i = 0; i < n; i++) {
                if (!body[i] || !state[i]) continue;
                memcpy(s, state[i], sizeof s);
                const LoopOp *op = &ops[i];
                switch (op->kind) {
                case OP_ADD:
                    if (op->rd >= 0) s[op->rd] = form_add(s[op->rn], op->imm, op->w);
                    break;
                case OP_MOV:
                    if (op->rd >= 0) s[op->rd] = op->rm < 0 ? VX : form_add(s[op->rm], 0, op->w);
                    break;
                case OP_ADDREG:
                    if (op->rd >= 0) {
                        Val a = op->rn >= 0 ? s[op->rn] : VX, b = op->rm >= 0 ? s[op->rm] : VX;
                        int fa = op->rn < 0 || !(wr >> op->rn & 1), fb = op->rm < 0 || !(wr >> op->rm & 1);
                        s[op->rd] = ((a.t == V_C && fb) || (b.t == V_C && fa)) ? VC : VX;
                    }
                    break;
                case OP_LOAD:
                case OP_STORE:
                    if (op->has_lit) {
                        if (!(text_lo <= op->lit && op->lit < text_hi)) {
                            result = 1;
                            goto analysis_done;
                        }
                    } else {
                        if (nchecks == capchecks) checks = realloc(checks, sizeof *checks * (size_t)(capchecks = capchecks ? capchecks * 2 : 16));
                        checks[nchecks++] = (Check){i, op->rn, op->rm, op->rm >= 0, s[op->rn], op->rm >= 0 ? s[op->rm] : VX};
                        if (op->has_wb) s[op->rn] = form_add(s[op->rn], op->wb, 64);
                    }
                    {
                        int mn = 1 << 30;
                        for (int q = 0; q < op->nsizes; q++)
                            if (op->sizes[q] < mn) mn = op->sizes[q];
                        for (int q = 0; q < op->ndests; q++) s[op->dests[q]] = mn > widest ? VC : VX;
                    }
                    break;
                case OP_OTHER: {
                    uint32_t m = written(texts[i]);
                    for (int r = 0; r < 32; r++)
                        if (m >> r & 1) s[r] = VX;
                    break;
                }
                }
                for (int k = succ->off[i]; k < succ->off[i + 1]; k++) {
                    int t = succ->idx[k];
                    if (!body[t] || t == head) continue;
                    if (!state[t]) {
                        state[t] = malloc(sizeof(Val) * 32);
                        memcpy(state[t], s, sizeof s);
                        changed = 1;
                    } else {
                        for (int r = 0; r < 32; r++) {
                            Val j = val_eq(state[t][r], s[r]) ? state[t][r] : VX;
                            if (!val_eq(j, state[t][r])) state[t][r] = j, changed = 1;
                        }
                    }
                }
            }
        }
        if (result < 0) {
            Val *at = state[edge];
            if (!at) {
                result = 1;
            } else {
                result = 0;
                for (int c = 0; c < nchecks && !result; c++) {
                    Check *k = &checks[c];
                    Val v;
                    int use_base;
                    if (k->rm < 0 || k->rm == 31) use_base = 1;
                    else if (!(wr >> k->rm & 1)) use_base = 1;
                    else if (!(wr >> k->rn & 1)) use_base = 0;
                    else {
                        result = 1;
                        break;
                    }
                    v = use_base ? k->base : k->index;
                    int moves = 0;
                    if (v.t == V_C) moves = 1;
                    else if (v.t == V_TUPLE) {
                        Val e = at[v.r];
                        moves = e.t == V_C || (e.t == V_TUPLE && e.r == v.r && (e.off & 0xFFFFFFFFull) != 0);
                    }
                    if (!moves) result = 1;
                }
            }
        }
    analysis_done:
        for (int i = 0; i < n; i++) free(state[i]);
        free(state), free(checks);
    }
done:
    free(back), free(body), free(work);
    return result;
}
