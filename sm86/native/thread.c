/* Logical warps, system registers and task/mesh IO; glsl/thread.py is the reference and provenance. */
#include "builder.h"
static const char *pred_field(StBuilder *b, const StInsn *i, const char *s, int u) {
    return st_pred(b, V(s), V(F("%s@not", s)), u);
}
static const char *sr_value(const char *name) {
    static const char *const names[] = {"SR_TID.X",   "SR_TID.Y",  "SR_TID.Z",  "SR_CTAID.X", "SR_CTAID.Y",
                                        "SR_CTAID.Z", "SR_LANEID", "SR_LTMASK", "SR_LEMASK",  "SR_GTMASK",
                                        "SR_GEMASK",  "SR_EQMASK", "SRZ",       "SR255"};
    static const char *const expr[] = {"gl_LocalInvocationID.x",
                                       "gl_LocalInvocationID.y",
                                       "gl_LocalInvocationID.z",
                                       "gl_WorkGroupID.x",
                                       "gl_WorkGroupID.y",
                                       "gl_WorkGroupID.z",
                                       "(gl_SubgroupInvocationID & 31u)",
                                       "gl_SubgroupLtMask[gl_SubgroupInvocationID >> 5u]",
                                       "gl_SubgroupLeMask[gl_SubgroupInvocationID >> 5u]",
                                       "gl_SubgroupGtMask[gl_SubgroupInvocationID >> 5u]",
                                       "gl_SubgroupGeMask[gl_SubgroupInvocationID >> 5u]",
                                       "gl_SubgroupEqMask[gl_SubgroupInvocationID >> 5u]",
                                       "0u",
                                       "0u"};
    for (size_t j = 0; j < sizeof(names) / sizeof(*names); j++)
        if (EQ(name, names[j]))
            return expr[j];
    return NULL;
}
const char *st_thread(StBuilder *b, const StInsn *i) {
    const char *op = i->op;
    if (EQ(op, "NOP") || EQ(op, "DEPBAR") || EQ(op, "BSSY") || EQ(op, "BSYNC") || EQ(op, "BREAK") ||
        EQ(op, "WARPSYNC") || EQ(op, "ERRBAR"))
        return "";
    if (EQ(op, "MEMBAR"))
        return EQ(S("sco"), "CTA") ? "groupMemoryBarrier();" : "memoryBarrier();";
    if (EQ(op, "BAR")) {
        if (!EQ(S("barmode"), "SYNC") || D("Sb", 0) != 0)
            st_fail(b->c, "BAR.%s", S("barmode"));
        return "barrier();";
    }
    if (EQ(op, "KILL")) {
        b->uses_demote = 1;
        return F("if (%s) demote;", pred_field(b, i, "Pp", 0));
    }
    if (EQ(op, "S2R") || EQ(op, "S2UR")) {
        const StField *f = st_field(i, "SRa");
        if (!f)
            st_fail(b->c, "%s: no field SRa", i->cls);
        const char *p = f->symbols, *value = NULL;
        while (*p) {
            const char *bar = strchr(p, '|');
            const char *name = bar ? st_nstr(b->c, p, (size_t)(bar - p)) : p;
            value = sr_value(name);
            if (value)
                break;
            if (!bar)
                break;
            p = bar + 1;
        }
        if (!value)
            st_fail(b->c, "%s %s", op, st_replace(b->c, f->symbols, "|", "/"));
        if (strstr(value, "Subgroup"))
            b->uses_subgroup = 1;
        if (EQ(op, "S2UR")) {
            long long n = V("URd");
            if (n == 63)
                return "";
            b->uregs[n] = 1;
            return F("ur%lld = %s;", n, value);
        }
        return st_dst(b, i, value);
    }
    if (EQ(op, "FSWZADD")) {
        b->uses_subgroup = 1;
        const char *k = F("((%lldu >> ((gl_SubgroupInvocationID & 3u) * 2u)) & 3u)", V("npCtrl")),
                   *x = st_src_f(b, i, 'a'), *z = st_src_f(b, i, 'c');
        return st_dst_f(b, i,
                        F("(%s * vec4(1.0, 1.0, -1.0, 0.0)[%s] + %s * vec4(1.0, -1.0, 1.0, 1.0)[%s])", x, k, z, k));
    }
    if (EQ(op, "LDSM")) {
        if (!EQ(S("sz"), "16") || (!EQ(S("mode"), "M88") && !EQ(S("mode"), "MT88")) || !EQ(S("num"), "4"))
            st_fail(b->c, "LDSM.%s.%s.%s", S("sz"), S("mode"), S("num"));
        b->uses_subgroup = b->uses_shared = b->uses_ldsm = 1;
        const char *addr = F("(%s + 0x%xu)", st_src(b, i, 'a'), (unsigned)st_sv(b->c, i, "Ra_offset"));
        int regs[4];
        const char *values[4];
        size_t nr = 0;
        long long n = V("Rd");
        if (n != 255)
            for (int k = 0; k < 4; k++) {
                regs[nr] = (int)n + k;
                values[nr++] = F("ldsm(%s, %du, %s)", addr, k, EQ(S("mode"), "MT88") ? "true" : "false");
                b->regs[n + k] = 1;
            }
        return st_multi_load(b, regs, values, nr);
    }
    if (EQ(op, "MOVM")) {
        if (!EQ(S("sz"), "16") || !EQ(S("mode"), "MT88"))
            st_fail(b->c, "MOVM.%s.%s", S("sz"), S("mode"));
        b->uses_subgroup = b->uses_movm = 1;
        return st_dst(b, i, F("movm(%s)", st_src(b, i, 'a')));
    }
    if (EQ(op, "HMMA")) {
        if (!EQ(S("size"), "16816") || !EQ(S("dstfmt"), "F16") || !EQ(S("srcfmt"), "F16"))
            st_fail(b->c, "HMMA.%s.%s.%s", S("size"), S("dstfmt"), S("srcfmt"));
        if (D("Ra@negate", 0) || D("Rb@negate", 0))
            st_fail(b->c, "HMMA with a negated source");
        b->uses_subgroup = b->uses_hmma = 1;
        StLines args = {0};
        const char *names[] = {"Ra", "Rb", "Rc"};
        int sizes[] = {4, 2, 2};
        for (int j = 0; j < 3; j++) {
            long long r = V(names[j]);
            for (int k = 0; k < sizes[j]; k++) {
                if (r != 255)
                    b->regs[r + k] = 1;
                st_line(b->c, &args, st_reg(b, r != 255 ? r + k : 255));
            }
        }
        const char *call = F("hmma(%s, hd0, hd1);", st_join(b->c, &args, ", "));
        long long d = V("Rd");
        if (d == 255)
            return F("{ uint hd0, hd1; %s }", call);
        b->regs[d] = b->regs[d + 1] = 1;
        return F("{ uint hd0, hd1; %s r%lld = hd0; r%lld = hd1; }", call, d, d + 1);
    }
    if (EQ(op, "SHFL")) {
        const char *s = S("shflmd");
        int mode = EQ(s, "IDX") ? 0 : EQ(s, "UP") ? 1 : EQ(s, "DOWN") ? 2 : EQ(s, "BFLY") ? 3 : -1;
        if (mode < 0)
            st_fail(b->c, "SHFL.%s", s);
        b->uses_subgroup = b->uses_shfl = 1;
        long long pu = V("Pu"), n = V("Rd");
        const char *x = st_src(b, i, 'a'), *y = st_src(b, i, 'b'), *z = st_src(b, i, 'c');
        StLines out = {0};
        st_line(b->c, &out, F("uint sr = shfl(%s, %s, %s, %du, sok);", x, y, z, mode));
        if (n != 255) {
            b->regs[n] = 1;
            st_line(b->c, &out, F("r%lld = sr;", n));
        }
        if (pu != 7)
            st_line(b->c, &out, F("p%lld = sok;", pu));
        return F("{ bool sok; %s }", st_join(b->c, &out, " "));
    }
    if (EQ(op, "MATCH")) {
        if (!EQ(S("sz"), "U32") && !EQ(S("sz"), "U64"))
            st_fail(b->c, "MATCH.%s", S("sz"));
        b->uses_subgroup = 1;
        const char *x = st_src(b, i, 'a');
        long long n = V("Rd");
        if (EQ(S("sz"), "U64"))
            x = F("uvec2(%s, %s)", x, st_src_hi(b, i, 'a'));
        const char *type = strstr(x, "uvec2") ? "uvec2" : "uint";
        StLines out = {0};
        if (EQ(S("op"), "ALL")) {
            st_line(b->c, &out, F("%s mv = %s; uint wmask = warp_ballot(true);", type, x));
            st_line(b->c, &out, "bool meq = warp_all(mv == warp_shuffle(mv, uint(findLSB(wmask))));");
            st_line(b->c, &out, "uint mm = meq ? wmask : 0u;");
            if (D("Pu", 7) != 7)
                st_line(b->c, &out, F("p%lld = meq;", V("Pu")));
        } else {
            st_line(b->c, &out, F("%s mv = %s; uint mm = 0u;", type, x));
            st_line(b->c, &out, "for (uint k = 0u; k < 32u; k++) if (warp_shuffle(mv, k) == mv) mm |= 1u << k;");
            st_line(b->c, &out, "mm &= warp_ballot(true);");
        }
        if (n != 255) {
            b->regs[n] = 1;
            st_line(b->c, &out, F("r%lld = mm;", n));
        }
        return F("{ %s }", st_join(b->c, &out, " "));
    }
    if (EQ(op, "VOTE") || EQ(op, "VOTEU")) {
        b->uses_subgroup = 1;
        const char *p = pred_field(b, i, "Pp", 0), *eq_p = p, *all_p = b->zombie ? F("(%s) || exited", p) : p;
        if (b->zombie)
            p = F("(%s) && !exited", p);
        const char *vote = S("voteop"), *v = EQ(vote, "ALL")   ? F("warp_all(%s)", all_p)
                                             : EQ(vote, "ANY") ? F("warp_any(%s)", p)
                                             : EQ(vote, "EQ")  ? F("warp_equal(%s)", eq_p)
                                                               : NULL;
        if (!v)
            st_fail(b->c, "%s.%s", op, vote);
        int u = EQ(op, "VOTEU");
        long long d = V(u ? "URd" : "Rd"), pu = V(u ? "UPu" : "Pu");
        StLines out = {0};
        if (d != (u ? 63 : 255)) {
            if (u)
                b->uregs[d] = 1;
            else
                b->regs[d] = 1;
            st_line(b->c, &out, F("%s%lld = warp_ballot(%s);", u ? "ur" : "r", d, p));
        }
        if (pu != 7)
            st_line(b->c, &out, F("%s%lld = %s;", u ? "up" : "p", pu, v));
        return st_join(b->c, &out, " ");
    }
    if (EQ(op, "REDUX")) {
        const char *op = S("op"), *fn = EQ(op, "SUM")   ? "subgroupAdd"
                                        : EQ(op, "MIN") ? "subgroupMin"
                                        : EQ(op, "MAX") ? "subgroupMax"
                                        : EQ(op, "AND") ? "subgroupAnd"
                                        : EQ(op, "OR")  ? "subgroupOr"
                                        : EQ(op, "XOR") ? "subgroupXor"
                                                        : NULL;
        if (!fn)
            st_fail(b->c, "REDUX.%s", op);
        b->uses_subgroup = b->uses_arith = 1;
        const char *x = st_src(b, i, 'a');
        int sign = EQ(S("sz"), "S32");
        const char *e = sign ? F("uint(%s(int(%s)))", fn, x) : F("%s(%s)", fn, x),
                   *initial = EQ(op, "AND")           ? "0xffffffffu"
                              : EQ(op, "MIN")         ? (sign ? "0x7fffffffu" : "0xffffffffu")
                              : EQ(op, "MAX") && sign ? "0x80000000u"
                                                      : "0u";
        const char *combine = EQ(op, "SUM")   ? "rv + rx"
                              : EQ(op, "AND") ? "rv & rx"
                              : EQ(op, "OR")  ? "rv | rx"
                              : EQ(op, "XOR") ? "rv ^ rx"
                              : EQ(op, "MIN") ? (sign ? "uint(min(int(rv), int(rx)))" : "min(rv, rx)")
                                              : (sign ? "uint(max(int(rv), int(rx)))" : "max(rv, rx)");
        const char *dst = st_dst(b, i, e), *fallback = st_dst(b, i, "rv");
        return F(
            "if (gl_SubgroupSize <= 32u) { %s } else { uint ra = %s, rv = %s, wmask = warp_ballot(true); for (uint k = "
            "0u; k < 32u; k++) { uint rx = warp_shuffle(ra, k); if (((wmask >> k) & 1u) != 0u) rv = %s; } %s }",
            dst, x, initial, combine, fallback);
    }
    if ((EQ(op, "ISBEWR") || EQ(op, "ISBERD")) && (b->task || b->mesh)) {
        long long ra = V("Ra"), off = V("Ra_offset"), rb = D("Rb", 255);
        int read = EQ(op, "ISBERD");
        if (b->task) {
            if (!EQ(S("base"), "ATTR") || (*S("sz") && !EQ(S("sz"), "32")))
                st_fail(b->c, "task %s.%s.%s", op, S("base"), S("sz"));
            if (read) {
                if (ra != 255 || off != 0 || EQ(S("io"), "O"))
                    st_fail(b->c, "task ISBERD [%s0x%llx]", ra != 255 ? "R" : "", off);
                return st_dst(b, i, "WG_INDEX");
            }
            if (rb != 255)
                b->regs[rb] = 1;
            if (ra == 255 && off == 4)
                return F("task_count = %s;", st_reg(b, rb));
            if (ra == 255 && off < 16)
                st_fail(b->c, "task ISBEWR [0x%llx]", off);
            const char *addr = ra != 255 ? F("(%s + 0x%llxu)", st_src(b, i, 'a'), off) : F("0x%llxu", off);
            return F("tp[min((%s - 0x10u) >> 2, 1023u)] = %s;", addr, st_reg(b, rb));
        }
        const char *addr = ra != 255 ? F("(%s + 0x%llxu)", st_src(b, i, 'a'), off) : F("0x%llxu", off);
        if (read) {
            if (!EQ(S("base"), "ATTR") || EQ(S("io"), "O"))
                st_fail(b->c, "mesh ISBERD.%s.%s", S("base"), S("io"));
            if (ra == 255 && off == 0)
                return st_dst(b, i, "WG_INDEX");
            return st_dst(b, i, F("tp[min((%s - 0x10u) >> 2, 1023u)]", addr));
        }
        if (rb != 255)
            b->regs[rb] = 1;
        if (EQ(S("base"), "ATTR") && EQ(S("skew"), "SKEW"))
            return F("{ uint w = %s >> 2; if (w < MV_WORDS) mv[w] = %s; }", addr, st_reg(b, rb));
        if (EQ(S("base"), "ATTR"))
            st_fail(b->c, "mesh ISBEWR.ATTR without SKEW");
        if (ra == 255 && off == 3 && EQ(S("sz"), "32"))
            return F("mprims = %s;", st_reg(b, rb));
        if (*S("sz") && !EQ(S("sz"), "8") && !EQ(S("sz"), "U8"))
            st_fail(b->c, "mesh ISBEWR.%s [0x%llx]", S("sz"), off);
        return F("{ uint ib = %s - 4u; if (ib < MESH_PRIMS * 3u) mib[ib] = %s & 0xffu; }", addr, st_reg(b, rb));
    }
    if (EQ(op, "EXIT")) {
        if (!EQ(b->stage, "ps"))
            return b->zombie && (D("Pg", 7) != 7 || D("Pg@not", 0)) ? "exited = true;" : "return;";
        StLines out = {0};
        int r = 0;
        for (int rt = 0; rt < 8; rt++) {
            unsigned mask = (b->p->sph[18] >> (rt * 4)) & 15;
            if (!mask)
                continue;
            for (int k = 0; k < 4; k++)
                if (mask >> k & 1) {
                    b->regs[r + k] = 1;
                    st_line(b->c, &out, F("out_color%d[%d] = uintBitsToFloat(r%d);", rt, k, r + k));
                    b->out_attrs[rt] = 1;
                }
            r += 4;
        }
        if (b->p->sph[19] >> 1 & 1) {
            b->regs[r + 1] = 1;
            st_line(b->c, &out, F("gl_FragDepth = uintBitsToFloat(r%d);", r + 1));
        }
        return F("%s return;", st_join(b->c, &out, " "));
    }
    return NULL;
}
