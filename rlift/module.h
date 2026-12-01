// One loaded module at its guest base, and the module layout of an ExeFS.
// C ports of recomp/module.py (image, .text words, function seeds) and recomp/layout.py (placements, bases).
#pragma once

#include "nso.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    const char *name;
    Nso nso;
    uint64_t base;          // guest address of the image
    const uint8_t *image;   // nso.image with any code-mod patches applied (none yet in the port)
    uint64_t lo, hi;        // .text
    const uint32_t *words;  // .text as little-endian words (the PS5 and PC are little-endian too)
    size_t nwords;
} Module;

int module_load(Module *m, const char *name, const char *path, uint64_t base, char *err, size_t errlen);
void module_free(Module *m);

static inline int module_in_text(const Module *m, uint64_t a) { return m->lo <= a && a < m->hi && !(a & 3); }
static inline int module_in_image(const Module *m, uint64_t a) { return m->base <= a && a - m->base < m->nso.size; }
static inline uint32_t module_word(const Module *m, uint64_t a) { return m->words[(a - m->lo) >> 2]; }

// Known function starts (absolute, sorted, unique, in .text): .eh_frame_hdr's table, exported FUNC symbols and
// R_AARCH64_RELATIVE targets. *out is malloc'd. Returns the count, or -1.
long module_seeds(const Module *m, uint64_t **out);

// ---- layout (recomp/layout.py)

typedef struct {
    const char *name;
    uint64_t module_base, kernel_base, hostfn_base, low_base, alias_base;
} Placement;

const Placement *placement_find(const char *profile);

typedef struct {
    char name[16];
    uint64_t base, size;
} ModuleSlot;

// The ExeFS's modules in load order (main, subsdk0..9, sdk) with their bases under the placement. Returns the
// count (at most 12), or -1 with a message in err.
int layout_modules(const char *exefs, const Placement *p, ModuleSlot out[12], char *err, size_t errlen);
