// The test title's program for rlift on the console (tools/ps5/build_clang_bench.py --program rlift): runs the native
// generator (rlift/gen.c) on the console's own ExeFS, then hashes every file it wrote, so the PC can compare the
// result with a Python generation without copying ~1 GB back.
//
// Input: /data/clangprobe/rlift/args.txt, one argument per line (what follows `rlift gen`), written by the build script.
// Output: /data/clangprobe/rlift/result.txt: "rc R seconds S" then "FNV1A64 SIZE PATH" per file (path relative to
// --out, sorted), and the same summary on stderr (klog). A title cannot chdir, so every path is absolute.
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

int gen_main(int argc, char **argv);

#define DIR_ "/data/clangprobe/rlift"

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

typedef struct {
    char **v;
    int n, cap;
} List;

static void add(List *l, const char *s) {
    if (l->n == l->cap) l->v = realloc(l->v, sizeof *l->v * (size_t)(l->cap = l->cap ? l->cap * 2 : 256));
    l->v[l->n++] = strdup(s);
}

static void walk(const char *root, const char *rel, List *out) {
    char path[4096];
    snprintf(path, sizeof path, "%s%s%s", root, *rel ? "/" : "", rel);
    DIR *d = opendir(path);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char r[4096], full[4096];
        snprintf(r, sizeof r, "%s%s%s", rel, *rel ? "/" : "", e->d_name);
        snprintf(full, sizeof full, "%s/%s", root, r);
        struct stat st;
        if (stat(full, &st)) continue;
        if (S_ISDIR(st.st_mode)) walk(root, r, out);
        else add(out, r);
    }
    closedir(d);
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

int main(void) {
    FILE *f = fopen(DIR_ "/args.txt", "r");
    if (!f) {
        fprintf(stderr, "rlift_title: no " DIR_ "/args.txt\n");
        return 1;
    }
    List args = {0};
    add(&args, "rlift");
    add(&args, "gen");
    char line[4096];
    const char *out = NULL;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (*line) add(&args, line);
    }
    fclose(f);
    for (int i = 0; i + 1 < args.n; i++)
        if (!strcmp(args.v[i], "--out")) out = args.v[i + 1];
    fprintf(stderr, "rlift_title: start, %d args\n", args.n);
    double t0 = now();
    int rc = gen_main(args.n, args.v);
    double secs = now() - t0;
    FILE *r = fopen(DIR_ "/result.txt", "w");
    if (!r) return 1;
    fprintf(r, "rc %d seconds %.2f\n", rc, secs);
    fprintf(stderr, "rlift_title: rc %d seconds %.2f\n", rc, secs);
    if (out) {
        List files = {0};
        walk(out, "", &files);
        qsort(files.v, (size_t)files.n, sizeof *files.v, cmp_str);
        static unsigned char buf[1 << 20];
        for (int i = 0; i < files.n; i++) {
            char full[4096];
            snprintf(full, sizeof full, "%s/%s", out, files.v[i]);
            FILE *g = fopen(full, "rb");
            if (!g) continue;
            uint64_t h = 0xcbf29ce484222325ull, size = 0;
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, g)) > 0) {
                for (size_t k = 0; k < n; k++) h = (h ^ buf[k]) * 0x100000001b3ull;
                size += n;
            }
            fclose(g);
            fprintf(r, "%016llx %llu %s\n", (unsigned long long)h, (unsigned long long)size, files.v[i]);
        }
        fprintf(stderr, "rlift_title: hashed %d files\n", files.n);
    }
    fprintf(r, "done\n");
    fclose(r);
    fprintf(stderr, "rlift_title: done\n");
    return rc;
}
