/* program.py and extract.py's sph_stage/trim, with the existing native decoder linked directly. */
#include "program.h"
#include "decode.h"
#include <inttypes.h>
#include <string.h>
static const char *stage_name(unsigned n, const char *fallback) {
    switch (n) {
    case 1:
        return "vs";
    case 2:
        return "tcs";
    case 3:
        return "tes";
    case 4:
        return "gs";
    case 5:
        return "ps";
    default:
        return fallback;
    }
}
const char *st_sph_stage(const void *data, size_t n) {
    if (n < 4)
        return NULL;
    uint32_t w = st_u32(data);
    if (((w & 31) != 1 && (w & 31) != 2) || ((w >> 5) & 31) != 4)
        return NULL;
    return ((w >> 10) & 15) == 3 ? "tes?" : stage_name((w >> 10) & 15, NULL);
}
size_t st_trim(const void *data, size_t n, const char *stage) {
    const unsigned char *p = data;
    size_t start = !strcmp(stage, "cs") ? 0 : 128;
    for (size_t at = start; at < n; at += 16) {
        size_t left = n - at;
        if (left < 16)
            break;
        uint64_t lo = st_u64(p + at), hi = st_u64(p + at + 8);
        if (!lo && !hi)
            return at;
        if (at > start && ((unsigned)p[at - 16] | (unsigned)p[at - 15] << 8) == 0x7918 && st_sph_stage(p + at, left))
            return at;
    }
    return n;
}
void st_program_load(StContext *c, StProgram *p, const void *data, size_t n, const void *ctl, size_t cn,
                     const char *stage) {
    memset(p, 0, sizeof(*p));
    p->stage = st_str(c, stage ? stage : (st_sph_stage(data, n) ? st_sph_stage(data, n) : "cs"));
    /* extract.sph_stage names type 3 'tes?', while program.Sph names it 'tes'. */
    if (!stage && n >= 4 && st_sph_stage(data, n) && ((st_u32(data) >> 10) & 15) == 3)
        p->stage = "tes?";
    p->trim_size = st_trim(data, n, p->stage);
    n = p->trim_size;
    size_t start = !strcmp(p->stage, "cs") ? 0 : 128;
    if (start && n < 128)
        st_fail(c, "program shorter than SPH");
    if (start) {
        p->has_sph = 1;
        for (unsigned k = 0; k < 32; k++)
            p->sph[k] = st_u32((const unsigned char *)data + 4 * k);
        p->sph_stage = stage_name((p->sph[0] >> 10) & 15, p->stage);
    }
    for (unsigned k = 0; k < 4; k++) {
        uint32_t v = cn >= 0x68 ? st_u32((const unsigned char *)ctl + 0x58 + 4 * k) : 0;
        p->shape[k] = k < 3 ? (v ? v : 1) : v;
    }
    size_t max = (n - start) / 16;
    p->insns = st_alloc(c, max * sizeof(*p->insns));
    struct sm86_insn d;
    for (size_t k = 0; k < max; k++) {
        const unsigned char *raw = (const unsigned char *)data + start + k * 16;
        uint64_t lo = st_u64(raw), hi = st_u64(raw + 8);
        if (!sm86_decode(lo, hi, &d))
            break;
        StInsn *i = &p->insns[p->count++];
        i->pc = k * 16;
        i->lo = lo;
        i->hi = hi;
        i->op = st_str(c, d.mnemonic);
        i->cls = st_str(c, d.cls);
        i->count = d.count;
        i->fields = st_alloc(c, d.count * sizeof(*i->fields));
        for (unsigned j = 0; j < d.count; j++) {
            struct sm86_field *f = &d.fields[j];
            StField *v = &i->fields[j];
            v->name = st_str(c, f->name);
            v->symbols = st_str(c, f->symbol);
            v->slots = f->slots;
            memcpy(v->width, f->width, 2);
            memcpy(v->value, f->value, sizeof(v->value));
        }
    }
}
const StField *st_field(const StInsn *i, const char *s) {
    for (size_t k = 0; k < i->count; k++)
        if (!strcmp(i->fields[k].name, s))
            return &i->fields[k];
    return NULL;
}
int64_t st_v(StContext *c, const StInsn *i, const char *s) {
    const StField *v = st_field(i, s);
    if (!v)
        st_fail(c, "%s: no field %s", i->cls, s);
    return (int64_t)v->value[0];
}
int64_t st_vd(const StInsn *i, const char *s, int64_t def) {
    const StField *v = st_field(i, s);
    return v ? (int64_t)v->value[0] : def;
}
int64_t st_sv(StContext *c, const StInsn *i, const char *s) {
    const StField *v = st_field(i, s);
    if (!v)
        st_fail(c, "%s: no field %s", i->cls, s);
    unsigned width = v->width[0] + (v->slots == 2 ? v->width[1] : 0);
    uint64_t x = v->value[0];
    return (int64_t)(x ^ (UINT64_C(1) << (width - 1))) - (int64_t)(UINT64_C(1) << (width - 1));
}
const char *st_sym(StContext *c, const StInsn *i, const char *s) {
    const StField *v = st_field(i, s);
    if (!v)
        return "";
    const char *bar = strchr(v->symbols, '|');
    return bar ? st_nstr(c, v->symbols, (size_t)(bar - v->symbols)) : v->symbols;
}
char *st_program_dump(StContext *c, const StProgram *p) {
    StString b = {0};
    st_append(c, &b, "{\"stage\":");
    st_json_string(c, &b, p->stage);
    st_append(c, &b, ",\"sph\":");
    if (!p->has_sph)
        st_append(c, &b, "null");
    else {
        st_append(c, &b, "{\"stage\":");
        st_json_string(c, &b, p->sph_stage);
        st_append(c, &b, ",\"words\":[");
        for (unsigned k = 0; k < 32; k++)
            st_append(c, &b, st_fmt(c, "%s%u", k ? "," : "", p->sph[k]));
        st_append(c, &b, "]}");
    }
    st_append(c, &b,
              st_fmt(c, ",\"shape\":[%u,%u,%u,%u],\"trim_size\":%zu,\"insns\":[", p->shape[0], p->shape[1], p->shape[2],
                     p->shape[3], p->trim_size));
    for (size_t k = 0; k < p->count; k++) {
        const StInsn *i = &p->insns[k];
        st_append(c, &b,
                  st_fmt(c, "%s{\"pc\":%zu,\"word\":\"%016" PRIx64 "%016" PRIx64 "\",\"op\":", k ? "," : "", i->pc,
                         i->hi, i->lo));
        st_json_string(c, &b, i->op);
        st_append(c, &b, ",\"cls\":");
        st_json_string(c, &b, i->cls);
        st_append(c, &b, ",\"fields\":{");
        for (size_t j = 0; j < i->count; j++) {
            const StField *f = &i->fields[j];
            if (j)
                st_append(c, &b, ",");
            st_json_string(c, &b, f->name);
            st_append(c, &b, st_fmt(c, ":[[%" PRIu64 ",%u]", f->value[0], f->width[0]));
            if (f->slots == 2)
                st_append(c, &b, st_fmt(c, ",[%" PRIu64 ",%u]", f->value[1], f->width[1]));
            st_append(c, &b, ",");
            st_json_string(c, &b, f->symbols);
            st_append(c, &b, "]");
        }
        st_append(c, &b, "}}");
    }
    st_append(c, &b, "]}");
    return st_string_finish(c, &b);
}
