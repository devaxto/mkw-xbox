// lld's ELF linker in this process, with inputs and outputs in memory (tools/ps5/ps5_llvm-lld-memory-files.patch).
// See link.cpp.
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// An input file named `path` in the arguments is read from data (len bytes, kept alive by the caller until the
// link is done); an output named `path` is kept in memory.
void lld_mem_input(const char *path, const void *data, size_t len);
void lld_mem_output(const char *path);
// The kept output, malloc'd (the caller frees it), or NULL.
void *lld_take_output(const char *path, size_t *len);
void lld_mem_clear(void);

// Runs `ld.lld args...` (args without the program name). Returns 0 on success; lld's messages in a malloc'd *msgs
// (NULL when it printed nothing). One link at a time: lld's own context is per call, but its errors go through
// process-wide state.
int lld_link(const char *const *args, int nargs, char **msgs);

#ifdef __cplusplus
}
#endif
