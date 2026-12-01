// The code half of a game build in one process (build.c): ExeFS + kit -> OUT/eboot.bin.
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*BuildLog)(void *ctx, const char *line);

typedef struct {
    const char *kit;      // ps5build/kit.py's output on this machine, as an absolute path
    const char *exefs;    // the dump's ExeFS
    const char *out;      // where eboot.bin goes (must exist)
    int lift_jobs;        // rlift gen's threads (default 4)
    int compile_jobs;     // compile threads (default 8)
    int keep_pie, keep_module;   // also write llvm-pie.elf / eboot.elf to OUT, for checks
    BuildLog log;         // progress lines; NULL: stderr
    void *log_ctx;
} BuildOptions;

// 0 on success; otherwise 1 with a message in err.
int ps5build_run(const BuildOptions *o, char *err, size_t errn);

#ifdef __cplusplus
}
#endif
