// Function-local general registers: C port of recomp/regs.py (its docstring says why and how). Register sets are
// bit masks: X0-X30 are bits 0-30, SP is bit 31 (regs.py's SP = 31).
#pragma once

#include "graph.h"

#include <stdint.h>

#define REG_SP 31
#define REG_LOCALS 6
#define CALLEE_SAVED_MASK (0x3FF80000u | (1u << REG_SP))   // X19-X29 and SP

// Markers gen.py puts where the Cpu must be current (regs.py SPILL, RELOAD, RELOAD_CALL). regs.py uses NUL + letter,
// which a C string cannot hold, so the port uses \x01 + letter; no lifted C contains either. regs_resolve expands them.
#define REG_SPILL "\x01" "S"
#define REG_RELOAD "\x01" "R"
#define REG_RELOAD_CALL "\x01" "C"   // split: "\x01C" would be the single byte 0x1C

typedef struct {
    uint32_t local;      // registers kept in locals
    uint32_t kept;       // registers a call leaves as they were
    uint32_t *spill;     // per instruction: registers stored at its sync points
    int n;
    char *reload, *reload_call;
} RegPlan;

// texts[i]: instruction i's C with markers; clean[i]: after it every local equals the Cpu; weight: NULL or per
// instruction use weights (gen.py --reg-loop-weight).
void regs_plan(RegPlan *p, char *const *texts, int n, const Graph *succ, const char *clean, int n_locals,
               uint32_t kept, const int *weight);
void regs_plan_free(RegPlan *p);
char *regs_decl(const RegPlan *p);                          // "" when no locals
char *regs_resolve(const RegPlan *p, int i, const char *text);   // malloc'd

// Registers a text reads or writes (regs.py refs), as counts per register into counts[32].
void regs_count(const char *text, int weight, long counts[32]);
