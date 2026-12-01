// calloc that is sure to zero. In a PS5 title calloc is the platform layer's direct-memory heap (dlmalloc), which
// handed back large blocks of recycled memory still holding old data (01/12/2026: the first console-built eboot.bin
// had leftover bytes in every gap ps5link leaves zero). The writers here count on zeroed buffers, so they clear
// them themselves.
#pragma once
#include <stdlib.h>
#include <string.h>

// memset through a volatile pointer: the compiler turns malloc + memset(0) into calloc (LLVM does at -O1 and up),
// which is the call to avoid; the first console build with a plain memset still came out dirty
static void *(*volatile zalloc_memset)(void *, int, size_t) = memset;

static inline void *zcalloc(size_t n, size_t size) {
    size_t total = n * size;
    void *p = malloc(total ? total : 1);
    if (p) zalloc_memset(p, 0, total ? total : 1);
    return p;
}
