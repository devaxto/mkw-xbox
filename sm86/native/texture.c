/* glsl/tex.py: preserve source packing, sampler type refinement, and emitted component order. */
#include "builder.h"
typedef struct {
    const char *name;
    int n, array;
} Dim;
static Dim dimension(const char *s) {
    if (EQ(s, "1D"))
        return (Dim){"1D", 1, 0};
    if (EQ(s, "2D"))
        return (Dim){"2D", 2, 0};
    if (EQ(s, "3D"))
        return (Dim){"3D", 3, 0};
    if (EQ(s, "CUBE"))
        return (Dim){"Cube", 3, 0};
    if (EQ(s, "ARRAY_1D"))
        return (Dim){"1DArray", 1, 1};
    if (EQ(s, "ARRAY_2D"))
        return (Dim){"2DArray", 2, 1};
    if (EQ(s, "ARRAY_CUBE"))
        return (Dim){"CubeArray", 3, 1};
    return (Dim){0};
}
static void texel_sampler(StBuilder *b, int bank, int idx, const char *type) {
    if (st_map_find(&b->txq_guess, bank, idx)) {
        st_map_delete(&b->txq_guess, bank, idx);
        st_map_set(b->c, &b->textures, bank, idx, type, 0);
    } else if (!st_map_find(&b->textures, bank, idx))
        st_map_set(b->c, &b->textures, bank, idx, type, 0);
}
static StLines tex_outs(StBuilder *b, const StInsn *i) {
    long long rd = V("Rd"), rd2 = V("Rd2");
    long long dests[4] = {rd, rd != 255 ? rd + 1 : 255, rd2, rd2 != 255 ? rd2 + 1 : 255};
    int comps[4], nc = 0;
    for (int k = 0; k < 4; k++)
        if (D("wmsk", 15) >> k & 1)
            comps[nc++] = k;
    StLines vals = {0}, out = {0};
    if (D("f16rm", 0)) {
        dests[1] = rd2 != 255 ? rd2 : dests[1];
        for (int k = 0; k < nc; k += 2)
            st_line(b->c, &vals,
                    F("packHalf2x16(vec2(tv[%d], %s))", comps[k], k + 1 < nc ? F("tv[%d]", comps[k + 1]) : "0.0"));
    } else
        for (int k = 0; k < nc; k++)
            st_line(b->c, &vals, F("floatBitsToUint(tv[%d])", comps[k]));
    for (size_t k = 0; k < vals.n; k++)
        if (dests[k] != 255) {
            b->regs[dests[k]] = 1;
            st_line(b->c, &out, F("r%lld = %s;", dests[k], vals.v[k]));
        }
    return out;
}
static const char *split_ref(StBuilder *b, const StLines *coords) {
    StLines p = *coords;
    p.n--;
    const char *vec = p.n == 1 ? p.v[0] : F("vec%zu(%s)", p.n, st_join(b->c, &p, ","));
    return F("%s, %s", vec, coords->v[coords->n - 1]);
}
static const char *float_reg(StBuilder *b, int r) { return F("uintBitsToFloat(%s)", st_reg(b, r)); }
static void pack_sources(StBuilder *b, const StInsn *i, const int *g0, int n0, const int *g1, int n1, int regs[10]) {
    int a = (int)V("Ra"), rb = (int)V("Rb");
    for (int j = 0; j < 10; j++)
        regs[j] = -1;
    if (EQ(S("scr"), "SCR")) {
        int n = n0 + n1;
        if (n > 4)
            st_fail(b->c, EQ(i->op, "TLD") ? "TLD.SCR with more than 4 sources" : "TEX.SCR with %d sources", n);
        int spots[4] = {a, rb, rb, rb + 1};
        if (n == 3 || n == 4)
            spots[1] = a + 1;
        for (int j = 0; j < n0; j++)
            regs[g0[j]] = spots[j];
        for (int j = 0; j < n1; j++)
            regs[g1[j]] = spots[n0 + j];
    } else {
        for (int j = 0; j < n0; j++)
            regs[g0[j]] = a + j;
        for (int j = 0; j < n1; j++)
            regs[g1[j]] = rb + j;
    }
    for (int j = 0; j < 10; j++)
        if (regs[j] >= 0 && regs[j] != 255)
            b->regs[regs[j]] = 1;
}
static const char *texture(StBuilder *b, const StInsn *i) {
    const char *dim = S("paramA"), *toff = S("toff"), *lod = S("lodlc");
    Dim d = dimension(dim);
    int aoffi = EQ(S("aoffi"), "AOFFI"), gather = EQ(i->op, "TLD4"), ptp = gather && EQ(toff, "PTP"),
        dc = EQ(S("dc"), "DC");
    if (!d.name || (*toff && !EQ(toff, "notoff") && !(gather && EQ(toff, "PTP"))) ||
        ((aoffi || ptp) && !strncmp(dim, "CUBE", 4)))
        st_fail(b->c, "%s %s %s%s", i->op, dim, S("aoffi"), toff);
    int g0[4], g1[5], n0 = 0, n1 = 0, regs[10];
    if (d.array)
        g0[n0++] = 0;
    for (int k = 0; k < d.n; k++)
        g0[n0++] = 1 + k;
    if (EQ(lod, "LL") || EQ(lod, "LB"))
        g1[n1++] = 4;
    if (aoffi)
        g1[n1++] = 5;
    if (ptp) {
        g1[n1++] = 6;
        g1[n1++] = 7;
    }
    if (dc)
        g1[n1++] = 8;
    pack_sources(b, i, g0, n0, g1, n1, regs);
    StLines coords = {0};
    for (int k = 0; k < d.n; k++)
        st_line(b->c, &coords, float_reg(b, regs[1 + k]));
    int bank = (int)V("bank5"), idx = (int)V("tsPtrIdx");
    const char *t = F("t%d_%d", bank, idx);
    if (aoffi) {
        const char *lvl = EQ(lod, "LL") ? F("int(%s)", float_reg(b, regs[4])) : "0";
        for (int k = 0; k < d.n; k++) {
            const char *off = F("float(bitfieldExtract(int(%s), %d, 4))", st_reg(b, regs[5]), 4 * k);
            coords.v[k] = F("(%s + %s / float(textureSize(%s, %s).%c))", coords.v[k], off, t, lvl, "xyz"[k]);
        }
    }
    if (d.array)
        st_line(b->c, &coords, F("float(%s)", st_reg(b, regs[0])));
    if (dc)
        st_line(b->c, &coords, float_reg(b, regs[8]));
    const char *vec = coords.n == 1 ? coords.v[0] : F("vec%zu(%s)", coords.n, st_join(b->c, &coords, ", "));
    st_map_set(b->c, &b->textures, bank, idx, F("sampler%s%s", d.name, dc ? "Shadow" : ""), 0);
    st_map_delete(&b->txq_guess, bank, idx);
    if (dc && EQ(lod, "LL"))
        b->uses_shadow_lod = 1;
    const char *call;
    if (ptp) {
        const char *comp = *S("comp") ? S("comp") : "R";
        int channel = EQ(comp, "R") ? 0 : EQ(comp, "G") ? 1 : EQ(comp, "B") ? 2 : 3;
        const char *ch = dc ? "" : F(", %d", channel), *args = dc ? split_ref(b, &coords) : vec;
        StLines values = {0};
        for (int k = 0; k < 4; k++) {
            const char *r = st_reg(b, regs[6 + k / 2]),
                       *off = F("ivec2(bitfieldExtract(int(%s), %d, 8), bitfieldExtract(int(%s), %d, 8))", r,
                                16 * (k % 2), r, 16 * (k % 2) + 8);
            st_line(b->c, &values, F("textureGatherOffset(%s, %s, %s%s).w", t, args, off, ch));
        }
        call = F("vec4(%s)", st_join(b->c, &values, ", "));
    } else if (gather) {
        const char *comp = *S("comp") ? S("comp") : "R";
        int ch = EQ(comp, "R") ? 0 : EQ(comp, "G") ? 1 : EQ(comp, "B") ? 2 : 3;
        call = dc ? F("textureGather(%s, %s)", t, split_ref(b, &coords)) : F("textureGather(%s, %s, %d)", t, vec, ch);
    } else if (EQ(lod, "LZ")) {
        const char *grad = d.n == 1 ? "0.0" : d.n == 2 ? "vec2(0.0)" : "vec3(0.0)";
        call = dc ? F("textureGrad(%s, %s, %s, %s)", t, vec, grad, grad) : F("textureLod(%s, %s, 0.0)", t, vec);
    } else if (EQ(lod, "LL"))
        call = F("textureLod(%s, %s, %s)", t, vec, float_reg(b, regs[4]));
    else if (EQ(lod, "LB"))
        call = F("texture(%s, %s, %s)", t, vec, float_reg(b, regs[4]));
    else if (!*lod || EQ(lod, "nolodlc"))
        call = F("texture(%s, %s)", t, vec);
    else
        st_fail(b->c, "TEX lod mode %s", lod);
    if (dc && !gather)
        call = F("vec4(%s, 0.0, 0.0, 1.0)", call);
    StLines outs = tex_outs(b, i);
    return outs.n ? F("{ vec4 tv = %s; %s }", call, st_join(b->c, &outs, " ")) : "";
}
static const char *tld(StBuilder *b, const StInsn *i) {
    const char *dim = S("paramA"), *lod = S("lodlc");
    Dim d = dimension(dim);
    int ms = EQ(S("ms"), "MS");
    if (!d.name || EQ(S("aoffi"), "AOFFI") || strstr(d.name, "Cube") || (ms && !strstr(dim, "2D")))
        st_fail(b->c, "TLD %s %s %s", dim, S("ms"), S("aoffi"));
    const char *name = d.name;
    if (ms) {
        name = st_replace(b->c, name, "2D", "2DMS");
        if (EQ(lod, "LL"))
            st_fail(b->c, "TLD.MS with a lod");
    }
    int g0[4], g1[2], n0 = 0, n1 = 0, regs[10];
    if (d.array)
        g0[n0++] = 0;
    for (int k = 0; k < d.n; k++)
        g0[n0++] = 1 + k;
    if (EQ(lod, "LL"))
        g1[n1++] = 4;
    if (ms)
        g1[n1++] = 9;
    pack_sources(b, i, g0, n0, g1, n1, regs);
    StLines ints = {0};
    for (int k = 0; k < d.n; k++)
        st_line(b->c, &ints, F("int(%s)", st_reg(b, regs[1 + k])));
    if (d.array)
        st_line(b->c, &ints, F("int(%s)", st_reg(b, regs[0])));
    const char *vec = ints.n == 1 ? ints.v[0] : F("ivec%zu(%s)", ints.n, st_join(b->c, &ints, ", "));
    int bank = (int)V("bank5"), idx = (int)V("tsPtrIdx");
    texel_sampler(b, bank, idx, F("sampler%s", name));
    const char *lv = ms || EQ(lod, "LL") ? F("int(%s)", st_reg(b, regs[ms ? 9 : 4])) : "0",
               *call = F("texelFetch(t%d_%d, %s, %s)", bank, idx, vec, lv);
    StLines outs = tex_outs(b, i);
    return outs.n ? F("{ vec4 tv = %s; %s }", call, st_join(b->c, &outs, " ")) : "";
}
static const char *tmml(StBuilder *b, const StInsn *i) {
    Dim d = dimension(S("paramA"));
    if (!d.name)
        st_fail(b->c, "TMML %s", S("paramA"));
    long long a = V("Ra");
    StLines coords = {0};
    for (int k = 0; k < d.n; k++)
        st_line(b->c, &coords, float_reg(b, (int)a + d.array + k));
    for (int k = 0; k < d.array + d.n; k++)
        if (a + k != 255)
            b->regs[a + k] = 1;
    const char *vec = coords.n == 1 ? coords.v[0] : F("vec%zu(%s)", coords.n, st_join(b->c, &coords, ", "));
    int bank = (int)V("bank5"), idx = (int)V("tsPtrIdx");
    texel_sampler(b, bank, idx, F("sampler%s", d.name));
    long long rd = V("Rd"), rd2 = V("Rd2"), dests[4] = {rd, rd != 255 ? rd + 1 : 255, rd2, rd2 != 255 ? rd2 + 1 : 255};
    StLines out = {0};
    int comp = 0;
    for (int k = 0; k < 4; k++)
        if (D("wmsk", 15) >> k & 1) {
            long long n = dests[comp++];
            if (n == 255)
                continue;
            b->regs[n] = 1;
            st_line(b->c, &out, F("r%lld = %s;", n, k < 2 ? F("uint(int(lq[%d] * 256.0))", k ^ 1) : "0u"));
        }
    return out.n ? F("{ vec2 lq = textureQueryLod(t%d_%d, %s); %s }", bank, idx, vec, st_join(b->c, &out, " ")) : "";
}
static const char *txq(StBuilder *b, const StInsn *i) {
    if (!EQ(S("query"), "TEX_HEADER_DIMENSION"))
        st_fail(b->c, "TXQ %s", S("query"));
    int bank = (int)V("bank5"), idx = (int)V("tsPtrIdx");
    if (!st_map_find(&b->textures, bank, idx)) {
        st_map_set(b->c, &b->textures, bank, idx, "sampler2D", 0);
        st_map_set(b->c, &b->txq_guess, bank, idx, NULL, 0);
    }
    st_map_set(b->c, &b->txq_tex, bank, idx, NULL, 0);
    const char *size = F("txqsz_%d_%d(int(%s))", bank, idx, st_src(b, i, 'a'));
    long long rd = V("Rd"), rd2 = V("Rd2"), dests[4] = {rd, rd != 255 ? rd + 1 : 255, rd2, rd2 != 255 ? rd2 + 1 : 255};
    long long mask = D("wmsk", 15);
    if (mask & 8)
        st_map_set(b->c, &b->txq_levels, bank, idx, NULL, 0);
    StLines out = {0};
    int comp = 0;
    for (int k = 0; k < 4; k++)
        if (mask >> k & 1) {
            long long n = dests[comp++];
            if (n == 255)
                continue;
            b->regs[n] = 1;
            st_line(b->c, &out,
                    F("r%lld = %s;", n, k < 3 ? F("uint(sz[%d])", k) : F("uint(txqlv_%d_%d())", bank, idx)));
        }
    return out.n ? F("{ ivec3 sz = %s; %s }", size, st_join(b->c, &out, " ")) : "";
}
static const char *image(StBuilder *b, const StInsn *i, const char **vec, int *channels) {
    const char *dim = S("dim");
    const char *name = EQ(dim, "1D")         ? "1D"
                       : EQ(dim, "2D")       ? "2D"
                       : EQ(dim, "3D")       ? "3D"
                       : EQ(dim, "1D_ARRAY") ? "1DArray"
                       : EQ(dim, "2D_ARRAY") ? "2DArray"
                                             : NULL;
    int n = EQ(dim, "1D") ? 1 : EQ(dim, "2D") || EQ(dim, "1D_ARRAY") ? 2 : 3;
    if (!name || (*S("clamp") && !EQ(S("clamp"), "IGN")))
        st_fail(b->c, "%s %s %s", i->op, dim, S("clamp"));
    long long a = V("Ra");
    StLines coords = {0};
    for (int k = 0; k < n; k++) {
        if (a != 255)
            b->regs[a + k] = 1;
        st_line(b->c, &coords, F("int(%s)", st_reg(b, a != 255 ? a + k : 255)));
    }
    *vec = n == 1 ? coords.v[0] : F("ivec%d(%s)", n, st_join(b->c, &coords, ", "));
    int bank = (int)V("bank5"), idx = (int)V("tsPtrIdx");
    const char *kind = EQ(i->op, "SURED") || EQ(i->op, "SUATOM") ? "uimage" : "image", *type = F("%s%s", kind, name);
    StEntry *old = st_map_find(&b->images, bank, idx);
    if (old && !EQ(old->text, type))
        st_fail(b->c, "%s: image (%d, %d) used both as float and for atomics", i->op, bank, idx);
    st_map_set(b->c, &b->images, bank, idx, type, 0);
    *channels = EQ(S("rgba"), "R") ? 1 : EQ(S("rgba"), "RG") ? 2 : EQ(S("rgba"), "RGBA") ? 4 : 0;
    return F("i%d_%d", bank, idx);
}
const char *st_texture(StBuilder *b, const StInsn *i) {
    if (EQ(i->op, "TEX") || EQ(i->op, "TLD4"))
        return texture(b, i);
    if (EQ(i->op, "TLD"))
        return tld(b, i);
    if (EQ(i->op, "TMML"))
        return tmml(b, i);
    if (EQ(i->op, "TXQ"))
        return txq(b, i);
    if (EQ(i->op, "SUST") || EQ(i->op, "SULD")) {
        int load = EQ(i->op, "SULD");
        if (load && D("Pu", 7) != 7)
            st_fail(b->c, "SULD with predicate");
        const char *vec;
        int n;
        const char *img = image(b, i, &vec, &n);
        if (!n)
            st_fail(b->c, "%s.%s", i->op, S("rgba"));
        long long r = V(load ? "Rd" : "Rb");
        StLines out = {0};
        if (load) {
            if (r != 255)
                for (int k = 0; k < n; k++) {
                    b->regs[r + k] = 1;
                    st_line(b->c, &out, F("r%lld = floatBitsToUint(iv[%d]);", r + k, k));
                }
            return out.n ? F("{ vec4 iv = imageLoad(%s, %s); %s }", img, vec, st_join(b->c, &out, " ")) : "";
        }
        for (int k = 0; k < 4; k++) {
            st_line(b->c, &out, k < n ? float_reg(b, (int)(r != 255 ? r + k : 255)) : "0.0");
            if (k < n && r != 255)
                b->regs[r + k] = 1;
        }
        return F("imageStore(%s, %s, vec4(%s));", img, vec, st_join(b->c, &out, ", "));
    }
    if (EQ(i->op, "SURED") || EQ(i->op, "SUATOM")) {
        int atomic = EQ(i->op, "SUATOM");
        if (atomic && D("Pu", 7) != 7)
            st_fail(b->c, "SUATOM with predicate out");
        const char *op = S("op"), *fn = EQ(op, "ADD")   ? "imageAtomicAdd"
                                        : EQ(op, "MIN") ? "imageAtomicMin"
                                        : EQ(op, "MAX") ? "imageAtomicMax"
                                        : EQ(op, "AND") ? "imageAtomicAnd"
                                        : EQ(op, "OR")  ? "imageAtomicOr"
                                        : EQ(op, "XOR") ? "imageAtomicXor"
                                                        : NULL;
        if (!fn || (!EQ(S("sz"), "32") && !EQ(S("sz"), "U32")))
            st_fail(b->c, "%s.%s.%s", i->op, op, S("sz"));
        const char *vec;
        int channels;
        const char *img = image(b, i, &vec, &channels);
        long long rb = V("Rb");
        if (rb != 255)
            b->regs[rb] = 1;
        const char *call = F("%s(%s, %s, %s)", fn, img, vec, st_reg(b, rb));
        if (!atomic || V("Rd") == 255)
            return F("%s;", call);
        long long n = V("Rd");
        b->regs[n] = 1;
        return F("r%lld = %s;", n, call);
    }
    return NULL;
}
