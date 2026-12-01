// A game build from a dump on this console into a title folder: tools/ps5/prepare_ps5.py's check, generate,
// compile, link and shaders steps, and its staging, with the console's own copy of the game used in place
// (prepare_ps5.py --console-game): a title writes its disk at about 1.5 MiB/s, so the 23 GB RomFS is never copied.
//   1. find the game in the dump as the runtime does (runtime/platform/ps5_recv.c add_game_tree: updates/<version>/,
//      newest first, then the folder itself), take the newest version the kit knows (prepare_ps5.py's PS5_VERSIONS
//      order), and check its RomFS as ps5_prepare_common.py's check() does
//   2. the code half (build.c) and the shader half (shaders.c), written as *.pitstop.part
//   3. pitstop-game.id, pitstop-runtime.json, seq_nodes*.tsv and pitstop-game-dirs.txt (the dump's folder, which
//      ps5_game_dir searches), then spirv.nup and last eboot.bin renamed into place: a build stopped halfway never
//      leaves a game eboot.bin without its shaders.
// A .nup dump is not handled yet: the runtime reads only a package's last title, so a dump with its update would need
// the runtime to merge them (nup.c here does) before it can be played in place.
#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "build.h"
#include "nup.h"

#define PART ".pitstop.part"   // the receiver's suffix (ps5_recv.c PART_SUFFIX)
#define ROMFS_MARGIN 0.95      // ps5_prepare_common.py: some dumping tools skip empty files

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

static int is_file(const char *p) {
    struct stat st;
    return !stat(p, &st) && S_ISREG(st.st_mode) && st.st_size > 0;
}

static int is_dir(const char *p) {
    struct stat st;
    return !stat(p, &st) && S_ISDIR(st.st_mode);
}

// ps5_recv.c has_game: exefs/main and romfs.nup or romfs/
static int has_game(const char *dir) {
    char p[4200], q[4200];
    snprintf(p, sizeof p, "%s/exefs/main", dir);
    snprintf(q, sizeof q, "%s/romfs.nup", dir);
    if (!is_file(p)) return 0;
    if (is_file(q)) return 1;
    snprintf(q, sizeof q, "%s/romfs", dir);
    return is_dir(q);
}

typedef struct {
    char id[17], patches[256];
    int number;
    long romfs_files;
} Version;

static int read_versions(const char *kit, Version *v, int max) {
    char p[4200];
    snprintf(p, sizeof p, "%s/versions.txt", kit);
    FILE *f = fopen(p, "r");
    if (!f) return 0;
    int n = 0;
    char line[512];
    while (n < max && fgets(line, sizeof line, f))
        if (sscanf(line, "%16s %d %255s %ld", v[n].id, &v[n].number, v[n].patches, &v[n].romfs_files) == 4) n++;
    fclose(f);
    return n;
}

static int main_build_id(const char *dir, char id[17]) {
    char p[4200];
    snprintf(p, sizeof p, "%s/exefs/main", dir);
    FILE *f = fopen(p, "rb");
    unsigned char h[0x48];
    int ok = f && fread(h, 1, sizeof h, f) == sizeof h && !memcmp(h, "NSO0", 4);
    if (f) fclose(f);
    if (ok)
        for (int i = 0; i < 8; i++) sprintf(id + 2 * i, "%02x", h[0x40 + i]);
    return ok;
}

static int cmp_desc(const void *a, const void *b) {
    unsigned long x = strtoul(*(char *const *)a, NULL, 10), y = strtoul(*(char *const *)b, NULL, 10);
    return x < y ? 1 : x > y ? -1 : 0;
}

// The game folders of a dump: updates/<version>/ newest first, then the dump itself (add_game_tree).
static int game_folders(const char *dump, char cands[][4200], int max) {
    int n = 0;
    char up[4200];
    snprintf(up, sizeof up, "%s/updates", dump);
    DIR *d = opendir(up);
    char *vers[32];
    int nv = 0;
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) && nv < 32) {
            if (e->d_name[0] == '.') continue;
            char c[4200];
            snprintf(c, sizeof c, "%s/%s", up, e->d_name);
            if (has_game(c)) vers[nv++] = strdup(e->d_name);
        }
        closedir(d);
    }
    qsort(vers, (size_t)nv, sizeof *vers, cmp_desc);
    for (int i = 0; i < nv; i++) {
        if (n < max) snprintf(cands[n++], 4200, "%s/%s", up, vers[i]);
        free(vers[i]);
    }
    if (n < max && has_game(dump)) snprintf(cands[n++], 4200, "%s", dump);
    return n;
}

// Files under dir, stopping at enough (ps5_prepare_common.py count_files)
static long count_files(const char *dir, long enough, long n) {
    DIR *d = opendir(dir);
    if (!d) return n;
    struct dirent *e;
    while (n < enough && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char p[4200];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (e->d_type == DT_DIR || (e->d_type == DT_UNKNOWN && is_dir(p))) n = count_files(p, enough, n);
        else n++;
    }
    closedir(d);
    return n;
}

// versions.romfs_mismatch: the RomFS names its game data version in System/Resource/ResourceSizeTable.Product.<n>.*;
// an executable opens only its own number's
static int romfs_numbers(const char *romfs, int *nums, int max) {
    char p[4200];
    int n = 0;
    const char *stem = "ResourceSizeTable.Product.";
    if (is_file(romfs)) {
        Nup nup;
        char err[256];
        if (nupk_open(&nup, romfs, err, sizeof err)) return -1;
        for (size_t i = 0; i < nup.nromfs && n < max; i++)
            if (!strncmp(nup.romfs[i].path, "System/Resource/", 16) && !strncmp(nup.romfs[i].path + 16, stem, strlen(stem)))
                nums[n++] = atoi(nup.romfs[i].path + 16 + strlen(stem));
        nupk_close(&nup);
        return n;
    }
    snprintf(p, sizeof p, "%s/System/Resource", romfs);
    DIR *d = opendir(p);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d)) && n < max)
        if (!strncmp(e->d_name, stem, strlen(stem))) nums[n++] = atoi(e->d_name + strlen(stem));
    closedir(d);
    return n;
}

static int write_text(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    if (!f) return 0;
    int ok = fputs(text, f) >= 0;
    return fclose(f) == 0 && ok;
}

static int copy_file(const char *from, const char *to) {
    FILE *a = fopen(from, "rb"), *b = a ? fopen(to, "wb") : NULL;
    if (!b) {
        if (a) fclose(a);
        return 0;
    }
    char buf[65536];
    size_t n;
    int ok = 1;
    while ((n = fread(buf, 1, sizeof buf, a)) > 0) ok &= fwrite(buf, 1, n, b) == n;
    fclose(a);
    return fclose(b) == 0 && ok;
}

// The game folder of a dump with the newest version the kit knows: its index in vers, -1 when the dump has no game
// folder, -2 when none is a known version.
static int find_game(const Version *vers, int nv, const char *dump, char *game, size_t cap) {
    char (*cands)[4200] = malloc(34 * sizeof *cands);   // the picker and the build may search at once
    int nc = game_folders(dump, cands, 34), best = -1, bestv = -1;
    for (int i = 0; i < nc; i++) {
        char id[17];
        if (!main_build_id(cands[i], id)) continue;
        for (int k = 0; k < nv; k++)
            if (!strcmp(id, vers[k].id) && (bestv < 0 || vers[k].number > vers[bestv].number)) best = i, bestv = k;
    }
    if (best >= 0) snprintf(game, cap, "%s", cands[best]);
    free(cands);
    return best < 0 ? (nc ? -2 : -1) : bestv;
}

int ps5build_find_game(const char *kit, const char *dump, char *game, size_t cap) {
    Version vers[8];
    int nv = read_versions(kit, vers, 8);
    if (!nv || is_file(dump)) return 0;
    int k = find_game(vers, nv, dump, game, cap);
    return k < 0 ? 0 : vers[k].number;
}

int ps5build_game(const GameOptions *o, char *err, size_t errn) {
    double t0 = now();
    Version vers[8];
    int nv = read_versions(o->kit, vers, 8);
    if (!nv) return snprintf(err, errn, "the kit has no versions.txt"), 1;
    if (is_file(o->dump)) return snprintf(err, errn, "a .nup dump cannot be played in place yet: use a dump folder"), 1;
    if (o->progress) o->progress(o->log_ctx, "Checking the dump", 0, 0);

    // 1. the game: of the dump's game folders, the newest version the kit knows
    char game[4200];
    int bestv = find_game(vers, nv, o->dump, game, sizeof game);
    if (bestv < 0)
        return snprintf(err, errn, bestv == -2 ? "no exefs/main of a version this build knows in %s"
                                               : "no exefs/main and romfs/ or romfs.nup in %s",
                        o->dump),
               1;
    const Version *v = &vers[bestv];
    char exefs[4200], romfs[4200];
    snprintf(exefs, sizeof exefs, "%s/exefs", game);
    snprintf(romfs, sizeof romfs, "%s/romfs.nup", game);
    if (!is_file(romfs)) snprintf(romfs, sizeof romfs, "%s/romfs", game);
    say(o->log, o->log_ctx, "game: version %d in %s", v->number, game);
    int nums[16], nn = romfs_numbers(romfs, nums, 16), match = nn <= 0;
    for (int i = 0; i < nn; i++) match |= nums[i] == v->number;
    if (!match) return snprintf(err, errn, "the RomFS in %s is another version's than its exefs/main (%d)", game, v->number), 1;
    if (is_dir(romfs)) {
        long need = (long)(v->romfs_files * ROMFS_MARGIN), got = count_files(romfs, need, 0);
        if (got < need) return snprintf(err, errn, "the RomFS has %ld files, version %d has %ld: an incomplete copy", got,
                                        v->number, v->romfs_files), 1;
    }

    // 2. both halves, into *.pitstop.part
    BuildOptions bo = {o->kit, exefs, o->title_dir, o->lift_jobs, o->compile_jobs, 0, 0, o->log, o->log_ctx,
                       "eboot.bin" PART, o->progress, o->cancel};
    if (ps5build_run(&bo, err, errn)) return 1;
    char spirv_part[4200];
    snprintf(spirv_part, sizeof spirv_part, "%s/spirv.nup" PART, o->title_dir);
    ShaderOptions so = {romfs, exefs, spirv_part, o->shader_jobs, o->log, o->log_ctx, o->progress, o->cancel};
    if (ps5build_shaders(&so, err, errn)) return 1;
    if (o->cancel && *o->cancel) return snprintf(err, errn, "cancelled"), 1;
    if (o->progress) o->progress(o->log_ctx, "Installing", 0, 0);

    // 3. what prepare_ps5.py's link_ps5_eboot writes beside eboot.bin, then the renames
    char p[4200], q[4200], meta[4200];
    snprintf(p, sizeof p, "%s/title/meta.txt", o->kit);
    FILE *mf = fopen(p, "r");
    char title_id[64] = "", port[128] = "", rtid[64] = "", profile[64] = "", key[64], val[128];
    while (mf && fscanf(mf, "%63s %127s", key, val) == 2) {
        if (!strcmp(key, "title_id")) snprintf(title_id, sizeof title_id, "%s", val);
        else if (!strcmp(key, "port_version")) snprintf(port, sizeof port, "%s", val);
        else if (!strcmp(key, "rt_game_id")) snprintf(rtid, sizeof rtid, "%s", val);
        else if (!strcmp(key, "profile")) snprintf(profile, sizeof profile, "%s", val);
    }
    if (mf) fclose(mf);
    if (!rtid[0]) return snprintf(err, errn, "the kit has no title/meta.txt"), 1;
    snprintf(p, sizeof p, "%s/pitstop-game.id", o->title_dir);
    snprintf(meta, sizeof meta, "%s\n", rtid);
    if (!write_text(p, meta)) return snprintf(err, errn, "cannot write %s", p), 1;
    // json.dumps(..., indent=2) + "\n" (the values are plain: no character needs escaping)
    snprintf(meta, sizeof meta,
             "{\n  \"title_id\": \"%s\",\n  \"port_version\": \"%s\",\n  \"rt_game_id\": \"%s\",\n  \"profile\": \"%s\"\n}\n",
             title_id, port, rtid, profile);
    snprintf(p, sizeof p, "%s/pitstop-runtime.json", o->title_dir);
    if (!write_text(p, meta)) return snprintf(err, errn, "cannot write %s", p), 1;
    snprintf(p, sizeof p, "%s/title", o->kit);
    DIR *d = opendir(p);
    struct dirent *e;
    while (d && (e = readdir(d)))
        if (!strncmp(e->d_name, "seq_nodes", 9)) {
            snprintf(p, sizeof p, "%s/title/%s", o->kit, e->d_name);
            snprintf(q, sizeof q, "%s/%s", o->title_dir, e->d_name);
            if (!copy_file(p, q)) {
                closedir(d);
                return snprintf(err, errn, "cannot write %s", q), 1;
            }
        }
    if (d) closedir(d);
    // the dump stays where it is: ps5_game_dir looks in the folders this names (and their updates/<version>/)
    snprintf(p, sizeof p, "%s/pitstop-game-dirs.txt", o->title_dir);
    snprintf(meta, sizeof meta, "%s\n", o->dump);
    if (!write_text(p, meta)) return snprintf(err, errn, "cannot write %s", p), 1;
    // 0777 on everything installed, as an FTP upload and the receiver leave files (ps5_recv.c): with the 0666 a title
    // writes, the console refused to start the built eboot.bin (CE-107750-0, 01/12/2026)
    static const char *const installed[] = {"spirv.nup" PART, "eboot.bin" PART, "mkw.sym", "pitstop-game.id",
                                            "pitstop-runtime.json", "pitstop-game-dirs.txt"};
    for (size_t i = 0; i < sizeof installed / sizeof *installed; i++) {
        snprintf(p, sizeof p, "%s/%s", o->title_dir, installed[i]);
        chmod(p, 0777);
    }
    snprintf(p, sizeof p, "%s/title", o->kit);   // the seq_nodes tables copied above
    DIR *sd = opendir(p);
    while (sd && (e = readdir(sd)))
        if (!strncmp(e->d_name, "seq_nodes", 9)) {
            snprintf(q, sizeof q, "%s/%s", o->title_dir, e->d_name);
            chmod(q, 0777);
        }
    if (sd) closedir(sd);
    snprintf(q, sizeof q, "%s/spirv.nup", o->title_dir);
    if (rename(spirv_part, q)) return snprintf(err, errn, "cannot rename %s", spirv_part), 1;
    snprintf(p, sizeof p, "%s/eboot.bin" PART, o->title_dir);
    snprintf(q, sizeof q, "%s/eboot.bin", o->title_dir);
    if (rename(p, q)) return snprintf(err, errn, "cannot rename %s", p), 1;
    say(o->log, o->log_ctx, "installed version %d into %s in %.0f s", v->number, o->title_dir, now() - t0);
    return 0;
}
