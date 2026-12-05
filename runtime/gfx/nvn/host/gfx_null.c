// The null graphics back end: no GPU. Every submit completes at
// once and advances the fence value, pools always initialise, presents are only counted, texel reads return zeros.
// A submit performs the CPU-visible side effects of its op streams in order: event signals, counter reports (timestamp
// ticks, counter 0), buffer-to-buffer copies and uniform updates.
// It is the CPU-side gate for the NVN front end. Also the back-end choice (gfx_backend) and the statistics (gfx_stats).
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cap.h"
#include "gfx.h"
#include "hangwatch.h"
#include "host.h"
#include "nvn_api.h"
#include "nvn_tex.h"

// tex_deswizzle.c — avoid pulling Vulkan via tex.h on the UWP null path.
int nvn_deswizzle(const nvn_texdesc *d, unsigned level, unsigned layer, const void *src, void *dst, size_t pitch);
int nvn_swizzle(const nvn_texdesc *d, unsigned level, unsigned layer, const void *src, size_t pitch, void *dst);

#ifdef MKW_UWP_NATIVE
#include "uwp_fb.h"
#endif

GfxStats gfx_counters;

GfxStats gfx_stats(void) {
    GfxStats s;
    s.frames = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    s.nvn_calls = __atomic_load_n(&gfx_counters.nvn_calls, __ATOMIC_RELAXED);
    s.nvn_distinct = __atomic_load_n(&gfx_counters.nvn_distinct, __ATOMIC_RELAXED);
    s.unimplemented = __atomic_load_n(&gfx_counters.unimplemented, __ATOMIC_RELAXED);
    s.validation_errors = __atomic_load_n(&gfx_counters.validation_errors, __ATOMIC_RELAXED);
    s.shader_failures = __atomic_load_n(&gfx_counters.shader_failures, __ATOMIC_RELAXED);
    s.draws_skipped = __atomic_load_n(&gfx_counters.draws_skipped, __ATOMIC_RELAXED);
    return s;
}

// MKW_GPU=null|vulkan, default vulkan (rt_config); chosen once.
// Xbox UWP bring-up has no Vulkan loader in the app container: stay on the null
// back end until the D3D12 GfxBackend is wired (docs/xbox/bringup.md).
const GfxBackend *gfx_backend(void) {
    static const GfxBackend *chosen;
    const GfxBackend *b = __atomic_load_n(&chosen, __ATOMIC_ACQUIRE);
    if (b) return b;
#ifdef MKW_UWP_NATIVE
    b = &gfx_null_backend;
#else
    const char *gpu = rt_config()->gpu;
    b = gpu && !strcmp(gpu, "null") ? &gfx_null_backend : cap_wrap(&gfx_vulkan_backend);
#endif
    __atomic_store_n(&chosen, b, __ATOMIC_RELEASE);
    return b;
}

static uint64_t fence;

static int null_pool_init(pool_t *p) { (void)p; return 1; }
static void null_pool_fini(pool_t *p) { (void)p; }
static int null_pool_map_virtual(pool_t *v, int n, const void *requests) { (void)v, (void)n, (void)requests; return 1; }
static void null_texture_register(int id, const tex_t *t, const view_t *v) { (void)id, (void)t, (void)v; }
static void null_sampler_register(int id, const samp_par *s) { (void)id, (void)s; }
static void null_texture_release(const tex_t *t) { (void)t; }
static void null_program_release(const prog_t *p) { (void)p; }

// The CPU-visible side effects of one op stream, in stream order (MNG nvn_mtl.m mtl_exec and the commit handler:
// 10618-10642, 1677-1678, 1960-1985). Everything else (draws, dispatches, clears, texture copies) has no effect here.
// Addresses of CPU-invisible pools (the GPU window) hold no host memory, so those writes are dropped.
static void *null_cpu_addr(uint64_t addr, uint64_t size, const char *what) {
    if (nvn_gpu_only(addr)) return NULL;
    if (!nvn_pool_find(addr, size ? size : 1)) rt_fatal("gfx: null back end: %s at %#llx (%llu bytes) is in no memory pool", what,
                                                        (unsigned long long)addr, (unsigned long long)size);
    return (void *)(uintptr_t)addr;
}

// NVNcounterData = {counter, timestamp}. Timestamps are GetSystemTick ticks (RT_TICK_HZ); every counter
// type the null GPU cannot measure (all but the timestamps, samples passed included) reports 0.
static void null_report(uint64_t addr) {
    NVNcounterData *d = null_cpu_addr(addr, sizeof *d, "counter report");
    if (!d) return;
    uint64_t rec[2] = {0, rt_ticks()};
    memcpy(d, rec, sizeof rec);
}

static void null_replay(uint64_t handle) {
    for (const op_hdr *h = nvn_op_first(handle);; h = nvn_op_next(h)) {
        const void *a = nvn_op_payload(h);
        switch (h->op) {
        case OP_END: return;
        case OP_SIGNAL_EVENT: {
            const p_signal_event *e = a;
            if (e->mode == NVN_EVENT_SIGNAL_MODE_ADD) __atomic_fetch_add(e->val, e->value, __ATOMIC_RELEASE);
            else __atomic_store_n(e->val, e->value, __ATOMIC_RELEASE);
            break;
        }
        case OP_REPORT_COUNTER: null_report(((const p_report_counter *)a)->addr); break;
        case OP_COPY_B2B: {
            const p_copy_b2b *b = a;
            void *s = null_cpu_addr(b->src, b->size, "buffer copy source"), *d = null_cpu_addr(b->dst, b->size, "buffer copy target");
            if (s && d) memmove(d, s, b->size);
            break;
        }
        case OP_CLEAR_BUF: {
            const p_clear_buf *f = a;
            uint32_t *d = null_cpu_addr(f->addr, f->size, "buffer fill");
            for (uint64_t i = 0; d && i < f->size / 4; i++) d[i] = f->value;
            break;
        }
        case OP_UPDATE_UB: {
            const p_update_ub *u = a;
            void *d = null_cpu_addr(u->dst, u->size, "uniform update");
            if (d) memcpy(d, u->data, u->size);
            break;
        }
        case OP_CLEAR_TEX: {
            // Soft present on UWP: fill CPU-visible RGBA8 targets so the host can blit something.
            const p_clear_tex *c = a;
            const tex_t *t = c->tex;
            if (!t || !t->mem || nvn_gpu_only((uintptr_t)t->mem)) break;
            if (t->d.format != NVN_FORMAT_RGBA8 && t->d.format != NVN_FORMAT_RGBA8_SRGB) break;
            if ((c->mask & 0xf) != 0xf) break;
            uint32_t w = t->d.width, h = t->d.height;
            if (!w || !h || w > 8192 || h > 8192) break;
            size_t pitch = (size_t)w * 4, bytes = pitch * h;
            static uint8_t *lin;
            static size_t lin_cap;
            if (lin_cap < bytes) {
                uint8_t *n = realloc(lin, bytes);
                if (!n) break;
                lin = n;
                lin_cap = bytes;
            }
            uint8_t px[4];
            if (c->is_uint) {
                for (int i = 0; i < 4; i++) px[i] = (uint8_t)(c->c.u[i] > 255u ? 255u : c->c.u[i]);
            } else {
                for (int i = 0; i < 4; i++) {
                    float f = c->c.f[i];
                    if (f < 0.f) f = 0.f;
                    if (f > 1.f) f = 1.f;
                    px[i] = (uint8_t)(f * 255.f + 0.5f);
                }
            }
            for (size_t i = 0; i < bytes; i += 4) memcpy(lin + i, px, 4);
            nvn_swizzle(&t->d, 0, 0, lin, pitch, t->mem);
            break;
        }
        case OP_COPY_T2T: {
            const p_copy_t2t *c = a;
            const tex_t *src = c->src, *dst = c->dst;
            if (!src || !dst || !src->mem || !dst->mem) break;
            if (nvn_gpu_only((uintptr_t)src->mem) || nvn_gpu_only((uintptr_t)dst->mem)) break;
            if (src->d.format != dst->d.format) break;
            if (src->d.format != NVN_FORMAT_RGBA8 && src->d.format != NVN_FORMAT_RGBA8_SRGB) break;
            if (src->d.width != dst->d.width || src->d.height != dst->d.height) break;
            uint32_t w = src->d.width, h = src->d.height;
            if (!w || !h || w > 8192 || h > 8192) break;
            size_t pitch = (size_t)w * 4, bytes = pitch * h;
            static uint8_t *copy_lin;
            static size_t copy_cap;
            if (copy_cap < bytes) {
                uint8_t *n = realloc(copy_lin, bytes);
                if (!n) break;
                copy_lin = n;
                copy_cap = bytes;
            }
            if (nvn_deswizzle(&src->d, 0, 0, src->mem, copy_lin, pitch)) break;
            nvn_swizzle(&dst->d, 0, 0, copy_lin, pitch, dst->mem);
            break;
        }
        default: break;
        }
    }
}

static uint64_t null_submit(const uint64_t *handles, int n) {
    for (int i = 0; i < n; i++) null_replay(handles[i]);
    return __atomic_add_fetch(&fence, 1, __ATOMIC_ACQ_REL);
}

// A held submission (nvn_qorder.c): its value now, its effects when its handles come (the null GPU has no queue to keep
// its place in; --probe-nvn checks the order nvn_qorder.c gives the ops through these effects).
static uint64_t null_submit_held(void **slot) {
    *slot = NULL;
    return __atomic_add_fetch(&fence, 1, __ATOMIC_ACQ_REL);
}

static void null_held_fill(void *slot, const uint64_t *handles, int n) {
    (void)slot;
    for (int i = 0; i < n; i++) null_replay(handles[i]);
}

static int null_fence_wait(uint64_t value, uint64_t timeout_ns) {
    (void)timeout_ns;
    return value <= __atomic_load_n(&fence, __ATOMIC_ACQUIRE);   // a value never submitted is never reached
}

static uint64_t null_fence_done(void) { return __atomic_load_n(&fence, __ATOMIC_ACQUIRE); }

#ifdef MKW_UWP_NATIVE
void uwp_on_guest_present(uint64_t frame);  // xboxhost: drives the CoreWindow clear / D3D12 path

static void null_publish_fb(const tex_t *t) {
    if (!t || !t->mem || nvn_gpu_only((uintptr_t)t->mem)) return;
    if (t->d.format != NVN_FORMAT_RGBA8 && t->d.format != NVN_FORMAT_RGBA8_SRGB) return;
    uint32_t w = t->d.width, h = t->d.height;
    if (!w || !h || w > 8192 || h > 8192) return;
    size_t pitch = (size_t)w * 4, bytes = pitch * h;
    static uint8_t *lin;
    static size_t lin_cap;
    if (lin_cap < bytes) {
        uint8_t *n = realloc(lin, bytes);
        if (!n) return;
        lin = n;
        lin_cap = bytes;
    }
    if (nvn_deswizzle(&t->d, 0, 0, t->mem, lin, pitch)) return;
    static int logged_nonzero;
    if (!logged_nonzero) {
        uint64_t sum = 0;
        for (size_t i = 0; i < bytes; i++) sum += lin[i];
        if (sum) {
            logged_nonzero = 1;
            rt_log("uwp_fb: first non-black guest present %ux%u (sum %llu)", w, h, (unsigned long long)sum);
        }
    }
    uwp_fb_publish(w, h, lin, (uint32_t)pitch);
}
#endif

static void null_present(const tex_t *t, const int crop[4], uint64_t at_ns) {
    (void)crop, (void)at_ns;
    uint64_t frame = __atomic_add_fetch(&gfx_counters.frames, 1, __ATOMIC_RELAXED);
    if (t && frame <= 8) {
        int cpu = t->mem && !nvn_gpu_only((uintptr_t)t->mem);
        rt_log("null present #%llu: %ux%u fmt=%d flags=0x%x cpu=%d", (unsigned long long)frame, t->d.width, t->d.height,
               t->d.format, t->d.flags, cpu);
    }
#ifdef MKW_UWP_NATIVE
    null_publish_fb(t);
#endif
    hang_frame(frame);
    perf_present(frame);
#ifdef MKW_UWP_NATIVE
    uwp_on_guest_present(frame);
#endif
}

static void null_finish(void) {}

static void null_read_texels(const tex_t *t, const view_t *v, const NVNcopyRegion *r, uint8_t *dst, uint64_t row,
                             uint64_t img) {
    (void)t, (void)v;
    int h = r->height > 0 ? r->height : 1, d = r->depth > 0 ? r->depth : 1;
    for (int z = 0; z < d; z++) memset(dst + (uint64_t)z * img, 0, row * (uint64_t)h);
}

static void null_write_texels(const tex_t *t, const view_t *v, const NVNcopyRegion *r, const uint8_t *src,
                              uint64_t row, uint64_t img) {
    (void)t, (void)v, (void)r, (void)src, (void)row, (void)img;
}

static void null_guest_written(uint64_t addr, uint64_t size) { (void)addr, (void)size; }
static void null_guest_read(uint64_t addr, uint64_t size) { (void)addr, (void)size; }
static void null_cpu_synced(uint64_t fence) { (void)fence; }

const GfxBackend gfx_null_backend = {
    .name = "null",
    .pool_init = null_pool_init,
    .pool_fini = null_pool_fini,
    .pool_map_virtual = null_pool_map_virtual,
    .texture_register = null_texture_register,
    .sampler_register = null_sampler_register,
    .texture_release = null_texture_release,
    .program_release = null_program_release,
    .submit = null_submit,
    .submit_held = null_submit_held,
    .held_fill = null_held_fill,
    .fence_wait = null_fence_wait,
    .fence_done = null_fence_done,
    .fence_queued = null_fence_done,
    .present = null_present,
    .finish = null_finish,
    .read_texels = null_read_texels,
    .write_texels = null_write_texels,
    .guest_written = null_guest_written,
    .guest_read = null_guest_read,
    .cpu_synced = null_cpu_synced,
};
