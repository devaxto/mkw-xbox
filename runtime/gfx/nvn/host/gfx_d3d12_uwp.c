// Translate supported NVN command records into the Xbox host's D3D12 replay.
#ifdef MKW_UWP_NATIVE

#include "nvn_api.h"
#include "nvn_tex.h"
#include "hangwatch.h"
#include "platform/uwp_d3d12.h"

enum { USER_BANK_COUNT = 18, CONSTANT_BYTES = 65536, DRIVER_BANK_BYTES = 0x800 };

typedef struct {
    UwpD3D12Target color[8];
    UwpD3D12Depth depth_target;
    va_st attributes[UWP_D3D12_VERTEX_SLOTS];
    vs_st streams[UWP_D3D12_VERTEX_SLOTS];
    NVNbufferRange buffers[UWP_D3D12_VERTEX_SLOTS];
    UwpD3D12ConstantBank user_banks[UWP_D3D12_GRAPHICS_STAGES][USER_BANK_COUNT];
    uint8_t driver_banks[UWP_D3D12_GRAPHICS_STAGES][DRIVER_BANK_BYTES];
    uint8_t push_constants[NVN_C24_BYTES];
    uint64_t textures[UWP_D3D12_GRAPHICS_STAGES][UWP_D3D12_TEXTURE_SLOTS];
    const prog_t *program;
    UwpD3D12Rect scissor;
    float viewport[6];
    float depth_near, depth_far;
    int64_t copy_stride;
    uint32_t unsupported_state, depth_compare, depth_write;
    UwpD3D12Blend blend;
    uint8_t color_write_mask, cull, front_ccw;
    int ncolor, have_viewport, have_scissor;
    int disabled, discard, conditional, primitive_restart;
} ReplayState;

typedef struct {
    uint64_t serial;
    char vertex[65], pixel[65];
    UwpD3D12ConstantBank literals[UWP_D3D12_GRAPHICS_STAGES];
} ProgramKeys;

static void unavailable(unsigned op) {
    static uint8_t warned[OP_COUNT_];
    if (op < OP_COUNT_ && !__atomic_exchange_n(&warned[op], 1, __ATOMIC_RELAXED))
        rt_log("d3d12: unsupported NVN operation or state: %s", nvn_op_name(op));
}

static int target_format(const tex_t *t, const view_t *view) {
    if (!t || !t->serial || t->d.target != NVN_TEXTURE_TARGET_2D || t->d.samples > 1
        || (t->d.flags & NVN_TEXTURE_FLAGS_SPARSE) || !t->d.width || !t->d.height
        || t->d.width > INT32_MAX || t->d.height > INT32_MAX) return NVN_FORMAT_NONE;
    int format = t->d.format;
    if (view) {
        if ((view->set_levels && view->base_level) || (view->set_layers && (view->min_layer || view->nlayers > 1))
            || (view->set_target && view->target != NVN_TEXTURE_TARGET_2D)) return NVN_FORMAT_NONE;
        if (view->set_format) format = view->format;
    }
    return format;
}

static UwpD3D12Target target_of(const tex_t *t, const view_t *view) {
    int format = target_format(t, view);
    if (format != NVN_FORMAT_RGBA8 && format != NVN_FORMAT_RGBA8_SRGB) return (UwpD3D12Target){0};
    return (UwpD3D12Target){t->serial, t->d.width, t->d.height, format == NVN_FORMAT_RGBA8_SRGB};
}

static int read_material(const void *storage, UwpD3D12Target target, void *rows, uint32_t pitch) {
    tex_t texture;
    if (!storage || nvn_gpu_only((uintptr_t)storage) || !nvn_tex_live_at(storage, &texture)
        || texture.serial != target.serial || texture.d.width != target.width || texture.d.height != target.height
        || (texture.d.format != NVN_FORMAT_RGBA8 && texture.d.format != NVN_FORMAT_RGBA8_SRGB)
        || !texture.L.size || texture.L.size > UINT64_MAX - (uintptr_t)storage) return 0;
    const pool_t *pool = nvn_pool_find((uintptr_t)storage, texture.L.size);
    if (!pool || pool != texture.pool || (pool->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS)) return 0;
    return nvn_deswizzle(&texture.d, 0, 0, storage, rows, pitch) == 0;
}

void gfx_d3d12_texture_register(int id, const tex_t *texture, const view_t *view) {
    if (id < 0) return;
    UwpD3D12Target target = target_of(texture, view);
    if (target.serial && ((texture->d.levels > 1 && (!view || !view->set_levels || view->nlevels != 1))
        || (view && view->set_swizzle) || texture->d.swizzle_r != 2 || texture->d.swizzle_g != 3
        || texture->d.swizzle_b != 4 || texture->d.swizzle_a != 5)) target = (UwpD3D12Target){0};
    uwp_d3d12_register_texture((uint32_t)id, target, target.serial ? texture->mem : NULL, read_material);
}

void gfx_d3d12_sampler_register(int id, const samp_par *s) {
    static const uint8_t address[] = {
        [NVN_WRAP_MODE_CLAMP] = UWP_TEX_CLAMP,
        [NVN_WRAP_MODE_REPEAT] = UWP_TEX_WRAP,
        [NVN_WRAP_MODE_MIRROR_CLAMP] = UWP_TEX_MIRROR_ONCE,
        [NVN_WRAP_MODE_MIRROR_CLAMP_TO_EDGE] = UWP_TEX_MIRROR_ONCE,
        [NVN_WRAP_MODE_MIRROR_CLAMP_TO_BORDER] = UINT8_MAX,
        [NVN_WRAP_MODE_CLAMP_TO_BORDER] = UWP_TEX_BORDER,
        [NVN_WRAP_MODE_MIRRORED_REPEAT] = UWP_TEX_MIRROR,
        [NVN_WRAP_MODE_CLAMP_TO_EDGE] = UWP_TEX_CLAMP,
    };
    if (id < 0) return;
    if (!s || s->minf > NVN_MIN_FILTER_LINEAR_MIPMAP_LINEAR || s->magf > NVN_MAG_FILTER_LINEAR
        || s->ws >= sizeof address || s->wt >= sizeof address || s->wr >= sizeof address || s->cmp_mode) {
        uwp_d3d12_register_sampler((uint32_t)id, NULL);
        return;
    }
    UwpD3D12Sampler sampler = {
        .address = {address[s->ws], address[s->wt], address[s->wr]},
        .linear_min = s->minf & 1, .linear_mag = s->magf, .linear_mip = s->minf >= NVN_MIN_FILTER_NEAREST_MIPMAP_LINEAR,
        .anisotropy = s->aniso >= 2 && s->aniso <= 16 ? (uint8_t)s->aniso : 1,
        .lod_min = s->lod_min, .lod_max = s->lod_max, .lod_bias = s->lod_bias,
    };
    memcpy(sampler.border, s->border, sizeof sampler.border);
    uwp_d3d12_register_sampler((uint32_t)id, &sampler);
}

static UwpD3D12Depth depth_target_of(const tex_t *t, const view_t *view) {
    uint32_t format;
    switch (target_format(t, view)) {
    case NVN_FORMAT_DEPTH16: format = UWP_DEPTH16; break;
    case NVN_FORMAT_DEPTH24:
    case NVN_FORMAT_DEPTH24_STENCIL8: format = UWP_DEPTH24_STENCIL8; break;
    case NVN_FORMAT_DEPTH32F: format = UWP_DEPTH32F; break;
    default: return (UwpD3D12Depth){0};
    }
    return (UwpD3D12Depth){t->serial, t->d.width, t->d.height, format};
}

static UwpD3D12Rect full_rect(UwpD3D12Target t) {
    return (UwpD3D12Rect){0, 0, (int32_t)t.width, (int32_t)t.height};
}

static int full_region(const NVNcopyRegion *r, UwpD3D12Target t) {
    return !r->xoffset && !r->yoffset && !r->zoffset && r->width == (int32_t)t.width
        && r->height == (int32_t)t.height && r->depth == 1;
}

static UwpD3D12ConstantBank constant_range(uint64_t address, uint64_t size) {
    if (!address) return (UwpD3D12ConstantBank){0};
    uint64_t length = size > CONSTANT_BYTES ? CONSTANT_BYTES : size;
    const pool_t *pool = nvn_gpu_only(address) ? NULL : nvn_pool_find(address, length ? length : 1);
    // Keep an unreadable binding distinct from an unbound bank.
    if (!pool || (pool->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS)) return (UwpD3D12ConstantBank){NULL, 1};
    uint64_t offset = address - (uintptr_t)pool->mem;
    if (offset >= pool->size || length > pool->size - offset) return (UwpD3D12ConstantBank){NULL, 1};
    if (!length) {
        length = pool->size - offset;
        if (length > CONSTANT_BYTES) length = CONSTANT_BYTES;
    }
    return (UwpD3D12ConstantBank){(const void *)(uintptr_t)address, (uint32_t)length};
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
        // The NVN2 control block describes the compiler constants in the shader blob (Vulkan ubo_info).
        uint32_t size, offset, total;
        memcpy(&size, control + 0x3c, sizeof size);
        memcpy(&offset, control + 0x40, sizeof offset);
        memcpy(&total, control + 0x44, sizeof total);
        if (size) {
            unsigned graphics_stage = stage == GFX_STAGE_VS ? 0 : 1;
            uint64_t address = (uintptr_t)code;
            entry->literals[graphics_stage] = offset < total && size <= total - offset && address <= UINT64_MAX - offset
                ? constant_range(address + offset, size) : (UwpD3D12ConstantBank){NULL, 1};
        }
    }
    return entry;
}

static void bind_state(ReplayState *state, const p_bind_state *bind) {
    int unsupported;
    switch (bind->kind) {
    case 0: {
        blend_st blend;
        memcpy(&blend, bind->bytes, sizeof blend);
        if (!blend.target) {
            state->blend.src_rgb = (uint8_t)blend.src_rgb;
            state->blend.dst_rgb = (uint8_t)blend.dst_rgb;
            state->blend.src_alpha = (uint8_t)blend.src_a;
            state->blend.dst_alpha = (uint8_t)blend.dst_a;
            state->blend.op_rgb = (uint8_t)blend.eq_rgb;
            state->blend.op_alpha = (uint8_t)blend.eq_a;
        }
        return;
    }
    case 1: {
        color_st color;
        memcpy(&color, bind->bytes, sizeof color);
        state->blend.enabled = (uint8_t)(color.blend_en & 1);
        unsupported = color.logic_op != NVN_LOGIC_OP_COPY || color.alpha_func != NVN_ALPHA_FUNC_ALWAYS;
        break;
    }
    case 2: {
        chmask_st mask;
        memcpy(&mask, bind->bytes, sizeof mask);
        state->color_write_mask = (uint8_t)(mask.mask & 15);
        return;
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
        state->cull = (uint8_t)polygon.cull;
        state->front_ccw = polygon.front == NVN_FRONT_FACE_CCW;
        unsupported = polygon.mode != NVN_POLYGON_MODE_FILL || polygon.offset_en;
        break;
    }
    case 5: {
        ds_st depth;
        memcpy(&depth, bind->bytes, sizeof depth);
        state->depth_compare = depth.dt ? depth.df : UWP_COMPARE_DISABLED;
        state->depth_write = depth.dt && depth.dw;
        unsupported = depth.st || (depth.dt && (depth.df < NVN_DEPTH_FUNC_NEVER || depth.df > NVN_DEPTH_FUNC_ALWAYS));
        break;
    }
    default: return;
    }
    uint32_t bit = 1u << bind->kind;
    if (unsupported) state->unsupported_state |= bit;
    else state->unsupported_state &= ~bit;
}

static int vertex_inputs(const ReplayState *state, UwpD3D12Draw *packet) {
    static const uint8_t formats[256] = {
        [NVN_FORMAT_R32F] = UWP_VERTEX_R32F,
        [NVN_FORMAT_RG32F] = UWP_VERTEX_RG32F,
        [NVN_FORMAT_RGB32F] = UWP_VERTEX_RGB32F,
        [NVN_FORMAT_RGBA32F] = UWP_VERTEX_RGBA32F,
        [NVN_FORMAT_R16F] = UWP_VERTEX_R16F,
        [NVN_FORMAT_RG16F] = UWP_VERTEX_RG16F,
        [NVN_FORMAT_RGBA16F] = UWP_VERTEX_RGBA16F,
        [NVN_FORMAT_R8] = UWP_VERTEX_R8,
        [NVN_FORMAT_RG8] = UWP_VERTEX_RG8,
        [NVN_FORMAT_RGBA8] = UWP_VERTEX_RGBA8,
        [NVN_FORMAT_R8SN] = UWP_VERTEX_R8SN,
        [NVN_FORMAT_RG8SN] = UWP_VERTEX_RG8SN,
        [NVN_FORMAT_RGBA8SN] = UWP_VERTEX_RGBA8SN,
        [NVN_FORMAT_R16] = UWP_VERTEX_R16,
        [NVN_FORMAT_RG16] = UWP_VERTEX_RG16,
        [NVN_FORMAT_RGBA16] = UWP_VERTEX_RGBA16,
        [NVN_FORMAT_R16SN] = UWP_VERTEX_R16SN,
        [NVN_FORMAT_RG16SN] = UWP_VERTEX_RG16SN,
        [NVN_FORMAT_RGBA16SN] = UWP_VERTEX_RGBA16SN,
        [NVN_FORMAT_RGB10A2] = UWP_VERTEX_RGB10A2,
    };
    for (unsigned i = 0; i < UWP_D3D12_VERTEX_SLOTS; ++i) {
        va_st a = state->attributes[i];
        if (a.fmt == NVN_FORMAT_NONE) continue;
        if (!formats[a.fmt] || a.stream >= UWP_D3D12_VERTEX_SLOTS) return 0;
        packet->attributes[i] = (UwpD3D12VertexAttribute){formats[a.fmt], a.stream, a.offset};
        if (packet->streams[a.stream].data) continue;
        NVNbufferRange range = state->buffers[a.stream];
        if (!range.address || nvn_gpu_only(range.address)) return 0;
        const pool_t *pool = nvn_pool_find(range.address, range.size ? range.size : 1);
        if (!pool || (pool->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS)) return 0;
        uint64_t offset = range.address - (uintptr_t)pool->mem;
        if (offset >= pool->size || range.size > pool->size - offset) return 0;
        vs_st stream = state->streams[a.stream];
        packet->streams[a.stream] = (UwpD3D12VertexStream){
            (const void *)(uintptr_t)range.address, range.size ? range.size : pool->size - offset,
            stream.stride, stream.divisor,
        };
    }
    return 1;
}

static int vertex_range(int first, int count) {
    return first >= 0 && first <= UWP_D3D12_VERTEX_SLOTS
        && count >= 0 && count <= UWP_D3D12_VERTEX_SLOTS - first;
}

static void graphics_constants(ReplayState *state, const ProgramKeys *keys, UwpD3D12Draw *packet) {
    for (unsigned stage = 0; stage < UWP_D3D12_GRAPHICS_STAGES; ++stage) {
        uint8_t *driver = state->driver_banks[stage];
        memcpy(driver + 0x644, &packet->base_instance, sizeof packet->base_instance);
        packet->constants[stage][0] = (UwpD3D12ConstantBank){driver, DRIVER_BANK_BYTES};
        packet->constants[stage][1] = keys->literals[stage];
        memcpy(&packet->constants[stage][3], state->user_banks[stage], sizeof state->user_banks[stage]);
        packet->constants[stage][24] = (UwpD3D12ConstantBank){state->push_constants, NVN_C24_BYTES};
    }
}

static int direct_draw(UwpD3D12Batch *batch, ReplayState *state, int primitive, int count,
                       int base_vertex, int base_instance, int instances, const void *indices, uint32_t index_stride) {
    if (state->disabled || state->discard || state->cull == NVN_FACE_FRONT_AND_BACK || !count) return 1;
    if (state->ncolor != 1 || state->conditional || state->unsupported_state
        || (state->depth_compare && !state->depth_target.serial)
        || nvn_depth_minus_w()
        || !state->color[0].serial || !state->program || !state->program->serial
        || (primitive != NVN_DRAW_PRIMITIVE_TRIANGLES && primitive != NVN_DRAW_PRIMITIVE_TRIANGLE_STRIP)
        || (!indices && base_vertex < 0) || count < 0 || base_instance < 0 || instances < 0) return 0;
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
        .depth = state->depth_target, .depth_compare = state->depth_compare, .depth_write = state->depth_write,
        .blend = state->blend, .color_write_mask = state->color_write_mask,
        .triangle_strip = primitive == NVN_DRAW_PRIMITIVE_TRIANGLE_STRIP,
        .cull = state->cull, .front_ccw = state->front_ccw,
    };
    if (!vertex_inputs(state, &packet)) return 0;
    if (state->have_viewport) memcpy(packet.viewport, state->viewport, sizeof packet.viewport);
    packet.viewport[4] = state->depth_near;
    packet.viewport[5] = state->depth_far;
    memcpy(packet.vertex_key, keys->vertex, sizeof packet.vertex_key);
    memcpy(packet.pixel_key, keys->pixel, sizeof packet.pixel_key);
    graphics_constants(state, keys, &packet);
    memcpy(packet.textures, state->textures, sizeof packet.textures);
    return uwp_d3d12_draw(batch, target, &packet);
}

static uint32_t index_size(int type) {
    switch (type) {
    case NVN_INDEX_TYPE_UNSIGNED_SHORT: return 2;
    case NVN_INDEX_TYPE_UNSIGNED_INT: return 4;
    default: return 0;
    }
}

static int indexed_draw(UwpD3D12Batch *batch, ReplayState *state, const p_draw_idx *draw) {
    if (state->disabled || state->discard || !draw->count) return 1;
    uint32_t stride = index_size(draw->itype);
    if (state->primitive_restart || draw->count < 0 || !stride || !draw->ibuf || nvn_gpu_only(draw->ibuf)) return 0;
    const pool_t *pool = nvn_pool_find(draw->ibuf, (uint64_t)draw->count * stride);
    if (!pool || (pool->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS)) return 0;
    return direct_draw(batch, state, draw->prim, draw->count, draw->base_vertex, draw->base_instance,
                       draw->instances, (const void *)(uintptr_t)draw->ibuf, stride);
}

static int indirect_draw(UwpD3D12Batch *batch, ReplayState *state, const p_draw_idx_ind *draw) {
    if (state->disabled || state->discard) return 1;
    // The NVN submit path snapshots one CPU-visible indirect argument block before it can be reused.
    if (!draw->snapped || draw->count) return 0;
    const uint32_t *args = draw->snap;
    if (!args[0] || !args[1]) return 1;
    if (args[0] > INT32_MAX || args[1] > INT32_MAX) return 0;
    if (draw->itype == -1) {
        if (args[2] > INT32_MAX || args[3] > INT32_MAX) return 0;
        return direct_draw(batch, state, draw->prim, (int)args[0], (int)args[2], (int)args[3], (int)args[1], NULL, 0);
    }
    const uint32_t stride = index_size(draw->itype);
    const uint64_t offset = (uint64_t)args[2] * stride;
    if (!stride || !draw->ibuf || draw->ibuf > UINT64_MAX - offset || args[4] > INT32_MAX) return 0;
    int32_t vertex;
    memcpy(&vertex, &args[3], sizeof vertex);
    const p_draw_idx indexed = {
        .prim = draw->prim, .itype = draw->itype, .count = (int32_t)args[0],
        .base_vertex = vertex, .base_instance = (int32_t)args[4], .instances = (int32_t)args[1],
        .ibuf = draw->ibuf + offset,
    };
    return indexed_draw(batch, state, &indexed);
}

static int copy_buffer_texture(UwpD3D12Batch *batch, const ReplayState *state, const p_copy_b2t *copy) {
    UwpD3D12Target dst = target_of(copy->tex, copy->has_view ? &copy->view : NULL);
    const NVNcopyRegion *r = &copy->r;
    if (!dst.serial || !copy->src || nvn_gpu_only(copy->src) || copy->flags || r->zoffset || r->depth != 1
        || r->xoffset < 0 || r->yoffset < 0 || r->width <= 0 || r->height <= 0
        || (int64_t)r->xoffset + r->width > dst.width || (int64_t)r->yoffset + r->height > dst.height) return 0;
    uint64_t row = (uint64_t)r->width * 4;
    uint64_t pitch = state->copy_stride > 0 ? (uint64_t)state->copy_stride : row;
    uint64_t last = (uint64_t)r->height - 1;
    if (pitch < row || pitch % 4 || last > (UINT64_MAX - row) / pitch) return 0;
    uint64_t size = last * pitch + row;
    if (copy->src > UINT64_MAX - size) return 0;
    const pool_t *pool = nvn_pool_find(copy->src, size);
    if (!pool || (pool->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS)) return 0;
    UwpD3D12Rect area = {r->xoffset, r->yoffset, r->width, r->height};
    return uwp_d3d12_upload(batch, dst, area, (const void *)(uintptr_t)copy->src, size, pitch);
}

static int record(UwpD3D12Batch *batch, ReplayState *state, const op_hdr *h) {
    const void *payload = nvn_op_payload(h);
    switch (h->op) {
    case OP_SET_RT: {
        const p_set_rt *rt = payload;
        state->ncolor = rt->n >= 0 && rt->n <= 8 ? rt->n : 0;
        state->depth_target = depth_target_of(rt->depth, rt->has_dview ? &rt->dview : NULL);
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
    case OP_BIND_VATTR: {
        const p_bind_vattr *bind = payload;
        if (!vertex_range(bind->first, bind->n)) return 0;
        memset(state->attributes, 0, sizeof state->attributes);
        memcpy(&state->attributes[bind->first], bind->st, (size_t)bind->n * sizeof bind->st[0]);
        return 1;
    }
    case OP_BIND_VSTREAM: {
        const p_bind_vstream *bind = payload;
        if (!vertex_range(bind->first, bind->n)) return 0;
        memset(state->streams, 0, sizeof state->streams);
        memcpy(&state->streams[bind->first], bind->st, (size_t)bind->n * sizeof bind->st[0]);
        return 1;
    }
    case OP_BIND_VBUF: {
        const p_bind_vbuf *bind = payload;
        if (!vertex_range(bind->first, bind->n)) return 0;
        memcpy(&state->buffers[bind->first], bind->r, (size_t)bind->n * sizeof bind->r[0]);
        return 1;
    }
    case OP_BIND_UBO: {
        const p_bind_buf *bind = payload;
        if ((unsigned)bind->stage < UWP_D3D12_GRAPHICS_STAGES && (unsigned)bind->index < USER_BANK_COUNT)
            state->user_banks[bind->stage][bind->index] = constant_range(bind->addr, bind->size);
        return 1;
    }
    case OP_BIND_SSBO: {
        const p_bind_buf *bind = payload;
        if ((unsigned)bind->stage < UWP_D3D12_GRAPHICS_STAGES && (unsigned)bind->index < 16) {
            // vk_c0_fill uses 16-byte entries {address, size, padding} in the graphics storage tables.
            unsigned base = bind->stage == NVN_SHADER_STAGE_VERTEX ? 0x110 : 0x510;
            uint8_t *entry = state->driver_banks[bind->stage] + base + 16 * bind->index;
            const uint32_t size = (uint32_t)bind->size;
            memcpy(entry, &bind->addr, sizeof bind->addr);
            memcpy(entry + sizeof bind->addr, &size, sizeof size);
        }
        return 1;
    }
    case OP_BIND_TEX: {
        const p_bind_handles *bind = payload;
        if ((unsigned)bind->stage >= UWP_D3D12_GRAPHICS_STAGES || bind->first >= UWP_D3D12_TEXTURE_SLOTS) return 1;
        if (bind->first < 0 || bind->n < 0 || bind->n > (int)(sizeof bind->h / sizeof bind->h[0])) return 0;
        int n = UWP_D3D12_TEXTURE_SLOTS - bind->first;
        if (n > bind->n) n = bind->n;
        memcpy(&state->textures[bind->stage][bind->first], bind->h, (size_t)n * sizeof bind->h[0]);
        return 1;
    }
    case OP_PUSH_CONST: {
        const p_push_const *push = payload;
        if (push->stage == NVN_SHADER_STAGE_COMPUTE) return 1;
        if ((unsigned)push->offset > NVN_C24_BYTES || (unsigned)push->size > NVN_C24_BYTES - (unsigned)push->offset)
            return 0;
        memcpy(state->push_constants + push->offset, push->data, (size_t)push->size);
        return 1;
    }
    case OP_CLEAR_COLOR: {
        const p_clear_color *clear = payload;
        if (state->disabled || !(clear->mask & 15)) return 1;
        if (state->conditional || (clear->mask & 15) != 15 || clear->index < 0 || clear->index >= state->ncolor)
            return 0;
        UwpD3D12Target t = state->color[clear->index];
        return t.serial && uwp_d3d12_clear(batch, t, clear->rgba, state->have_scissor ? state->scissor : full_rect(t));
    }
    case OP_CLEAR_DS: {
        const p_clear_ds *clear = payload;
        uint8_t stencil_mask = (uint8_t)clear->stencil_mask;
        if (state->disabled || (!clear->depth_mask && !stencil_mask)) return 1;
        UwpD3D12Depth t = state->depth_target;
        if (state->conditional || !t.serial || (stencil_mask && stencil_mask != UINT8_MAX)) return 0;
        UwpD3D12Rect rect = state->have_scissor ? state->scissor
            : (UwpD3D12Rect){0, 0, (int32_t)t.width, (int32_t)t.height};
        return uwp_d3d12_clear_depth(batch, t, rect, clear->depth_mask, clear->depth,
                                     stencil_mask != 0, (uint8_t)clear->stencil);
    }
    case OP_CLEAR_TEX: {
        const p_clear_tex *clear = payload;
        if (!(clear->mask & 15)) return 1;
        UwpD3D12Target t = target_of(clear->tex, clear->has_view ? &clear->view : NULL);
        const NVNcopyRegion *r = &clear->r;
        return t.serial && !clear->is_uint && (clear->mask & 15) == 15 && !r->zoffset && r->depth == 1
            && uwp_d3d12_clear(batch, t, clear->c.f, (UwpD3D12Rect){r->xoffset, r->yoffset, r->width, r->height});
    }
    case OP_COPY_STRIDE:
        state->copy_stride = ((const p_copy_stride *)payload)->stride;
        return 1;
    case OP_COPY_B2T:
        return copy_buffer_texture(batch, state, payload);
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
    case OP_DRAW_IDX_IND:
        return indirect_draw(batch, state, payload);
    case OP_DRAW_MESH: case OP_DISPATCH: case OP_DISPATCH_IND:
    case OP_COPY_T2B:
        return 0;
    default:
        return 1;
    }
}

uint64_t gfx_d3d12_submit(const uint64_t *handles, int count) {
    UwpD3D12Batch *batch = uwp_d3d12_begin();
    ReplayState state = {
        .depth_far = 1,
        .blend = {0, UWP_BLEND_ONE, UWP_BLEND_ZERO, UWP_BLEND_ONE, UWP_BLEND_ZERO, UWP_BLEND_ADD, UWP_BLEND_ADD},
        .color_write_mask = 15, .front_ccw = 1,
    };
    const float max_point_size = 2047.0f;
    for (unsigned stage = 0; stage < UWP_D3D12_GRAPHICS_STAGES; ++stage)
        memcpy(state.driver_banks[stage] + 0x610, &max_point_size, sizeof max_point_size);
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
