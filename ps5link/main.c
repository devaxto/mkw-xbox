// ps5link: the PS5 link steps of a build, in C so they run on the console too.
//   ps5link self IN.elf OUT.bin [--authority X] [--app-version X] [--fw-version X]
//       wrap a PS5 module ELF in a fake-signed SELF (self.c)
//   ps5link link --in PIE.elf --out MODULE.elf [--stub SO]... [--stub-dir DIR] [--module-sdk X] [--companion-sdk X]
//                [--file-name NAME] [--component NAME]...
//       turn lld's -pie output into a PS5 module (module.c); --stub files are looked up first, then DIR's *.so
//       in byte order of their paths
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "module.h"
#include "self.h"

static uint8_t *slurp(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long l = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(l > 0 ? (size_t)l : 1);
    *n = fread(b, 1, (size_t)l, f);
    fclose(f);
    return b;
}

static int spit(const char *path, const uint8_t *b, size_t n) {
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    int ok = fwrite(b, 1, n, f) == n;
    return fclose(f) == 0 && ok;
}

static int usage(void) {
    fprintf(stderr, "usage: ps5link self IN.elf OUT.bin [--authority X] [--app-version X] [--fw-version X]\n"
                    "       ps5link link --in PIE --out MODULE [--stub SO]... [--stub-dir DIR] [--module-sdk X]\n"
                    "                    [--companion-sdk X] [--file-name NAME] [--component NAME]...\n");
    return 2;
}

static int cmd_self(int argc, char **argv) {
    if (argc < 2) return usage();
    SelfOptions o = {SELF_DEFAULT_AUTHORITY, 0, 0};
    for (int i = 2; i + 1 < argc; i += 2) {
        uint64_t v = strtoull(argv[i + 1], NULL, 0);
        if (!strcmp(argv[i], "--authority")) o.authority = v;
        else if (!strcmp(argv[i], "--app-version")) o.app_version = v;
        else if (!strcmp(argv[i], "--fw-version")) o.fw_version = v;
        else return usage();
    }
    size_t n, out_n;
    uint8_t *elf = slurp(argv[0], &n);
    if (!elf) return fprintf(stderr, "ps5link: cannot read %s\n", argv[0]), 1;
    char err[256];
    uint8_t *out = self_write(elf, n, &o, &out_n, err, sizeof err);
    if (!out) return fprintf(stderr, "ps5link: %s: %s\n", argv[0], err), 1;
    if (!spit(argv[1], out, out_n)) return fprintf(stderr, "ps5link: cannot write %s\n", argv[1]), 1;
    free(elf), free(out);
    return 0;
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static int add_stub(Ps5Stub **st, size_t *n, const char *path) {
    size_t len;
    uint8_t *b = slurp(path, &len);
    if (!b) return fprintf(stderr, "ps5link: cannot read %s\n", path), 0;
    char err[256];
    *st = realloc(*st, sizeof **st * (*n + 1));
    int ok = stub_read(b, len, &(*st)[*n], err, sizeof err);
    free(b);
    if (!ok) return fprintf(stderr, "ps5link: %s: %s\n", path, err), 0;
    (*n)++;
    return 1;
}

static int cmd_link(int argc, char **argv) {
    const char *in = NULL, *outp = NULL, *dir = NULL;
    ModuleOptions o = {"eboot.elf", 0, 0, NULL, 0};
    const char **comps = calloc((size_t)argc + 1, sizeof *comps);
    Ps5Stub *st = NULL;
    size_t nst = 0, nc = 0;
    for (int i = 0; i + 1 < argc; i += 2) {
        const char *k = argv[i], *v = argv[i + 1];
        if (!strcmp(k, "--in")) in = v;
        else if (!strcmp(k, "--out")) outp = v;
        else if (!strcmp(k, "--stub")) { if (!add_stub(&st, &nst, v)) return 1; }
        else if (!strcmp(k, "--stub-dir")) dir = v;
        else if (!strcmp(k, "--module-sdk")) o.module_sdk = (uint32_t)strtoul(v, NULL, 0);
        else if (!strcmp(k, "--companion-sdk")) o.companion_sdk = (uint32_t)strtoul(v, NULL, 0);
        else if (!strcmp(k, "--file-name")) o.file_name = v;
        else if (!strcmp(k, "--component")) comps[nc++] = v;
        else return usage();
    }
    if (!in || !outp) return usage();
    if (dir) {
        DIR *d = opendir(dir);
        if (!d) return fprintf(stderr, "ps5link: cannot open %s\n", dir), 1;
        char **names = NULL;
        size_t nn = 0;
        struct dirent *e;
        while ((e = readdir(d))) {
            size_t l = strlen(e->d_name);
            if (l < 4 || strcmp(e->d_name + l - 3, ".so")) continue;
            names = realloc(names, sizeof *names * (nn + 1));
            names[nn] = malloc(strlen(dir) + l + 2);
            sprintf(names[nn++], "%s/%s", dir, e->d_name);
        }
        closedir(d);
        qsort(names, nn, sizeof *names, cmp_str);
        for (size_t i = 0; i < nn; i++) {
            if (!add_stub(&st, &nst, names[i])) return 1;
            free(names[i]);
        }
        free(names);
    }
    if (!nst) return fprintf(stderr, "ps5link: link needs at least one stub\n"), 1;
    if (nc) o.components = comps, o.ncomponents = nc;
    size_t n, out_n;
    uint8_t *pie = slurp(in, &n);
    if (!pie) return fprintf(stderr, "ps5link: cannot read %s\n", in), 1;
    char err[256];
    uint8_t *out = module_write(pie, n, st, nst, &o, &out_n, err, sizeof err);
    if (!out) return fprintf(stderr, "ps5link: %s: %s\n", in, err), 1;
    if (!spit(outp, out, out_n)) return fprintf(stderr, "ps5link: cannot write %s\n", outp), 1;
    for (size_t i = 0; i < nst; i++) stub_free(&st[i]);
    free(st), free(pie), free(out), free(comps);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) return usage();
    if (!strcmp(argv[1], "self")) return cmd_self(argc - 2, argv + 2);
    if (!strcmp(argv[1], "link")) return cmd_link(argc - 2, argv + 2);
    return usage();
}
