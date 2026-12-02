// Static jump-table resolution for computed `br`: C port of recomp/jumptables.py (its docstring says how it works).
#pragma once

#include "module.h"

#include <stdint.h>

typedef struct JtModule JtModule;

// Module-wide indexes (direct branches by target, exception landing pads), built once per module.
JtModule *jt_module(const Module *m);
void jt_module_free(JtModule *j);

typedef struct {
    uint64_t pc;
    int computed;        // is_computed()
    uint64_t *targets;   // resolve(): sorted targets inside [entry, end), or NULL
    int ntargets;
} JtBr;

// Every `br Xn` of [entry, end): is_computed and resolve as gen.py's Emitter.scan asks them. *out is malloc'd (free
// with jt_brs_free). Returns the count.
int jt_function(JtModule *j, uint64_t entry, uint64_t end, JtBr **out);
void jt_brs_free(JtBr *b, int n);
