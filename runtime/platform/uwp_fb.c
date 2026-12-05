// Double-buffered RGBA8 soft framebuffer shared by the null GPU present and the D3D12 host blit.
#include "uwp_fb.h"

#include <string.h>

typedef struct {
    uint32_t ready;  // 1 when rgba holds a published frame
    uint64_t seq;
    uint8_t rgba[UWP_FB_W * UWP_FB_H * 4];
} Slot;

static Slot slots[2];
static volatile uint32_t write_i;
static volatile uint64_t published_seq;

static void downsample(uint32_t sw, uint32_t sh, const uint8_t *src, uint32_t src_stride, uint8_t *dst) {
    for (uint32_t y = 0; y < UWP_FB_H; y++) {
        uint32_t sy = (uint32_t)((uint64_t)y * sh / UWP_FB_H);
        const uint8_t *row = src + (size_t)sy * src_stride;
        uint8_t *out = dst + (size_t)y * UWP_FB_W * 4;
        for (uint32_t x = 0; x < UWP_FB_W; x++) {
            uint32_t sx = (uint32_t)((uint64_t)x * sw / UWP_FB_W);
            memcpy(out + x * 4, row + sx * 4, 4);
        }
    }
}

void uwp_fb_publish(uint32_t w, uint32_t h, const uint8_t *rgba, uint32_t stride_bytes) {
    if (!rgba || !w || !h || stride_bytes < w * 4) return;
    uint32_t i = (write_i + 1u) & 1u;
    Slot *s = &slots[i];
    if (w == UWP_FB_W && h == UWP_FB_H && stride_bytes == UWP_FB_W * 4)
        memcpy(s->rgba, rgba, sizeof s->rgba);
    else
        downsample(w, h, rgba, stride_bytes, s->rgba);
    s->seq = published_seq + 1;
    s->ready = 1;
    write_i = i;
    published_seq = s->seq;
}

int uwp_fb_take(uint8_t *dst, uint32_t dst_stride, uint64_t *seq) {
    if (!dst || dst_stride < UWP_FB_W * 4) return 0;
    uint32_t i = write_i;
    Slot *s = &slots[i];
    if (!s->ready) return 0;
    uint64_t got = s->seq;
    if (seq && *seq == got) return 0;
    for (uint32_t y = 0; y < UWP_FB_H; y++)
        memcpy(dst + (size_t)y * dst_stride, s->rgba + (size_t)y * UWP_FB_W * 4, UWP_FB_W * 4);
    if (seq) *seq = got;
    return 1;
}
