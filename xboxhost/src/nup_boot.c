// Open the on-console MKW .nup, index ExeFS/RomFS, map raw ExeFS "main" into the desktop guest VA.
// TOC walk mirrors runtime/sdk/fs/nup.c (no zstd — compressed RomFS files are counted, not loaded here).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include "platform.h"

enum { NUP_EXEFS = 0, NUP_ROMFS = 1 };
enum { ENTRY_RAW = 0, ENTRY_ZSTD = 1 };

typedef struct {
    char *name;
    uint64_t offset, size, stored;
    int kind;
} NupEntry;

typedef struct {
    char path[520];
    PlatFile *file;
    uint64_t file_size;
    NupEntry *part[2];
    size_t count[2];
    uint64_t title_id;
    uint32_t version;
} NupBoot;

static uint32_t u32(uint8_t const *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static uint64_t u64(uint8_t const *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

static int read_all(PlatFile *f, void *buf, uint64_t n, uint64_t off) {
    for (uint64_t done = 0; done < n;) {
        uint32_t want = n - done > (8u << 20) ? (8u << 20) : (uint32_t)(n - done);
        int64_t got = plat_file_pread(f, (uint8_t *)buf + done, want, off + done);
        if (got <= 0) return 0;
        done += (uint64_t)got;
    }
    return 1;
}

typedef struct {
    uint8_t const *t;
    uint64_t size, nd, nf, dirs, files, children, pool, pool_size, file_size;
    NupEntry *out;
    size_t n, cap;
    int depth;
    char const *err;
} Walk;

static int name_at(Walk *w, uint32_t off, uint32_t len, char const **s) {
    if ((uint64_t)off + len > w->pool_size || !len || memchr(w->t + w->pool + off, '/', len) ||
        memchr(w->t + w->pool + off, 0, len))
        return 0;
    *s = (char const *)w->t + w->pool + off;
    return 1;
}

static void walk(Walk *w, uint64_t dir, char const *prefix) {
    if (w->err) return;
    if (dir >= w->nd || ++w->depth > 64) {
        w->err = "bad directory";
        return;
    }
    uint8_t const *d = w->t + w->dirs + dir * 24;
    uint64_t first = u32(d + 8), count = u32(d + 12);
    if (first + count > (w->size - w->children) / 4) {
        w->err = "child list out of range";
        return;
    }
    for (uint64_t k = first; k < first + count && !w->err; k++) {
        uint64_t c = u32(w->t + w->children + k * 4);
        int is_dir = c < w->nd;
        uint8_t const *r = is_dir ? w->t + w->dirs + c * 24 : w->t + w->files + (c - w->nd) * 80;
        if (!is_dir && c - w->nd >= w->nf) {
            w->err = "file index out of range";
            return;
        }
        char const *nm;
        if (!name_at(w, u32(r), u32(r + 4), &nm)) {
            w->err = "bad name";
            return;
        }
        size_t pl = strlen(prefix), nl = u32(r + 4);
        char *path = malloc(pl + nl + 2);
        if (!path) {
            w->err = "memory";
            return;
        }
        memcpy(path, prefix, pl);
        if (pl) path[pl++] = '/';
        memcpy(path + pl, nm, nl);
        path[pl + nl] = 0;
        if (is_dir) {
            walk(w, c, path);
            free(path);
            continue;
        }
        NupEntry e = {path, u64(r + 16), u64(r + 8), u64(r + 24), r[0x40] == 1 ? ENTRY_ZSTD : ENTRY_RAW};
        if (r[0x40] > 1) w->err = "unknown codec";
        else if (e.kind == ENTRY_RAW && e.stored != e.size) w->err = "raw size mismatch";
        else if (e.offset > w->file_size || e.stored > w->file_size - e.offset) w->err = "file past end";
        if (w->err) {
            free(path);
            return;
        }
        if (w->n == w->cap) {
            w->cap = w->cap ? w->cap * 2 : 4096;
            NupEntry *g = realloc(w->out, w->cap * sizeof *g);
            if (!g) {
                free(path);
                w->err = "memory";
                return;
            }
            w->out = g;
        }
        w->out[w->n++] = e;
    }
    w->depth--;
}

static int entry_cmp(void const *a, void const *b) {
    return strcmp(((NupEntry const *)a)->name, ((NupEntry const *)b)->name);
}

#define GAME_ID(tid) ((tid) & ~0xFFFull)

typedef struct {
    uint8_t const *rec;
    uint32_t version;
    uint32_t index;
} Title;

static int title_cmp(void const *a, void const *b) {
    Title const *x = a, *y = b;
    if (x->version != y->version) return x->version < y->version ? -1 : 1;
    return x->index < y->index ? -1 : x->index > y->index;
}

static void nup_free(NupBoot *n) {
    if (!n) return;
    for (int p = 0; p < 2; p++) {
        for (size_t i = 0; i < n->count[p]; i++) free(n->part[p][i].name);
        free(n->part[p]);
        n->part[p] = NULL;
        n->count[p] = 0;
    }
    if (n->file) {
        plat_file_close(n->file);
        n->file = NULL;
    }
}

static char g_parse_err[128];

static int nup_parse(NupBoot *n, char const *path) {
    memset(n, 0, sizeof *n);
    g_parse_err[0] = 0;
    snprintf(n->path, sizeof n->path, "%s", path);
    PlatFile *f = plat_file_open(path);
    PlatFileId id;
    uint8_t h[0x30];
    uint8_t *t = NULL;
    char const *err = NULL;
    if (!f || !plat_file_id(f, &id)) {
        err = "cannot open";
        goto bad;
    }
    if (plat_file_pread(f, h, 12, 0) != 12 || memcmp(h, "NUP\x01", 4)) {
        err = "no NUP magic";
        goto bad;
    }
    uint64_t toc = u32(h + 8);
    if (plat_file_pread(f, h, 0x30, toc) != 0x30 || memcmp(h, "TOC\x01", 4)) {
        err = "no TOC";
        goto bad;
    }
    uint64_t nt = u32(h + 4), nd = u64(h + 8), nf = u64(h + 16), pool = u64(h + 24), pool_size = u64(h + 32);
    uint64_t size = pool + pool_size, dirs = 0x30 + nt * 0x40, files = dirs + nd * 24, children = files + nf * 80;
    enum { TOC_MAX = 256u << 20 };
    if (!nt || nt > 4096 || nd > TOC_MAX || nf > TOC_MAX || pool > TOC_MAX || pool_size > TOC_MAX || size > TOC_MAX ||
        children > pool || toc + size > id.size) {
        err = "TOC out of range";
        goto bad;
    }
    t = malloc(size);
    if (!t || !read_all(f, t, size, toc)) {
        err = "TOC unreadable";
        goto bad;
    }
    uint64_t game = UINT64_MAX;
    for (uint32_t i = 0; i < nt; i++) {
        uint64_t g = GAME_ID(u64(t + 0x30 + (uint64_t)i * 0x40));
        if (g < game) game = g;
    }
    Title *ts = malloc(nt * sizeof *ts);
    size_t used = 0;
    if (!ts) {
        err = "memory";
        goto bad;
    }
    for (uint32_t i = 0; i < nt; i++) {
        uint8_t const *r = t + 0x30 + (uint64_t)i * 0x40;
        if (GAME_ID(u64(r)) == game) ts[used++] = (Title){r, u32(r + 20), i};
    }
    qsort(ts, used, sizeof *ts, title_cmp);
    uint8_t const *title = ts[used - 1].rec;
    n->title_id = u64(title);
    n->version = u32(title + 20);
    for (int p = 0; p < 2; p++) {
        Walk w = {t, size, nd, nf, dirs, files, children, pool, pool_size, id.size, NULL, 0, 0, 0, NULL};
        if (p == NUP_EXEFS) {
            for (size_t k = used; k-- > 0 && !w.n && !w.err;)
                if (u32(ts[k].rec + 12) < nd) walk(&w, u32(ts[k].rec + 12), "");
        } else {
            for (size_t k = 0; k < used && !w.err; k++)
                if (u32(ts[k].rec + 16) < nd) walk(&w, u32(ts[k].rec + 16), "");
        }
        if (w.err) {
            for (size_t i = 0; i < w.n; i++) free(w.out[i].name);
            free(w.out);
            free(ts);
            err = w.err;
            goto bad;
        }
        qsort(w.out, w.n, sizeof *w.out, entry_cmp);
        n->part[p] = w.out;
        n->count[p] = w.n;
    }
    free(ts);
    free(t);
    n->file = f;
    n->file_size = id.size;
    return 1;
bad:
    if (err) snprintf(g_parse_err, sizeof g_parse_err, "%s", err);
    free(t);
    if (f) plat_file_close(f);
    n->file = NULL;
    return 0;
}

static NupEntry const *find_entry(NupBoot const *n, int part, char const *name) {
    for (size_t i = 0; i < n->count[part]; i++)
        if (!strcmp(n->part[part][i].name, name)) return &n->part[part][i];
    return NULL;
}

static uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

static char const *kModuleOrder[] = {"main", "subsdk0", "subsdk1", "subsdk2", "subsdk3", "subsdk4",
                                     "subsdk5", "subsdk6", "subsdk7", "subsdk8", "subsdk9", "sdk"};

static int map_one(char const *name, uint64_t size, int (*fill)(void *dst, uint64_t n, void *ctx), void *ctx,
                   uint64_t *at, uint64_t kernelBase, char *out, size_t cap, size_t *used) {
    uint64_t span = align_up(size, 0x200000ull);
    if (*at + span > kernelBase) {
        *used += (size_t)snprintf(out + *used, cap > *used ? cap - *used : 0, "boot_map=overflow\n");
        return 0;
    }
    if (!plat_mem_reserve(*at, span, 0) || !plat_mem_commit(*at, (size_t)size)) {
        *used += (size_t)snprintf(out + *used, cap > *used ? cap - *used : 0,
                                  "boot_map_%s=fail win32=%lu\n", name, GetLastError());
        return 0;
    }
    if (!fill((void *)(uintptr_t)*at, size, ctx)) {
        *used += (size_t)snprintf(out + *used, cap > *used ? cap - *used : 0, "boot_read_%s=fail\n", name);
        return 0;
    }
    uint8_t magic[4] = {0};
    memcpy(magic, (void *)(uintptr_t)*at, 4);
    *used += (size_t)snprintf(out + *used, cap > *used ? cap - *used : 0,
                              "boot_mod_%s=0x%llx size=%llu magic=%c%c%c%c\n", name, (unsigned long long)*at,
                              (unsigned long long)size, magic[0] ? magic[0] : '?', magic[1] ? magic[1] : '?',
                              magic[2] ? magic[2] : '?', magic[3] ? magic[3] : '?');
    *at = align_up(*at + size, 0x200000ull);
    return 1;
}

typedef struct {
    PlatFile *file;
    uint64_t offset;
} NupReadCtx;

static int fill_nup(void *dst, uint64_t n, void *ctx) {
    NupReadCtx *c = ctx;
    return read_all(c->file, dst, n, c->offset);
}

static int fill_file(void *dst, uint64_t n, void *ctx) {
    PlatFile *f = ctx;
    return read_all(f, dst, n, 0);
}

// Map raw ExeFS modules into desktop guest VA (recomp/layout.py desktop bases).
static int map_exefs(NupBoot *n, char *out, size_t cap, size_t *used) {
    static uint64_t const moduleBase = 0x7000000000ull;
    static uint64_t const kernelBase = 0x7010000000ull;
    uint64_t at = moduleBase;
    size_t mapped = 0;
    uint64_t bytes = 0;
    for (size_t i = 0; i < sizeof kModuleOrder / sizeof kModuleOrder[0]; i++) {
        NupEntry const *e = find_entry(n, NUP_EXEFS, kModuleOrder[i]);
        if (!e) continue;
        if (e->kind != ENTRY_RAW) {
            *used += (size_t)snprintf(out + *used, cap > *used ? cap - *used : 0,
                                      "boot_skip_%s=zstd\n", kModuleOrder[i]);
            continue;
        }
        NupReadCtx ctx = {n->file, e->offset};
        if (!map_one(kModuleOrder[i], e->size, fill_nup, &ctx, &at, kernelBase, out, cap, used)) return 0;
        mapped++;
        bytes += e->size;
    }
    *used += (size_t)snprintf(out + *used, cap > *used ? cap - *used : 0,
                              "boot_modules_mapped=%zu\n"
                              "boot_modules_bytes=%llu\n"
                              "boot_guest_next=0x%llx\n",
                              mapped, (unsigned long long)bytes, (unsigned long long)at);
    return mapped > 0;
}

// Loose ExeFS folder (tools/xbox/extract_exefs.py → DevelopmentFiles\mkw\exefs).
static int map_loose_exefs(char const *dir, char *out, size_t cap) {
    static uint64_t const moduleBase = 0x7000000000ull;
    static uint64_t const kernelBase = 0x7010000000ull;
    uint64_t at = moduleBase;
    size_t mapped = 0, used = 0;
    uint64_t bytes = 0;
    used += (size_t)snprintf(out + used, cap - used, "boot_exefs_dir=%s\n", dir);
    for (size_t i = 0; i < sizeof kModuleOrder / sizeof kModuleOrder[0]; i++) {
        char path[540];
        snprintf(path, sizeof path, "%s\\%s", dir, kModuleOrder[i]);
        if (!plat_file_exists(path)) continue;
        int64_t size = plat_file_size(path);
        if (size <= 0) continue;
        PlatFile *f = plat_file_open(path);
        if (!f) {
            used += (size_t)snprintf(out + used, cap > used ? cap - used : 0, "boot_open_%s=fail\n", kModuleOrder[i]);
            return 0;
        }
        int ok = map_one(kModuleOrder[i], (uint64_t)size, fill_file, f, &at, kernelBase, out, cap, &used);
        plat_file_close(f);
        if (!ok) return 0;
        mapped++;
        bytes += (uint64_t)size;
    }
    used += (size_t)snprintf(out + used, cap > used ? cap - used : 0,
                             "boot_modules_mapped=%zu\n"
                             "boot_modules_bytes=%llu\n"
                             "boot_guest_next=0x%llx\n"
                             "boot_exefs_map=%s\n",
                             mapped, (unsigned long long)bytes, (unsigned long long)at, mapped ? "ok" : "fail");
    return mapped > 0;
}

static int try_path(char const *path, char *out, size_t cap) {
    NupBoot n;
    size_t used = 0;
    if (!nup_parse(&n, path)) {
        snprintf(out, cap, "boot_nup_open=fail path=%s err=%s\n", path, g_parse_err[0] ? g_parse_err : "?");
        return 0;
    }
    used += (size_t)snprintf(out + used, cap - used,
                             "boot_nup_path=%s\n"
                             "boot_nup_bytes=%llu\n"
                             "boot_title_id=%016llx\n"
                             "boot_version=%u\n"
                             "boot_exefs_files=%zu\n"
                             "boot_romfs_files=%zu\n",
                             n.path, (unsigned long long)n.file_size, (unsigned long long)n.title_id, n.version,
                             n.count[NUP_EXEFS], n.count[NUP_ROMFS]);
    int ok = map_exefs(&n, out, cap, &used);
    nup_free(&n);
    used += (size_t)snprintf(out + used, cap > used ? cap - used : 0, "boot_exefs_map=%s\n", ok ? "ok" : "fail");
    return ok;
}

// Free the smoke map so the runtime loader can reserve the same desktop guest VA.
void uwp_boot_exefs_release(void) {
    static uint64_t const moduleBase = 0x7000000000ull;
    static uint64_t const kernelBase = 0x7010000000ull;
    VirtualFree((void *)(uintptr_t)moduleBase, 0, MEM_RELEASE);
    // Also release any leftover reserved holes up to the kernel window.
    for (uint64_t at = moduleBase; at < kernelBase;) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((void *)(uintptr_t)at, &mbi, sizeof mbi)) break;
        uint64_t next = (uint64_t)(uintptr_t)mbi.BaseAddress + mbi.RegionSize;
        if (mbi.State != MEM_FREE && (uint64_t)(uintptr_t)mbi.BaseAddress < kernelBase)
            VirtualFree(mbi.BaseAddress, 0, MEM_RELEASE);
        at = next > at ? next : at + 0x1000;
    }
}

int uwp_boot_exefs(char const *local_dir, char *out, size_t cap) {
    if (!out || !cap) return 0;
    out[0] = 0;

    // Prefer decompressed loose ExeFS (zstd dumps cannot map modules without libzstd).
    char const *loose[] = {
        "D:\\DevelopmentFiles\\mkw\\exefs",
        "\\\\?\\D:\\DevelopmentFiles\\mkw\\exefs",
    };
    for (size_t i = 0; i < sizeof loose / sizeof loose[0]; i++) {
        char mainPath[540];
        snprintf(mainPath, sizeof mainPath, "%s\\main", loose[i]);
        if (plat_file_exists(mainPath) && map_loose_exefs(loose[i], out, cap)) return 1;
    }
    if (local_dir && *local_dir) {
        char mainPath[540];
        snprintf(mainPath, sizeof mainPath, "%s\\exefs\\main", local_dir);
        if (plat_file_exists(mainPath)) {
            char dir[520];
            snprintf(dir, sizeof dir, "%s\\exefs", local_dir);
            if (map_loose_exefs(dir, out, cap)) return 1;
        }
    }

    char candidates[3][520];
    int n = 0;
    if (local_dir && *local_dir) snprintf(candidates[n++], sizeof candidates[0], "%s\\mkw.nup", local_dir);
    snprintf(candidates[n++], sizeof candidates[0], "D:\\DevelopmentFiles\\mkw\\mkw.nup");
    snprintf(candidates[n++], sizeof candidates[0], "\\\\?\\D:\\DevelopmentFiles\\mkw\\mkw.nup");
    char last[640] = "boot_exefs_map=missing_dump\n";
    for (int i = 0; i < n; i++) {
        if (!plat_file_exists(candidates[i])) {
            snprintf(last, sizeof last, "boot_try=%s missing\n", candidates[i]);
            continue;
        }
        if (try_path(candidates[i], out, cap)) return 1;
        snprintf(last, sizeof last, "%s", out);
    }
    snprintf(out, cap, "%s", last);
    return 0;
}
