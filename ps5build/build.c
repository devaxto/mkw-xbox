// The code half of a game build in one process, as a PS5 title will run it: ExeFS -> eboot.bin with nothing in
// between on disk. It does what tools/ps5/prepare_ps5.py's generate, compile and link steps do on the PC, from a kit
// that ps5build/kit.py makes out of the same PS5 builder bundle, so the two eboot.bin files can be compared:
//   1. lift: rlift gen (rlift/gen.h) with a sink, so every chunk goes to the compile queue as soon as it is made
//   2. compile: clang's cc1 in this process on N threads, memory to memory (compile.h); modules.c (rlift/glue.h)
//   3. link: lld in this process, relocatable then final, inputs and outputs in memory (link.h)
//   4. PS5 module and fake SELF (ps5link/), written as OUT/eboot.bin
// Not yet: the null-import check after the final link, and mkw.sym (prepare_ps5.py does both).
#include "build.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../ps5link/module.h"
#include "../ps5link/self.h"
#include "../rlift/gen.h"
#include "../rlift/glue.h"
#include "compile.h"
#include "link.h"
#include "../ps5link/zalloc.h"

#define GEN "/mem/gen"   // rlift's output folder: never created, every file goes through the sink

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void say(BuildLog log, void *ctx, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (log) log(ctx, buf);
    else fprintf(stderr, "ps5build: %s\n", buf);
}

static char *slurp(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long l = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)(l > 0 ? l : 0) + 1);
    size_t got = fread(b, 1, (size_t)(l > 0 ? l : 0), f);
    b[got] = 0;
    if (n) *n = got;
    fclose(f);
    return b;
}

// ---- argument templates: one argument per line; {kit} is the kit folder, the rest are per use ----

typedef struct {
    char **v;
    int n, cap;
} Args;

static void args_add(Args *a, const char *s) {
    if (a->n == a->cap) a->v = realloc(a->v, sizeof *a->v * (size_t)(a->cap = a->cap ? a->cap * 2 : 64));
    a->v[a->n++] = strdup(s);
}

static void args_free(Args *a) {
    for (int i = 0; i < a->n; i++) free(a->v[i]);
    free(a->v);
    memset(a, 0, sizeof *a);
}

// Replaces each "{key}" of keys[2i] by keys[2i+1] in s.
static char *expand(const char *s, const char *const *keys, int nkeys) {
    size_t cap = strlen(s) + 1, n = 0;
    for (int k = 0; k < nkeys; k++) cap += strlen(keys[2 * k + 1]) * 4;
    char *o = malloc(cap + 4096);
    while (*s) {
        int hit = 0;
        for (int k = 0; k < nkeys && !hit; k++) {
            size_t l = strlen(keys[2 * k]);
            if (!strncmp(s, keys[2 * k], l)) {
                size_t vl = strlen(keys[2 * k + 1]);
                memcpy(o + n, keys[2 * k + 1], vl);
                n += vl, s += l, hit = 1;
            }
        }
        if (!hit) o[n++] = *s++;
    }
    o[n] = 0;
    return o;
}

static int load_template(const char *kit, const char *name, Args *out, char *err, size_t errn) {
    char path[4200];
    snprintf(path, sizeof path, "%s/%s", kit, name);
    char *t = slurp(path, NULL);
    if (!t) return snprintf(err, errn, "cannot read %s", path), 0;
    const char *keys[] = {"{kit}", kit};
    for (char *line = strtok(t, "\n"); line; line = strtok(NULL, "\n")) {
        char *x = expand(line, keys, 1);
        args_add(out, x);
        free(x);
    }
    free(t);
    return 1;
}

// ---- the lift's files and the compile queue ----

typedef struct {
    char *path;   // as rlift named it, under GEN
    char *text;
    size_t len;
    void *obj;
    size_t obj_len;
} File;

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t more;
    File *files;
    long n, cap;
    long next;          // next .c file to compile
    int closed;         // the lift is done
    long compiled, failed;
    char err[2048];
    Args cc1;           // cc1-lift.txt
    BuildLog log;
    void *log_ctx;
    BuildProgress progress;
    volatile int *cancel;
    long nc;            // .c files the lift handed over
    long planned;       // .c files it will hand over (gen_set_plan), 0 until discovery is done
    double t0, compile_s;
} Build;

static int is_c(const char *p) {
    size_t l = strlen(p);
    return l > 2 && !strcmp(p + l - 2, ".c");
}

static void on_plan(void *ctx, long c_files) {
    Build *b = ctx;
    pthread_mutex_lock(&b->lock);
    b->planned = c_files;
    pthread_mutex_unlock(&b->lock);
    if (b->progress) b->progress(b->log_ctx, "Compiling the game code", 0, c_files);
}

static int sink(void *ctx, const char *path, const char *text, size_t len) {
    Build *b = ctx;
    pthread_mutex_lock(&b->lock);
    if (b->n == b->cap) b->files = realloc(b->files, sizeof *b->files * (size_t)(b->cap = b->cap ? b->cap * 2 : 1024));
    File *f = &b->files[b->n++];
    memset(f, 0, sizeof *f);
    f->path = strdup(path);
    f->text = malloc(len + 1);
    memcpy(f->text, text, len);
    f->text[len] = 0;
    f->len = len;
    b->nc += is_c(path);
    pthread_cond_broadcast(&b->more);
    pthread_mutex_unlock(&b->lock);
    return 0;
}

static const char *base_name(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

static void *compiler(void *arg) {
    Build *b = arg;
    for (;;) {
        pthread_mutex_lock(&b->lock);
        while (b->next < b->n && !is_c(b->files[b->next].path)) b->next++;
        while (b->next >= b->n && !b->closed) {
            pthread_cond_wait(&b->more, &b->lock);
            while (b->next < b->n && !is_c(b->files[b->next].path)) b->next++;
        }
        if (b->cancel && *b->cancel && !b->err[0]) snprintf(b->err, sizeof b->err, "cancelled");
        if (b->next >= b->n || b->err[0]) {
            pthread_mutex_unlock(&b->lock);
            return NULL;
        }
        long i = b->next++;
        // the file array may move while we compile: work on copies of what we need
        char *path = strdup(b->files[i].path), *text = b->files[i].text;
        size_t len = b->files[i].len;
        b->files[i].text = NULL;
        pthread_mutex_unlock(&b->lock);

        char name[512], obj[600];
        snprintf(name, sizeof name, "%s", base_name(path));
        snprintf(obj, sizeof obj, "%.500s.o", path);
        const char *keys[] = {"{src}", path, "{name}", name, "{obj}", obj};
        char **argv = malloc(sizeof *argv * (size_t)b->cc1.n);
        for (int k = 0; k < b->cc1.n; k++) argv[k] = expand(b->cc1.v[k], keys, 3);
        size_t olen = 0;
        char *diag = NULL;
        double t = now();
        void *o = cc1_compile((const char *const *)argv, b->cc1.n, path, text, len, &olen, &diag);
        double dt = now() - t;
        for (int k = 0; k < b->cc1.n; k++) free(argv[k]);
        free(argv);
        free(text);   // the C is done with: the chunks are ~2.5 MB each

        pthread_mutex_lock(&b->lock);
        b->files[i].obj = o;
        b->files[i].obj_len = olen;
        b->compile_s += dt;
        if (o) b->compiled++;
        else {
            b->failed++;
            if (!b->err[0]) snprintf(b->err, sizeof b->err, "compiling %s failed: %.1800s", path, diag ? diag : "");
        }
        long done = b->compiled, total = b->closed ? b->nc : b->planned ? b->planned : -1;
        pthread_mutex_unlock(&b->lock);
        if (b->progress) b->progress(b->log_ctx, "Compiling the game code", done, total);
        // the count as a line only without a progress display (the PC command): a screen shows it in its bar
        if (o && done % 25 == 0 && !b->progress) say(b->log, b->log_ctx, "compiled %ld chunks, %.0f s", done, now() - b->t0);
        free(diag);
        free(path);
    }
}

static File *find_file(Build *b, const char *path) {
    for (long i = 0; i < b->n; i++)
        if (!strcmp(b->files[i].path, path)) return &b->files[i];
    return NULL;
}

static int cmp_path(const void *x, const void *y) {
    return strcmp((*(File *const *)x)->path, (*(File *const *)y)->path);
}

// The layout's module names, in layout.json's order (what build.py's read_checked gives).
static int layout_names(const char *json, char **names, int max) {
    int n = 0;
    for (const char *p = json; (p = strstr(p, "\"name\": \"")) && n < max;) {
        p += 9;
        size_t l = strcspn(p, "\"");
        names[n] = malloc(l + 1);
        memcpy(names[n], p, l);
        names[n++][l] = 0;
        p += l;
    }
    return n;
}

static int write_file(const char *path, const void *data, size_t n) {
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    int ok = fwrite(data, 1, n, f) == n;
    return fclose(f) == 0 && ok;
}


// ---- prepare_ps5.py's checks of the final link, and mkw.sym ----

typedef void (*SymFn)(void *ctx, unsigned type, unsigned bind, unsigned shndx, uint64_t value, const char *name,
                      uint64_t sh_flags);

// Every symbol of the ELF's sections of type `want` (2 symtab, 11 dynsym): prepare_ps5.py's _iter_elf_symbols.
static void elf_symbols(const uint8_t *d, size_t n, uint32_t want, SymFn fn, void *ctx) {
#define R16(o) ((uint16_t)(d[o] | d[(o) + 1] << 8))
#define R32(o) ((uint32_t)R16(o) | (uint32_t)R16((o) + 2) << 16)
#define R64(o) ((uint64_t)R32(o) | (uint64_t)R32((o) + 4) << 32)
    if (n < 64 || memcmp(d, "\x7f" "ELF", 4) || d[4] != 2 || d[5] != 1) return;
    uint64_t shoff = R64(40);
    unsigned shent = R16(58), shnum = R16(60);
    if (!shoff || !shnum || shoff + (uint64_t)shnum * shent > n) return;
    for (unsigned i = 0; i < shnum; i++) {
        uint64_t h = shoff + (uint64_t)i * shent;
        if (R32(h + 4) != want) continue;
        uint32_t link = R32(h + 40);
        if (link >= shnum) continue;
        uint64_t off = R64(h + 24), size = R64(h + 32), ent = R64(h + 56) ? R64(h + 56) : 24;
        uint64_t lh = shoff + (uint64_t)link * shent, str = R64(lh + 24), strn = R64(lh + 32);
        for (uint64_t at = off; at + 24 <= off + size && at + 24 <= n; at += ent) {
            uint32_t nm = R32(at);
            if (nm >= strn || str + nm >= n) continue;
            unsigned info = d[at + 4], shndx = R16(at + 6);
            uint64_t flags = 0 < shndx && shndx < shnum ? R64(shoff + (uint64_t)shndx * shent + 8) : 0;
            fn(ctx, info & 0xF, info >> 4, shndx, R64(at + 8), (const char *)d + str + nm, flags);
        }
    }
#undef R16
#undef R32
#undef R64
}

typedef struct {
    char **v;
    size_t n, cap;
} Strs;

static void strs_add(Strs *l, const char *s, size_t len) {
    if (l->n == l->cap) l->v = realloc(l->v, sizeof *l->v * (l->cap = l->cap ? l->cap * 2 : 1024));
    l->v[l->n] = malloc(len + 1);
    memcpy(l->v[l->n], s, len);
    l->v[l->n++][len] = 0;
}

static int cmp_strp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static void undefined_dynsym(void *ctx, unsigned type, unsigned bind, unsigned shndx, uint64_t value, const char *name,
                             uint64_t sh_flags) {
    (void)type, (void)bind, (void)value, (void)sh_flags;
    size_t l = strcspn(name, "@");   // without the @version
    if (l && !shndx) strs_add(ctx, name, l);
}

static void defined_dynsym(void *ctx, unsigned type, unsigned bind, unsigned shndx, uint64_t value, const char *name,
                           uint64_t sh_flags) {
    (void)type, (void)bind, (void)value, (void)sh_flags;
    size_t l = strcspn(name, "@");
    if (l && shndx) strs_add(ctx, name, l);
}

typedef struct {
    uint64_t addr;
    char *name;
} SymLine;

typedef struct {
    SymLine *v;
    size_t n, cap;
} SymLines;

static void host_function(void *ctx, unsigned type, unsigned bind, unsigned shndx, uint64_t value, const char *name,
                          uint64_t sh_flags) {
    SymLines *l = ctx;
    if (!*name || !strncmp(name, "f_", 2) || !shndx || shndx >= 0xFF00) return;   // lifted guest functions out
    if (!(sh_flags & 0x4) && type != 2) return;                                   // code or STT_FUNC
    if (bind > 2) return;
    if (l->n == l->cap) l->v = realloc(l->v, sizeof *l->v * (l->cap = l->cap ? l->cap * 2 : 4096));
    l->v[l->n++] = (SymLine){value, strdup(name)};
}

static int cmp_symline(const void *a, const void *b) {
    const SymLine *x = a, *y = b;
    if (x->addr != y->addr) return x->addr < y->addr ? -1 : 1;
    return strcmp(x->name, y->name);
}

// mkw.sym: "<hex address> <name>" for the image's host functions, sorted, each pair once (write_mkw_sym)
static int write_sym(const char *path, const uint8_t *pie, size_t n, size_t *count) {
    SymLines l = {0};
    elf_symbols(pie, n, 2, host_function, &l);
    qsort(l.v, l.n, sizeof *l.v, cmp_symline);
    FILE *f = fopen(path, "w");
    size_t k = 0;
    for (size_t i = 0; i < l.n; i++) {
        if (i && l.v[i].addr == l.v[i - 1].addr && !strcmp(l.v[i].name, l.v[i - 1].name)) continue;
        if (f) fprintf(f, "%llx %s\n", (unsigned long long)l.v[i].addr, l.v[i].name);
        k++;
    }
    for (size_t i = 0; i < l.n; i++) free(l.v[i].name);
    free(l.v);
    *count = k;
    return f && fclose(f) == 0;
}

static int has_str(Strs *sorted, const char *s) {
    return bsearch(&s, sorted->v, sorted->n, sizeof *sorted->v, cmp_strp) != NULL;
}

int ps5build_run(const BuildOptions *o, char *err, size_t errn) {
    Build b;
    memset(&b, 0, sizeof b);
    pthread_mutex_init(&b.lock, NULL);
    pthread_cond_init(&b.more, NULL);
    b.log = o->log, b.log_ctx = o->log_ctx;
    b.progress = o->progress, b.cancel = o->cancel;
    b.t0 = now();
    int ok = 0, nth = o->compile_jobs > 0 ? o->compile_jobs : 8;
    pthread_t *th = NULL;
    char *names[16] = {0};
    int nnames = 0;
    File **objs = NULL;
    Args r_args = {0}, f_args = {0}, tab = {0};
    void *combined = NULL, *pie = NULL, *module = NULL, *self = NULL;
    size_t combined_n = 0, pie_n = 0, module_n = 0, self_n = 0;
    Ps5Stub *stubs = NULL;
    size_t nstubs = 0;
    Strs exported = {0};   // what the modules a title loads export
    char path[4200];
#define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto done; } while (0)

    // the dump's version: the first 8 bytes of exefs/main's build id (recomp/versions.py), in kit/versions.txt
    snprintf(path, sizeof path, "%s/main", o->exefs);
    FILE *mf = fopen(path, "rb");
    unsigned char head[0x48];
    if (!mf || fread(head, 1, sizeof head, mf) != sizeof head) {
        if (mf) fclose(mf);
        FAIL("cannot read %s", path);
    }
    fclose(mf);
    char id[17];
    for (int i = 0; i < 8; i++) sprintf(id + 2 * i, "%02x", head[0x40 + i]);
    snprintf(path, sizeof path, "%s/versions.txt", o->kit);
    char *vt = slurp(path, NULL), patches[4200] = "";
    int version = 0;
    if (!vt) FAIL("cannot read %s", path);
    for (char *line = strtok(vt, "\n"); line; line = strtok(NULL, "\n")) {
        char bid[32], pf[256];
        int num;
        if (sscanf(line, "%31s %d %255s", bid, &num, pf) == 3 && !strcmp(bid, id)) {
            version = num;
            snprintf(patches, sizeof patches, "%s/%s", o->kit, pf);
        }
    }
    free(vt);
    if (!version) FAIL("exefs/main's build id %s is not a version the kit knows", id);
    say(b.log, b.log_ctx, "version %d (main %s)", version, id);

    if (!load_template(o->kit, "cc1-lift.txt", &b.cc1, err, errn) ||
        !load_template(o->kit, "cc1-tables.txt", &tab, err, errn) ||
        !load_template(o->kit, "link-r.txt", &r_args, err, errn) ||
        !load_template(o->kit, "link-final.txt", &f_args, err, errn))
        goto done;

    // 1+2: the lift on its own threads, the compiles on theirs, overlapping
    th = zcalloc((size_t)nth, sizeof *th);
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 16u << 20);   // clang recurses on the chunks' long functions
    for (int i = 0; i < nth; i++) pthread_create(&th[i], &at, compiler, &b);
    pthread_attr_destroy(&at);
    gen_set_sink(sink, &b);
    gen_set_plan(on_plan);
    if (o->progress) o->progress(o->log_ctx, "Finding the game's functions", 0, 0);
    char jobs[16], stack[16];
    snprintf(jobs, sizeof jobs, "%d", o->lift_jobs > 0 ? o->lift_jobs : 4);
    snprintf(stack, sizeof stack, "%d", 16);
    char *gargv[] = {"rlift", "gen", "--exefs", (char *)o->exefs, "--out", GEN, "--guest-layout", "ps5-high144",
                     "--patches", patches, "--jobs", jobs, "--stack-mb", stack, NULL};
    int grc = gen_main(14, gargv);
    gen_set_sink(NULL, NULL);
    gen_set_plan(NULL);
    double lift_end = now() - b.t0;
    pthread_mutex_lock(&b.lock);
    b.closed = 1;
    if (grc && !b.err[0]) snprintf(b.err, sizeof b.err, "rlift gen failed (%d)", grc);
    pthread_cond_broadcast(&b.more);
    pthread_mutex_unlock(&b.lock);
    for (int i = 0; i < nth; i++) pthread_join(th[i], NULL);
    if (b.err[0]) FAIL("%s", b.err);
    if (o->cancel && *o->cancel) FAIL("cancelled");
    if (o->progress) o->progress(o->log_ctx, "Linking", 0, 0);
    say(b.log, b.log_ctx, "lift done at %.0f s; %ld chunks compiled at %.0f s (%.0f compile-seconds)", lift_end,
        b.compiled, now() - b.t0, b.compile_s);

    // modules.c: the tables, compiled with layout.h and patches.h served from memory
    File *lj = find_file(&b, GEN "/layout.json");
    if (!lj) FAIL("rlift wrote no layout.json");
    nnames = layout_names(lj->text, names, 16);
    char *glue = module_glue((const char *const *)names, nnames, o->exefs, version, err, errn);
    if (!glue) goto done;
    {
        const char *mpath = GEN "/modules.c";
        const char *keys[] = {"{src}", mpath, "{name}", "modules.c", "{obj}", GEN "/modules.o", "{gen}", GEN};
        char **argv = malloc(sizeof *argv * (size_t)tab.n);
        for (int k = 0; k < tab.n; k++) argv[k] = expand(tab.v[k], keys, 4);
        size_t olen = 0;
        char *diag = NULL;
        File *lh = find_file(&b, GEN "/layout.h"), *ph = find_file(&b, GEN "/patches.h");
        CompileFile extra[2];
        int nextra = 0;
        if (lh) extra[nextra++] = (CompileFile){lh->path, lh->text, lh->len};
        if (ph) extra[nextra++] = (CompileFile){ph->path, ph->text, ph->len};
        void *obj = cc1_compile_with((const char *const *)argv, tab.n, mpath, glue, strlen(glue), extra, nextra, &olen,
                                     &diag);
        for (int k = 0; k < tab.n; k++) free(argv[k]);
        free(argv);
        free(glue);
        if (!obj) {
            snprintf(err, errn, "compiling modules.c failed: %.1800s", diag ? diag : "");
            free(diag);
            goto done;
        }
        free(diag);
        sink(&b, GEN "/modules.c.obj", "", 0);   // a slot for the object, after every chunk
        File *mo = &b.files[b.n - 1];
        mo->obj = obj, mo->obj_len = olen;
    }

    // 3: the links. Objects in prepare_ps5.py's order: per module in layout order its .c files by name, then modules.o
    objs = zcalloc((size_t)b.n + 1, sizeof *objs);
    long nobj = 0;
    for (int m = 0; m < nnames; m++) {
        char prefix[64];
        snprintf(prefix, sizeof prefix, GEN "/%s/", names[m]);
        long start = nobj;
        for (long i = 0; i < b.n; i++)
            if (b.files[i].obj && !strncmp(b.files[i].path, prefix, strlen(prefix))) objs[nobj++] = &b.files[i];
        qsort(objs + start, (size_t)(nobj - start), sizeof *objs, cmp_path);
    }
    for (long i = 0; i < b.n; i++)
        if (!strcmp(b.files[i].path, GEN "/modules.c.obj")) objs[nobj++] = &b.files[i];
    {
        Args a = {0};
        for (int k = 0; k < r_args.n; k++) {
            if (strcmp(r_args.v[k], "{objects}")) {
                args_add(&a, r_args.v[k]);
                continue;
            }
            for (long i = 0; i < nobj; i++) {
                char op[600];
                snprintf(op, sizeof op, "%.500s.o", objs[i]->path);
                lld_mem_input(op, objs[i]->obj, objs[i]->obj_len);
                args_add(&a, op);
            }
        }
        args_add(&a, "-o"), args_add(&a, "/mem/combined.o");
        lld_mem_output("/mem/combined.o");
        char *msgs = NULL;
        double t = now();
        int rc = lld_link((const char *const *)a.v, a.n, &msgs);
        args_free(&a);
        combined = lld_take_output("/mem/combined.o", &combined_n);
        if (rc || !combined) {
            snprintf(err, errn, "relocatable link failed: %.1800s", msgs ? msgs : "");
            free(msgs);
            goto done;
        }
        free(msgs);
        lld_mem_clear();
        for (long i = 0; i < b.n; i++) free(b.files[i].obj), b.files[i].obj = NULL;
        say(b.log, b.log_ctx, "relocatable link: %zu bytes in %.1f s", combined_n, now() - t);
    }
    {
        Args a = {0};
        for (int k = 0; k < f_args.n; k++) {
            if (!strcmp(f_args.v[k], "{combined}")) args_add(&a, "/mem/combined.o");
            else args_add(&a, f_args.v[k]);
        }
        args_add(&a, "-o"), args_add(&a, "/mem/llvm-pie.elf");
        lld_mem_input("/mem/combined.o", combined, combined_n);
        lld_mem_output("/mem/llvm-pie.elf");
        char *msgs = NULL;
        double t = now();
        int rc = lld_link((const char *const *)a.v, a.n, &msgs);
        args_free(&a);
        pie = lld_take_output("/mem/llvm-pie.elf", &pie_n);
        lld_mem_clear();
        free(combined), combined = NULL;
        if (rc || !pie) {
            snprintf(err, errn, "final link failed: %.1800s", msgs ? msgs : "");
            free(msgs);
            goto done;
        }
        free(msgs);
        say(b.log, b.log_ctx, "final link: %zu bytes in %.1f s", pie_n, now() - t);
        if (o->keep_pie) {
            snprintf(path, sizeof path, "%s/llvm-pie.elf", o->out);
            write_file(path, pie, pie_n);
        }
    }

    // 4: the PS5 module and its fake SELF, with the kit's stubs (stubs.txt: the order prepare_ps5.py passes them)
    snprintf(path, sizeof path, "%s/stubs.txt", o->kit);
    char *st = slurp(path, NULL);
    if (!st) FAIL("cannot read %s", path);
    for (char *line = strtok(st, "\n"); line; line = strtok(NULL, "\n")) {
        char sp[4200];
        snprintf(sp, sizeof sp, "%s/%s", o->kit, line);
        size_t sn;
        char *so = slurp(sp, &sn);
        if (!so) {
            free(st);
            FAIL("cannot read %s", sp);
        }
        stubs = realloc(stubs, sizeof *stubs * (nstubs + 1));
        int sok = stub_read((const uint8_t *)so, sn, &stubs[nstubs], err, errn);
        // a title loads neither of these, so what only they define stays null at run time (IGNORED_NULL_LIBS)
        const char *base = strrchr(line, '/') ? strrchr(line, '/') + 1 : line;
        if (sok && strcmp(base, "libkernel_sys.so") && strcmp(base, "libScePosixForWebKit.so"))
            elf_symbols((const uint8_t *)so, sn, 11, defined_dynsym, &exported);
        free(so);
        if (!sok) {
            free(st);
            goto done;
        }
        nstubs++;
    }
    free(st);
    {   // the checks prepare_ps5.py makes on llvm-pie.elf, then mkw.sym
        Strs undef = {0}, def = {0};
        elf_symbols((const uint8_t *)pie, pie_n, 11, undefined_dynsym, &undef);
        elf_symbols((const uint8_t *)pie, pie_n, 11, defined_dynsym, &def);
        qsort(exported.v, exported.n, sizeof *exported.v, cmp_strp);
        qsort(def.v, def.n, sizeof *def.v, cmp_strp);
        qsort(undef.v, undef.n, sizeof *undef.v, cmp_strp);
        snprintf(path, sizeof path, "%s/link-checks.txt", o->kit);
        char *checks = slurp(path, NULL);
        int bad_locale = checks && strstr(checks, "localeconv") && has_str(&undef, "localeconv");
        free(checks);
        char nulls[1024] = "";
        size_t nn = 0;
        for (size_t i = 0; i < undef.n; i++)
            if ((!i || strcmp(undef.v[i], undef.v[i - 1])) && !has_str(&exported, undef.v[i]) && !has_str(&def, undef.v[i]) &&
                nn++ < 20)
                snprintf(nulls + strlen(nulls), sizeof nulls - strlen(nulls), " %s", undef.v[i]);
        for (size_t i = 0; i < undef.n; i++) free(undef.v[i]);
        for (size_t i = 0; i < def.n; i++) free(def.v[i]);
        free(undef.v), free(def.v);
        if (bad_locale) FAIL("localeconv is not bound to libps5platform's ps5_localeconv");
        if (nn) FAIL("unresolved null runtime imports in ELF:%s", nulls);
        size_t nsym;
        snprintf(path, sizeof path, "%s/mkw.sym", o->out);
        if (!write_sym(path, (const uint8_t *)pie, pie_n, &nsym)) FAIL("cannot write %s", path);
        say(b.log, b.log_ctx, "mkw.sym: %zu host symbols", nsym);
    }
    ModuleOptions mopt = {"eboot.elf", 0x02000009, 0x08050001, NULL, 0};
    module = module_write((const uint8_t *)pie, pie_n, stubs, nstubs, &mopt, &module_n, err, errn);
    if (!module) goto done;
    free(pie), pie = NULL;
    SelfOptions sopt = {SELF_DEFAULT_AUTHORITY, 0, 0};
    self = self_write(module, module_n, &sopt, &self_n, err, errn);
    if (!self) goto done;
    if (o->keep_module) {
        snprintf(path, sizeof path, "%s/eboot.elf", o->out);
        write_file(path, module, module_n);
    }
    snprintf(path, sizeof path, "%s/%s", o->out, o->eboot_name ? o->eboot_name : "eboot.bin");
    double tw = now();
    if (!write_file(path, self, self_n)) FAIL("cannot write %s", path);
    say(b.log, b.log_ctx, "wrote %s (%zu bytes) in %.1f s; total %.0f s", path, self_n, now() - tw, now() - b.t0);
    ok = 1;
done:
    gen_set_sink(NULL, NULL);
    lld_mem_clear();
    for (long i = 0; i < b.n; i++) free(b.files[i].path), free(b.files[i].text), free(b.files[i].obj);
    free(b.files), free(objs), free(th);
    for (int i = 0; i < nnames; i++) free(names[i]);
    for (size_t i = 0; i < nstubs; i++) stub_free(&stubs[i]);
    for (size_t i = 0; i < exported.n; i++) free(exported.v[i]);
    free(exported.v);
    free(stubs), free(combined), free(pie), free(module), free(self);
    args_free(&b.cc1), args_free(&tab), args_free(&r_args), args_free(&f_args);
    return ok ? 0 : 1;
#undef FAIL
}
