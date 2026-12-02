// PS5 module writer: lld's position-independent ELF (sections intact) -> the dynamic executable a PS5 loads
// (ELF type 0xfe10, OS ABI 9), which self.c then wraps.
//
// The format was learned from the output of PS5_Vulkan's ps5-native-tool (`link`, GPL: format facts only, no code);
// selfcheck.py proves this writer gives the same bytes. What changes from lld's image:
//   - Imports. Every dynamic symbol must be an import. Each gets a module: the first module named by DT_NEEDED whose
//     SDK stub exports it. Its name becomes "NID#L#M": NID = the first 8 bytes of SHA-1(name + a fixed 16-byte
//     suffix), reversed, in base64 ('/' written '-'), 11 characters; L and M = library and module numbers in a
//     base-64 digit string. The hash table (SysV, nbucket = nchain = symbol count) hashes "NID#library#module".
//   - The dynamic table moves out of the loaded image into its own segment after the data, with the strings,
//     symbols, PLT relocations, relocations, hash and a GNU build-ID note, and uses the PS5's tags for needed
//     modules and libraries.
//   - The RELRO segment gains the process parameters ("ORBI", the SDK versions) and six parameter blocks for the
//     runtime libraries (+ a heap-size word), with 8 relative relocations that point the blocks at each other.
//   - Fixed program headers (14), a "PATH" comment with the file name, version records per component, and a
//     trailing note whose first 8 bytes of description are the build ID too.
#include "module.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sha1.h"
#include "zalloc.h"

#define PAGE 0x4000ull
#define SHT_NOBITS 8u
#define SHT_DYNSYM 11u
#define SHT_DYNAMIC 6u
#define SHF_WRITE 1u
#define SHF_ALLOC 2u
#define SHF_EXEC 4u
#define SHF_TLS 0x400u

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)rd16(p) | (uint32_t)rd16(p + 2) << 16; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, (uint16_t)v), wr16(p + 2, (uint16_t)(v >> 16)); }
static void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)v), wr32(p + 4, (uint32_t)(v >> 32)); }
static void wr32be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v;
}
static uint64_t up(uint64_t v, uint64_t a) { return a <= 1 ? v : (v + a - 1) / a * a; }
static uint64_t max64(uint64_t a, uint64_t b) { return a > b ? a : b; }
static uint64_t min64(uint64_t a, uint64_t b) { return a < b ? a : b; }

static void fail(char *err, size_t errn, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, errn, fmt, ap);
    va_end(ap);
}

// ---- ELF sections ----

typedef struct {
    const char *name;
    uint32_t type, link;
    uint64_t flags, addr, off, size, align, entsize;
    const uint8_t *data;   // NULL for NOBITS
} Sec;

typedef struct {
    Sec *s;
    size_t n;
} Secs;

static int read_sections(const uint8_t *e, size_t n, Secs *out, char *err, size_t errn) {
    if (n < 0x40 || rd32(e) != 0x464c457fu || e[4] != 2) return fail(err, errn, "not a 64-bit ELF"), 0;
    uint64_t shoff = rd64(e + 0x28);
    size_t shn = rd16(e + 0x3c), shstr = rd16(e + 0x3e);
    if (rd16(e + 0x3a) != 0x40 || shoff > n || shn > (n - shoff) / 0x40 || shstr >= shn)
        return fail(err, errn, "bad section header table"), 0;
    const uint8_t *strs = e + rd64(e + shoff + shstr * 0x40 + 0x18);
    out->s = zcalloc(shn ? shn : 1, sizeof *out->s);
    out->n = shn;
    for (size_t i = 0; i < shn; i++) {
        const uint8_t *h = e + shoff + i * 0x40;
        Sec *s = &out->s[i];
        s->name = (const char *)strs + rd32(h);
        s->type = rd32(h + 4), s->flags = rd64(h + 8), s->addr = rd64(h + 0x10), s->off = rd64(h + 0x18);
        s->size = rd64(h + 0x20), s->link = rd32(h + 0x28), s->align = rd64(h + 0x30), s->entsize = rd64(h + 0x38);
        if (!s->align) s->align = 1;
        if (s->type != SHT_NOBITS && s->type != 0) {
            if (s->off > n || s->size > n - s->off) return fail(err, errn, "section %s reaches past the file", s->name), 0;
            s->data = e + s->off;
        }
    }
    return 1;
}

static const Sec *find(const Secs *ss, const char *name) {
    for (size_t i = 0; i < ss->n; i++)
        if (!strcmp(ss->s[i].name, name)) return &ss->s[i];
    return NULL;
}

static int starts(const char *s, const char *p) { return !strncmp(s, p, strlen(p)); }

// Sections the PS5 module rebuilds in its dynamic segment (lld's copies are dropped).
static int is_meta(const char *n) {
    return !strcmp(n, ".dynstr") || !strcmp(n, ".dynsym") || !strcmp(n, ".dynamic") || !strcmp(n, ".hash") ||
           !strcmp(n, ".gnu.hash") || starts(n, ".rela.");
}

static int is_relro(const char *n) {
    return !strcmp(n, ".got") || !strcmp(n, ".got.plt") || starts(n, ".data.rel.ro") || starts(n, ".preinit_array") ||
           starts(n, ".init_array") || starts(n, ".fini_array");
}

static char *dupstr(const char *s) {
    size_t l = strlen(s) + 1;
    char *d = malloc(l);
    memcpy(d, s, l);
    return d;
}

static char *soname_norm(const char *s) {   // ".sprx" -> ".prx"
    char *d = dupstr(s);
    size_t l = strlen(d);
    if (l >= 5 && !strcmp(d + l - 5, ".sprx")) memmove(d + l - 5, ".prx", 5);
    return d;
}

static char *module_of(const char *soname) {   // after the last '/' or '\', up to the first '.'
    const char *b = soname;
    for (const char *p = soname; *p; p++)
        if (*p == '/' || *p == '\\') b = p + 1;
    size_t l = strcspn(b, ".");
    char *d = malloc(l + 1);
    memcpy(d, b, l);
    d[l] = 0;
    return d;
}

int stub_read(const uint8_t *so, size_t n, Ps5Stub *out, char *err, size_t errn) {
    memset(out, 0, sizeof *out);
    Secs ss;
    if (!read_sections(so, n, &ss, err, errn)) return 0;
    const Sec *sym = NULL, *dyn = NULL;
    for (size_t i = 0; i < ss.n; i++) {
        if (ss.s[i].type == SHT_DYNSYM) sym = &ss.s[i];
        if (ss.s[i].type == SHT_DYNAMIC) dyn = &ss.s[i];
    }
    if (!sym || !dyn || dyn->link >= ss.n || dyn->entsize != 16 || sym->link >= ss.n) {
        free(ss.s);
        return fail(err, errn, "the stub has no dynamic symbols or table"), 0;
    }
    const char *dstr = (const char *)ss.s[dyn->link].data, *sstr = (const char *)ss.s[sym->link].data;
    for (uint64_t at = 0; at + 16 <= dyn->size; at += 16) {
        uint64_t tag = rd64(dyn->data + at);
        if (!tag) break;
        if (tag == 14) out->soname = soname_norm(dstr + rd64(dyn->data + at + 8));   // DT_SONAME
    }
    if (!out->soname) {
        free(ss.s);
        return fail(err, errn, "the stub has no SONAME"), 0;
    }
    out->module = module_of(out->soname);
    out->exports = zcalloc(sym->size / 24 + 1, sizeof *out->exports);
    for (uint64_t at = 0; at + 24 <= sym->size; at += 24) {
        const uint8_t *p = sym->data + at;
        unsigned bind = p[4] >> 4;
        const char *name = sstr + rd32(p);
        if (rd16(p + 6) != 0 && (bind == 1 || bind == 2) && *name) out->exports[out->nexports++] = dupstr(name);
    }
    free(ss.s);
    return 1;
}

void stub_free(Ps5Stub *s) {
    for (size_t i = 0; i < s->nexports; i++) free(s->exports[i]);
    free(s->exports), free(s->soname), free(s->module);
    memset(s, 0, sizeof *s);
}

// ---- small builders ----

typedef struct {
    uint8_t *b;
    size_t n, cap;
} Buf;

static void put(Buf *b, const void *p, size_t n) {
    if (b->n + n > b->cap) {
        while (b->n + n > b->cap) b->cap = b->cap ? b->cap * 2 : 4096;
        b->b = realloc(b->b, b->cap);
    }
    memcpy(b->b + b->n, p, n);
    b->n += n;
}

// The dynamic string table: one copy of each string, in first-use order, after a leading NUL.
typedef struct {
    Buf data;
    uint32_t *offs;
    size_t n, cap;
} Strs;

static uint32_t str_add(Strs *t, const char *s) {
    for (size_t i = 0; i < t->n; i++)
        if (!strcmp((const char *)t->data.b + t->offs[i], s)) return t->offs[i];
    if (t->n == t->cap) t->offs = realloc(t->offs, sizeof *t->offs * (t->cap = t->cap ? t->cap * 2 : 64));
    uint32_t off = (uint32_t)t->data.n;
    put(&t->data, s, strlen(s) + 1);
    t->offs[t->n++] = off;
    return off;
}

// A symbol's NID: SHA-1 of the name and a fixed suffix, first 8 bytes reversed, base64 of the 64 bits as 11 digits
// (the last digit takes the final 4 bits shifted up), '/' written '-'.
static void nid(const char *name, char out[12]) {
    static const uint8_t suffix[16] = {0x51, 0x8d, 0x64, 0xa6, 0x35, 0xde, 0xd8, 0xc1,
                                       0xe6, 0xb0, 0x39, 0xb1, 0xc3, 0xe5, 0x52, 0x30};
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    Sha1 s;
    uint8_t d[20];
    pl_sha1_init(&s);
    pl_sha1_update(&s, name, strlen(name));
    pl_sha1_update(&s, suffix, sizeof suffix);
    pl_sha1_final(&s, d);
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = v << 8 | d[i];
    for (int i = 0; i < 10; i++) out[i] = b64[(v >> (58 - 6 * i)) & 63];
    out[10] = b64[(v << 2) & 63];
    out[11] = 0;
}

static void encode_id(int id, char *out) {   // base-64 digits, most significant first; 0 is "A"
    static const char a[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    char tmp[16];
    int n = 0;
    if (!id) tmp[n++] = 'A';
    for (; id > 0; id /= 64) tmp[n++] = a[id % 64];
    for (int i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
    out[n] = 0;
}

static uint32_t elf_hash(const char *s) {
    uint32_t h = 0;
    for (; *s; s++) {
        h = (h << 4) + (uint8_t)*s;
        uint32_t g = h & 0xf0000000u;
        if (g) h ^= g >> 24;
        h &= ~g;
    }
    return h;
}

static void dyn_put(Buf *b, uint64_t tag, uint64_t value) {
    uint8_t e[16];
    wr64(e, tag), wr64(e + 8, value);
    put(b, e, 16);
}

static uint64_t dyn_value(const Sec *d, uint64_t tag) {
    for (uint64_t at = 0; at + 16 <= d->size; at += 16) {
        uint64_t t = rd64(d->data + at);
        if (t == tag) return rd64(d->data + at + 8);
        if (!t) break;
    }
    return 0;
}

typedef struct {
    uint32_t type, flags;
    uint64_t off, addr, filesz, memsz, align;
} Phdr;

// Parameter blocks after the process parameters: six blocks, each starting with its size (and a count for some),
// then a heap-size word (all ones) and a u32 1.
static const uint64_t BLOCK_SIZE[6] = {0xa8, 0x38, 0x10, 0x78, 0xc0, 0x38};
static const uint64_t BLOCK_COUNT[6] = {0x000000010000000eull, 0, 0, 2, 3, 1};

uint8_t *module_write(const uint8_t *e, size_t n, const Ps5Stub *stubs, size_t nstubs, const ModuleOptions *o,
                      size_t *out_n, char *err, size_t errn) {
    Secs ss = {0};
    uint8_t *out = NULL;
    const Ps5Stub **order = NULL, **prov = NULL;
    Strs strs = {0};
    Buf dynamic = {0}, version = {0};
    uint8_t *dsyms = NULL, *hash = NULL, *rela = NULL;
    char **hnames = NULL;
    size_t nsym = 0, norder = 0;
#define FAIL(...) do { fail(err, errn, __VA_ARGS__); goto done; } while (0)
    if (!read_sections(e, n, &ss, err, errn)) goto done;
    if (rd16(e + 0x10) != 3) FAIL("not an ELF shared image (lld -pie output)");
    const Sec *text = find(&ss, ".text"), *dsrc = find(&ss, ".dynamic"), *got = find(&ss, ".got");
    const Sec *ehh = find(&ss, ".eh_frame_hdr"), *dsym = NULL;
    if (!text || !dsrc || !got) FAIL("the image lacks .text, .dynamic or .got");
    if (!(text->flags & SHF_EXEC) || text->addr != 0 || text->off < PAGE) FAIL("unexpected .text layout");
    if (dsrc->entsize != 16) FAIL("unexpected .dynamic layout");
    for (size_t i = 0; i < ss.n; i++)
        if (ss.s[i].type == SHT_DYNSYM) dsym = &ss.s[i];
    if (!dsym || dsym->link >= ss.n) FAIL("the image has no dynamic symbol table");
    const char *dsymstr = (const char *)ss.s[dsym->link].data;
    nsym = dsym->size / 24;

    // Segment extents from the sections.
    uint64_t file_end = PAGE, text_end = text->addr + text->size, ro_start = UINT64_MAX, ro_end = 0;
    uint64_t relro_start = UINT64_MAX, relro_cend = 0, data_start = dsrc->addr, data_end = data_start + 8;
    uint64_t data_send = data_start + 8, tls_start = 0, tls_fend = 0, tls_mend = 0, tls_align = 0x20;
    for (size_t i = 0; i < ss.n; i++) {
        const Sec *s = &ss.s[i];
        if (!(s->flags & SHF_ALLOC)) continue;
        if (s->type != SHT_NOBITS) file_end = max64(file_end, s->off + s->size);
        if (!strcmp(s->name, ".dynamic")) continue;
        uint64_t end = s->addr + s->size;
        if (s->flags & SHF_EXEC) text_end = max64(text_end, end);
        else if (s->flags & SHF_TLS) {
            tls_start = tls_start ? min64(tls_start, s->addr) : s->addr;
            tls_mend = max64(tls_mend, end);
            if (s->type != SHT_NOBITS) tls_fend = max64(tls_fend, end);
            tls_align = max64(tls_align, s->align);
        } else if (is_relro(s->name)) {
            relro_start = min64(relro_start, s->addr);
            relro_cend = max64(relro_cend, end);
        } else if ((s->flags & SHF_WRITE) || s->type == SHT_NOBITS) {
            data_start = min64(data_start, s->addr);
            data_end = max64(data_end, end);
            if (s->type != SHT_NOBITS) data_send = max64(data_send, end);
        } else if (!is_meta(s->name)) {
            ro_start = min64(ro_start, s->addr);
            ro_end = max64(ro_end, end);
        }
    }
    if (relro_start == UINT64_MAX) FAIL("the image has no GOT/RELRO region");
    if (ro_start == UINT64_MAX) ro_start = ro_end = up(text_end, PAGE);

    uint64_t blocks_size = 0, block_off[6];
    for (int i = 0; i < 6; i++) block_off[i] = blocks_size, blocks_size += BLOCK_SIZE[i];
    uint64_t heap_size = blocks_size, heap_ext = blocks_size + 8, blocks_len = blocks_size + 16;
    uint64_t proc_addr = up(max64(relro_cend, ro_end > relro_start ? ro_end : 0), 8);
    uint64_t blocks_addr = up(proc_addr + 0x60, 8), relro_end = blocks_addr + blocks_len;
    if (relro_end > data_start) FAIL("no room for the process parameters before the data");

    // Modules: one per DT_NEEDED, in order; each is also its own library.
    order = zcalloc(dsrc->size / 16 + 1, sizeof *order);
    const char *dstr = (const char *)ss.s[dsrc->link < ss.n ? dsrc->link : 0].data;
    for (uint64_t at = 0; at + 16 <= dsrc->size; at += 16) {
        uint64_t tag = rd64(dsrc->data + at);
        if (!tag) break;
        if (tag != 1) continue;
        char *need = soname_norm(dstr + rd64(dsrc->data + at + 8));
        const Ps5Stub *p = NULL;
        for (size_t k = 0; k < nstubs && !p; k++)
            if (!strcmp(stubs[k].soname, need)) p = &stubs[k];
        if (!p) {
            fail(err, errn, "no SDK stub for needed module %s", need);
            free(need);
            goto done;
        }
        free(need);
        order[norder++] = p;
    }
    prov = zcalloc(nsym + 1, sizeof *prov);
    for (size_t i = 1; i < nsym; i++) {
        const uint8_t *p = dsym->data + i * 24;
        const char *name = dsymstr + rd32(p);
        if (rd16(p + 6) != 0) FAIL("dynamic symbol %s is defined: modules that export are not supported", name);
        for (size_t m = 0; m < norder && !prov[i]; m++)
            for (size_t k = 0; k < order[m]->nexports; k++)
                if (!strcmp(order[m]->exports[k], name)) {
                    prov[i] = order[m];
                    break;
                }
        if (!prov[i]) FAIL("no SDK stub exports %s", name);
    }

    put(&strs.data, "", 1);   // the leading NUL (not an entry: an empty name would get a string of its own)
    uint32_t *mod_soname = zcalloc(norder + 1, 4), *mod_name = zcalloc(norder + 1, 4), *lib_name = zcalloc(norder + 1, 4);
    for (size_t m = 0; m < norder; m++) {
        mod_soname[m] = str_add(&strs, order[m]->soname);
        mod_name[m] = str_add(&strs, order[m]->module);
        lib_name[m] = str_add(&strs, order[m]->module);
    }
    const char *fname = o->file_name ? o->file_name : "eboot.elf";
    uint32_t fname_off = str_add(&strs, fname);
    char *mname = dupstr(fname), *dot = strrchr(mname, '.');
    if (dot) *dot = 0;
    uint32_t mname_off = str_add(&strs, mname);
    free(mname);

    dsyms = zcalloc(nsym ? nsym : 1, 24);
    hnames = zcalloc(nsym ? nsym : 1, sizeof *hnames);
    for (size_t i = 1; i < nsym; i++) {
        const uint8_t *p = dsym->data + i * 24;
        size_t m = 0;
        while (order[m] != prov[i]) m++;
        char id[12], lib[16], mod[16], mangled[64];
        nid(dsymstr + rd32(p), id);
        encode_id((int)m, lib), encode_id((int)m + 1, mod);
        snprintf(mangled, sizeof mangled, "%s#%s#%s", id, lib, mod);
        uint8_t *q = dsyms + i * 24;
        wr32(q, str_add(&strs, mangled));
        memcpy(q + 4, p + 4, 20);   // info, other, section, value, size as lld wrote them
        size_t hl = strlen(id) + strlen(prov[i]->module) * 2 + 3;
        hnames[i] = malloc(hl);
        snprintf(hnames[i], hl, "%s#%s#%s", id, prov[i]->module, prov[i]->module);
    }
    // SysV hash: nbucket = nchain = symbol count; chains built from the last symbol down to 1.
    size_t hash_len = 8 + nsym * 8;
    hash = zcalloc(1, hash_len);
    wr32(hash, (uint32_t)nsym), wr32(hash + 4, (uint32_t)nsym);
    for (size_t i = nsym; i-- > 1;) {
        size_t b = elf_hash(hnames[i]) % nsym;
        wr32(hash + 8 + nsym * 4 + i * 4, rd32(hash + 8 + b * 4));
        wr32(hash + 8 + b * 4, (uint32_t)i);
    }

    // Relocations: the 8 parameter-block pointers, then lld's relative ones, then the rest.
    const Sec *rsrc = find(&ss, ".rela.dyn"), *rplt = find(&ss, ".rela.plt");
    size_t nrsrc = rsrc ? rsrc->size / 24 : 0, nrel = 8 + nrsrc, nrelative = 8;
    if (rsrc && rsrc->entsize != 24) FAIL("unexpected .rela.dyn layout");
    rela = zcalloc(nrel, 24);
    const uint64_t ptr[8][2] = {
        {proc_addr + 0x38, blocks_addr + block_off[0]}, {proc_addr + 0x40, blocks_addr + block_off[1]},
        {proc_addr + 0x48, blocks_addr + block_off[2]}, {blocks_addr + 0x30, blocks_addr + block_off[3]},
        {blocks_addr + 0x38, blocks_addr + block_off[4]}, {blocks_addr + 0x60, blocks_addr + block_off[5]},
        {blocks_addr + 0x10, blocks_addr + heap_size}, {blocks_addr + 0x20, blocks_addr + heap_ext},
    };
    for (int i = 0; i < 8; i++) wr64(rela + i * 24, ptr[i][0]), wr64(rela + i * 24 + 8, 8), wr64(rela + i * 24 + 16, ptr[i][1]);
    for (int pass = 0; pass < 2; pass++)
        for (size_t i = 0; i < nrsrc; i++) {
            const uint8_t *r = rsrc->data + i * 24;
            if ((rd32(r + 8) == 8) == (pass == 0)) memcpy(rela + (nrelative++) * 24, r, 24);
        }
    nrelative = 8;
    for (size_t i = 0; i < nrsrc; i++) nrelative += rd32(rsrc->data + i * 24 + 8) == 8;
    size_t rplt_len = rplt ? rplt->size : 0;

    // The dynamic segment's layout.
    uint64_t dyn_base = up(max64(data_end, data_start + 8), 16);
    uint64_t str_addr = dyn_base, sym_addr = up(str_addr + strs.data.n, 8), jmp_addr = up(sym_addr + nsym * 24, 8);
    uint64_t rel_addr = up(jmp_addr + rplt_len, 8), hash_addr = up(rel_addr + nrel * 24, 8);
    uint64_t note_addr = up(hash_addr + hash_len, 4), dyn_addr = up(note_addr + 0x24, 8);

#define DYN(t, v) dyn_put(&dynamic, (uint64_t)(t), (uint64_t)(v))
    for (size_t m = 0; m < norder; m++) {
        DYN(1, mod_soname[m]);   // DT_NEEDED
        DYN(0x61000045, mod_name[m] | 1ull << 32 | (uint64_t)(m + 1) << 48);   // needed module
        DYN(0x61000049, lib_name[m] | 1ull << 32 | (uint64_t)m << 48);         // import library
        DYN(0x61000019, (uint64_t)m << 48 | 9);                                 // its attributes
    }
    free(mod_soname), free(mod_name), free(lib_name);
    DYN(0x61000043, mname_off | 1ull << 32);   // module info
    DYN(0x61000011, 0);                         // module attributes
    DYN(0x61000041, fname_off);                 // original file name
    DYN(21, 0), DYN(7, rel_addr), DYN(8, nrel * 24), DYN(9, 24), DYN(0x6ffffff9, nrelative);
    DYN(23, jmp_addr), DYN(2, rplt_len), DYN(3, got->addr), DYN(20, 7);
    DYN(6, sym_addr), DYN(11, 24), DYN(5, str_addr), DYN(10, strs.data.n), DYN(4, hash_addr);
    DYN(32, dyn_value(dsrc, 32)), DYN(33, dyn_value(dsrc, 33)), DYN(25, dyn_value(dsrc, 25));
    DYN(27, dyn_value(dsrc, 27)), DYN(26, dyn_value(dsrc, 26)), DYN(28, dyn_value(dsrc, 28));
    DYN(12, dyn_value(dsrc, 12)), DYN(13, dyn_value(dsrc, 13));
    DYN(0x6100003f, nsym * 24), DYN(0x6100003d, hash_len), DYN(0, 0);
    uint64_t dyn_end = dyn_addr + dynamic.n;

    // Version records: per component, u16 0, u16 body size, 8, "name:", then twice (module SDK, 1) big-endian.
    for (size_t c = 0; c < (o->components ? o->ncomponents : norder + 1); c++) {
        const char *name = o->components ? o->components[c] : c == 0 ? "app_crt.o" : order[c - 1]->soname;
        size_t l = strlen(name) + 1, body = 1 + l + 16;
        uint8_t rec[512] = {0};
        if (4 + body > sizeof rec) FAIL("version component name too long");
        wr16(rec + 2, (uint16_t)body);
        rec[4] = 8;
        memcpy(rec + 5, name, l - 1);
        rec[5 + l - 1] = ':';
        for (int k = 0; k < 2; k++) wr32be(rec + 5 + l + k * 8, o->module_sdk), wr32be(rec + 5 + l + k * 8 + 4, 1);
        put(&version, rec, 4 + body);
    }

    // File layout: lld's bytes stay at their offsets; the dynamic segment follows, page-congruent with its address.
    uint64_t res = dyn_base % PAGE;
    uint64_t dyn_file = file_end <= res ? res : up(file_end - res, PAGE) + res;
#define AT(a) (dyn_file + ((a) - dyn_base))
    size_t clen = 12 + strlen(fname) + 1;
    clen = (size_t)up(clen, 4);
    uint64_t comment_file = up(AT(dyn_end), 8), version_file = up(comment_file + clen, 4);
    uint64_t tail_file = up(version_file + version.n, 4);
    size_t total = (size_t)tail_file + 0x18;
    out = zcalloc(1, total);
    if (!out) FAIL("out of memory (%zu bytes)", total);
    const Sec *relro_first = NULL;
    for (size_t i = 0; i < ss.n; i++) {
        const Sec *s = &ss.s[i];
        if (!(s->flags & SHF_ALLOC)) continue;
        if (s->type != SHT_NOBITS && !is_meta(s->name) && strcmp(s->name, ".dynamic"))
            memcpy(out + s->off, s->data, s->size);
        if (is_relro(s->name) && (!relro_first || s->addr < relro_first->addr)) relro_first = s;
    }
    if (!relro_first || relro_first->addr != relro_start) FAIL("RELRO start section mismatch");
    uint64_t relro_file = relro_first->off;
    uint8_t *pp = out + relro_file + proc_addr - relro_start;   // process parameters
    wr64(pp, 0x60), memcpy(pp + 8, "ORBI", 4), wr32(pp + 0x0c, 5), wr32(pp + 0x10, o->companion_sdk);
    wr32(pp + 0x14, o->module_sdk), wr32(pp + 0x58, 1);
    uint8_t *bp = out + relro_file + blocks_addr - relro_start;
    for (int i = 0; i < 6; i++) {
        wr64(bp + block_off[i], BLOCK_SIZE[i]);
        if (BLOCK_COUNT[i]) wr64(bp + block_off[i] + 8, BLOCK_COUNT[i]);
    }
    wr64(bp + heap_size, UINT64_MAX), wr32(bp + heap_ext, 1);
    memcpy(out + AT(str_addr), strs.data.b, strs.data.n);
    memcpy(out + AT(sym_addr), dsyms, nsym * 24);
    if (rplt_len) memcpy(out + AT(jmp_addr), rplt->data, rplt_len);
    memcpy(out + AT(rel_addr), rela, nrel * 24);
    memcpy(out + AT(hash_addr), hash, hash_len);
    uint8_t *note = out + AT(note_addr);   // GNU build ID: namesz 4, descsz 0x14, type 3
    wr32(note, 4), wr32(note + 4, 0x14), wr32(note + 8, 3), memcpy(note + 12, "GNU", 3);
    memcpy(out + AT(dyn_addr), dynamic.b, dynamic.n);
    uint8_t *cm = out + comment_file;   // "PATH", size after the first 8 bytes, name length, name
    memcpy(cm, "PATH", 4), wr32(cm + 4, (uint32_t)(clen - 8)), wr32(cm + 8, (uint32_t)(strlen(fname) + 1));
    memcpy(cm + 12, fname, strlen(fname));
    memcpy(out + version_file, version.b, version.n);
    uint8_t *tn = out + tail_file;   // namesz 4, descsz 8, type 3
    wr32(tn, 4), wr32(tn + 4, 8), wr32(tn + 8, 3), memcpy(tn + 12, "SIE", 3);

    // ELF header: ELF64 LE, OS ABI 9 version 2, type 0xfe10, x86-64, 14 program headers, no sections.
    memset(out, 0, 0x40);
    memcpy(out, "\x7f" "ELF\x02\x01\x01\x09\x02", 9);
    wr16(out + 0x10, 0xfe10), wr16(out + 0x12, 0x3e), wr32(out + 0x14, 1), wr64(out + 0x18, rd64(e + 0x18));
    wr64(out + 0x20, 0x40), wr16(out + 0x34, 0x40), wr16(out + 0x36, 0x38), wr16(out + 0x38, 14), wr16(out + 0x3a, 0x40);
    uint64_t ro_file = ehh ? ehh->off : (find(&ss, ".eh_frame") ? find(&ss, ".eh_frame")->off : 0);
    uint64_t tls_file = tls_start ? relro_file + (tls_start - relro_start) : relro_file + (relro_end - relro_start);
    uint64_t relro_len = relro_end - relro_start;
    const Phdr ph[14] = {
        {1, 1, text->off, 0, text_end, text_end, PAGE},
        {1, 4, ro_file, ro_start, ro_end - ro_start, ro_end - ro_start, PAGE},
        {1, 6, relro_file, relro_start, relro_len, relro_len, PAGE},
        {0x6474e552, 4, relro_file, relro_start, relro_len, up(relro_len, PAGE), 1},
        {1, 6, dsrc->off, data_start, max64(8, data_send - data_start), data_end - data_start, PAGE},
        {0x61000001, 4, relro_file + proc_addr - relro_start, proc_addr, 0x60, 0x60, 8},
        {2, 6, AT(dyn_addr), dyn_addr, dynamic.n, dynamic.n, 8},
        {7, 4, tls_start ? tls_file : relro_file, tls_start ? tls_start : relro_start,
         tls_start ? tls_fend - tls_start : 0, tls_start ? tls_mend - tls_start : 0, tls_start ? tls_align : 1},
        {0x6474e550, 4, ehh ? ehh->off : ro_file, ehh ? ehh->addr : ro_start, ehh ? ehh->size : 0,
         ehh ? ehh->size : 0, 4},
        {1, 0, dyn_file, dyn_base, dyn_end - dyn_base, dyn_end - dyn_base, PAGE},
        {0x6fffff00, 0, comment_file, 0, clen, 0, 0x10},
        {0x6fffff01, 0, version_file, 0, version.n, version.n, 1},
        {4, 0, AT(note_addr), note_addr, 0x24, 0x24, 4},
        {4, 0, tail_file, 0, 0x18, 0, 4},
    };
    for (int i = 0; i < 14; i++) {
        // the loader refuses a LOAD whose offset and address differ modulo its alignment
        if (ph[i].type == 1 && ph[i].align > 1 && ph[i].off % ph[i].align != ph[i].addr % ph[i].align)
            FAIL("LOAD %d at 0x%llx is not page-congruent with its file offset", i, (unsigned long long)ph[i].addr);
        uint8_t *h = out + 0x40 + i * 0x38;
        wr32(h, ph[i].type), wr32(h + 4, ph[i].flags), wr64(h + 8, ph[i].off), wr64(h + 16, ph[i].addr);
        wr64(h + 24, ph[i].addr), wr64(h + 32, ph[i].filesz), wr64(h + 40, ph[i].memsz), wr64(h + 48, ph[i].align);
    }
    uint8_t id[20];   // build ID: SHA-1 of the finished file with both ID fields still zero
    pl_sha1(out, total, id);
    memcpy(note + 16, id, 16);
    memcpy(tn + 16, id, 8);
    *out_n = total;
    uint8_t *ok = out;
    out = NULL;
    free(ss.s), free(order), free(prov), free(strs.data.b), free(strs.offs), free(dynamic.b), free(version.b);
    free(dsyms), free(hash), free(rela);
    for (size_t i = 0; i < nsym; i++) free(hnames ? hnames[i] : NULL);
    free(hnames);
    return ok;
done:
    free(ss.s), free(order), free(prov), free(strs.data.b), free(strs.offs), free(dynamic.b), free(version.b);
    free(dsyms), free(hash), free(rela), free(out);
    for (size_t i = 0; hnames && i < nsym; i++) free(hnames[i]);
    free(hnames);
    return NULL;
#undef FAIL
#undef DYN
#undef AT
}
