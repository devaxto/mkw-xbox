// The code half of a game build in one process (build.c): ExeFS + kit -> OUT/eboot.bin.
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*BuildLog)(void *ctx, const char *line);
// The step under way and how far (total -1: not known yet, 0: no count); called from worker threads too.
typedef void (*BuildProgress)(void *ctx, const char *step, long done, long total);

typedef struct {
    const char *kit;      // ps5build/kit.py's output on this machine, as an absolute path
    const char *exefs;    // the dump's ExeFS
    const char *out;      // where eboot.bin goes (must exist)
    int lift_jobs;        // rlift gen's threads (default 4)
    int compile_jobs;     // compile threads (default 8)
    int keep_pie, keep_module;   // also write llvm-pie.elf / eboot.elf to OUT, for checks
    BuildLog log;         // progress lines; NULL: stderr
    void *log_ctx;
    const char *eboot_name;   // the file written in OUT; NULL: eboot.bin
    BuildProgress progress;   // with log_ctx; may be NULL
    volatile int *cancel;     // set nonzero to stop: the run ends with "cancelled" at the next chunk or step
} BuildOptions;

// 0 on success; otherwise 1 with a message in err.
int ps5build_run(const BuildOptions *o, char *err, size_t errn);

// The shader half (shaders.c): RomFS + ExeFS -> spirv.nup, as prepare_ps5.py's `shaders` step.
typedef struct {
    const char *romfs;     // a folder or a .nup package
    const char *exefs;
    const char *out_nup;   // the spirv.nup to write
    int jobs;              // translate + compile threads (default 8)
    BuildLog log;
    void *log_ctx;
    BuildProgress progress;
    volatile int *cancel;
} ShaderOptions;

int ps5build_shaders(const ShaderOptions *o, char *err, size_t errn);

// A whole game build from a dump on this console into a title folder (install.c): the dump is checked and used in
// place, both halves run, and eboot.bin, spirv.nup, mkw.sym and the title's metadata are installed (eboot.bin last).
typedef struct {
    const char *kit;
    const char *dump;        // a dump folder: exefs/ + romfs/ or romfs.nup, or updates/<version>/ below it
    const char *title_dir;   // where the title's files go (the placeholder's folder)
    int lift_jobs, compile_jobs, shader_jobs;
    BuildLog log;
    void *log_ctx;
    BuildProgress progress;
    volatile int *cancel;
} GameOptions;

int ps5build_game(const GameOptions *o, char *err, size_t errn);

// The game in a dump folder as ps5build_game finds it: RtGame.version (100, 180) with its folder in game, or 0.
int ps5build_find_game(const char *kit, const char *dump, char *game, size_t cap);

// What the placeholder's "Build on this PS5" screen calls (runtime/ui/menu/ps5_build_ui.cpp). engine.c, linked into
// the placeholder title only, fills ps5_build_engine before main; the game's eboot links the same runtime object without
// it, so the pointer stays NULL there and the game carries no compiler.
typedef struct {
    int (*game)(const GameOptions *o, char *err, size_t errn);
    int (*find_game)(const char *kit, const char *dump, char *game, size_t cap);
} Ps5BuildEngine;
extern const Ps5BuildEngine *ps5_build_engine;

#ifdef __cplusplus
}
#endif
