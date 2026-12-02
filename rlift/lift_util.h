// Helpers shared by lifter.c and simd_c.c: a per-instruction string arena, the Unsupported escape (lifter.py raises
// Unsupported(message); here lx_unsupported longjmps to lift(), which makes the rt_udf trap with the message), and
// lifter.py's small formatting helpers.
#pragma once

#include "lifter.h"

#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>

#define BITS(w, lo, n) ((int)(((uint32_t)(w) >> (lo)) & ((1u << (n)) - 1)))

typedef struct LxBlock LxBlock;

typedef struct {
    Insn *out;
    jmp_buf unsupported;
    char msg[256];
    LxBlock *blocks;   // every lx_fmt string of this instruction; freed by lx_reset
} Lx;

typedef struct {
    char *s;
    size_t n, cap;
} LxBuf;

const char *lx_fmt(Lx *x, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void lx_cat(Lx *x, LxBuf *b, const char *s);   // appends; b->s lives in the arena
char *lx_keep(const char *s);                  // malloc'd copy for an Insn field
void lx_reset(Lx *x);
_Noreturn void lx_unsupported(Lx *x, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

const char *lx_hx(Lx *x, uint64_t v);   // hx(): "0x%llxull"
static inline int64_t lx_sext(uint64_t v, int n) {
    return (v & (1ull << (n - 1))) ? (int64_t)v - (int64_t)(1ull << n) : (int64_t)v;
}

const char *lx_X(Lx *x, int r);
const char *lx_XS(Lx *x, int r);
const char *lx_W(Lx *x, int r);
const char *lx_set_reg(Lx *x, int sf, int r, const char *expr, int sp);

// simd_c.c (recomp/simd_c.py): FP/SIMD loads and stores, data processing, CRC32.
void simd_c_ldst(Lx *x, uint32_t w, uint64_t pc);
void simd_c_dp(Lx *x, uint32_t w, uint64_t pc);
void simd_c_crc(Lx *x, uint32_t w);
