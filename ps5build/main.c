// ps5build on the PC: the console build's code (build.c) run as a command, to check it against prepare_ps5.py.
//   ps5build KIT EXEFS OUT [--lift-jobs N] [--compile-jobs N] [--keep]    the code half: OUT/eboot.bin
//   ps5build shaders ROMFS EXEFS OUT.nup [--jobs N]                        the shader half: spirv.nup
//   ps5build game KIT DUMP TITLE_DIR                                       both, from a dump, installed
// --keep also writes OUT/llvm-pie.elf and OUT/eboot.elf.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "build.h"

int main(int argc, char **argv) {
    if (argc >= 5 && !strcmp(argv[1], "game")) {
        char kit[4096];
        if (!realpath(argv[2], kit)) return fprintf(stderr, "ps5build: no kit at %s\n", argv[2]), 1;
        GameOptions go = {kit, argv[3], argv[4], 4, 8, 8, NULL, NULL, NULL, NULL};
        char err[4096];
        if (ps5build_game(&go, err, sizeof err)) return fprintf(stderr, "ps5build: %s\n", err), 1;
        return 0;
    }
    if (argc >= 5 && !strcmp(argv[1], "shaders")) {
        ShaderOptions so = {argv[2], argv[3], argv[4], 8, NULL, NULL, NULL, NULL};
        for (int i = 5; i + 1 < argc; i += 2)
            if (!strcmp(argv[i], "--jobs")) so.jobs = atoi(argv[i + 1]);
        char err[4096];
        if (ps5build_shaders(&so, err, sizeof err)) return fprintf(stderr, "ps5build: %s\n", err), 1;
        return 0;
    }
    if (argc < 4) {
        fprintf(stderr, "usage: ps5build KIT EXEFS OUT [--lift-jobs N] [--compile-jobs N] [--keep]\n");
        return 2;
    }
    // the kit's templates hand cc1 -working-directory {kit}: a relative kit would be resolved against itself
    char kit[4096];
    if (!realpath(argv[1], kit)) return fprintf(stderr, "ps5build: no kit at %s\n", argv[1]), 1;
    BuildOptions o = {kit, argv[2], argv[3], 4, 8, 0, 0, NULL, NULL, NULL, NULL, NULL};
    for (int i = 4; i < argc; i++) {
        if (!strcmp(argv[i], "--lift-jobs") && i + 1 < argc) o.lift_jobs = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--compile-jobs") && i + 1 < argc) o.compile_jobs = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--keep")) o.keep_pie = o.keep_module = 1;
        else return fprintf(stderr, "ps5build: unknown argument %s\n", argv[i]), 2;
    }
    char err[4096];
    if (ps5build_run(&o, err, sizeof err)) return fprintf(stderr, "ps5build: %s\n", err), 1;
    return 0;
}
