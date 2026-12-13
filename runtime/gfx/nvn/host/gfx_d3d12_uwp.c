// Translate supported NVN command records into the Xbox host's D3D12 replay.
#ifdef MKW_UWP_NATIVE

#include "nvn_api.h"
#include "hangwatch.h"
#include "platform/uwp_d3d12.h"

typedef struct {
    UwpD3D12Target color[8];
    const prog_t *program;
    UwpD3D12Rect scissor;
    float viewport[6];
    float depth_near, depth_far;
    uint32_t unsupported_state;
    int ncolor, depth, have_viewport, have_scissor;
    int disabled, discard, conditional, resource_binds, primitive_restart;
} ReplayState;

typedef struct { uint64_t serial; char vertex[65], pixel[65]; } ProgramKeys;

static void unavailable(unsigned op) {
    static uint8_t warned[OP_COUNT_];
    if (op < OP_COUNT_ && !__atomic_exchange_n(&warned[op], 1, __ATOMIC_RELAXED))
        rt_log("d3d12: unsupported NVN operation or state: %s", nvn_op_name(op));
}

static UwpD3D12Target target_of(const tex_t *t, const view_t *view) {
    if (!t || !t->serial || t->d.target != NVN_TEXTURE_TARGET_2D || t->d.samples > 1
        || (t->d.flags & NVN_TEXTURE_FLAGS_SPARSE) || !t->d.width || !t->d.height
        || t->d.width > INT32_MAX || t->d.height > INT32_MAX) return (UwpD3D12Target){0};
    int format = t->d.format;
    if (view) {
        if ((view->set_levels && view->base_level) || (view->set_layers && (view->min_layer || view->nlayers > 1))
            || (view->set_target && view->target != NVN_TEXTURE_TARGET_2D)) return (UwpD3D12Target){0};
        if (view->set_format) format = view->format;
    }
    if (format != NVN_FORMAT_RGBA8 && format != NVN_FORMAT_RGBA8_SRGB) return (UwpD3D12Target){0};
    return (UwpD3D12Target){t->serial, t->d.width, t->d.height, format == NVN_FORMAT_RGBA8_SRGB};
}

static UwpD3D12Rect full_rect(UwpD3D12Target t) {
    return (UwpD3D12Rect){0, 0, (int32_t)t.width, (int32_t)t.height};
}

static int full_region(const NVNcopyRegion *r, UwpD3D12Target t) {
    return !r->xoffset && !r->yoffset && !r->zoffset && r->width == (int32_t)t.width
        && r->height == (int32_t)t.height && r->depth == 1;
}

static const ProgramKeys *program_keys(const prog_t *program) {
    static _Thread_local ProgramKeys cache[128];
    ProgramKeys *entry = &cache[program->serial % 128];
    if (entry->serial == program->serial) return entry;
    *entry = (ProgramKeys){.serial = program->serial};
    uint32_t count = program->nstage;
    if (count > sizeof program->sd / sizeof program->sd[0]) return entry;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *control = program->sd[i].control;
        const uint8_t *code = (const uint8_t *)(uintptr_t)program->sd[i].data;
        if (!control || !code || nvn_gpu_only((uintptr_t)code)) continue;
        int stage = nvn2_program_stage(control, code);
        char *out = stage == GFX_STAGE_VS ? entry->vertex : stage == GFX_STAGE_FS ? entry->pixel : NULL;
        if (!out) continue;
        uint8_t key[32];
        nvn2_program_key(control, code, key);
        static const char digits[] = "0123456789abcdef";
        for (size_t j = 0; j < sizeof key; ++j) {
            out[j * 2] = digits[key[j] >> 4];
            out[j * 2 + 1] = digits[key[j] & 15];
        }
    }
    return entry;
}

static void bind_state(ReplayState *state, const p_bind_state *bind) {
    int unsupported;
    switch (bind->kind) {
    case 1: {
        color_st color;
        memcpy(&color, bind->bytes, sizeof color);
        unsupported = (color.blend_en & 1) || color.logic_op != NVN_LOGIC_OP_COPY || color.alpha_func != NVN_ALPHA_FUNC_ALWAYS;
        break;
    }
    case 2: {
        chmask_st mask;
        memcpy(&mask, bind->bytes, sizeof mask);
        unsupported = (mask.mask & 15) != 15;
        break;
    }
    case 3: {
        ms_st multisample;
        memcpy(&multisample, bind->bytes, sizeof multisample);
        unsupported = multisample.a2c || (multisample.enable && multisample.samples > 1);
        break;
    }
    case 4: {
        poly_st polygon;
        memcpy(&polygon, bind->bytes, sizeof polygon);
        unsupported = polygon.cull != NVN_FACE_NONE || polygon.mode != NVN_POLYGON_MODE_FILL || polygon.offset_en;
        break;
    }
    case 5: {
        ds_st depth;
        memcpy(&depth, bind->bytes, sizeof depth);
        unsupported = depth.dt || depth.st;
        break;
    }
    default: return;
    }
    uint32_t bit = 1u << bind->kind;
    if (unsupported) state->unsupported_state |= bit;
    else state->unsupported_state &= ~bit;
}

static int direct_draw(UwpD3D12Batch *batch, const ReplayState *state, int primitive, int count,
                       int base_vertex, int base_instance, int instances, const void *indices, uint32_t index_stride) {
    if (state->disabled || state->discard || !count) return 1;
    if (state->ncolor != 1 || state->depth || state->conditional || state->resource_binds || state->unsupported_state
        || nvn_depth_minus_w()
        || !state->color[0].serial || !state->program || !state->program->serial
        || primitive != NVN_DRAW_PRIMITIVE_TRIANGLES || (!indices && base_vertex < 0) || count < 0
        || base_instance < 0 || instances < 0) return 0;
    const ProgramKeys *keys = program_keys(state->program);
    if (!keys->vertex[0] || !keys->pixel[0]) return 0;
    UwpD3D12Target target = state->color[0];
    UwpD3D12Draw packet = {
        .program = state->program->serial,
        .viewport = {0, 0, (float)target.width, (float)target.height, 0, 1},
        .scissor = state->have_scissor ? state->scissor : full_rect(target),
        .first = (uint32_t)base_vertex, .count = (uint32_t)count,
        .base_instance = (uint32_t)base_instance, .instances = instances > 0 ? (uint32_t)instances : 1,
        .indices = indices, .index_stride = index_stride,
    };
    if (state->have_viewport) memcpy(packet.viewport, state->viewport, sizeof packet.viewport);
    packet.viewport[4] = state->depth_near;
    packet.viewport[5] = state->depth_far;
    memcpy(packet.vertex_key, keys->vertex, sizeof packet.vertex_key);
    memcpy(packet.pixel_key, keys->pixel, sizeof packet.pixel_key);
    return uwp_d3d12_draw(batch, target, &packet);
}

static int indexed_draw(UwpD3D12Batch *batch, const ReplayState *state, const p_draw_idx *draw) {
    if (state->disabled || state->discard || !draw->count) return 1;
    uint32_t stride = draw->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? 2 : 4;
    if (state->primitive_restart || draw->count < 0
        || (draw->itype != NVN_INDEX_TYPE_UNSIGNED_SHORT && draw->itype != NVN_INDEX_TYPE_UNSIGNED_INT)
        || !draw->ibuf || nvn_gpu_only(draw->ibuf) || !nvn_pool_find(draw->ibuf, (uint64_t)draw->count * stride)) return 0;
    return direct_draw(batch, state, draw->prim, draw->count, draw->base_vertex, draw->base_instance,
                       draw->instances, (const void *)(uintptr_t)draw->ibuf, stride);
}

static int record(UwpD3D12Batch *batch, ReplayState *state, const op_hdr *h) {
    const void *payload = nvn_op_payload(h);
    switch (h->op) {
    case OP_SET_RT: {
        const p_set_rt *rt = payload;
        state->ncolor = rt->n >= 0 && rt->n <= 8 ? rt->n : 0;
        state->depth = rt->depth != NULL;
        for (int i = 0; i < state->ncolor; ++i)
            state->color[i] = target_of(rt->color[i], rt->has_cview[i] ? &rt->cview[i] : NULL);
        return 1;
    }
    case OP_VIEWPORTS: {
        const p_viewports *v = payload;
        if (v->first == 0 && v->n == 1) {
            memcpy(state->viewport, v->v[0], sizeof state->viewport);
            state->have_viewport = 1;
        }
        return 1;
    }
    case OP_DEPTH_RANGE: {
        const p_depth_range *range = payload;
        state->depth_near = range->n;
        state->depth_far = range->f;
        return 1;
    }
    case OP_SCISSOR: {
        const p_scissor *r = payload;
        state->scissor = (UwpD3D12Rect){r->x, r->y, r->w, r->h};
        state->have_scissor = 1;
        return 1;
    }
    case OP_RENDER_ENABLE:
        state->disabled = !((const p_flag *)payload)->value;
        state->conditional = 0;
        return 1;
    case OP_RENDER_COND:
        state->conditional = 1;
        return 1;
    case OP_RASTER_DISCARD:
        state->discard = ((const p_flag *)payload)->value != 0;
        return 1;
    case OP_PRIM_RESTART:
        state->primitive_restart = ((const p_prim_restart *)payload)->enable != 0;
        return 1;
    case OP_BIND_PROGRAM: {
        const p_bind_program *bind = payload;
        const unsigned graphics = NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT;
        if (bind->stages & graphics) {
            state->program = ((unsigned)bind->stages & graphics) == graphics ? bind->prog : NULL;
        }
        return 1;
    }
    case OP_BIND_STATE:
        bind_state(state, payload);
        return 1;
    case OP_BIND_VATTR: case OP_BIND_VBUF: case OP_BIND_UBO:
    case OP_BIND_SSBO: case OP_BIND_TEX: case OP_BIND_SAMP: case OP_BIND_IMG: case OP_PUSH_CONST:
        state->resource_binds = 1;
        return 1;
    case OP_CLEAR_COLOR: {
        const p_clear_color *clear = payload;
        if (state->disabled || !(clear->mask & 15)) return 1;
        if (state->conditional || (clear->mask & 15) != 15 || clear->index < 0 || clear->index >= state->ncolor)
            return 0;
        UwpD3D12Target t = state->color[clear->index];
        return t.serial && uwp_d3d12_clear(batch, t, clear->rgba, state->have_scissor ? state->scissor : full_rect(t));
    }
    case OP_CLEAR_TEX: {
        const p_clear_tex *clear = payload;
        if (!(clear->mask & 15)) return 1;
        UwpD3D12Target t = target_of(clear->tex, clear->has_view ? &clear->view : NULL);
        const NVNcopyRegion *r = &clear->r;
        return t.serial && !clear->is_uint && (clear->mask & 15) == 15 && !r->zoffset && r->depth == 1
            && uwp_d3d12_clear(batch, t, clear->c.f, (UwpD3D12Rect){r->xoffset, r->yoffset, r->width, r->height});
    }
    case OP_COPY_T2T: {
        const p_copy_t2t *copy = payload;
        UwpD3D12Target src = target_of(copy->src, copy->has_sv ? &copy->sv : NULL);
        UwpD3D12Target dst = target_of(copy->dst, copy->has_dv ? &copy->dv : NULL);
        return src.serial && dst.serial && !copy->flags && full_region(&copy->sr, src)
            && full_region(&copy->dr, dst) && uwp_d3d12_copy(batch, src, dst);
    }
    case OP_DRAW: {
        const p_draw *draw = payload;
        return direct_draw(batch, state, draw->prim, draw->count, draw->first, draw->base_instance, draw->instances, NULL, 0);
    }
    case OP_DRAW_IDX:
        return indexed_draw(batch, state, payload);
    case OP_DRAW_IDX_IND: case OP_DRAW_MESH: case OP_DISPATCH: case OP_DISPATCH_IND:
    case OP_COPY_B2T: case OP_COPY_T2B: case OP_CLEAR_DS:
        return 0;
    default:
        return 1;
    }
}

uint64_t gfx_d3d12_submit(const uint64_t *handles, int count) {
    UwpD3D12Batch *batch = uwp_d3d12_begin();
    ReplayState state = {.depth_far = 1};
    for (int i = 0; i < count; ++i) {
        for (const op_hdr *h = nvn_op_first(handles[i]); h->op != OP_END; h = nvn_op_next(h)) {
            if (h->op == OP_SIGNAL_EVENT || h->op == OP_REPORT_COUNTER) {
                // A CPU-visible signal or report must follow the GPU commands before it.
                uint64_t fence = uwp_d3d12_end(batch);
                if (!uwp_d3d12_fence_wait(fence, 5000000000ull)) unavailable(h->op);
                gfx_cpu_replay(h);
                batch = uwp_d3d12_begin();
                continue;
            }
            gfx_cpu_replay(h);
            if (!record(batch, &state, h)) {
                unavailable(h->op);
                if (h->op == OP_DRAW || h->op == OP_DRAW_IDX || h->op == OP_DRAW_IDX_IND || h->op == OP_DRAW_MESH)
                    __atomic_fetch_add(&gfx_counters.draws_skipped, 1, __ATOMIC_RELAXED);
            }
        }
    }
    uint64_t fence = uwp_d3d12_end(batch);
    return fence ? fence : uwp_d3d12_fence_queued();
}

void gfx_d3d12_present(const tex_t *texture, const int crop[4], uint64_t at_ns) {
    (void)at_ns;
    UwpD3D12Target target = target_of(texture, NULL);
    UwpD3D12Rect rect = full_rect(target);
    if (crop && crop[2] > 0 && crop[3] > 0) rect = (UwpD3D12Rect){crop[0], crop[1], crop[2], crop[3]};
    uint64_t frame = __atomic_add_fetch(&gfx_counters.frames, 1, __ATOMIC_RELAXED);
    int presented = target.serial && uwp_d3d12_publish(target, rect);
    if (frame <= 8)
        rt_log("d3d12: NVN present #%llu serial=%llu gpu_image=%d", (unsigned long long)frame,
               (unsigned long long)target.serial, presented);
    hang_frame(frame);
    perf_present(frame);
    uwp_on_guest_present(frame);
}

#endif
