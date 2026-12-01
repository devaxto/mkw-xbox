// CPU reads of GPU-written storage: mirrored textures the GPU rendered into, written back to their storage when the
// CPU reads it (an invalidate, a memcpy, ReadTexels) or waits for their fence (the small ones), and the readback of
// compute-written pitch textures that serves them. From vk_tex_texel.c.
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "gfx.h"
#include "host.h"
#include "nvn_api.h"
#include "nvn_hmap.h"
#include "nvn_tex.h"
#include "tex.h"
#include "vk.h"
#include "vk_exec.h"
#include "vk_tex_internal.h"
#include "platform/platform.h"

// ---------------------------------------------------------------- readback of compute-written pitch textures
// MKW's water collision height maps (two 256x256 pitch R16G16B16A16_SNORM textures, 512 KiB, #410) are written by a
// dispatch every frame and go back to their storage at the fence, on the game thread (vk_texture_write_back_small).
// write_back read the image with its own submission and waited for it there; on the PS5 that was most of what the
// write-back cost 2-player split, which is bound by the game thread (roadmap, 18/11/2026). Instead the copy into a
// host-visible buffer of the entry is recorded right after the dispatch, in the replay's command buffer, and the fence
// only copies bytes. The buffer serves a write-back while rb_fence is the submission of the image's last GPU write and
// no other kind of write (render, copy, clear) was recorded in it: chunks of one submission are recorded in parallel,
// so the order their marks take the lock in is not the GPU's. Copies from two dispatches of one submission land in GPU
// order, the later last. The game thread holds the texture lock while it reads the buffer, and the next copy into it is
// recorded under the same lock, so it cannot run before the read is done.
// MKW_TEX_READBACK (default 1; 0: the image read at the fence, as before; "ab").
static int rb_mode = -1;

// The region write_back copies for a pitch texture: its one level and layer (nl: the NVN level of image level 0).
static int rb_region(const Tex *e, Region *g, NVNcopyRegion *r) {
    const nvn_texdesc *d = &e->t.d;
    uint32_t nl = e->pub.drop;
    view_t v = {.set_levels = 1, .set_layers = 1, .base_level = (uint8_t)nl, .min_layer = 0};
    *r = (NVNcopyRegion){.width = (int)mip(d->width, nl), .height = d->target == 0 || d->target == 3 ? 1 : (int)mip(d->height, nl),
                         .depth = 1};
    return region_of(&e->t, &v, r, 0, 0, g);
}

void readback_record_locked(Tex *e, VkCommandBuffer cb) {
    if (rb_mode < 0) rb_mode = rt_knob("TEX_READBACK", "1");
    uint64_t f = e->gpu_fence;
    e->rb_fence = 0;
    if (!cb || !RT_KNOB_ON(rb_mode) || !e->pub.mirrored || !e->gpu_dirty || !f || e->rb_other == f) return;
    const nvn_texdesc *d = &e->t.d;
    if (!nvn_tex_is_linear(d) || d->target == NVN_TEXTURE_TARGET_3D || e->pub.drop || e->f.expand_rgb || e->f.astc_bw ||
        e->f.depth || e->f.stencil)
        return;
    Region g;
    NVNcopyRegion r;
    if (!rb_region(e, &g, &r) || g.nz != 1 || g.bw != 1 || g.bh != 1) return;
    size_t size = g.wb * g.hb;
    if (!size || size > (16u << 20)) return;
    VkCtx *c = vk_ctx();
    if (!e->rb || e->rb_size < size) {
        if (e->rb) vk_defer_buffer(e->rb, e->rba), e->rb = VK_NULL_HANDLE, e->rbp = NULL, e->rb_size = 0;
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                                 .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        if (vmaCreateBuffer(c->vma, &bi, &ai, &e->rb, &e->rba, &info) != VK_SUCCESS) {
            e->rb = VK_NULL_HANDLE;   // the write-back reads the image at the fence instead
            return;
        }
        e->rbp = info.pMappedData, e->rb_size = size;
    }
    VkBufferImageCopy rg = {.bufferOffset = 0, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, g.level, 0, 1},
                            .imageOffset = {0, 0, 0}, .imageExtent = {(uint32_t)r.width, (uint32_t)r.height, 1}};
    barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    vkCmdCopyImageToBuffer(cb, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, e->rb, 1, &rg);
    // The host reads the buffer after the fence; later commands may write the image again once the copy is done.
    barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_HOST_BIT | VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
    e->rb_fence = f;
}

// write_back from the recorded copy: 1 done, 0 not possible (the image is read instead).
static int write_back_rb(Tex *e) {
    if (!e->rb || !e->rb_fence || e->rb_fence != e->gpu_fence || e->rb_other == e->rb_fence) return 0;
    Region g;
    NVNcopyRegion r;
    if (!rb_region(e, &g, &r) || g.wb * g.hb > e->rb_size) return 0;
    vmaInvalidateAllocation(vk_ctx()->vma, e->rba, 0, VK_WHOLE_SIZE);
    uint8_t *buf = e->rbp;
    if (g.row != g.wb) {   // storage_texels takes rows g.row apart
        buf = malloc(g.img);
        if (!buf) return 0;
        for (size_t y = 0; y < g.hb; y++) memcpy(buf + y * g.row, e->rbp + y * g.wb, g.wb);
    }
    int ok = storage_texels(&e->t, &g, &r, buf, 1);
    if (buf != e->rbp) free(buf);
    static volatile int32_t n_rb;
    if (ok) log_limited(&n_rb, "pitch texture %#llx %ux%u written back from the copy recorded after its dispatch (fence %llu)",
                        (unsigned long long)e->pub.addr, e->t.d.width, e->t.d.height, (unsigned long long)e->rb_fence);
    return ok;
}

// ---------------------------------------------------------------- CPU reads of GPU-written storage
// A mirrored texture the GPU rendered into holds its texels in its image only; its storage keeps what the CPU last put
// there. The game may still read that storage with the CPU: TotK moves its generated grass maps between pools with
// memcpy once the GPU is done, and the copy then carried zeros. Such a read writes the image back first.
static void write_back(Tex *e) {
    int ok = 1;
    const nvn_texdesc *d = &e->t.d;
    // The storage is held writable for the whole write-back (plat_mem_back_hold: one protection call for each run of
    // armed pages, prot_watch_hold) instead of taking a write-watch fault on each page the copy reaches. MKW's water
    // collision height maps (two 256x256 pitch textures, 512 KiB, #410) go back at every fence on the game thread, and
    // the watch arms their pages again in between: on the PS5 ~70 page faults or unprotects a frame at ~34-40 us each,
    // while 2-player split is bound by the game thread (COMPUTE_WRITTEN=ab in split: 1.9 ms a frame, 0.8 with this
    // and the runs, ab-split-batch, 18/11/2026). The pages end up marked written either way; gpu_baseline below makes
    // them the image's own bytes.
    int held = plat_mem_back_hold(e->pub.addr, e->t.L.size);
    if (write_back_rb(e)) {
        if (held) plat_mem_back_release(e->pub.addr, e->t.L.size);
        e->gpu_dirty = 0;
        gpu_baseline(e);
        return;
    }
    int linear = nvn_tex_is_linear(d), is3d = d->target == NVN_TEXTURE_TARGET_3D;
    uint32_t levels = linear ? 1 : e->pub.levels, layers = linear || is3d ? 1 : e->pub.layers;
    for (uint32_t lv = 0; lv < levels; lv++)
        for (uint32_t ly = 0; ly < layers; ly++) {
            uint32_t nl = lv + e->pub.drop;   // the NVN level of image level lv
            view_t v = {.set_levels = 1, .set_layers = 1, .base_level = (uint8_t)nl, .min_layer = (uint16_t)ly};
            NVNcopyRegion r = {.width = (int)mip(d->width, nl),
                               .height = d->target == 0 || d->target == 3 ? 1 : (int)mip(d->height, nl),
                               .depth = is3d ? (int)mip(d->depth, nl) : 1};
            Region g;
            if (!region_of(&e->t, &v, &r, 0, 0, &g)) continue;
            uint8_t *buf = malloc(g.img * (size_t)g.nz);
            if (!buf) rt_fatal("vk: out of memory for a texture write-back");
            if (image_texels(e, &g, &r, buf, 0)) storage_texels(&e->t, &g, &r, buf, 1);
            else ok = 0;
            free(buf);
        }
    if (held) plat_mem_back_release(e->pub.addr, e->t.L.size);
    if (!ok) return;   // a level not read back (no staging): still dirty, written back at the next read
    e->gpu_dirty = 0;
    gpu_baseline(e);   // these storage writes are the image's own bytes, not a CPU write after the render
}

// Mirrored textures overlapping [addr, addr+size) that the GPU wrote since their last write-back.
static int owned_dirty(uint64_t addr, uint64_t size, Tex **hit) {
    int n = 0;
    for (int i = owned_lower(addr > max_owned ? addr - max_owned : 0); i < nowned && owned[i]->pub.addr < addr + size; i++) {
        Tex *e = owned[i];
        if (__atomic_load_n(&e->gpu_dirty, __ATOMIC_RELAXED) && e->pub.addr + e->t.L.size > addr) {
            if (!hit) return 1;
            hit[n++] = e;
        }
    }
    return n;
}

// A storage image may be written by the shaders of the submission being recorded (texture lock held, vk_exec_bind.c
// tex_info). Its storage is not marked GPU-owned: only the write fence for ReadTexels.
void vk_texture_storage_bound_locked(const VkTexImage *img) {
    Tex *e = (Tex *)img;   // pub is the first member
    uint64_t f = vk_exec_recording_fence();
    if (f > e->wr_fence) e->wr_fence = f;
}

uint64_t vk_texture_last_write(const tex_t *t) {
    lock();
    Tex *e = entry_of(t);
    uint64_t f = e ? e->wr_fence : 0;
    unlock();
    return f;
}

size_t vk_texture_texel_span(const tex_t *t, const view_t *v, const NVNcopyRegion *r, uint64_t row, uint64_t img) {
    Region g;
    if (!region_of(t, v, r, row, img, &g)) return 0;
    return (size_t)(g.nz - 1) * g.img + (g.hb - 1) * g.row + g.wb;
}

int vk_texture_cpu_stale(uint64_t addr, uint64_t size) {
    if (!size || !__atomic_load_n(&nowned, __ATOMIC_ACQUIRE)) return 0;
    plat_mutex_lock_shared(&owned_lock);
    int dirty = owned_dirty(addr, size, NULL);
    plat_mutex_unlock_shared(&owned_lock);
    return dirty;
}

// The newest submission recorded to write a GPU-written mirrored texture overlapping [addr, addr+size); 0: none.
uint64_t vk_texture_dirty_fence(uint64_t addr, uint64_t size) {
    if (!size || !__atomic_load_n(&nowned, __ATOMIC_ACQUIRE)) return 0;
    lock();
    uint64_t f = 0;
    for (int i = owned_lower(addr > max_owned ? addr - max_owned : 0); i < nowned && owned[i]->pub.addr < addr + size; i++) {
        const Tex *e = owned[i];
        if (!e->gpu_dirty || e->pub.addr + e->t.L.size <= addr) continue;
        if (e->gpu_fence > f) f = e->gpu_fence;
        if (e->wr_fence > f) f = e->wr_fence;
    }
    unlock();
    return f;
}

// The image is the newest content only while nothing wrote the storage since the GPU render: TotK finalizes grass maps,
// reuses their storage for new data and memcpys that data on, and writing the old image back first handed the copy
// a stale map or stale resource bytes (wrong textures in the distance). Every hit is checked before any is written
// back, since a write-back is itself a CPU write to storage another hit may share; the hits then go back oldest render
// first, so where two descriptors share storage the newer render wins.
void vk_texture_write_back(uint64_t addr, uint64_t size) {
    lock();
    Tex **hit = malloc(sizeof *hit * (size_t)(nowned + 1));
    if (!hit) rt_fatal("vk: out of memory for a texture write-back");
    int n = owned_dirty(addr, size, hit), k = 0;   // owned[] cannot change while tex_lock is held
    for (int i = 0; i < n; i++) {
        if (rewritten_since_gpu(hit[i])) hit[i]->gpu_dirty = 0;
        else hit[k++] = hit[i];
    }
    for (int i = 1; i < k; i++)
        for (int j = i; j > 0 && hit[j - 1]->gpu_seq > hit[j]->gpu_seq; j--) {
            Tex *x = hit[j];
            hit[j] = hit[j - 1], hit[j - 1] = x;
        }
    for (int i = 0; i < k; i++) write_back(hit[i]);
    for (int i = 0; i < k; i++) perf_count(PERF_CNT_WB);
    for (int i = k; i < n; i++) perf_count(PERF_CNT_WB_SKIP);
    free(hit);
    unlock();
}

// TotK's grass system renders a 128x128 RGBA8 map of cut and trampled grass into a CPU-cached pool every frame and its
// CPU code reads the pool bytes without nvnMemoryPoolInvalidateMappedRange (cut reactions: blades, insects, the cut
// itself). On the Switch the bytes are there once the frame's fence has passed. So when the
// CPU waits for a fence, mirrored targets up to WB_SMALL bytes rendered by work up to that fence go back to their
// storage, unless the CPU rewrote it since. Larger targets still go back on an invalidate, memcpy or ReadTexels.
// Pitch textures go back at the fence whatever their size (wb_at_fence). MKW fills, on the GPU, three pitch RGBA16F
// textures for each animation of its instanced characters (scale, rotation, translation: 8x1218 texels, 0x80 bytes a
// row, 152 KiB each) and its CPU code reads the pool bytes with plain loads, every frame, for each bone (1.8.0:
// main+0x42bea0). Left on the GPU, the storage stayed as the heap had it: zeros gave the bones scale 0 and stale bytes
// gave huge matrices, the giant triangles over Shy Guy Bazaar (#72; free roam there, the same drive: 17 of 600 frames
// wrong, then 0).
int vk_texture_small_dirty(void) { return __atomic_load_n(&small_pending, __ATOMIC_ACQUIRE); }

void vk_texture_write_back_small(uint64_t fence) {
    lock();
    __atomic_store_n(&small_pending, 0, __ATOMIC_RELAXED);
    plat_mutex_lock_shared(&owned_lock);
    int n = 0, later = 0;
    for (int i = 0; i < nowned; i++) n += owned[i]->gpu_dirty && wb_at_fence(&owned[i]->t.d, owned[i]->t.L.size);
    Tex **hit = n ? malloc(sizeof *hit * (size_t)n) : NULL;
    if (n && !hit) rt_fatal("vk: out of memory for a texture write-back");
    n = 0;
    for (int i = 0; i < nowned; i++) {
        Tex *e = owned[i];
        if (!e->gpu_dirty || !wb_at_fence(&e->t.d, e->t.L.size)) continue;
        if (e->gpu_fence > fence) later = 1;
        else hit[n++] = e;
    }
    plat_mutex_unlock_shared(&owned_lock);
    if (later) __atomic_store_n(&small_pending, 1, __ATOMIC_RELEASE);
    int k = 0;
    for (int i = 0; i < n; i++) {
        if (rewritten_since_gpu(hit[i])) hit[i]->gpu_dirty = 0;
        else hit[k++] = hit[i];
    }
    for (int i = 1; i < k; i++)
        for (int j = i; j > 0 && hit[j - 1]->gpu_seq > hit[j]->gpu_seq; j--) {
            Tex *x = hit[j];
            hit[j] = hit[j - 1], hit[j - 1] = x;
        }
    for (int i = 0; i < k; i++) write_back(hit[i]);
    for (int i = 0; i < k; i++) perf_count(PERF_CNT_WB);
    for (int i = k; i < n; i++) perf_count(PERF_CNT_WB_SKIP);
    static volatile int32_t n_pitch;
    for (int i = 0; i < k; i++)
        if (hit[i]->t.L.size > WB_SMALL)
            log_limited(&n_pitch, "pitch texture %#llx %ux%u format %#x (%llu bytes) written back to its storage at fence %llu",
                        (unsigned long long)hit[i]->pub.addr, hit[i]->t.d.width, hit[i]->t.d.height, hit[i]->t.d.format,
                        (unsigned long long)hit[i]->t.L.size, (unsigned long long)fence);
    free(hit);
    unlock();
}
