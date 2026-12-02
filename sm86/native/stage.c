/* Diagnostic adapters; the translation itself never launches a process or reads a reference file. */
#include "stage.h"
#include "program.h"
#include <stdlib.h>
#include <string.h>
static char *copy(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p)
        memcpy(p, s, n);
    return p;
}
void sm86_stage_free(Sm86StageResult *r) {
    free(r->data);
    free(r->error);
    memset(r, 0, sizeof(*r));
}
static int finish(StContext *c, Sm86StageResult *r, const char *s) {
    r->data = copy(s);
    r->arena_bytes = c->peak;
    st_destroy(c);
    free(c);
    return r->data != NULL;
}
static int failure(StContext *c, Sm86StageResult *r) {
    r->error = copy(c->error);
    r->arena_bytes = c->peak;
    st_destroy(c);
    free(c);
    return 0;
}
int sm86_dump_program(const void *code, size_t n, const void *ctl, size_t cn, const char *stage, Sm86StageResult *out) {
    memset(out, 0, sizeof(*out));
    StContext *c = calloc(1, sizeof(*c));
    if (!c)
        return 0;
    if (setjmp(c->escape))
        return failure(c, out);
    if ((n && !code) || (cn && !ctl))
        st_fail(c, "null input buffer");
    StProgram p;
    st_program_load(c, &p, code, n, ctl, cn, stage);
    return finish(c, out, st_program_dump(c, &p));
}
int sm86_dump_flow(const char **stmts, size_t n, const StBranch *branches, size_t nb, int raw, Sm86StageResult *out) {
    memset(out, 0, sizeof(*out));
    StContext *c = calloc(1, sizeof(*c));
    if (!c)
        return 0;
    if (setjmp(c->escape))
        return failure(c, out);
    if (n > 1000000 || nb > n)
        st_fail(c, "flow size exceeds limits");
    for (size_t j = 0; j < n; j++)
        if (!stmts[j])
            st_fail(c, "null statement");
    StFlow f = {stmts, n, (StBranch *)branches, nb};
    StLines lines = {0};
    int ok = raw ? st_structure_raw(c, &f, &lines) : st_structure(c, &f, &lines);
    StString result = {0};
    if (!ok)
        st_append(c, &result, "null");
    else {
        st_append(c, &result, "[");
        for (size_t j = 0; j < lines.n; j++) {
            if (j)
                st_append(c, &result, ",");
            st_json_string(c, &result, lines.v[j]);
        }
        st_append(c, &result, "]");
    }
    return finish(c, out, st_string_finish(c, &result));
}

#include "builder.h"
int sm86_dump_alu(const void *code, size_t n, const void *ctl, size_t cn, const char *stage, Sm86StageResult *out) {
    memset(out, 0, sizeof(*out));
    StContext *c = calloc(1, sizeof(*c));
    if (!c)
        return 0;
    if (setjmp(c->escape))
        return failure(c, out);
    StProgram p;
    st_program_load(c, &p, code, n, ctl, cn, stage);
    StBuilder b;
    st_builder_init(&b, c, &p);
    StString json = {0};
    st_append(c, &json, "{\"statements\":[");
    for (size_t j = 0; j < p.count; j++) {
        StInsn *i = &p.insns[j];
        b.predicated = st_vd(i, "Pg", 7) != 7 || st_vd(i, "Pg@not", 0) || st_vd(i, "UPg", 7) != 7;
        const char *s = st_alu(&b, i);
        if (j)
            st_append(c, &json, ",");
        if (s)
            st_json_string(c, &json, s);
        else
            st_append(c, &json, "null");
    }
    st_append(c, &json, "]");
    const char *names[] = {"regs", "uregs", "cbufs"};
    const unsigned char *sets[] = {b.regs, b.uregs, b.cbufs};
    int sizes[] = {512, 128, 32};
    for (int k = 0; k < 3; k++) {
        st_append(c, &json, st_fmt(c, ",\"%s\":[", names[k]));
        int count = 0;
        for (int j = 0; j < sizes[k]; j++)
            if (sets[k][j])
                st_append(c, &json, st_fmt(c, "%s%d", count++ ? "," : "", j));
        st_append(c, &json, "]");
    }
    st_append(c, &json, "}");
    return finish(c, out, st_string_finish(c, &json));
}
static void dump_set(StContext *c, StString *json, const char *name, const unsigned char *set, int n) {
    st_append(c, json, st_fmt(c, ",\"%s\":[", name));
    int count = 0;
    for (int k = 0; k < n; k++)
        if (set[k])
            st_append(c, json, st_fmt(c, "%s%d", count++ ? "," : "", k));
    st_append(c, json, "]");
}
static void dump_tracking(StContext *c, StString *json, const char *name, const int *map, int n) {
    st_append(c, json, st_fmt(c, ",\"%s\":[", name));
    int count = 0;
    for (int k = 0; k < n; k++)
        if (map[k] >= 0)
            st_append(c, json, st_fmt(c, "%s[%d,%d]", count++ ? "," : "", k, map[k]));
    st_append(c, json, "]");
}
static void dump_resources(StBuilder *b, StString *json, const char *name, StMap *map, int set) {
    StMap m = set ? st_map_sorted(b, map) : *map;
    st_append(b->c, json, F(",\"%s\":[", name));
    for (size_t k = 0; k < m.n; k++) {
        if (k)
            st_append(b->c, json, ",");
        if (set)
            st_append(b->c, json, F("%d", m.v[k].a));
        else {
            st_append(b->c, json, F("[%d,%d,", m.v[k].a, m.v[k].b));
            st_json_string(b->c, json, m.v[k].text ? m.v[k].text : "");
            st_append(b->c, json, "]");
        }
    }
    st_append(b->c, json, "]");
}
int sm86_dump_operations(const void *code, size_t n, const void *ctl, size_t cn, const char *stage,
                         Sm86StageResult *out) {
    memset(out, 0, sizeof(*out));
    StContext *c = calloc(1, sizeof(*c));
    if (!c)
        return 0;
    if (setjmp(c->escape))
        return failure(c, out);
    StProgram p;
    st_program_load(c, &p, code, n, ctl, cn, stage);
    StBuilder b;
    st_builder_init(&b, c, &p);
    st_mark_modes(&b);
    StString json = {0};
    st_append(c, &json, "{\"statements\":[");
    for (size_t j = 0; j < p.count; j++) {
        StInsn *i = &p.insns[j];
        b.predicated = st_vd(i, "Pg", 7) != 7 || st_vd(i, "Pg@not", 0) || st_vd(i, "UPg", 7) != 7;
        memset(b.fold_new, 0, sizeof(b.fold_new));
        const char *s = st_insn(&b, i);
        if (s) {
            st_track_ssbo(&b, i);
            st_clear_writes(&b, s);
        }
        if (j)
            st_append(c, &json, ",");
        if (s)
            st_json_string(c, &json, s);
        else
            st_append(c, &json, "null");
    }
    st_append(c, &json, "]");
    dump_set(c, &json, "regs", b.regs, 512);
    dump_set(c, &json, "uregs", b.uregs, 128);
    dump_set(c, &json, "cbufs", b.cbufs, 32);
    dump_set(c, &json, "cbufs_w", b.cbufs_w, 32);
    dump_set(c, &json, "in_attrs", b.in_attrs, 64);
    dump_set(c, &json, "out_attrs", b.out_attrs, 64);
    dump_tracking(c, &json, "ur_ssbo", b.ur_ssbo, 128);
    dump_tracking(c, &json, "ur_derived", b.ur_derived, 128);
    dump_tracking(c, &json, "reg_ssbo", b.reg_ssbo, 512);
    dump_resources(&b, &json, "textures", &b.textures, 0);
    dump_resources(&b, &json, "images", &b.images, 0);
    dump_resources(&b, &json, "ssbos", &b.ssbos, 1);
    dump_resources(&b, &json, "ssbos_written", &b.ssbos_written, 1);
    st_append(c, &json, st_fmt(c, ",\"lmem_bytes\":%d}", b.lmem_bytes));
    return finish(c, out, st_string_finish(c, &json));
}
