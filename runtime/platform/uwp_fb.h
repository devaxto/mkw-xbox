// Shared guest→host framebuffer for the UWP null-GPU soft present (D3D12 blit).
#pragma once
#include <stdint.h>

enum { UWP_FB_W = 1280, UWP_FB_H = 720 };

#ifdef __cplusplus
extern "C" {
#endif

// Guest thread: publish a linear RGBA8 frame (any size; downsampled to UWP_FB_*).
void uwp_fb_publish(uint32_t w, uint32_t h, const uint8_t *rgba, uint32_t stride_bytes);

// Host thread: copy the latest published frame into dst (UWP_FB_W * 4 bytes/row). Returns 1 when seq is new.
int uwp_fb_take(uint8_t *dst, uint32_t dst_stride, uint64_t *seq);

#ifdef __cplusplus
}
#endif
