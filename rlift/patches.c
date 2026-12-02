// C port of the parts of recomp/patches.py the generator uses (see patches.h). Error messages follow the Python's.
#include "patches.h"
#include "strbuf.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PAGE 0x1000ull
#define MARKER_TAIL "GENERATED_FROM_GAME_CODE"   // printed after "MKW_RECOMP_" (emitter.h says why)

void patches_empty(PatchTable *t) { memset(t, 0, sizeof *t); }

static int find_set(const PatchTable *t, const char *name) {
    for (int i = 0; i < t->nsets; i++)
        if (!strcmp(t->sets[i].name, name)) return i;
    return -1;
}

static const ModuleSlot *find_mod(const ModuleSlot *mods, int n, const char *name) {
    for (int i = 0; i < n; i++)
        if (!strcmp(mods[i].name, name)) return &mods[i];
    return NULL;
}

static int parse_hex(const char *s, uint64_t *v) {
    char *e;
    if (!*s) return -1;
    *v = strtoull(s, &e, 16);
    return *e ? -1 : 0;
}

int patches_load(PatchTable *t, const char *path, const ModuleSlot *mods, int nmods, char *err, size_t errlen) {
    memset(t, 0, sizeof *t);
    FILE *f = fopen(path, "r");
    if (!f) return snprintf(err, errlen, "%s: cannot open", path), -1;
    char line[8192];   // fgets, not getline: the PS5 title's libc headers do not declare getline
    int no = 0;
    while (fgets(line, sizeof line, f)) {
        no++;
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        char *fld[64];
        int nf = 0;
        for (char *tok = strtok(line, " \t\r\n\v\f"); tok && nf < 64; tok = strtok(NULL, " \t\r\n\v\f")) fld[nf++] = tok;
        if (!nf) continue;
        char where[600];
        snprintf(where, sizeof where, "%s:%d", path, no);
        if (!strcmp(fld[0], "set") && nf == 4) {
            if (find_set(t, fld[1]) >= 0) return snprintf(err, errlen, "%s: set %s defined twice", where, fld[1]), -1;
            t->sets = realloc(t->sets, sizeof *t->sets * (size_t)(t->nsets + 1));
            PatchSet *s = &t->sets[t->nsets++];
            snprintf(s->name, sizeof s->name, "%s", fld[1]);
            snprintf(s->env, sizeof s->env, "%s", fld[2]);
            s->dflt = atoi(fld[3]);
        } else if (!strcmp(fld[0], "site") && nf >= 6) {
            int k = find_set(t, fld[1]);
            if (k < 0) return snprintf(err, errlen, "%s: unknown set %s", where, fld[1]), -1;
            if (!find_mod(mods, nmods, fld[2])) return snprintf(err, errlen, "%s: module %s not in the layout", where, fld[2]), -1;
            uint64_t off, orig;
            if (parse_hex(fld[3], &off) || parse_hex(fld[4], &orig)) return snprintf(err, errlen, "%s: bad hex", where), -1;
            if (nf - 5 > 16) return snprintf(err, errlen, "%s: more than 16 replacement words", where), -1;
            for (int i = 0; i < t->nsites; i++)
                if (!strcmp(t->sites[i].module, fld[2]) && t->sites[i].off == off)
                    return snprintf(err, errlen, "%s: %s+%#llx patched twice", where, fld[2], (unsigned long long)off), -1;
            for (int i = 0; i < t->nspans; i++)
                if (!strcmp(t->spans[i].module, fld[2]) && t->spans[i].off <= off && off < t->spans[i].off + 4ull * (unsigned)t->spans[i].nwords)
                    return snprintf(err, errlen, "%s: %s+%#llx is both a site and in a span", where, fld[2], (unsigned long long)off), -1;
            t->sites = realloc(t->sites, sizeof *t->sites * (size_t)(t->nsites + 1));
            PatchSite *s = &t->sites[t->nsites++];
            memset(s, 0, sizeof *s);
            snprintf(s->module, sizeof s->module, "%s", fld[2]);
            s->off = off, s->set = k, s->orig = (uint32_t)orig, s->nrepl = nf - 5;
            for (int i = 0; i < s->nrepl; i++) {
                s->page_reg[i] = -1;
                if (!strncmp(fld[5 + i], "@page:x", 7)) {
                    s->page_reg[i] = atoi(fld[5 + i] + 7);
                } else {
                    uint64_t w;
                    if (parse_hex(fld[5 + i], &w)) return snprintf(err, errlen, "%s: bad hex", where), -1;
                    s->repl[i] = (uint32_t)w;
                }
            }
        } else if (!strcmp(fld[0], "span") && nf >= 6) {
            int k = find_set(t, fld[1]);
            if (k < 0) return snprintf(err, errlen, "%s: unknown set %s", where, fld[1]), -1;
            if (!find_mod(mods, nmods, fld[2])) return snprintf(err, errlen, "%s: module %s not in the layout", where, fld[2]), -1;
            uint64_t off;
            if (parse_hex(fld[3], &off)) return snprintf(err, errlen, "%s: bad hex", where), -1;
            int nw = nf - 4;
            for (int i = 0; i < t->nspans; i++) {
                PatchSpan *o = &t->spans[i];
                if (strcmp(o->module, fld[2])) continue;
                if (o->off == off) return snprintf(err, errlen, "%s: %s+%#llx spanned twice", where, fld[2], (unsigned long long)off), -1;
                if (off < o->off + 4ull * (unsigned)o->nwords && o->off < off + 4ull * (unsigned)nw)
                    return snprintf(err, errlen, "%s: %s+%#llx overlaps the span at %#llx", where, fld[2], (unsigned long long)off, (unsigned long long)o->off), -1;
            }
            for (int i = 0; i < t->nsites; i++)
                if (!strcmp(t->sites[i].module, fld[2]) && off <= t->sites[i].off && t->sites[i].off < off + 4ull * (unsigned)nw)
                    return snprintf(err, errlen, "%s: %s+%#llx is both a site and in a span", where, fld[2], (unsigned long long)t->sites[i].off), -1;
            t->spans = realloc(t->spans, sizeof *t->spans * (size_t)(t->nspans + 1));
            PatchSpan *s = &t->spans[t->nspans++];
            snprintf(s->module, sizeof s->module, "%s", fld[2]);
            s->off = off, s->set = k, s->nwords = nw;
            s->words = malloc(sizeof *s->words * (size_t)nw);
            for (int i = 0; i < nw; i++) {
                uint64_t w;
                if (parse_hex(fld[4 + i], &w)) return snprintf(err, errlen, "%s: bad hex", where), -1;
                s->words[i] = (uint32_t)w;
            }
        } else if (!strcmp(fld[0], "spin") && nf >= 4) {
            if (!find_mod(mods, nmods, fld[1])) return snprintf(err, errlen, "%s: module %s not in the layout", where, fld[1]), -1;
            uint64_t head;
            if (parse_hex(fld[2], &head)) return snprintf(err, errlen, "%s: bad hex", where), -1;
            for (int i = 3; i < nf; i++) {
                uint64_t b;
                if (parse_hex(fld[i], &b)) return snprintf(err, errlen, "%s: bad hex", where), -1;
                for (int q = 0; q < t->nspins; q++)
                    if (!strcmp(t->spins[q].module, fld[1]) && t->spins[q].back == b)
                        return snprintf(err, errlen, "%s: %s+%#llx is a back-edge twice", where, fld[1], (unsigned long long)b), -1;
                t->spins = realloc(t->spins, sizeof *t->spins * (size_t)(t->nspins + 1));
                PatchSpin *s = &t->spins[t->nspins++];
                snprintf(s->module, sizeof s->module, "%s", fld[1]);
                s->back = b, s->head = head;
            }
        } else {
            return snprintf(err, errlen, "%s: cannot parse", where), -1;
        }
    }
    fclose(f);
    const ModuleSlot *main_ = find_mod(mods, nmods, "main");
    if (!main_) return snprintf(err, errlen, "no main module"), -1;
    t->page = (main_->base + main_->size + PAGE - 1) & ~(PAGE - 1);
    uint64_t nxt = 0;
    for (int i = 0; i < nmods; i++)
        if (mods[i].base > main_->base && (!nxt || mods[i].base < nxt)) nxt = mods[i].base;
    if (nxt && t->page + PAGE > nxt)
        return snprintf(err, errlen, "no room for the patch page after main (%#llx)", (unsigned long long)t->page), -1;
    return 0;
}

static uint64_t branch_target(uint32_t w, uint64_t a, int *ok) {
    *ok = 1;
    if (w >> 26 == 0x05) return a + (uint64_t)((((int64_t)(w & 0x3FFFFFF) ^ 0x2000000) - 0x2000000) * 4);
    if ((w & 0xFF000010) == 0x54000000 || (w & 0x7E000000) == 0x34000000)
        return a + (uint64_t)((((int64_t)((w >> 5) & 0x7FFFF) ^ 0x40000) - 0x40000) * 4);
    if ((w & 0x7E000000) == 0x36000000) return a + (uint64_t)((((int64_t)((w >> 5) & 0x3FFF) ^ 0x2000) - 0x2000) * 4);
    *ok = 0;
    return 0;
}

int patches_check(const PatchTable *t, const Module *m, char *err, size_t errlen) {
    for (int i = 0; i < t->nsites; i++) {
        const PatchSite *s = &t->sites[i];
        if (strcmp(s->module, m->name)) continue;
        uint64_t a = m->base + s->off;
        if (!module_in_text(m, a)) return snprintf(err, errlen, "%s+%#llx: patch site outside .text", m->name, (unsigned long long)s->off), -1;
        uint32_t have = module_word(m, a);
        if (have != s->orig)
            return snprintf(err, errlen, "%s+%#llx: module has %08x, the patch expects %08x", m->name, (unsigned long long)s->off, have, s->orig), -1;
    }
    for (int i = 0; i < t->nspans; i++) {
        const PatchSpan *s = &t->spans[i];
        if (strcmp(s->module, m->name)) continue;
        for (int k = 0; k < s->nwords; k++) {
            uint64_t a = m->base + s->off + 4ull * (unsigned)k;
            if (!module_in_text(m, a)) return snprintf(err, errlen, "%s+%#llx: patch span outside .text", m->name, (unsigned long long)s->off), -1;
            uint32_t have = module_word(m, a);
            if (have != s->words[k])
                return snprintf(err, errlen, "%s+%#llx: module has %08x, the span expects %08x", m->name, (unsigned long long)(s->off + 4ull * (unsigned)k), have, s->words[k]), -1;
        }
    }
    for (int i = 0; i < t->nspins; i++) {
        const PatchSpin *s = &t->spins[i];
        if (strcmp(s->module, m->name)) continue;
        uint64_t a = m->base + s->back;
        int ok = 0;
        uint64_t tg = module_in_text(m, a) ? branch_target(module_word(m, a), a, &ok) : 0;
        if (!ok || tg != m->base + s->head)
            return snprintf(err, errlen, "%s+%#llx: not a direct branch to the spin wait head %s+%#llx", m->name, (unsigned long long)s->back, m->name, (unsigned long long)s->head), -1;
    }
    return 0;
}

char *patches_header(const PatchTable *t) {
    Sb b = {0};
    sb_printf(&b, "// MKW_RECOMP_%s: code patch sets, generated by recomp/gen.py --patches. Do not edit or commit.\n",
              MARKER_TAIL);
    sb_cat(&b, "#pragma once\n\n");
    sb_printf(&b, "#define RT_PATCH_COUNT %d\n", t->nsets);
    if (t->page) sb_printf(&b, "#define RT_PATCH_PAGE %#llxull\n", (unsigned long long)t->page);
    else sb_cat(&b, "#define RT_PATCH_PAGE 0x0ull\n");   // Python's f'{0:#x}' is "0x0"
    sb_cat(&b, "// X(index, name, env switch, default)\n");
    sb_cat(&b, "#define RT_PATCH_SETS(X) ");
    for (int i = 0; i < t->nsets; i++)
        sb_printf(&b, "%sX(%d, %s, \"%s\", %d)", i ? " " : "", i, t->sets[i].name, t->sets[i].env, t->sets[i].dflt);
    sb_cat(&b, "\n\n");
    sb_cat(&b, "// the enabled code mods' bytes (gen.py --image): X(module, offset, \"bytes\", count)\n");
    sb_cat(&b, "#define RT_IMAGE_PATCH_COUNT 0\n");
    sb_cat(&b, "#define RT_IMAGE_PATCHES(X) \n");
    return sb_take(&b);
}

static uint32_t adrp(uint64_t pc, uint64_t target, int rd, int *ok) {
    int64_t imm = (int64_t)(target >> 12) - (int64_t)(pc >> 12);
    *ok = imm >= -(1 << 20) && imm < (1 << 20);
    uint64_t u = (uint64_t)imm & 0x1FFFFF;
    return 0x90000000u | (uint32_t)(u & 3) << 29 | (uint32_t)(u >> 2) << 5 | (uint32_t)rd;
}

static int cmp_site(const void *a, const void *b) {
    const SiteAt *x = a, *y = b;
    return (x->a > y->a) - (x->a < y->a);
}
static int cmp_spin(const void *a, const void *b) {
    const SpinAt *x = a, *y = b;
    return (x->back > y->back) - (x->back < y->back);
}
static int cmp_span(const void *a, const void *b) {
    const SpanAt *x = a, *y = b;
    return (x->start > y->start) - (x->start < y->start);
}

int mod_patches(const PatchTable *t, const char *name, uint64_t base, ModPatches *o, char *err, size_t errlen) {
    memset(o, 0, sizeof *o);
    o->sites = malloc(sizeof *o->sites * (size_t)(t->nsites + 1));
    for (int i = 0; i < t->nsites; i++) {
        const PatchSite *s = &t->sites[i];
        if (strcmp(s->module, name)) continue;
        SiteAt *at = &o->sites[o->nsites++];
        at->a = base + s->off, at->set = s->set, at->nwords = s->nrepl;
        for (int k = 0; k < s->nrepl; k++) {
            if (s->page_reg[k] < 0) {
                at->words[k] = s->repl[k];
            } else {
                int ok;
                at->words[k] = adrp(at->a, t->page, s->page_reg[k], &ok);
                if (!ok) return snprintf(err, errlen, "%#llx: patch page %#llx out of ADRP range", (unsigned long long)at->a, (unsigned long long)t->page), -1;
            }
        }
    }
    qsort(o->sites, (size_t)o->nsites, sizeof *o->sites, cmp_site);
    o->spins = malloc(sizeof *o->spins * (size_t)(t->nspins + 1));
    for (int i = 0; i < t->nspins; i++)
        if (!strcmp(t->spins[i].module, name)) o->spins[o->nspins++] = (SpinAt){base + t->spins[i].back, base + t->spins[i].head};
    qsort(o->spins, (size_t)o->nspins, sizeof *o->spins, cmp_spin);
    o->spans = malloc(sizeof *o->spans * (size_t)(t->nspans + 1));
    for (int i = 0; i < t->nspans; i++)
        if (!strcmp(t->spans[i].module, name))
            o->spans[o->nspans++] = (SpanAt){base + t->spans[i].off, base + t->spans[i].off + 4ull * (unsigned)t->spans[i].nwords, t->spans[i].set};
    qsort(o->spans, (size_t)o->nspans, sizeof *o->spans, cmp_span);
    return 0;
}

const SiteAt *site_at(const ModPatches *p, uint64_t a) {
    int lo = 0, hi = p->nsites;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (p->sites[mid].a < a) lo = mid + 1;
        else hi = mid;
    }
    return lo < p->nsites && p->sites[lo].a == a ? &p->sites[lo] : NULL;
}

int spin_head(const ModPatches *p, uint64_t a, uint64_t *head) {
    int lo = 0, hi = p->nspins;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (p->spins[mid].back < a) lo = mid + 1;
        else hi = mid;
    }
    if (lo < p->nspins && p->spins[lo].back == a) return *head = p->spins[lo].head, 1;
    return 0;
}

const SpanAt *span_at(const ModPatches *p, uint64_t a) {
    for (int i = 0; i < p->nspans; i++)
        if (p->spans[i].start == a) return &p->spans[i];
    return NULL;
}
