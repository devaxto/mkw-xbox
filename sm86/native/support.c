/* Mirror Python's per-translation ownership: the caller can free every temporary at once. */
#include "support.h"
#include <stdalign.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
struct StBlock {
    struct StBlock *next;
    size_t used, capacity;
    max_align_t alignment;
    unsigned char data[];
};
_Noreturn void st_fail(StContext *c, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->error, sizeof(c->error), fmt, ap);
    va_end(ap);
    longjmp(c->escape, 1);
}
void *st_alloc(StContext *c, size_t n) {
    size_t a = alignof(max_align_t);
    if (n > SIZE_MAX - a)
        st_fail(c, "allocation overflow");
    n = (n + a - 1) & ~(a - 1);
    StBlock *b = c->blocks;
    if (!b || n > b->capacity - b->used) {
        size_t cap = n > 65536 ? n : 65536;
        if (cap > SIZE_MAX - sizeof(*b))
            st_fail(c, "allocation overflow");
        b = malloc(sizeof(*b) + cap);
        if (!b)
            st_fail(c, "out of memory");
        b->next = c->blocks;
        b->used = 0;
        b->capacity = cap;
        c->blocks = b;
        c->bytes += sizeof(*b) + cap;
        if (c->peak < c->bytes)
            c->peak = c->bytes;
    }
    void *p = b->data + b->used;
    b->used += n;
    memset(p, 0, n);
    return p;
}
void st_destroy(StContext *c) {
    while (c->blocks) {
        StBlock *b = c->blocks;
        c->blocks = b->next;
        free(b);
    }
}
char *st_nstr(StContext *c, const char *s, size_t n) {
    char *p = st_alloc(c, n + 1);
    memcpy(p, s, n);
    return p;
}
char *st_str(StContext *c, const char *s) { return st_nstr(c, s, strlen(s)); }
char *st_fmt(StContext *c, const char *fmt, ...) {
    if (!fmt)
        st_fail(c, "null format string");
    va_list a, b;
    va_start(a, fmt);
    va_copy(b, a);
    int n = vsnprintf(NULL, 0, fmt, a);
    va_end(a);
    if (n < 0) {
        va_end(b);
        st_fail(c, "formatting failed");
    }
    char *s = st_alloc(c, (size_t)n + 1);
    vsnprintf(s, (size_t)n + 1, fmt, b);
    va_end(b);
    return s;
}
void st_append(StContext *c, StString *b, const char *s) {
    size_t n = strlen(s);
    if (n > SIZE_MAX - b->size - 1)
        st_fail(c, "string overflow");
    if (b->size + n + 1 > b->capacity) {
        size_t cap = b->capacity ? b->capacity : 256;
        while (cap < b->size + n + 1) {
            if (cap > SIZE_MAX / 2)
                st_fail(c, "string overflow");
            cap *= 2;
        }
        char *p = st_alloc(c, cap);
        if (b->size)
            memcpy(p, b->data, b->size);
        b->data = p;
        b->capacity = cap;
    }
    memcpy(b->data + b->size, s, n + 1);
    b->size += n;
}
void st_json_string(StContext *c, StString *b, const char *s) {
    st_append(c, b, "\"");
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        char tmp[8];
        if (*p == '"' || *p == '\\') {
            tmp[0] = '\\';
            tmp[1] = (char)*p;
            tmp[2] = 0;
        } else if (*p == '\n')
            strcpy(tmp, "\\n");
        else if (*p == '\r')
            strcpy(tmp, "\\r");
        else if (*p == '\t')
            strcpy(tmp, "\\t");
        else if (*p < 32)
            snprintf(tmp, sizeof(tmp), "\\u%04x", *p);
        else {
            tmp[0] = (char)*p;
            tmp[1] = 0;
        }
        st_append(c, b, tmp);
    }
    st_append(c, b, "\"");
}
char *st_string_finish(StContext *c, StString *b) { return b->data ? b->data : st_str(c, ""); }
uint32_t st_u32(const void *p) {
    const unsigned char *b = p;
    return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}
uint64_t st_u64(const void *p) {
    const unsigned char *b = p;
    return st_u32(b) | (uint64_t)st_u32(b + 4) << 32;
}

StMark st_mark(StContext *c) { return (StMark){c->blocks, c->blocks ? c->blocks->used : 0, c->bytes}; }
void st_restore(StContext *c, StMark m) {
    while (c->blocks != m.block) {
        StBlock *b = c->blocks;
        c->blocks = b->next;
        free(b);
    }
    if (c->blocks)
        c->blocks->used = m.used;
    c->bytes = m.bytes;
}
