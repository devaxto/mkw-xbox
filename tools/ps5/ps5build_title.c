// The test title's program for the console build (tools/ps5/build_clang_bench.py --program ps5build): runs
// ps5build/build.c on the console's own ExeFS with the kit sent to the console (ps5build/kit.py), and writes
// eboot.bin plus a log with timings and the FNV-1a hash of eboot.bin, so the PC can compare it with its own build
// without copying ~240 MB back.
//
// Paths (a title cannot chdir, so all absolute): kit DIR_/kit, ExeFS /data/homebrew/PPSA99193/exefs, RomFS its
// romfs.nup or else romfs/, output DIR_/out (eboot.bin, spirv.nup), log DIR_/result.txt. Threads: DIR_/threads.txt
// ("LIFT COMPILE [SHADER]", default "4 12 8"). DIR_/mode.txt: "code", "shaders", "both" (default "code") or "game":
// the whole build from the dump DIR_/dump.txt names into the stand-in title folder DIR_/install (install.c).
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

// zstd's tracing hooks (lib/common/zstd_trace.h), weak in libzstd.a and defined by no console module: begin
// returning 0 means "not traced", so end is never called.
__attribute__((visibility("hidden"))) unsigned long long ZSTD_trace_decompress_begin(const void *dctx) {
    (void)dctx;
    return 0;
}
__attribute__((visibility("hidden"))) void ZSTD_trace_decompress_end(unsigned long long ctx, const void *trace) {
    (void)ctx, (void)trace;
}
__attribute__((visibility("hidden"))) unsigned long long ZSTD_trace_compress_begin(const void *cctx) {
    (void)cctx;
    return 0;
}
__attribute__((visibility("hidden"))) void ZSTD_trace_compress_end(unsigned long long ctx, const void *trace) {
    (void)ctx, (void)trace;
}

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

// "NAME FNV1A64 SIZE" for the PC to compare (spirv.nup: the 16 UUID bytes at 0x50 read as zero, since the PC's
// nup_writer.py writes a random one)
static void hash_file(const char *path, const char *name) {
    FILE *e = fopen(path, "rb");
    uint64_t h = 0xcbf29ce484222325ull, size = 0;
    static unsigned char buf[1 << 20];
    size_t n;
    while (e && (n = fread(buf, 1, sizeof buf, e)) > 0) {
        for (size_t k = 0; k < n; k++) {
            unsigned char c = !strcmp(name, "spirv.nup") && size + k >= 0x50 && size + k < 0x60 ? 0 : buf[k];
            h = (h ^ c) * 0x100000001b3ull;
        }
        size += n;
    }
    if (e) fclose(e);
    fprintf(g_log, "%s %016llx %llu\n", name, (unsigned long long)h, (unsigned long long)size);
    fflush(g_log);
}

int main(void) {
    g_t0 = now();
    g_log = fopen(DIR_ "/result.txt", "w");
    if (!g_log) return 1;
    int lift = 4, comp = 12, shader = 8;
    FILE *t = fopen(DIR_ "/threads.txt", "r");
    if (t) {
        if (fscanf(t, "%d %d %d", &lift, &comp, &shader) < 2) lift = 4, comp = 12;
        fclose(t);
    }
    char mode[16] = "code";
    FILE *m = fopen(DIR_ "/mode.txt", "r");
    if (m) {
        if (fscanf(m, "%15s", mode) != 1) strcpy(mode, "code");
        fclose(m);
    }
    int do_code = strcmp(mode, "shaders") != 0, do_shaders = strcmp(mode, "code") != 0;
    mkdir(DIR_ "/out", 0777);
    BuildOptions o = {DIR_ "/kit", "/data/homebrew/PPSA99193/exefs", DIR_ "/out", lift, comp, 0, 0, log_line, NULL, NULL, NULL, NULL};
    char err[4096];
    fprintf(g_log, "start: %s; lift %d threads, compile %d threads, shaders %d threads\n", mode, lift, comp, shader);
    fflush(g_log);
    int rc = 0;
    if (!strcmp(mode, "game")) {   // a whole build from DIR_/dump.txt's dump into DIR_/install, a stand-in title folder
        char dump[1024] = "";
        FILE *df = fopen(DIR_ "/dump.txt", "r");
        if (df) {
            if (!fgets(dump, sizeof dump, df)) dump[0] = 0;
            fclose(df);
        }
        dump[strcspn(dump, "\r\n")] = 0;
        mkdir(DIR_ "/install", 0777);
        GameOptions go = {DIR_ "/kit", dump, DIR_ "/install", lift, comp, shader, log_line, NULL, NULL, NULL};
        rc = ps5build_game(&go, err, sizeof err);
        if (rc) fprintf(g_log, "FAILED: %s\n", err);
        else hash_file(DIR_ "/install/eboot.bin", "eboot.bin"), hash_file(DIR_ "/install/spirv.nup", "spirv.nup");
        do_code = do_shaders = 0;
    }
    if (do_code) {
        rc = ps5build_run(&o, err, sizeof err);
        if (rc) fprintf(g_log, "FAILED: %s\n", err);
        else hash_file(DIR_ "/out/eboot.bin", "eboot.bin");
    }
    if (!rc && do_shaders) {
        struct stat st;
        const char *romfs = !stat("/data/homebrew/PPSA99193/romfs.nup", &st) ? "/data/homebrew/PPSA99193/romfs.nup"
                                                                               : "/data/homebrew/PPSA99193/romfs";
        fprintf(g_log, "shaders from %s\n", romfs);
        fflush(g_log);
        ShaderOptions so = {romfs, "/data/homebrew/PPSA99193/exefs", DIR_ "/out/spirv.nup", shader, log_line, NULL, NULL, NULL};
        rc = ps5build_shaders(&so, err, sizeof err);
        if (rc) fprintf(g_log, "FAILED: %s\n", err);
        else hash_file(DIR_ "/out/spirv.nup", "spirv.nup");
    }
    fprintf(g_log, "done %d %.1f\n", rc, now() - g_t0);
    fclose(g_log);
    return rc;
}
