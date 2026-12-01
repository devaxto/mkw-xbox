// Compile GLSL files to SPIR-V the way tools/shaders/translate.py does through libshaderc (target Vulkan 1.3,
// performance optimization = glslc -O) and print an FNV-1a 64 hash of each result: the check that the shaderc built from
// source (tools/ps5/build_shaderc_ps5.py) gives the SPIR-V the builder's pinned glslc gives, on the PC and on the PS5.
//
// Input, either:
//   a list file, one "STAGE GLSL_PATH" per line (stage vs, ps, cs, task or mesh), or
//   a pack (first line "shaderc-pack"), then per program a "STAGE NAME SIZE" line and SIZE bytes of GLSL: one file to
//   send to the console instead of 11,587 small ones (FTP pays per file).
// Output: "HASH SIZE NAME" per program in finishing order (HASH "error" with the message when it does not compile),
// then "done COUNT SECONDS THREADS".
//   host:   shaderc_check INPUT [OUT [THREADS]]     (OUT "-" or missing = stdout; THREADS defaults to 1)
//   title:  built with -DSHADERC_CHECK_TITLE: INPUT /data/clangprobe/shaderc/pack.bin, OUT result.txt beside it,
//           THREADS from threads.txt beside it (default 8)
// One shaderc compiler is shared by every thread: shaderc documents compile calls on one compiler as thread-safe, and
// a build on the console will use it that way, so the check does too.
#include <shaderc/shaderc.h>

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static int kind_of(const char *s, shaderc_shader_kind *k) {
    if (!strcmp(s, "vs")) *k = shaderc_vertex_shader;
    else if (!strcmp(s, "ps")) *k = shaderc_fragment_shader;
    else if (!strcmp(s, "cs")) *k = shaderc_compute_shader;
    else if (!strcmp(s, "task")) *k = shaderc_task_shader;
    else if (!strcmp(s, "mesh")) *k = shaderc_mesh_shader;
    else return 0;
    return 1;
}

static char *slurp(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long l = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)l + 1);
    *n = fread(b, 1, (size_t)l, f);
    b[*n] = 0;
    fclose(f);
    return b;
}

typedef struct {
    shaderc_shader_kind kind;
    char *name;        // the name handed to shaderc (the path for a list, the bare name for a pack)
    long off;          // >= 0: the GLSL is `len` bytes at this offset of the pack; -1: read `name` from disk
    size_t len;
} Job;

static Job *jobs;
static long njobs, next_job;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *out;
static shaderc_compiler_t comp;
static shaderc_compile_options_t opts;

static FILE *pack;   // read one program at a time under `lock`: the 1.0.0 pack is ~480 MB, a title's heap 1 GiB

static void add_job(shaderc_shader_kind k, char *name, long off, size_t len) {
    static long cap;
    if (njobs == cap) jobs = realloc(jobs, sizeof *jobs * (size_t)(cap = cap ? cap * 2 : 1024));
    jobs[njobs++] = (Job){k, name, off, len};
}

static int load(const char *input) {
    FILE *f = fopen(input, "rb");
    if (!f) return 0;
    char line[640];
    if (fgets(line, sizeof line, f) && !strcmp(line, "shaderc-pack\n")) {
        while (fgets(line, sizeof line, f)) {
            char stage[16], name[512];
            size_t sz;
            shaderc_shader_kind k;
            if (sscanf(line, "%15s %511s %zu", stage, name, &sz) != 3 || !kind_of(stage, &k))
                return fprintf(stderr, "shaderc_check: bad pack entry: %s", line), 0;
            add_job(k, strdup(name), ftell(f), sz);
            fseek(f, (long)sz, SEEK_CUR);
        }
        pack = f;
        return 1;
    }
    fclose(f);
    size_t n;
    char *b = slurp(input, &n);
    if (!b) return 0;
    for (char *line = strtok(b, "\r\n"); line; line = strtok(NULL, "\r\n")) {
        char *sp = strchr(line, ' ');
        shaderc_shader_kind k;
        if (!sp) continue;
        *sp = 0;
        if (kind_of(line, &k)) add_job(k, strdup(sp + 1), -1, 0);
    }
    return 1;
}

static void *worker(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&lock);
        long i = next_job++;
        pthread_mutex_unlock(&lock);
        if (i >= njobs) return NULL;
        Job *j = &jobs[i];
        const char *base = strrchr(j->name, '/');
        base = base ? base + 1 : j->name;
        size_t len = j->len;
        char *src = NULL;
        if (j->off >= 0) {
            src = malloc(len + 1);
            pthread_mutex_lock(&lock);
            fseek(pack, j->off, SEEK_SET);
            len = fread(src, 1, len, pack);
            pthread_mutex_unlock(&lock);
            src[len] = 0;
        } else src = slurp(j->name, &len);
        if (!src) {
            pthread_mutex_lock(&lock);
            fprintf(out, "error 0 %s cannot read\n", base);
            pthread_mutex_unlock(&lock);
            continue;
        }
        // The name goes in as translate.py passes it (the .glsl path) on the PC and bare on the console; -O drops debug
        // info, so the SPIR-V must not depend on it, and this check would show it if it did.
        shaderc_compilation_result_t r = shaderc_compile_into_spv(comp, src, len, j->kind, j->name, "main", opts);
        char text[640];
        if (shaderc_result_get_compilation_status(r) != shaderc_compilation_status_success) {
            const char *msg = shaderc_result_get_error_message(r);
            snprintf(text, sizeof text, "error 0 %s %.*s\n", base, (int)strcspn(msg, "\n"), msg);
        } else {
            const unsigned char *b = (const unsigned char *)shaderc_result_get_bytes(r);
            size_t sz = shaderc_result_get_length(r);
            uint64_t h = 0xcbf29ce484222325ull;
            for (size_t k = 0; k < sz; k++) h = (h ^ b[k]) * 0x100000001b3ull;
            snprintf(text, sizeof text, "%016llx %zu %s\n", (unsigned long long)h, sz, base);
        }
        shaderc_result_release(r);
        free(src);
        pthread_mutex_lock(&lock);
        fputs(text, out);
        fflush(out);   // a crash then names the programs that finished
        pthread_mutex_unlock(&lock);
    }
}

int main(int argc, char **argv) {
#ifdef SHADERC_CHECK_TITLE
#define DIR_ "/data/clangprobe/shaderc"
    const char *input = DIR_ "/pack.bin", *outp = DIR_ "/result.txt";
    int threads = 8;
    FILE *tf = fopen(DIR_ "/threads.txt", "r");
    if (tf) {
        if (fscanf(tf, "%d", &threads) != 1) threads = 8;
        fclose(tf);
    }
    (void)argc, (void)argv;
#else
    if (argc < 2) return fprintf(stderr, "usage: shaderc_check INPUT [OUT [THREADS]]\n"), 2;
    const char *input = argv[1], *outp = argc > 2 && strcmp(argv[2], "-") ? argv[2] : NULL;
    int threads = argc > 3 ? atoi(argv[3]) : 1;
#endif
    if (threads < 1) threads = 1;
    out = outp ? fopen(outp, "w") : stdout;
    if (!out) return 1;
    double t0 = now();
    if (!load(input)) return fprintf(out, "cannot read %s\n", input), fclose(out), 1;
    fprintf(stderr, "shaderc_check: %ld programs, %d threads\n", njobs, threads);
    comp = shaderc_compiler_initialize();
    opts = shaderc_compile_options_initialize();
    shaderc_compile_options_set_target_env(opts, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
    shaderc_compile_options_set_optimization_level(opts, shaderc_optimization_level_performance);
    // glslang and SPIRV-Tools recurse on deep expressions; a title's default thread stack is small, so give each worker
    // the 16 MiB rlift's workers use.
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 16u << 20);
    pthread_t *tid = calloc((size_t)threads, sizeof *tid);
    for (int i = 0; i < threads; i++) pthread_create(&tid[i], &attr, worker, NULL);
    for (int i = 0; i < threads; i++) pthread_join(tid[i], NULL);
    double secs = now() - t0;
    fprintf(out, "done %ld %.2f %d\n", njobs, secs, threads);
    fprintf(stderr, "shaderc_check: done %ld programs in %.2f s\n", njobs, secs);
    if (out != stdout) fclose(out);
    shaderc_compile_options_release(opts);
    shaderc_compiler_release(comp);
    return 0;
}
