// Code patch table: C port of recomp/patches.py's load(), check(), header_text() and the per-module views gen.py uses.
// Mods' patches (load_mods, mods/<mod>/mod.json) and --image are not ported yet: rlift stops if a mods folder exists.
#pragma once

#include "module.h"

#include <stdint.h>

typedef struct {
    char name[64], env[64];
    int dflt;
} PatchSet;

typedef struct {
    char module[16];
    uint64_t off;
    int set;
    int nrepl;
    uint32_t repl[16];
    int page_reg[16];   // >= 0: the word is adrp x<reg>, <patch page> (resolved per site address)
    uint32_t orig;
} PatchSite;

typedef struct {
    char module[16];
    uint64_t off;
    int set;
    int nwords;
    uint32_t *words;
} PatchSpan;

typedef struct {
    char module[16];
    uint64_t back, head;
} PatchSpin;

typedef struct {
    PatchSet *sets;
    int nsets;
    PatchSite *sites;   // in file order
    int nsites;
    PatchSpan *spans;
    int nspans;
    PatchSpin *spins;
    int nspins;
    uint64_t page;
} PatchTable;

// mods: the layout (module name, base, size). Returns 0, or -1 with err.
int patches_load(PatchTable *t, const char *path, const ModuleSlot *mods, int nmods, char *err, size_t errlen);
void patches_empty(PatchTable *t);   // patches.Table(): no sets
int patches_check(const PatchTable *t, const Module *m, char *err, size_t errlen);
char *patches_header(const PatchTable *t);   // header_text(table, gen.py's GENERATED_MARKER)

// The module views (absolute addresses), sorted by address for lookup.
typedef struct {
    uint64_t a;
    int set, nwords;
    uint32_t words[16];
} SiteAt;

typedef struct {
    uint64_t back, head;
} SpinAt;

typedef struct {
    uint64_t start, end;
    int set;
} SpanAt;

typedef struct {
    SiteAt *sites;
    int nsites;
    SpinAt *spins;
    int nspins;
    SpanAt *spans;
    int nspans;
} ModPatches;

int mod_patches(const PatchTable *t, const char *name, uint64_t base, ModPatches *out, char *err, size_t errlen);
const SiteAt *site_at(const ModPatches *p, uint64_t a);
int spin_head(const ModPatches *p, uint64_t a, uint64_t *head);   // 1 if a is a spin back-edge
const SpanAt *span_at(const ModPatches *p, uint64_t a);           // span starting at a
