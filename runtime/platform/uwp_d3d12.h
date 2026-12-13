// C interface from the NVN replay to the Xbox host's Direct3D device.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct UwpD3D12Batch UwpD3D12Batch;

typedef struct {
    uint64_t serial;
    uint32_t width, height;
    int srgb;
} UwpD3D12Target;

typedef struct { int32_t x, y, width, height; } UwpD3D12Rect;

typedef struct {
    uint64_t program;
    char vertex_key[65], pixel_key[65];
    float viewport[6];
    UwpD3D12Rect scissor;
    uint32_t first, count, base_instance, instances;
    const void *indices;
    uint32_t index_stride;
} UwpD3D12Draw;

UwpD3D12Batch *uwp_d3d12_begin(void);
uint64_t uwp_d3d12_end(UwpD3D12Batch *batch);
int uwp_d3d12_clear(UwpD3D12Batch *batch, UwpD3D12Target target, const float rgba[4], UwpD3D12Rect rect);
int uwp_d3d12_copy(UwpD3D12Batch *batch, UwpD3D12Target source, UwpD3D12Target target);
int uwp_d3d12_draw(UwpD3D12Batch *batch, UwpD3D12Target target, const UwpD3D12Draw *draw);
int uwp_d3d12_publish(UwpD3D12Target target, UwpD3D12Rect crop);
void uwp_d3d12_release_texture(uint64_t serial);
void uwp_d3d12_release_program(uint64_t serial);
uint64_t uwp_d3d12_fence_done(void);
uint64_t uwp_d3d12_fence_queued(void);
int uwp_d3d12_fence_wait(uint64_t value, uint64_t timeout_ns);

#ifdef __cplusplus
}
#endif
