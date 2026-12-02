/* first_store.py and int_hints.py. Match their fixed GLSL patterns directly: no regex/runtime dependency. */
#include "builder.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
static const char *trimmed(StBuilder *b, const char *s) {
    while (isspace((unsigned char)*s))
        s++;
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1]))
        n--;
    return st_nstr(b->c, s, n);
}
static int wordchar(char x) {
    return (x >= 'a' && x <= 'z') || (x >= 'A' && x <= 'Z') || (x >= '0' && x <= '9') || x == '_';
}
static const char *word_find(const char *s, const char *needle, int right) {
    size_t n = strlen(needle);
    for (const char *p = s; (p = strstr(p, needle)); p++)
        if ((p == s || !wordchar(p[-1])) && (!right || !wordchar(p[n])))
            return p;
    return NULL;
}
static int var(const char *s, int *u, int *reg, const char **end) {
    const char *p = s;
    *u = 0;
    if (p[0] == 'u' && p[1] == 'r') {
        *u = 1;
        p += 2;
    } else if (*p == 'r')
        p++;
    else
        return 0;
    if (!isdigit((unsigned char)*p))
        return 0;
    long n = strtol(p, (char **)&p, 10);
    if (n < 0 || n >= 512)
        return 0;
    *reg = (int)n;
    if (end)
        *end = p;
    return 1;
}
static int guarded(const char *s, int *pred, const char **body, size_t *len) {
    int end = 0;
    if (sscanf(s, "if (!p%d) { %n", pred, &end) != 1 || !end || *pred < 0 || *pred >= 7)
        return 0;
    size_t n = strlen(s);
    if (n < (size_t)end + 2 || strcmp(s + n - 2, " }"))
        return 0;
    *body = s + end;
    *len = n - (size_t)end - 2;
    return 1;
}
static int uint_literal(const char *s, unsigned *value) {
    size_t n = strlen(s);
    if (n < 2 || s[n - 1] != 'u')
        return 0;
    if (!isdigit((unsigned char)s[0]))
        return 0;
    char *end;
    unsigned long v = strtoul(s, &end, 0);
    if (end != s + n - 1 || v > 0xffffffffUL)
        return 0;
    *value = (unsigned)v;
    return 1;
}
static int store_literal(const char *s) {
    const char *p = s;
    if (strncmp(p, "sb", 2))
        return 0;
    p += 2;
    if (!isdigit((unsigned char)*p))
        return 0;
    while (isdigit((unsigned char)*p))
        p++;
    if (strncmp(p, ".d[", 3))
        return 0;
    const char *end = NULL;
    for (const char *q = p; (q = strstr(q, "] = ")); q++)
        end = q;
    if (!end)
        return 0;
    const char *v = end + 4;
    size_t n = strlen(v);
    if (n < 2 || v[n - 1] != ';')
        return 0;
    char lit[64];
    if (n >= sizeof(lit))
        return 0;
    memcpy(lit, v, n - 1);
    lit[n - 1] = 0;
    unsigned value;
    return uint_literal(lit, &value);
}
static int memory_write(const char *s) {
    if (strstr(s, "atomic") || strstr(s, "imageStore") || strstr(s, "barrier(") || strstr(s, "lmem[") ||
        word_find(s, "SMEM(", 0) || word_find(s, "gst", 0))
        return 1;
    for (const char *p = s; (p = strstr(p, "sb")); p++) {
        if (p != s && wordchar(p[-1]))
            continue;
        const char *q = p + 2;
        if (!isdigit((unsigned char)*q))
            continue;
        while (isdigit((unsigned char)*q))
            q++;
        if (!strncmp(q, ".d[", 3) && strstr(q, "] = "))
            return 1;
    }
    return 0;
}
static void forget_writes(const char *s, const char *defs[2][512], int first[7]) {
    for (const char *p = s; *p; p++) {
        if (p != s && wordchar(p[-1]))
            continue;
        const char *end;
        int u, r;
        if (var(p, &u, &r, &end) && !strncmp(end, " = ", 3))
            defs[u][r] = NULL;
        else if (*p == 'p' && isdigit((unsigned char)p[1])) {
            long n = strtol(p + 1, (char **)&end, 10);
            if (n >= 0 && n < 7 && !strncmp(end, " = ", 3))
                first[n] = 0;
        }
    }
}
static const char *value(StBuilder *b, const char *defs[2][512], const char *expr) {
    int w = -1, loc = -1, end = 0;
    char literal[64];
    unsigned k = 0;
    int matched = sscanf(expr, "(r%d * %63[0-9a-fxu] + r%d)%n", &w, literal, &loc, &end) == 3 && end &&
                  (size_t)end == strlen(expr) && uint_literal(literal, &k);
    if (!matched) {
        int shift = 0;
        end = 0;
        if (sscanf(expr, "((r%d << %du) + r%d)%n", &w, &shift, &loc, &end) != 3 || !end ||
            (size_t)end != strlen(expr) || shift < 0 || shift >= 32)
            return expr;
        k = 1u << shift;
    }
    if (w < 0 || w >= 512 || loc < 0 || loc >= 512)
        return expr;
    for (char axis = 'x'; axis <= 'y'; axis++) {
        const char *wg = F("gl_WorkGroupID.%c", axis), *tid = F("gl_LocalInvocationID.%c", axis);
        if (defs[0][w] && EQ(defs[0][w], wg) && defs[0][loc] && EQ(defs[0][loc], tid))
            return F("index.%c.%u", axis, k);
    }
    return expr;
}
static int is_index(StBuilder *b, const char *defs[2][512], int r, char axis, unsigned size) {
    return r >= 0 && r < 512 && defs[0][r] && EQ(defs[0][r], F("index.%c.%u", axis, size));
}
StLines st_first_store(StBuilder *b, StLines lines, int *form) {
    const char *defs[2][512] = {{0}};
    int first[7] = {0};
    size_t *stores = st_alloc(b->c, lines.n * sizeof(*stores));
    size_t ns = 0;
    int found = 0;
    unsigned lx = b->p->shape[0], ly = b->p->shape[1], lz = b->p->shape[2];
    for (size_t n = 0; n < lines.n; n++) {
        const char *raw = lines.v[n];
        if (strncmp(raw, "        ", 8) || !strncmp(raw, "         ", 9))
            break;
        const char *s = trimmed(b, raw), *body = NULL;
        size_t blen = 0;
        int gp = 0, g = guarded(s, &gp, &body, &blen);
        if (g && first[gp] && store_literal(st_nstr(b->c, body, blen)) && (!found || found == first[gp])) {
            stores[ns++] = n;
            found = first[gp];
            continue;
        }
        if (memory_write(s) || strstr(s, "return") || strstr(s, "continue") || strstr(s, "break") ||
            (strlen(s) && s[strlen(s) - 1] == '{') || EQ(s, "}"))
            break;
        if (g) {
            forget_writes(st_nstr(b->c, body, blen), defs, first);
            continue;
        }
        int pred = -1, reg = -1, end = 0;
        if (sscanf(s, "p%d = ((r%d) != (0u)) && true;%n", &pred, &reg, &end) == 2 && end && !s[end] && pred >= 0 &&
            pred < 7) {
            first[pred] = 0;
            if (ly == 1 && lz == 1 && is_index(b, defs, reg, 'x', lx))
                first[pred] = 1;
            continue;
        }
        int temp = -1, other = -1, x = -1, y = -1;
        end = 0;
        if (sscanf(s, "{ uint lr%d = ((r%d) | (r%d)); p%d = (lr%d != 0u) || !true; }%n", &temp, &x, &y, &pred, &other,
                   &end) == 5 &&
            end && !s[end] && temp == other && pred >= 0 && pred < 7) {
            first[pred] = 0;
            if (lz == 1 && is_index(b, defs, x, 'x', lx) && is_index(b, defs, y, 'y', ly))
                first[pred] = 2;
            continue;
        }
        int u = 0, r = 0;
        const char *e;
        if (var(s, &u, &r, &e) && !strncmp(e, " = ", 3)) {
            const char *expr = e + 3, *semi = strchr(expr, ';');
            if (semi && semi[1] == 0) {
                defs[u][r] = value(b, defs, st_nstr(b->c, expr, (size_t)(semi - expr)));
                continue;
            }
        }
        forget_writes(s, defs, first);
    }
    *form = found;
    if (!ns)
        return lines;
    StLines out = {0};
    size_t index = 0;
    for (size_t n = 0; n < lines.n; n++) {
        if (index < ns && stores[index] == n) {
            int gp;
            const char *body;
            size_t len;
            if (!guarded(trimmed(b, lines.v[n]), &gp, &body, &len))
                st_fail(b->c, "first store guard changed");
            st_line(b->c, &out, F("        if (!p%d && FIRST_STORE != 2u) { %s }", gp, st_nstr(b->c, body, len)));
            index++;
        } else
            st_line(b->c, &out, lines.v[n]);
        if (n == stores[ns - 1])
            st_line(b->c, &out, "        if (FIRST_STORE == 1u) return;");
    }
    return out;
}
static StLines split_lines(StBuilder *b, const char *s) {
    StLines out = {0};
    for (;;) {
        const char *end = strchr(s, '\n');
        if (!end) {
            st_line(b->c, &out, s);
            break;
        }
        st_line(b->c, &out, st_nstr(b->c, s, (size_t)(end - s)));
        s = end + 1;
    }
    return out;
}
static int lhs(const char *line, const char *at, const char *name) {
    size_t n = strlen(name);
    if (strncmp(at, name, n) || strncmp(at + n, " = ", 3))
        return 0;
    const char *p = at;
    while (p > line && isspace((unsigned char)p[-1]))
        p--;
    return p == line || p[-1] == '{' || p[-1] == ';';
}
static int int_use(const char *s, const char *name) {
    char small[64];
    snprintf(small, sizeof(small), "int(%s)", name);
    static const char *const funcs[] = {"texelFetch(", "imageLoad(", "imageStore("};
    for (int k = 0; k < 3; k++)
        for (const char *p = s; (p = strstr(p, funcs[k])); p++) {
            const char *semi = strchr(p, ';');
            for (const char *q = p; (q = strstr(q, small)); q++)
                if ((!semi || q < semi) && (q == s || !wordchar(q[-1])))
                    return 1;
        }
    snprintf(small, sizeof(small), ".d[((%s", name);
    /* int_hints.py:int_inputs uses regex search: a register prefix must not hide a later whole-word hit. */
    for (const char *needle = s; (needle = strstr(needle, small)); needle++)
        if (!wordchar(needle[strlen(small)]))
            return 1;
    return 0;
}
static uint64_t int_inputs(StBuilder *b, const char *src) {
    StLines lines = split_lines(b, src);
    uint64_t as_int = 0, other = 0;
    for (size_t j = 0; j < lines.n; j++) {
        const char *s = lines.v[j];
        while (isspace((unsigned char)*s))
            s++;
        int r = -1, loc = -1, comp = -1, end = 0;
        if (sscanf(s, "r%d = floatBitsToUint(in_attr%d[%d]);%n", &r, &loc, &comp, &end) != 3 || !end || r < 0 ||
            loc < 0 || loc >= 64)
            continue;
        char name[40];
        snprintf(name, sizeof(name), "r%d", r);
        uint64_t bit = UINT64_C(1) << loc;
        for (size_t k = j + 1; k < lines.n; k++) {
            const char *later = lines.v[k];
            int assigns = 0, used = 0;
            size_t len = strlen(name);
            for (const char *p = later; (p = strstr(p, name)); p++) {
                if ((p != later && wordchar(p[-1])) || wordchar(p[len]))
                    continue;
                if (lhs(later, p, name))
                    assigns = 1;
                else
                    used = 1;
            }
            if (int_use(later, name))
                as_int |= bit;
            else if (used)
                other |= bit;
            if (assigns)
                break;
        }
    }
    return as_int & ~other;
}
static uint64_t raw_outputs(StBuilder *b, const char *src) {
    if (b->textures.n || b->images.n)
        return 0;
    StLines lines = split_lines(b, src);
    int inputs = 0;
    for (size_t k = 0; k < lines.n; k++) {
        const char *s = lines.v[k];
        int location = -1, end = 0;
        if (sscanf(s, "layout(location = %d)%n", &location, &end) != 1 || !end)
            continue;
        const char *p = s + end;
        if (!strncmp(p, " flat in ", 9)) {
            inputs++;
            continue;
        }
        if (!strncmp(p, " in ", 4))
            return 0;
    }
    if (!inputs)
        return 0;
    uint64_t mask = 0;
    for (const char *p = src; (p = strstr(p, "out_color")); p++) {
        if (p != src && wordchar(p[-1]))
            continue;
        char c = p[9];
        if (c >= '0' && c <= '9' && p[10] == '[')
            mask |= UINT64_C(1) << (c - '0');
    }
    return mask;
}
const char *st_int_hints(StBuilder *b, const char *src, const char *reflection) {
    uint64_t mask = 0;
    const char *key = NULL;
    if (EQ(b->stage, "vs")) {
        mask = int_inputs(b, src);
        key = "int_inputs";
    } else if (EQ(b->stage, "ps")) {
        mask = raw_outputs(b, src);
        key = "raw_outputs";
    }
    return mask ? st_json_add(b, reflection, key, F("%llu", (unsigned long long)mask)) : reflection;
}
