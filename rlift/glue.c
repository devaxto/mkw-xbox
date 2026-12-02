// modules.c, the game code's tables, in C: tools/build/build.py's module_glue (library=False, the PS5 build) for the
// console build, which has no Python. The text must equal build.py's, since the PS5 objects are compared with the
// PC builder's; `rlift glue` prints it for that check.
#include "glue.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "../ps5link/sha256.h"
#include "strbuf.h"

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

char *module_glue(const char *const *mods, int nmods, const char *exefs, int version, char *err, size_t errn) {
    // the ExeFS files build.py hashes: regular files not starting with '.', sorted by name (Python Path order is the
    // name's code points here: one folder, ASCII names)
    DIR *d = opendir(exefs);
    if (!d) return snprintf(err, errn, "cannot open %s", exefs), NULL;
    char **names = NULL;
    size_t nn = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char path[4200];
        struct stat st;
        snprintf(path, sizeof path, "%s/%s", exefs, e->d_name);
        if (stat(path, &st) || !S_ISREG(st.st_mode)) continue;
        names = realloc(names, sizeof *names * (nn + 1));
        names[nn++] = strdup(e->d_name);
    }
    closedir(d);
    qsort(names, nn, sizeof *names, cmp_str);

    Sb b = {0};
    sb_cat(&b, "// Game code tables written by tools/build/build.py; do not edit.\n#include \"gamelib.h\"\n"
               "#include \"layout.h\"\n#if __has_include(\"patches.h\")\n#include \"patches.h\"\n#endif\n\n");
    for (int i = 0; i < nmods; i++)
        sb_printf(&b, "extern const uint64_t %s_fn_addrs[];\nextern const GuestFn %s_fn_ptrs[];\n"
                      "extern const uint64_t %s_fn_count;\n", mods[i], mods[i], mods[i]);
    sb_cat(&b, "\nstatic const RtGameModule modules[] = {\n");
    for (int i = 0; i < nmods; i++) {
        char up[64];
        size_t k = 0;
        for (; mods[i][k] && k < sizeof up - 1; k++)
            up[k] = (char)(mods[i][k] >= 'a' && mods[i][k] <= 'z' ? mods[i][k] - 32 : mods[i][k]);
        up[k] = 0;
        sb_printf(&b, "    {\"%s\", MOD_%s_BASE, MOD_%s_SIZE, %s_fn_addrs, %s_fn_ptrs, &%s_fn_count},\n", mods[i], up, up,
                  mods[i], mods[i], mods[i]);
    }
    sb_cat(&b, "};\n\nstatic const RtFileHash exefs_sha256[] = {\n");
    for (size_t i = 0; i < nn; i++) {
        char path[4200];
        snprintf(path, sizeof path, "%s/%s", exefs, names[i]);
        FILE *f = fopen(path, "rb");
        if (!f) {
            snprintf(err, errn, "cannot read %s", path);
            for (size_t k = 0; k < nn; k++) free(names[k]);
            free(names), free(sb_take(&b));
            return NULL;
        }
        Sha256 s;
        pl_sha256_init(&s);
        static unsigned char buf[1 << 16];
        size_t got;
        while ((got = fread(buf, 1, sizeof buf, f)) > 0) pl_sha256_update(&s, buf, got);
        fclose(f);
        unsigned char dg[32];
        pl_sha256_final(&s, dg);
        char hex[65];
        for (int k = 0; k < 32; k++) sprintf(hex + 2 * k, "%02x", dg[k]);
        // json.dumps of an ASCII name without quotes or backslashes is the name in quotes
        sb_printf(&b, "    {\"%s\", \"%s\"},\n", names[i], hex);
        free(names[i]);
    }
    free(names);
    sb_cat(&b, "};\n\n#ifdef RT_PATCH_COUNT\nstatic const RtPatchSet patch_sets[] = {\n#define X(i, n, e, d) {#n, e, d},\n"
               "    RT_PATCH_SETS(X)\n#undef X\n};\n#else\n#define RT_PATCH_COUNT 0\n#define RT_PATCH_PAGE 0\n"
               "static const RtPatchSet *const patch_sets = 0;\n#endif\n#if defined(RT_IMAGE_PATCH_COUNT) && RT_IMAGE_PATCH_COUNT\n"
               "static const RtImagePatch image_patches[] = {\n#define X(m, off, b, n) {m, off, (const uint8_t *)b, n},\n"
               "    RT_IMAGE_PATCHES(X)\n#undef X\n};\n#else\n#undef RT_IMAGE_PATCH_COUNT\n#define RT_IMAGE_PATCH_COUNT 0\n"
               "static const RtImagePatch *const image_patches = 0;\n#endif\n\nvolatile int g_fnprof;\n"
               "uint8_t rt_patch_on[RT_MAX_PATCH_SETS];\n\n"
               "static const RtGame game = {RT_GAME_ABI, RT_GAME_ID, modules, sizeof modules / sizeof *modules,\n"
               "                            exefs_sha256, sizeof exefs_sha256 / sizeof *exefs_sha256, patch_sets,\n");
    sb_printf(&b, "                            RT_PATCH_COUNT, RT_PATCH_PAGE, %d, &g_fnprof, rt_patch_on,\n", version);
    sb_cat(&b, "                            image_patches, RT_IMAGE_PATCH_COUNT};\n\n"
               "const RtGame *rt_game_builtin(void) { return &game; }\n");
    return sb_take(&b);
}
