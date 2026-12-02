/* Control-flow stage. Branch order is retained because Python dictionaries retain insertion order. */
#ifndef SM86_NATIVE_FLOW_H
#define SM86_NATIVE_FLOW_H
#include "support.h"
typedef struct {
    char **v;
    size_t n, cap;
} StLines;
typedef struct {
    int at, target;
    const char *condition;
} StBranch;
typedef struct {
    const char **statements;
    size_t count;
    StBranch *branches;
    size_t branch_count;
} StFlow;
void st_line(StContext *, StLines *, const char *);
int st_structure_raw(StContext *, const StFlow *, StLines *);
int st_structure(StContext *, const StFlow *, StLines *);
int st_flow_same(StContext *, const StFlow *, const StLines *);
unsigned st_oracle(unsigned seed, const char *name, unsigned occurrence);
#endif
