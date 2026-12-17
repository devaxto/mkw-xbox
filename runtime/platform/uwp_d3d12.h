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

enum {
    UWP_D3D12_VERTEX_SLOTS = 16, UWP_D3D12_GRAPHICS_STAGES = 2,
    UWP_D3D12_CONSTANT_BANKS = 32, UWP_D3D12_TEXTURE_SLOTS = 32,
};
typedef enum { UWP_TEX_CLAMP, UWP_TEX_WRAP, UWP_TEX_MIRROR, UWP_TEX_BORDER, UWP_TEX_MIRROR_ONCE } UwpD3D12Address;
typedef struct {
    uint8_t address[3], linear_min, linear_mag, linear_mip, anisotropy;
    float lod_min, lod_max, lod_bias, border[4];
} UwpD3D12Sampler;

typedef enum {
    UWP_VERTEX_NONE,
    UWP_VERTEX_R32F, UWP_VERTEX_RG32F, UWP_VERTEX_RGB32F, UWP_VERTEX_RGBA32F,
    UWP_VERTEX_R16F, UWP_VERTEX_RG16F, UWP_VERTEX_RGBA16F,
    UWP_VERTEX_R8, UWP_VERTEX_RG8, UWP_VERTEX_RGBA8,
    UWP_VERTEX_R8SN, UWP_VERTEX_RG8SN, UWP_VERTEX_RGBA8SN,
    UWP_VERTEX_R16, UWP_VERTEX_RG16, UWP_VERTEX_RGBA16,
    UWP_VERTEX_R16SN, UWP_VERTEX_RG16SN, UWP_VERTEX_RGBA16SN,
    UWP_VERTEX_RGB10A2,
} UwpD3D12VertexFormat;

typedef struct { uint32_t format, stream, offset; } UwpD3D12VertexAttribute;
typedef struct { const void *data; uint64_t size; uint32_t stride, divisor; } UwpD3D12VertexStream;
// A bound range with a null pointer is inaccessible to this replay. A zero size leaves the bank unbound.
typedef struct { const void *data; uint32_t size; } UwpD3D12ConstantBank;

typedef enum { UWP_DEPTH_NONE, UWP_DEPTH16, UWP_DEPTH24_STENCIL8, UWP_DEPTH32F } UwpD3D12DepthFormat;
typedef struct { uint64_t serial; uint32_t width, height, format; } UwpD3D12Depth;

typedef enum {
    UWP_BLEND_ZERO = 1, UWP_BLEND_ONE, UWP_BLEND_SRC_COLOR, UWP_BLEND_INV_SRC_COLOR,
    UWP_BLEND_SRC_ALPHA, UWP_BLEND_INV_SRC_ALPHA, UWP_BLEND_DST_ALPHA, UWP_BLEND_INV_DST_ALPHA,
    UWP_BLEND_DST_COLOR, UWP_BLEND_INV_DST_COLOR, UWP_BLEND_SRC_ALPHA_SAT,
} UwpD3D12BlendFactor;
typedef enum { UWP_BLEND_ADD = 1, UWP_BLEND_SUB, UWP_BLEND_REV_SUB, UWP_BLEND_MIN, UWP_BLEND_MAX } UwpD3D12BlendOp;
typedef struct { uint8_t enabled, src_rgb, dst_rgb, src_alpha, dst_alpha, op_rgb, op_alpha; } UwpD3D12Blend;
typedef enum { UWP_CULL_NONE, UWP_CULL_FRONT, UWP_CULL_BACK } UwpD3D12Cull;

typedef enum {
    UWP_COMPARE_DISABLED, UWP_COMPARE_NEVER, UWP_COMPARE_LESS, UWP_COMPARE_EQUAL, UWP_COMPARE_LEQUAL,
    UWP_COMPARE_GREATER, UWP_COMPARE_NOTEQUAL, UWP_COMPARE_GEQUAL, UWP_COMPARE_ALWAYS,
} UwpD3D12Compare;

typedef struct {
    uint64_t program;
    char vertex_key[65], pixel_key[65];
    float viewport[6];
    UwpD3D12Rect scissor;
    uint32_t first, count, base_instance, instances;
    const void *indices;
    uint32_t index_stride;
    UwpD3D12VertexAttribute attributes[UWP_D3D12_VERTEX_SLOTS];
    UwpD3D12VertexStream streams[UWP_D3D12_VERTEX_SLOTS];
    UwpD3D12Depth depth;
    uint32_t depth_compare, depth_write;
    UwpD3D12Blend blend;
    uint8_t color_write_mask, triangle_strip, cull, front_ccw;
    UwpD3D12ConstantBank constants[UWP_D3D12_GRAPHICS_STAGES][UWP_D3D12_CONSTANT_BANKS];
    uint64_t textures[UWP_D3D12_GRAPHICS_STAGES][UWP_D3D12_TEXTURE_SLOTS];
} UwpD3D12Draw;

UwpD3D12Batch *uwp_d3d12_begin(void);
uint64_t uwp_d3d12_end(UwpD3D12Batch *batch);
int uwp_d3d12_clear(UwpD3D12Batch *batch, UwpD3D12Target target, const float rgba[4], UwpD3D12Rect rect);
int uwp_d3d12_clear_depth(UwpD3D12Batch *batch, UwpD3D12Depth target, UwpD3D12Rect rect,
                          int clear_depth, float depth, int clear_stencil, uint8_t stencil);
int uwp_d3d12_upload(UwpD3D12Batch *batch, UwpD3D12Target target, UwpD3D12Rect area,
                    const void *data, uint64_t size, uint64_t row_pitch);
int uwp_d3d12_copy(UwpD3D12Batch *batch, UwpD3D12Target source, UwpD3D12Target target);
int uwp_d3d12_draw(UwpD3D12Batch *batch, UwpD3D12Target target, const UwpD3D12Draw *draw);
int uwp_d3d12_publish(UwpD3D12Target target, UwpD3D12Rect crop);
typedef int (*UwpTextureReader)(const void *storage, UwpD3D12Target texture, void *rows, uint32_t pitch);
void uwp_d3d12_register_texture(uint32_t id, UwpD3D12Target texture, const void *storage, UwpTextureReader reader);
void uwp_d3d12_register_sampler(uint32_t id, const UwpD3D12Sampler *sampler);
void uwp_d3d12_release_texture(uint64_t serial);
void uwp_d3d12_release_program(uint64_t serial);
uint64_t uwp_d3d12_fence_done(void);
uint64_t uwp_d3d12_fence_queued(void);
int uwp_d3d12_fence_wait(uint64_t value, uint64_t timeout_ns);

#ifdef __cplusplus
}
#endif
