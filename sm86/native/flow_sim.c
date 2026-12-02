/* Off-GPU flow equivalence, ported from frontend/flow_sim.py.
 * The one-byte BLAKE2b oracle follows RFC 7693; no external crypto library or Python runtime is used.
 * Each simulation owns its occurrence counters, flags, trace and syntax tree.
 */
#include "flow.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static uint64_t rotr(uint64_t x, unsigned n) { return x >> n | x << (64 - n); }
static void mix(uint64_t v[16], int a, int b, int c, int d, uint64_t x, uint64_t y) {
    v[a] += v[b] + x;
    v[d] = rotr(v[d] ^ v[a], 32);
    v[c] += v[d];
    v[b] = rotr(v[b] ^ v[c], 24);
    v[a] += v[b] + y;
    v[d] = rotr(v[d] ^ v[a], 16);
    v[c] += v[d];
    v[b] = rotr(v[b] ^ v[c], 63);
}
unsigned st_oracle(unsigned seed, const char *name, unsigned occurrence) {
    static const uint64_t iv[8] = {UINT64_C(0x6a09e667f3bcc908), UINT64_C(0xbb67ae8584caa73b),
                                   UINT64_C(0x3c6ef372fe94f82b), UINT64_C(0xa54ff53a5f1d36f1),
                                   UINT64_C(0x510e527fade682d1), UINT64_C(0x9b05688c2b3e6c1f),
                                   UINT64_C(0x1f83d9abfb41bd6b), UINT64_C(0x5be0cd19137e2179)};
    static const unsigned char sigma[10][16] = {
        {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15}, {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3},
        {11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4}, {7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8},
        {9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13}, {2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9},
        {12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11}, {13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10},
        {6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5}, {10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0}};
    char text[96];
    int length = snprintf(text, sizeof(text), "%u:%s:%u", seed, name, occurrence);
    /* flow_sim.named generates C<instruction>, and marker EXITs ask X<instruction>. */
    if (length < 0 || (size_t)length >= sizeof(text))
        return 0;
    uint64_t h[8], v[16], m[16] = {0};
    memcpy(h, iv, sizeof(h));
    h[0] ^= UINT64_C(0x01010001);
    for (int j = 0; j < length; j++)
        m[j / 8] |= (uint64_t)(unsigned char)text[j] << ((j % 8) * 8);
    memcpy(v, h, sizeof(h));
    memcpy(v + 8, iv, sizeof(h));
    v[12] ^= (uint64_t)length;
    v[14] = ~v[14];
    for (int r = 0; r < 12; r++) {
        const unsigned char *s = sigma[r % 10];
        mix(v, 0, 4, 8, 12, m[s[0]], m[s[1]]);
        mix(v, 1, 5, 9, 13, m[s[2]], m[s[3]]);
        mix(v, 2, 6, 10, 14, m[s[4]], m[s[5]]);
        mix(v, 3, 7, 11, 15, m[s[6]], m[s[7]]);
        mix(v, 0, 5, 10, 15, m[s[8]], m[s[9]]);
        mix(v, 1, 6, 11, 12, m[s[10]], m[s[11]]);
        mix(v, 2, 7, 8, 13, m[s[12]], m[s[13]]);
        mix(v, 3, 4, 9, 14, m[s[14]], m[s[15]]);
    }
    return (unsigned)(h[0] ^ v[0] ^ v[8]) & 1;
}
typedef struct Node Node;
struct Node {
    int kind;
    const char *cond, *guard, *stmt;
    Node *body, *other, *next;
};
typedef struct {
    StContext *c;
    const StLines *lines;
    size_t pos;
    int valid;
} Parser;
static const char *strip(StContext *c, const char *s) {
    while (isspace((unsigned char)*s))
        s++;
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1]))
        n--;
    return st_nstr(c, s, n);
}
static int starts(const char *s, const char *p) { return !strncmp(s, p, strlen(p)); }
static int ends(const char *s, const char *p) {
    size_t n = strlen(s), m = strlen(p);
    return n >= m && !strcmp(s + n - m, p);
}
static int reset_line(const char *s) {
    const char *p = s;
    if (*p != 'g')
        return 0;
    while (*p) {
        if (*p++ != 'g' || !isdigit((unsigned char)*p))
            return 0;
        while (isdigit((unsigned char)*p))
            p++;
        if (strncmp(p, " = false;", 9))
            return 0;
        p += 9;
        if (*p == ' ')
            p++;
    }
    return 1;
}
static Node *parse_block(Parser *p, int stop) {
    Node *head = NULL, **tail = &head;
    StContext *c = p->c;
    while (p->pos < p->lines->n) {
        const char *s = strip(c, p->lines->v[p->pos]);
        if (stop && starts(s, "}"))
            break;
        p->pos++;
        if (!*s || starts(s, "bool "))
            continue;
        Node *n = st_alloc(c, sizeof(*n));
        *tail = n;
        tail = &n->next;
        if (!strcmp(s, "do {")) {
            n->kind = 3;
            n->body = parse_block(p, 1);
            if (p->pos == p->lines->n) {
                p->valid = 0;
                return head;
            }
            const char *last = strip(c, p->lines->v[p->pos++]);
            const char *end = strstr(last, ") && ++loops < LOOP_CAP);");
            if (!starts(last, "} while ((") || !end) {
                p->valid = 0;
                return head;
            }
            n->cond = st_nstr(c, last + 10, (size_t)(end - (last + 10)));
        } else if (starts(s, "if (!(") && ends(s, ") {")) {
            n->kind = 2;
            size_t len = strlen(s);
            if (len < 10) {
                p->valid = 0;
                return head;
            }
            n->cond = st_nstr(c, s + 6, len - 10);
            n->body = parse_block(p, 1);
            if (p->pos >= p->lines->n) {
                p->valid = 0;
                return head;
            }
            if (!strcmp(strip(c, p->lines->v[p->pos]), "} else {")) {
                p->pos++;
                n->other = parse_block(p, 1);
            }
            if (p->pos >= p->lines->n) {
                p->valid = 0;
                return head;
            }
            p->pos++;
        } else if (reset_line(s)) {
            n->kind = 4;
            n->stmt = s;
        } else {
            if (starts(s, "if (!(")) {
                const char *split = strstr(s, ")) { ");
                if (split && ends(s, " }")) {
                    n->guard = st_nstr(c, s + 6, (size_t)(split - s - 6));
                    s = st_nstr(c, split + 5, strlen(split + 5) - 2);
                }
            }
            const char *q = s;
            if (*q == 'g') {
                q++;
                while (isdigit((unsigned char)*q))
                    q++;
            }
            if (q > s + 1 && !strncmp(q, " = ", 3) && ends(s, ";")) {
                n->kind = 1;
                n->stmt = st_nstr(c, s, (size_t)(q - s));
                n->cond = st_nstr(c, q + 3, strlen(q + 3) - 1);
            } else {
                n->kind = 0;
                n->stmt = s;
            }
        }
    }
    return head;
}
typedef struct {
    StContext *c;
    unsigned seed;
    size_t n;
    unsigned *occ;
    int *trace;
    size_t count;
    unsigned char *flags;
    int done, steps, valid;
} Run;
static Run make_run(StContext *c, size_t n, unsigned seed) {
    Run r = {.c = c, .seed = seed, .n = n, .valid = 1};
    r.occ = st_alloc(c, (2 * n + 2) * sizeof(*r.occ));
    r.trace = st_alloc(c, 20001 * sizeof(*r.trace));
    r.flags = st_alloc(c, n + 1);
    return r;
}
static int ask(Run *r, const char *s) {
    if ((*s != 'C' && *s != 'X') || !isdigit((unsigned char)s[1])) {
        r->valid = 0;
        return 0;
    }
    char *e;
    unsigned long k = strtoul(s + 1, &e, 10);
    if (*e || k > r->n) {
        r->valid = 0;
        return 0;
    }
    size_t index = k + (*s == 'X' ? (r->n + 1) : 0);
    unsigned n = r->occ[index]++;
    return (int)st_oracle(r->seed, s, n);
}
static int balanced(const char *s, size_t n) {
    int d = 0;
    for (size_t j = 0; j < n; j++) {
        d += s[j] == '(';
        d -= s[j] == ')';
        if (d < 0)
            return 0;
    }
    return d == 0;
}
static int top_or(const char *s, size_t n) {
    int d = 0;
    for (size_t j = 0; j + 3 < n; j++) {
        d += s[j] == '(';
        d -= s[j] == ')';
        if (d == 0 && !strncmp(s + j, " || ", 4))
            return (int)j;
    }
    return -1;
}
static int condition(Run *r, const char *input) {
    const char *s = strip(r->c, input);
    size_t n = strlen(s);
    if (!strcmp(s, "true"))
        return 1;
    int at = top_or(s, n);
    if (at >= 0)
        return condition(r, st_nstr(r->c, s, (size_t)at)) || condition(r, s + at + 4);
    if (n >= 2 && s[0] == '(' && s[n - 1] == ')' && top_or(s + 1, n - 2) < 0 && balanced(s + 1, n - 2))
        return condition(r, st_nstr(r->c, s + 1, n - 2));
    if (n >= 3 && starts(s, "!(") && s[n - 1] == ')')
        return !condition(r, st_nstr(r->c, s + 2, n - 3));
    if (s[0] == 'g' && isdigit((unsigned char)s[1])) {
        char *e;
        unsigned long k = strtoul(s + 1, &e, 10);
        if (!*e && k <= r->n)
            return r->flags[k];
    }
    return ask(r, s);
}
static void statement(Run *r, const char *s) {
    if (!*s)
        return;
    char kind = *s;
    char *e;
    long k = strtol(s + 1, &e, 10);
    if ((kind != 'S' && kind != 'R' && kind != 'X') || k < 0) {
        r->valid = 0;
        return;
    }
    r->trace[r->count++] = (int)k;
    if (kind == 'R' || (kind == 'X' && ask(r, st_fmt(r->c, "X%ld", k))))
        r->done = 1;
}
static void execute(Run *r, Node *nodes) {
    for (Node *n = nodes; n; n = n->next) {
        if (r->done || r->steps >= 20000)
            return;
        r->steps++;
        if ((n->kind == 0 || n->kind == 1) && n->guard && condition(r, n->guard))
            continue;
        if (n->kind == 0)
            statement(r, n->stmt);
        else if (n->kind == 1) {
            unsigned long k = strtoul(n->stmt + 1, NULL, 10);
            if (k <= r->n)
                r->flags[k] = (unsigned char)condition(r, n->cond);
            else
                r->valid = 0;
        } else if (n->kind == 2)
            execute(r, condition(r, n->cond) ? n->other : n->body);
        else if (n->kind == 3) {
            do {
                execute(r, n->body);
                if (r->done || r->steps >= 20000 || !condition(r, n->cond))
                    break;
            } while (1);
        } else {
            const char *p = n->stmt;
            while (*p) {
                char *end;
                unsigned long k = strtoul(p + 1, &end, 10);
                if (k <= r->n)
                    r->flags[k] = 0;
                else
                    r->valid = 0;
                p = end + 9;
                if (*p == ' ')
                    p++;
            }
        }
    }
}
static StFlow named(StContext *c, const StFlow *in) {
    StFlow out = *in;
    const char **stmts = st_alloc(c, in->count * sizeof(*stmts));
    out.statements = stmts;
    for (size_t j = 0; j < in->count; j++) {
        const char *s = in->statements[j];
        while (isspace((unsigned char)*s))
            s++;
        stmts[j] = !*s ? "" : st_fmt(c, "%c%zu;", strstr(s, "return;") ? (starts(s, "if (") ? 'X' : 'R') : 'S', j);
    }
    out.branches = st_alloc(c, in->branch_count * sizeof(*out.branches));
    for (size_t j = 0; j < in->branch_count; j++) {
        out.branches[j] = in->branches[j];
        if (out.branches[j].condition)
            out.branches[j].condition = st_fmt(c, "C%d", out.branches[j].at);
    }
    return out;
}
static int compare(StContext *c, const StFlow *mk, const StLines *lines) {
    Parser p = {.c = c, .lines = lines, .valid = 1};
    Node *tree = parse_block(&p, 0);
    if (!p.valid)
        return 0;
    const StBranch **branches = st_alloc(c, (mk->count + 1) * sizeof(*branches));
    for (size_t j = 0; j < mk->branch_count; j++)
        branches[mk->branches[j].at] = &mk->branches[j];
    for (unsigned seed = 0; seed < 4; seed++) {
        Run a = make_run(c, mk->count, seed), b = make_run(c, mk->count, seed);
        int pc = 0;
        while (pc >= 0 && (size_t)pc < mk->count && !a.done && a.steps < 20000) {
            a.steps++;
            const StBranch *br = branches[pc];
            if (br) {
                pc = !br->condition || ask(&a, br->condition) ? br->target : pc + 1;
                continue;
            }
            if (*mk->statements[pc])
                statement(&a, mk->statements[pc]);
            pc++;
        }
        execute(&b, tree);
        if (!a.valid || !b.valid || a.count != b.count || memcmp(a.trace, b.trace, a.count * sizeof(int)))
            return 0;
    }
    return 1;
}
int st_flow_same(StContext *c, const StFlow *in, const StLines *unused) {
    (void)unused;
    /* flow_sim.py's temporary graphs and traces die at this call's return, not at program end. */
    StMark mark = st_mark(c);
    StFlow mk = named(c, in);
    StLines lines = {0};
    int same = st_structure_raw(c, &mk, &lines) && compare(c, &mk, &lines);
    st_restore(c, mark);
    return same;
}
extern int st_flow_duplicate_markers(StContext *, const StFlow *, int, int, StFlow *);
int st_flow_copy_same(StContext *c, const StFlow *in, int joins, int falls) {
    StMark mark = st_mark(c);
    StFlow mk = named(c, in), copy = {0};
    StLines lines = {0};
    int same = st_flow_duplicate_markers(c, &mk, joins, falls, &copy) && st_structure_raw(c, &copy, &lines) &&
               compare(c, &mk, &lines);
    st_restore(c, mark);
    return same;
}
