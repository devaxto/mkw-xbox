// AArch64 -> C, one instruction at a time: C port of recomp/lifter.py with simd='c' (the only mode gen.py uses).
// FP/SIMD loads, stores and data processing and CRC32 go to simd_c (recomp/simd_c.py); until that is ported they
// come back as INSN_PENDING.
#pragma once

#include <stddef.h>
#include <stdint.h>

typedef enum { INSN_OP, INSN_B, INSN_BCOND, INSN_BL, INSN_BLR, INSN_BR, INSN_RET, INSN_TRAP, INSN_PENDING } InsnKind;

extern const char *const INSN_KIND_NAMES[];   // "op", "b", ... as lifter.py's Insn.kind

typedef struct {
    InsnKind kind;
    char *code;        // C statements ('op', 'trap'); NULL when empty
    uint64_t target;   // b, bcond, bl
    char *target_reg;  // br, blr: register expression
    char *cond;        // bcond: condition expression
} Insn;

// Lifts word w at absolute pc (module.py Module.lift: an unsupported encoding becomes an rt_udf trap whose comment
// carries lifter.py's message). The strings in *out are malloc'd; insn_free releases them.
void lift(uint32_t w, uint64_t pc, Insn *out);
void insn_free(Insn *in);
