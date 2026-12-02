// Which loop back edges need the compiler barrier: C port of recomp/loops.py (its docstring says why and how).
#pragma once

#include "graph.h"

#include <stdint.h>

enum { OP_LOAD, OP_STORE, OP_ADD, OP_MOV, OP_ADDREG, OP_NONE, OP_OTHER, OP_MEM };

typedef struct {
    int kind;
    int rd, rn, rm;        // -1 for None
    uint64_t imm;
    int w;
    int sizes[2], nsizes;
    int dests[2], ndests;
    int has_wb;
    uint64_t wb;
    int pre;
    int has_lit;
    uint64_t lit;
} LoopOp;

void loops_decode(uint32_t w, uint64_t pc, LoopOp *op);
LoopOp loops_other(void);   // loops.Op('other')

// needs_barrier(ops, texts, succ, preds, head, edge, blocked, opaque, text_range). preds is succ's inverse.
int loops_needs_barrier(const LoopOp *ops, char *const *texts, const Graph *succ, const Graph *preds, int head,
                        int edge, const char *blocked, const char *opaque, uint64_t text_lo, uint64_t text_hi);

void graph_predecessors(const Graph *succ, Graph *preds);   // loops.predecessors
