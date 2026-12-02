// The string arena and helpers of lift_util.h.
#include "lift_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct LxBlock {
    LxBlock *next;
    char s[];
};

static char *alloc(Lx *x, size_t n) {
    LxBlock *b = malloc(sizeof *b + n);
    if (!b) abort();
    b->next = x->blocks;
    x->blocks = b;
    return b->s;
}

static const char *vfmt(Lx *x, const char *fmt, va_list ap) {
    va_list cp;
    va_copy(cp, ap);
    int n = vsnprintf(NULL, 0, fmt, cp);
    va_end(cp);
    char *s = alloc(x, (size_t)n + 1);
    vsnprintf(s, (size_t)n + 1, fmt, ap);
    return s;
}

const char *lx_fmt(Lx *x, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const char *s = vfmt(x, fmt, ap);
    va_end(ap);
    return s;
}

void lx_cat(Lx *x, LxBuf *b, const char *s) {
    size_t n = strlen(s);
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 256;
        while (cap < b->n + n + 1) cap *= 2;
        char *t = alloc(x, cap);
        if (b->n) memcpy(t, b->s, b->n);
        b->s = t, b->cap = cap;
    }
    memcpy(b->s + b->n, s, n + 1);
    b->n += n;
}

char *lx_keep(const char *s) {
    char *t = strdup(s);
    if (!t) abort();
    return t;
}

void lx_reset(Lx *x) {
    while (x->blocks) {
        LxBlock *n = x->blocks->next;
        free(x->blocks);
        x->blocks = n;
    }
}

_Noreturn void lx_unsupported(Lx *x, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(x->msg, sizeof x->msg, fmt, ap);
    va_end(ap);
    longjmp(x->unsupported, 1);
}

const char *lx_hx(Lx *x, uint64_t v) { return lx_fmt(x, "0x%llxull", (unsigned long long)v); }
