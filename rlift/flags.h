// Function-local NZCV: C port of recomp/flags.py (its docstring says why and how). A function's flags live in a local
// `Flags F`; plan() decides per instruction which form a read uses, which definitions also pack F.nz, and what a tail
// exit publishes to c->nzcv; rewrite() moves an instruction's C onto F.
#pragma once

#include "graph.h"

typedef enum { FK_NONE, FK_SUB32, FK_SUB64, FK_ADD32, FK_ADD64, FK_LOGIC32, FK_LOGIC64, FK_NZ } FlagKind;
extern const char *const FK_NAMES[];   // "-", "sub32", ..., "nz"

typedef struct {
    int reads;
    FlagKind kind;
} Effect;

// flags.effect(code). Returns 0, or -1 (FlagError: several flag definitions in one instruction).
int flags_effect(const char *code, Effect *e);

typedef struct {
    int n;
    FlagKind *reader;   // kind a flag read of instruction i uses (FK_NONE: no read)
    char *pack;         // its definition also writes F.nz
    FlagKind *exit;     // kind to publish in c->nzcv at its tail exit (FK_NONE: nothing)
    int entry, entry_read, after_call, used;
} FlagPlan;

// effects[i], succ over n = len(effects) nodes, is_call[i], is_exit[i] (flags.plan's calls and exits).
void flags_plan(FlagPlan *p, const Effect *effects, int n, const Graph *succ, const char *is_call, const char *is_exit);
void flags_plan_free(FlagPlan *p);

// Plan.decl(), Plan.publish(i), Plan.rewrite(i, code): malloc'd strings. rewrite returns NULL on a FlagError.
char *flags_decl(const FlagPlan *p);
char *flags_publish(const FlagPlan *p, int i);
char *flags_rewrite(const FlagPlan *p, int i, const char *code);
