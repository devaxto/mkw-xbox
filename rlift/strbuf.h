// A growable string, and the small text helpers the plans (flags.c, regs.c) and the emitter share.
#pragma once

#include <stddef.h>

typedef struct {
    char *s;      // always NUL-terminated once anything was added
    size_t n, cap;
} Sb;

void sb_catn(Sb *b, const char *s, size_t n);
void sb_cat(Sb *b, const char *s);
void sb_printf(Sb *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
char *sb_take(Sb *b);   // the string (malloc'd, "" if empty); b is reset

static inline int is_word(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

// Replaces every occurrence of from with to (str.replace). Returns a malloc'd string.
char *str_replace(const char *s, const char *from, const char *to);
