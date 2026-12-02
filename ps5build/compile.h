// One C file to one object, both in memory, by clang's cc1 in this process. See compile.cpp.
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// args: a cc1 command line (no "clang -cc1" in front) whose input is `path` and whose -o is ignored. The source is
// `src` (len bytes), served for `path` without touching the disk; headers still come from disk. On success returns
// a malloc'd object (*obj_len bytes); on failure NULL, with clang's messages in a malloc'd *diag (also on success
// when it warned; NULL when there was nothing). Thread-safe: every call has its own compiler.
void *cc1_compile(const char *const *args, int nargs, const char *path, const char *src, size_t len, size_t *obj_len,
                  char **diag);

// The same with more files served from memory (headers the source includes: rlift's layout.h and patches.h).
typedef struct {
    const char *path;
    const char *data;
    size_t len;
} CompileFile;
void *cc1_compile_with(const char *const *args, int nargs, const char *path, const char *src, size_t len,
                       const CompileFile *extra, int nextra, size_t *obj_len, char **diag);

#ifdef __cplusplus
}
#endif
