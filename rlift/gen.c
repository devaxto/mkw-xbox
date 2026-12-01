// `rlift gen`: C port of recomp/gen.py's main()/generate(): the whole output tree, emitted on worker threads.
//   rlift gen --exefs DIR --out DIR [--guest-layout P] [--patches FILE] [--jobs N] [--modules a,b] [--stack-mb N]
// Writes what gen.py writes: layout.h/json, placement.json, patches.h, <mod>/<mod>_NNNN.c, <mod>/<mod>_table.c and
// <mod>/manifest.json (timings differ run to run). Not ported yet: --limit, --chunk-* other than the defaults,
// --reg-locals, --reg-loop-weight, --no-callee-saved-trust, --all-loop-barriers, --image, mods (stops if a mods
// folder sits next to the ExeFS), spans in the patch table.
#include "gen.h"
#include "discover.h"
#include "emitter.h"
#include "jumptables.h"
#include "module.h"
#include "patches.h"
#include "strbuf.h"

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CHUNK_FNS 3000
#define CHUNK_BYTES 3000000
#define BIG_FN 300000

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static GenSink g_sink;
static void *g_sink_ctx;

static GenPlan g_plan;

void gen_set_plan(GenPlan plan) { g_plan = plan; }

void gen_set_sink(GenSink sink, void *ctx) {
    g_sink = sink;
    g_sink_ctx = ctx;
}

// write_if_changed: 1 if written, 0 if the file already had this text, -1 on error. With a sink set (gen_set_sink),
// every file goes to it instead: the console build compiles the chunks from memory as they are made.
static int write_if_changed(const char *path, const char *text) {
    size_t n = strlen(text);
    if (g_sink) return g_sink(g_sink_ctx, path, text, n) ? -1 : 1;
    FILE *f = fopen(path, "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        if (sz == (long)n) {
            fseek(f, 0, SEEK_SET);
            char *old = malloc(n + 1);
            size_t got = fread(old, 1, n, f);
            int same = got == n && !memcmp(old, text, n);
            free(old);
            if (same) {
                fclose(f);
                return 0;
            }
        }
        fclose(f);
    }
    char tmp[4200];
    const char *slash = strrchr(path, '/');
    snprintf(tmp, sizeof tmp, "%.*s.%s.tmp", slash ? (int)(slash - path + 1) : 0, path, slash ? slash + 1 : path);
    f = fopen(tmp, "wb");
    if (!f) return -1;
    if (fwrite(text, 1, n, f) != n) {
        fclose(f);
        return -1;
    }
    fclose(f);
    return rename(tmp, path) ? -1 : 1;
}

typedef struct {
    char name[16];
    uint64_t base, size;
    Module m;
    JtModule *jm;
    ModPatches mp;
    uint64_t *starts;   // absolute
    long nstarts;
    Chunk *chunks;
    long nchunks;
    DiscoverStats ds;
    double discover_s;
    char dir[4096];
    // results per chunk
    long *c_bytes, *c_fns;
    int *c_written;
    double *c_secs;
    EmitStats st;
    double done_at;
} Mod;

typedef struct {
    int mod;
    long chunk;
    int64_t est;
} Task;

typedef struct {
    Mod *mods;
    int nmods;
    Task *tasks;
    long ntasks, next;
    pthread_mutex_t lock;
    double t_emit;
    char err[600];
    long done;
} Pool;

static void stats_add(EmitStats *a, const EmitStats *b) {
    long *x = (long *)a;
    const long *y = (const long *)b;
    for (size_t i = 0; i < sizeof *a / sizeof(long); i++) x[i] += y[i];
}

static void *worker(void *arg) {
    Pool *p = arg;
    Emitter *em = calloc((size_t)p->nmods, sizeof *em);
    char *ready = calloc((size_t)p->nmods, 1);
    for (;;) {
        pthread_mutex_lock(&p->lock);
        long t = p->err[0] ? p->ntasks : p->next++;
        pthread_mutex_unlock(&p->lock);
        if (t >= p->ntasks) break;
        Task *task = &p->tasks[t];
        Mod *md = &p->mods[task->mod];
        if (!ready[task->mod]) {
            emitter_init(&em[task->mod], &md->m, md->jm, &md->mp, md->starts, md->nstarts);
            ready[task->mod] = 1;
        }
        Emitter *e = &em[task->mod];
        memset(&e->st, 0, sizeof e->st);
        double t0 = now();
        Chunk c = md->chunks[task->chunk];
        long nf = c.i1 - c.i0;
        uint64_t *ends = malloc(sizeof *ends * (size_t)nf);
        for (long i = 0; i < nf; i++) ends[i] = c.i0 + i + 1 < md->nstarts ? md->starts[c.i0 + i + 1] : md->m.hi;
        char *text = chunk_text(e, md->name, (int)task->chunk, md->starts + c.i0, ends, (int)nf);
        free(ends);
        if (!text) {
            pthread_mutex_lock(&p->lock);
            if (!p->err[0]) snprintf(p->err, sizeof p->err, "%s chunk %04ld: %s", md->name, task->chunk, e->err);
            pthread_mutex_unlock(&p->lock);
            break;
        }
        char path[4200];
        snprintf(path, sizeof path, "%s/%s_%04ld.c", md->dir, md->name, task->chunk);
        int w = write_if_changed(path, text);
        pthread_mutex_lock(&p->lock);
        if (w < 0 && !p->err[0]) snprintf(p->err, sizeof p->err, "%s: cannot write", path);
        md->c_bytes[task->chunk] = (long)strlen(text);
        md->c_fns[task->chunk] = nf;
        md->c_written[task->chunk] = w > 0;
        md->c_secs[task->chunk] = now() - t0;
        stats_add(&md->st, &e->st);
        md->done_at = now() - p->t_emit;
        p->done++;
        if (p->done % 200 == 0 || p->done == p->ntasks)
            fprintf(stderr, "emitted %ld/%ld chunks, %.0fs\n", p->done, p->ntasks, now() - p->t_emit);
        pthread_mutex_unlock(&p->lock);
        free(text);
    }
    for (int i = 0; i < p->nmods; i++)
        if (ready[i]) emitter_free(&em[i]);
    free(em), free(ready);
    return NULL;
}

static int cmp_task(const void *a, const void *b) {   // largest first; Python's sort is stable
    const Task *x = a, *y = b;
    if (x->est != y->est) return x->est < y->est ? 1 : -1;
    if (x->mod != y->mod) return x->mod - y->mod;
    return (x->chunk > y->chunk) - (x->chunk < y->chunk);
}

static int cmp_i64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

static void layout_files(const char *out, const char *profile, const Placement *pl, const ModuleSlot *slots, int n) {
    char path[4200];
    Sb b = {0};
    sb_printf(&b, "{\n \"profile\": \"%s\",\n \"module_base\": %llu,\n \"kernel_base\": %llu,\n \"hostfn_base\": %llu,\n"
                  " \"low_base\": %llu,\n \"alias_base\": %llu\n}\n",
              profile, (unsigned long long)pl->module_base, (unsigned long long)pl->kernel_base,
              (unsigned long long)pl->hostfn_base, (unsigned long long)pl->low_base, (unsigned long long)pl->alias_base);
    snprintf(path, sizeof path, "%s/placement.json", out);
    char *t = sb_take(&b);
    write_if_changed(path, t);
    free(t);
    sb_cat(&b, "[");
    for (int i = 0; i < n; i++)
        sb_printf(&b, "%s\n {\n  \"name\": \"%s\",\n  \"base\": \"%#llx\",\n  \"size\": \"%#llx\"\n }", i ? "," : "",
                  slots[i].name, (unsigned long long)slots[i].base, (unsigned long long)slots[i].size);
    sb_cat(&b, "\n]\n");
    snprintf(path, sizeof path, "%s/layout.json", out);
    t = sb_take(&b);
    write_if_changed(path, t);
    free(t);
    sb_cat(&b, "// Module layout chosen by recomp/layout.py. Generated; do not edit.\n#pragma once\n\n");
    for (int i = 0; i < n; i++) {
        char up[16];
        for (int k = 0; k < 16; k++) up[k] = (char)(slots[i].name[k] >= 'a' && slots[i].name[k] <= 'z' ? slots[i].name[k] - 32 : slots[i].name[k]);
        sb_printf(&b, "#define MOD_%s_BASE %#llxull\n#define MOD_%s_SIZE %#llxull\n", up, (unsigned long long)slots[i].base, up,
                  (unsigned long long)slots[i].size);
    }
    sb_printf(&b, "\n#define MOD_COUNT %d\n#define MOD_LIST(X)", n);
    for (int i = 0; i < n; i++) {
        char up[16];
        for (int k = 0; k < 16; k++) up[k] = (char)(slots[i].name[k] >= 'a' && slots[i].name[k] <= 'z' ? slots[i].name[k] - 32 : slots[i].name[k]);
        sb_printf(&b, " X(%s, %s)", slots[i].name, up);
    }
    sb_cat(&b, "\n");
    snprintf(path, sizeof path, "%s/layout.h", out);
    t = sb_take(&b);
    write_if_changed(path, t);
    free(t);
}

static long remove_stale(const char *dir, const char *name, long nchunks) {
    DIR *d = opendir(dir);
    if (!d) return 0;
    long removed = 0;
    struct dirent *de;
    size_t nl = strlen(name);
    while ((de = readdir(d))) {
        const char *s = de->d_name;
        size_t l = strlen(s);
        int stale = 0;
        if (l == nl + 7 && !strncmp(s, name, nl) && s[nl] == '_' && !strcmp(s + nl + 5, ".c")) {
            int digits = 1;
            for (int k = 1; k <= 4; k++) digits &= s[nl + k] >= '0' && s[nl + k] <= '9';
            if (digits && atol(s + nl + 1) >= nchunks) stale = 1;
        }
        if (s[0] == '.' && l > 4 && !strcmp(s + l - 4, ".tmp")) stale = 1;
        if (stale) {
            char p[4400];
            snprintf(p, sizeof p, "%s/%s", dir, s);
            if (!unlink(p)) removed++;
        }
    }
    closedir(d);
    return removed;
}

static void manifest(Mod *md, int table_written, long removed, double table_s) {
    Sb b = {0};
    sb_printf(&b, "{\n \"module\": \"%s\",\n \"marker\": \"MKW_RECOMP_%s\",\n \"base\": \"%#llx\",\n \"text\": [\n  \"%#llx\",\n  \"%#llx\"\n ],\n",
              md->name, GENERATED_MARKER_TAIL, (unsigned long long)md->base, (unsigned long long)md->m.lo, (unsigned long long)md->m.hi);
    sb_printf(&b, " \"function_count\": %ld,\n \"chunks\": [", md->nstarts);
    for (long i = 0; i < md->nchunks; i++) sb_printf(&b, "%s\n  \"%s_%04ld.c\"", i ? "," : "", md->name, i);
    sb_printf(&b, "%s],\n \"table\": \"%s_table.c\",\n \"chunk_info\": [", md->nchunks ? "\n " : "", md->name);
    long c_bytes = 0, largest = 0, written = table_written;
    double worker_s = 0;
    for (long i = 0; i < md->nchunks; i++) {
        sb_printf(&b, "%s\n  {\n   \"file\": \"%s_%04ld.c\",\n   \"functions\": %ld,\n   \"bytes\": %ld,\n   \"seconds\": %.2f\n  }",
                  i ? "," : "", md->name, i, md->c_fns[i], md->c_bytes[i], md->c_secs[i]);
        c_bytes += md->c_bytes[i];
        if (md->c_bytes[i] > largest) largest = md->c_bytes[i];
        written += md->c_written[i];
        worker_s += md->c_secs[i];
    }
    EmitStats *s = &md->st;
    sb_printf(&b, "%s],\n \"stats\": {\n", md->nchunks ? "\n " : "");
    sb_printf(&b, "  \"seeds\": %ld,\n  \"bl_targets\": %ld,\n  \"materialised_targets\": %ld,\n  \"initial_starts\": %ld,\n"
                  "  \"rounds\": %ld,\n  \"functions\": %ld,\n",
              md->ds.seeds, md->ds.bl_targets, md->ds.materialised_targets, md->ds.initial_starts, md->ds.rounds, md->ds.functions);
    sb_printf(&b, "  \"emitted_functions\": %ld,\n  \"instructions\": %ld,\n  \"jump_tables\": %ld,\n  \"jump_table_targets\": %ld,\n"
                  "  \"all_label_fallbacks\": %ld,\n  \"br_dispatch\": %ld,\n  \"traps\": %ld,\n  \"patched_sites\": %ld,\n"
                  "  \"local_flag_functions\": %ld,\n  \"flag_reads_direct\": %ld,\n  \"flag_reads_packed\": %ld,\n"
                  "  \"flag_entry_functions\": %ld,\n  \"flag_entry_reads\": %ld,\n  \"flag_reads_after_call\": %ld,\n"
                  "  \"flag_publishing_exits\": %ld,\n  \"spin_gates\": %ld,\n  \"loop_barriers\": %ld,\n"
                  "  \"loop_barriers_dropped\": %ld,\n  \"unsupported\": %ld,\n  \"external_branches\": %ld,\n"
                  "  \"external_calls\": %ld,\n  \"c_bytes\": %ld,\n  \"largest_chunk_bytes\": %ld,\n"
                  "  \"chunks_written\": %ld,\n  \"stale_chunks_removed\": %ld\n },\n",
              s->functions, s->instructions, s->jump_tables, s->jump_table_targets, s->all_label_fallbacks, s->br_dispatch,
              s->traps, s->patched_sites, s->local_flag_functions, s->flag_reads_direct, s->flag_reads_packed,
              s->flag_entry_functions, s->flag_entry_reads, s->flag_reads_after_call, s->flag_publishing_exits,
              s->spin_gates, s->loop_barriers, s->loop_barriers_dropped, s->unsupported, s->external_branches,
              s->external_calls, c_bytes, largest, written, removed);
    // unsupported_census: messages are not collected yet (both ported versions have none)
    sb_printf(&b, " \"unsupported_census\": {},\n \"timings\": {\n  \"discover_s\": %.2f,\n  \"emit_wall_s\": %.2f,\n"
                  "  \"emit_worker_s\": %.2f,\n  \"table_s\": %.2f\n }\n}\n",
              md->discover_s, md->done_at, worker_s, table_s);
    char path[4200];
    snprintf(path, sizeof path, "%s/manifest.json", md->dir);
    char *t = sb_take(&b);
    write_if_changed(path, t);
    free(t);
    fprintf(stderr, "%s: %ld functions, %ld chunks, %.0f MB of C, %ld jump tables, %ld all-label fallbacks, %ld br via dispatch, "
                    "%ld traps (%ld unsupported)\n",
            md->name, s->functions, md->nchunks, (double)c_bytes / 1e6, s->jump_tables, s->all_label_fallbacks, s->br_dispatch,
            s->traps, s->unsupported);
}

int gen_main(int argc, char **argv) {
    const char *exefs = NULL, *out = NULL, *profile = "desktop", *patch_path = NULL, *only = NULL;
    int jobs = (int)sysconf(_SC_NPROCESSORS_ONLN), stack_mb = 64;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--exefs") && i + 1 < argc) exefs = argv[++i];
        else if (!strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "--guest-layout") && i + 1 < argc) profile = argv[++i];
        else if (!strcmp(argv[i], "--patches") && i + 1 < argc) patch_path = argv[++i];
        else if (!strcmp(argv[i], "--jobs") && i + 1 < argc) jobs = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--modules") && i + 1 < argc) only = argv[++i];
        else if (!strcmp(argv[i], "--stack-mb") && i + 1 < argc) stack_mb = atoi(argv[++i]);
        else return fprintf(stderr, "rlift gen: unknown or unsupported argument %s\n", argv[i]), 2;
    }
    if (!exefs || !out) return fprintf(stderr, "rlift gen --exefs DIR --out DIR [--guest-layout P] [--patches F] [--jobs N]\n"), 2;
    if (jobs < 1) jobs = 1;
    double t0 = now();
    char err[600];
    char mods_dir[4200];
    snprintf(mods_dir, sizeof mods_dir, "%s/../mods", exefs);
    struct stat sst;
    if (!stat(mods_dir, &sst) && S_ISDIR(sst.st_mode))
        return fprintf(stderr, "rlift gen: %s: mods are not supported by the native generator yet\n", mods_dir), 1;
    const Placement *pl = placement_find(profile);
    if (!pl) return fprintf(stderr, "unknown guest layout %s\n", profile), 1;
    ModuleSlot slots[12];
    int nslots = layout_modules(exefs, pl, slots, err, sizeof err);
    if (nslots < 0) return fprintf(stderr, "%s\n", err), 1;
    PatchTable table;
    if (patch_path) {
        if (patches_load(&table, patch_path, slots, nslots, err, sizeof err)) return fprintf(stderr, "%s\n", err), 1;
        if (table.nspans) return fprintf(stderr, "rlift gen: patch spans are not supported by the native generator yet\n"), 1;
    } else {
        patches_empty(&table);
    }
    mkdir(out, 0777);
    char path[4200];
    snprintf(path, sizeof path, "%s/patches.h", out);
    char *ph = patches_header(&table);
    write_if_changed(path, ph);
    free(ph);
    snprintf(path, sizeof path, "%s/generation.pending", out);
    FILE *pend = fopen(path, "w");
    if (pend) fclose(pend);
    layout_files(out, profile, pl, slots, nslots);

    Mod *mods = calloc((size_t)nslots, sizeof *mods);
    int nm = 0;
    Task *tasks = NULL;
    long ntasks = 0;
    for (int s = 0; s < nslots; s++) {
        if (only) {   // comma-separated list
            int want = 0;
            const char *p = only;
            size_t l = strlen(slots[s].name);
            while (*p) {
                const char *c = strchr(p, ',');
                size_t n = c ? (size_t)(c - p) : strlen(p);
                if (n == l && !strncmp(p, slots[s].name, l)) want = 1;
                p += n + (c ? 1 : 0);
            }
            if (!want) continue;
        }
        Mod *md = &mods[nm++];
        double t = now();
        snprintf(md->name, sizeof md->name, "%s", slots[s].name);
        md->base = slots[s].base, md->size = slots[s].size;
        char mp[4200];
        snprintf(mp, sizeof mp, "%s/%s", exefs, md->name);
        if (module_load(&md->m, md->name, mp, md->base, err, sizeof err)) return fprintf(stderr, "%s\n", err), 1;
        if (patches_check(&table, &md->m, err, sizeof err)) return fprintf(stderr, "%s\n", err), 1;
        if (mod_patches(&table, md->name, md->base, &md->mp, err, sizeof err)) return fprintf(stderr, "%s\n", err), 1;
        int64_t *starts, *est;
        long cnt = discover(&md->m, &starts, &md->ds);
        estimate_sizes(&md->m, starts, cnt, &est);
        md->nstarts = cnt;
        md->starts = malloc(sizeof *md->starts * (size_t)(cnt ? cnt : 1));
        for (long i = 0; i < cnt; i++) md->starts[i] = md->m.lo + (uint64_t)starts[i] * 4;
        md->nchunks = partition(est, cnt, CHUNK_FNS, CHUNK_BYTES, BIG_FN, &md->chunks);
        md->c_bytes = calloc((size_t)md->nchunks + 1, sizeof *md->c_bytes);
        md->c_fns = calloc((size_t)md->nchunks + 1, sizeof *md->c_fns);
        md->c_written = calloc((size_t)md->nchunks + 1, sizeof *md->c_written);
        md->c_secs = calloc((size_t)md->nchunks + 1, sizeof *md->c_secs);
        snprintf(md->dir, sizeof md->dir, "%s/%s", out, md->name);
        mkdir(md->dir, 0777);
        md->jm = jt_module(&md->m);
        tasks = realloc(tasks, sizeof *tasks * (size_t)(ntasks + md->nchunks));
        for (long c = 0; c < md->nchunks; c++) {
            int64_t sum = 0;
            for (long i = md->chunks[c].i0; i < md->chunks[c].i1; i++) sum += est[i];
            tasks[ntasks++] = (Task){nm - 1, c, sum};
        }
        free(starts), free(est);
        md->discover_s = now() - t;
        fprintf(stderr, "%s: %ld functions (%ld seeds, %ld rounds), %ld chunks, discovery %.1fs\n", md->name, md->ds.functions,
                md->ds.seeds, md->ds.rounds, md->nchunks, md->discover_s);
    }
    qsort(tasks, (size_t)ntasks, sizeof *tasks, cmp_task);
    if (g_plan) g_plan(g_sink_ctx, ntasks + nm);   // the chunks and one table per module
    Pool pool;
    memset(&pool, 0, sizeof pool);
    pool.mods = mods, pool.nmods = nm, pool.tasks = tasks, pool.ntasks = ntasks;
    pthread_mutex_init(&pool.lock, NULL);
    pool.t_emit = now();
    pthread_t *th = malloc(sizeof *th * (size_t)jobs);
    for (int i = 0; i < jobs; i++) {
        pthread_attr_t at;
        pthread_attr_init(&at);
        // the jump-table and loop analyses recurse on big functions; 64 MiB by default, less in a PS5 title
        pthread_attr_setstacksize(&at, (size_t)(stack_mb > 0 ? stack_mb : 64) << 20);
        pthread_create(&th[i], &at, worker, &pool);
        pthread_attr_destroy(&at);
    }
    for (int i = 0; i < jobs; i++) pthread_join(th[i], NULL);
    free(th);
    if (pool.err[0]) return fprintf(stderr, "rlift gen: %s\n", pool.err), 1;
    for (int i = 0; i < nm; i++) {
        Mod *md = &mods[i];
        double t = now();
        char *tt = table_text(md->name, md->starts, md->nstarts);
        snprintf(path, sizeof path, "%s/%s_table.c", md->dir, md->name);
        int tw = write_if_changed(path, tt);
        free(tt);
        long removed = remove_stale(md->dir, md->name, md->nchunks);
        manifest(md, tw > 0, removed, now() - t);
    }
    fprintf(stderr, "total %.0fs\n", now() - t0);
    snprintf(path, sizeof path, "%s/generation.pending", out);
    unlink(path);
    (void)cmp_i64;
    return 0;
}
