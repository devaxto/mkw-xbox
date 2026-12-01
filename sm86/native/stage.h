/* Stage diagnostics are owned memory buffers, usable from PC test drivers without subprocesses. */
#ifndef SM86_NATIVE_STAGE_H
#define SM86_NATIVE_STAGE_H
#include "flow.h"
typedef struct {
    char *data, *error;
    size_t arena_bytes;
} Sm86StageResult;
int sm86_dump_program(const void *code, size_t code_size, const void *control, size_t control_size, const char *stage,
                      Sm86StageResult *out);
int sm86_dump_flow(const char **statements, size_t count, const StBranch *branches, size_t branch_count, int raw,
                   Sm86StageResult *out);
int sm86_dump_alu(const void *, size_t, const void *, size_t, const char *, Sm86StageResult *);
int sm86_dump_operations(const void *, size_t, const void *, size_t, const char *, Sm86StageResult *);
void sm86_stage_free(Sm86StageResult *);
#endif
