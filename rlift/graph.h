// A function's control flow as gen.py's succ lists: node i's successors are idx[off[i] .. off[i + 1]).
#pragma once

typedef struct {
    int n;
    int *off;   // n + 1 entries
    int *idx;
} Graph;
