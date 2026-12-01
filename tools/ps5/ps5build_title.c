// The test title's program for the console build (tools/ps5/build_clang_bench.py --program ps5build): runs
// ps5build/build.c on the console's own ExeFS with the kit sent to the console (ps5build/kit.py), and writes
// eboot.bin plus a log with timings and the FNV-1a hash of eboot.bin, so the PC can compare it with its own build
// without copying ~240 MB back.
//
// Paths (a title cannot chdir, so all absolute): kit DIR_/kit, ExeFS /data/homebrew/PPSA99193/exefs, output DIR_/out
// (eboot.bin), log DIR_/result.txt. Threads: DIR_/threads.txt ("LIFT COMPILE", default "4 12").
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "../../ps5build/build.h"

#define DIR_ "/data/clangprobe/ps5build"

// lld's code reads llvm::parallel::threadIndex, an `extern thread_local`; for those the compiler calls a weak
// "TLS init" hook when it exists. Nothing defines it (the variable has no dynamic initializer), so the weak reference
// stays an import no console module exports. An empty hidden definition is what the hook means: nothing to run.
__attribute__((visibility("hidden"))) void _ZTHN4llvm8parallel11threadIndexE(void) {}

static FILE *g_log;
static double g_t0;

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void log_line(void *ctx, const char *line) {
    (void)ctx;
    fprintf(g_log, "%7.1f %s\n", now() - g_t0, line);
    fflush(g_log);   // a crash then shows how far it got
    fprintf(stderr, "ps5build: %s\n", line);
}

int main(void) {
    g_t0 = now();
    g_log = fopen(DIR_ "/result.txt", "w");
    if (!g_log) return 1;
    int lift = 4, comp = 12;
    FILE *t = fopen(DIR_ "/threads.txt", "r");
    if (t) {
        if (fscanf(t, "%d %d", &lift, &comp) != 2) lift = 4, comp = 12;
        fclose(t);
    }
    mkdir(DIR_ "/out", 0777);
    BuildOptions o = {DIR_ "/kit", "/data/homebrew/PPSA99193/exefs", DIR_ "/out", lift, comp, 0, 0, log_line, NULL};
    char err[4096];
    fprintf(g_log, "start: lift %d threads, compile %d threads\n", lift, comp);
    fflush(g_log);
    int rc = ps5build_run(&o, err, sizeof err);
    if (rc) fprintf(g_log, "FAILED: %s\n", err);
    else {
        FILE *e = fopen(DIR_ "/out/eboot.bin", "rb");
        uint64_t h = 0xcbf29ce484222325ull, size = 0;
        static unsigned char buf[1 << 20];
        size_t n;
        while (e && (n = fread(buf, 1, sizeof buf, e)) > 0) {
            for (size_t k = 0; k < n; k++) h = (h ^ buf[k]) * 0x100000001b3ull;
            size += n;
        }
        if (e) fclose(e);
        fprintf(g_log, "eboot.bin %016llx %llu\n", (unsigned long long)h, (unsigned long long)size);
    }
    fprintf(g_log, "done %d %.1f\n", rc, now() - g_t0);
    fclose(g_log);
    return rc;
}
