// Function discovery, size estimate and chunk partition: C port of discover(), estimate_sizes() and partition()
// in recomp/gen.py (numpy there, plain loops here; rlift/check.py compares them).
#pragma once

#include "module.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    long seeds, bl_targets, materialised_targets, initial_starts, rounds, functions;
} DiscoverStats;

// Function starts as sorted word indices into m->words. *starts is malloc'd. Returns the count, or -1.
long discover(const Module *m, int64_t **starts, DiscoverStats *stats);

// Estimated bytes of C per function (for chunking). *sizes is malloc'd, one per start.
void estimate_sizes(const Module *m, const int64_t *starts, long nstarts, int64_t **sizes);

typedef struct {
    long i0, i1;   // [i0, i1) function indices
} Chunk;

// Contiguous function ranges: at most max_fns functions and about max_bytes of C each; a function estimated above
// big_fn gets a chunk of its own. *chunks is malloc'd. Returns the count.
long partition(const int64_t *est, long n, long max_fns, int64_t max_bytes, int64_t big_fn, Chunk **chunks);
