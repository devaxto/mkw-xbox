// C for the functions of one module: C port of recomp/gen.py's Emitter (function(), scan(), flow(), flag_plan()),
// setjmp_owners() and chunk_text().
#pragma once

#include "jumptables.h"
#include "module.h"
#include "patches.h"

#include <stdint.h>

// gen.py's Counter of statistics, summed into the manifest.
typedef struct {
    long jump_tables, jump_table_targets, all_label_fallbacks, br_dispatch, traps, unsupported, setjmp_owners,
        local_flag_functions, flag_reads_direct, flag_reads_packed, flag_entry_functions, flag_entry_reads,
        flag_reads_after_call, flag_publishing_exits, external_branches, external_calls, spin_gates, loop_barriers,
        loop_barriers_dropped, patched_sites, spans, local_reg_functions, reg_spills, functions, instructions;
} EmitStats;

typedef struct {
    const Module *m;
    JtModule *jm;
    const ModPatches *patches;
    const uint64_t *starts;   // sorted absolute function starts
    long nstarts;
    uint64_t *sj_owners;      // sorted
    int nsj;
    int reg_locals;
    uint32_t kept;
    int loop_analysis;
    int uses_patches;
    EmitStats st;
    char err[512];            // set when emission failed (gen.py raises PatchError / ValueError)
} Emitter;

// starts: sorted absolute function starts of the module (shared, not copied).
void emitter_init(Emitter *e, const Module *m, JtModule *jm, const ModPatches *p, const uint64_t *starts, long nstarts);
void emitter_free(Emitter *e);

// chunk_text(name, number, emitter, fns): the chunk's whole text (malloc'd), or NULL with e->err.
char *chunk_text(Emitter *e, const char *name, int number, const uint64_t *entries, const uint64_t *ends, int nfns);

// table_text(name, addrs)
char *table_text(const char *name, const uint64_t *addrs, long n);

// gen.py's GENERATED_MARKER, which every generated file carries (the pre-commit hook and release_ps5.py look for it).
// Printed as "MKW_RECOMP_%s" with this tail, never stored whole: the placeholder eboot links rlift for the on-console
// build, and the release's game-content check would take a whole marker in it for compiled game code.
#define GENERATED_MARKER_TAIL "GENERATED_FROM_GAME_CODE"
