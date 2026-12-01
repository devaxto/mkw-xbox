#include "strbuf.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void sb_catn(Sb *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 64;
        while (cap < b->n + n + 1) cap *= 2;
        char *t = realloc(b->s, cap);
        if (!t) abort();
        b->s = t, b->cap = cap;
    }
    memcpy(b->s + b->n, s, n);
    b->n += n;
    b->s[b->n] = 0;
}

void sb_cat(Sb *b, const char *s) { sb_catn(b, s, strlen(s)); }

void sb_printf(Sb *b, const char *fmt, ...) {
    va_list ap, cp;
    va_start(ap, fmt);
    va_copy(cp, ap);
    int n = vsnprintf(NULL, 0, fmt, cp);
    va_end(cp);
    char small[256], *t = (size_t)n < sizeof small ? small : malloc((size_t)n + 1);
    vsnprintf(t, (size_t)n + 1, fmt, ap);
    va_end(ap);
    sb_catn(b, t, (size_t)n);
    if (t != small) free(t);
}

char *sb_take(Sb *b) {
    char *s = b->s ? b->s : calloc(1, 1);
    b->s = NULL, b->n = b->cap = 0;
    return s;
}

char *str_replace(const char *s, const char *from, const char *to) {
    Sb b = {0};
    size_t fl = strlen(from);
    const char *p;
    while (fl && (p = strstr(s, from))) {
        sb_catn(&b, s, (size_t)(p - s));
        sb_cat(&b, to);
        s = p + fl;
    }
    sb_cat(&b, s);
    return sb_take(&b);
}
