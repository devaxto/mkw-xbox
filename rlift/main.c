// rlift: the native port of recomp/gen.py (work in progress). Until the port is complete it offers the stages done so
// far as dump commands, which rlift/check.py compares with the Python reference.
//
//   rlift nso PATH IMAGE_OUT                         header, symbols, relocations (text); image bytes to IMAGE_OUT
//   rlift layout EXEFS PROFILE                       module name, base and size per line
//   rlift seeds EXEFS PROFILE MODULE                 function seeds, one hex address per line
//   rlift discover EXEFS PROFILE MODULE              discovery stats, then "fn ADDR EST" per function and
//                                                    "chunk I0 I1" per chunk (gen.py's defaults: 3000 fns, 3 MB, 300 kB)
//   rlift lift EXEFS PROFILE MODULE                  every .text word lifted: "PC KIND TARGET COND CODE" ("-" if none)
//   rlift replay FILE                                flag and register plans recorded from Python (replay.c)
//   rlift gen --exefs DIR --out DIR [--guest-layout P] [--patches F] [--jobs N]   the generator itself (gen.c)
//   rlift jt EXEFS PROFILE MODULE                    every `br` of every function: "PC COMPUTED TARGETS|-"
#include "discover.h"
#include "jumptables.h"
#include "lifter.h"
#include "module.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int replay(const char *path);
#include "gen.h"
#include "glue.h"

static int usage(void) {
    fprintf(stderr, "usage: rlift nso PATH IMAGE_OUT | layout EXEFS PROFILE | seeds|discover|lift|jt EXEFS PROFILE MODULE\n");
    return 2;
}

static int cmd_nso(const char *path, const char *image_out) {
    char err[512];
    Nso n;
    if (nso_load(&n, path, err, sizeof err)) return fprintf(stderr, "%s\n", err), 1;
    printf("build %s size %#zx text %#x+%#x ro %#x+%#x data %#x+%#x bss %#x\n", n.build_id, n.size, n.text_off,
           n.text_size, n.rodata_off, n.rodata_size, n.data_off, n.data_size, n.bss_size);
    printf("mod0 dynamic %#" PRIx64 " bss %#" PRIx64 "-%#" PRIx64 " eh %#" PRIx64 "-%#" PRIx64 " modobj %#" PRIx64 "\n",
           n.dynamic, n.bss_start, n.bss_end, n.eh_start, n.eh_end, n.module_obj);
    for (size_t i = 0; i < n.nsyms; i++)
        printf("sym %s %u %u %#" PRIx64 " %#" PRIx64 "\n", n.syms[i].name, n.syms[i].info, n.syms[i].shndx,
               n.syms[i].value, n.syms[i].size);
    for (size_t i = 0; i < n.nrelocs; i++)
        printf("rel %#" PRIx64 " %u %u %" PRId64 "\n", n.relocs[i].off, n.relocs[i].type, n.relocs[i].sym,
               n.relocs[i].addend);
    FILE *f = fopen(image_out, "wb");
    if (!f || fwrite(n.image, 1, n.size, f) != n.size) return fprintf(stderr, "%s: cannot write\n", image_out), 1;
    fclose(f);
    nso_free(&n);
    return 0;
}

static int find_module(const char *exefs, const char *profile, const char *name, Module *m, char *err, size_t errlen) {
    const Placement *p = placement_find(profile);
    if (!p) return snprintf(err, errlen, "unknown guest layout %s", profile), -1;
    ModuleSlot slots[12];
    int cnt = layout_modules(exefs, p, slots, err, errlen);
    if (cnt < 0) return -1;
    for (int i = 0; i < cnt; i++)
        if (!strcmp(slots[i].name, name)) {
            char path[4096];
            snprintf(path, sizeof path, "%s/%s", exefs, name);
            return module_load(m, slots[i].name, path, slots[i].base, err, errlen);
        }
    return snprintf(err, errlen, "%s: no module %s", exefs, name), -1;
}

int main(int argc, char **argv) {
    char err[512];
    if (argc == 4 && !strcmp(argv[1], "nso")) return cmd_nso(argv[2], argv[3]);
    if (argc == 3 && !strcmp(argv[1], "replay")) return replay(argv[2]);
    if (argc >= 2 && !strcmp(argv[1], "gen")) return gen_main(argc, argv);
    if (argc == 5 && !strcmp(argv[1], "glue")) {   // rlift glue GENERATED EXEFS VERSION: modules.c on stdout
        char *names[16], path[4096];
        int n = 0;
        snprintf(path, sizeof path, "%s/layout.json", argv[2]);
        FILE *f = fopen(path, "r");
        if (!f) return fprintf(stderr, "cannot read %s\n", path), 1;
        char line[512];
        while (fgets(line, sizeof line, f) && n < 16) {
            char *q = strstr(line, "\"name\": \"");
            if (!q) continue;
            q += 9;
            q[strcspn(q, "\"")] = 0;
            names[n++] = strdup(q);
        }
        fclose(f);
        char *t = module_glue((const char *const *)names, n, argv[3], atoi(argv[4]), err, sizeof err);
        if (!t) return fprintf(stderr, "%s\n", err), 1;
        fputs(t, stdout);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "layout")) {
        const Placement *p = placement_find(argv[3]);
        if (!p) return fprintf(stderr, "unknown guest layout %s\n", argv[3]), 1;
        ModuleSlot slots[12];
        int cnt = layout_modules(argv[2], p, slots, err, sizeof err);
        if (cnt < 0) return fprintf(stderr, "%s\n", err), 1;
        for (int i = 0; i < cnt; i++) printf("%s %#" PRIx64 " %#" PRIx64 "\n", slots[i].name, slots[i].base, slots[i].size);
        return 0;
    }
    if (argc == 5 && !strcmp(argv[1], "seeds")) {
        Module m;
        if (find_module(argv[2], argv[3], argv[4], &m, err, sizeof err)) return fprintf(stderr, "%s\n", err), 1;
        uint64_t *seeds;
        long cnt = module_seeds(&m, &seeds);
        if (cnt < 0) return fprintf(stderr, "%s: bad .eh_frame_hdr encoding\n", argv[4]), 1;
        for (long i = 0; i < cnt; i++) printf("%#" PRIx64 "\n", seeds[i]);
        free(seeds);
        module_free(&m);
        return 0;
    }
    if (argc == 5 && !strcmp(argv[1], "discover")) {
        Module m;
        if (find_module(argv[2], argv[3], argv[4], &m, err, sizeof err)) return fprintf(stderr, "%s\n", err), 1;
        int64_t *starts, *est;
        DiscoverStats st;
        long cnt = discover(&m, &starts, &st);
        if (cnt < 0) return fprintf(stderr, "%s: discovery failed\n", argv[4]), 1;
        printf("stats seeds %ld bl_targets %ld materialised_targets %ld initial_starts %ld rounds %ld functions %ld\n",
               st.seeds, st.bl_targets, st.materialised_targets, st.initial_starts, st.rounds, st.functions);
        estimate_sizes(&m, starts, cnt, &est);
        for (long i = 0; i < cnt; i++) printf("fn %#" PRIx64 " %" PRId64 "\n", m.lo + (uint64_t)starts[i] * 4, est[i]);
        Chunk *chunks;
        long nch = partition(est, cnt, 3000, 3000000, 300000, &chunks);
        for (long i = 0; i < nch; i++) printf("chunk %ld %ld\n", chunks[i].i0, chunks[i].i1);
        free(starts), free(est), free(chunks);
        module_free(&m);
        return 0;
    }
    if (argc == 5 && !strcmp(argv[1], "jt")) {
        Module m;
        if (find_module(argv[2], argv[3], argv[4], &m, err, sizeof err)) return fprintf(stderr, "%s\n", err), 1;
        int64_t *starts;
        DiscoverStats st;
        long cnt = discover(&m, &starts, &st);
        JtModule *jm = jt_module(&m);
        for (long i = 0; i < cnt; i++) {
            uint64_t entry = m.lo + (uint64_t)starts[i] * 4, end = i + 1 < cnt ? m.lo + (uint64_t)starts[i + 1] * 4 : m.hi;
            JtBr *brs;
            int n = jt_function(jm, entry, end, &brs);
            for (int k = 0; k < n; k++) {
                printf("%#" PRIx64 " %d", brs[k].pc, brs[k].computed);
                if (!brs[k].targets) printf(" -");
                for (int q = 0; q < brs[k].ntargets; q++) printf(" %#" PRIx64, brs[k].targets[q]);
                printf("\n");
            }
            jt_brs_free(brs, n);
        }
        jt_module_free(jm);
        free(starts);
        module_free(&m);
        return 0;
    }
    if (argc == 5 && !strcmp(argv[1], "lift")) {
        Module m;
        if (find_module(argv[2], argv[3], argv[4], &m, err, sizeof err)) return fprintf(stderr, "%s\n", err), 1;
        for (size_t i = 0; i < m.nwords; i++) {
            uint64_t pc = m.lo + i * 4;
            Insn in;
            lift(m.words[i], pc, &in);
            printf("%#" PRIx64 " %s ", pc, INSN_KIND_NAMES[in.kind]);
            if (in.target_reg) printf("%s", in.target_reg);
            else if (in.kind == INSN_B || in.kind == INSN_BCOND || in.kind == INSN_BL) printf("%#" PRIx64, in.target);
            else printf("-");
            printf(" %s %s\n", in.cond ? in.cond : "-", in.code ? in.code : "-");
            insn_free(&in);
        }
        module_free(&m);
        return 0;
    }
    return usage();
}
