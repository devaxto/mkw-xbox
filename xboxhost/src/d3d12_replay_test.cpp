// Verify the replay's queued draw, GPU copy, crop and lifetime on Windows WARP.
#include <windows.h>
#include <dxgi1_4.h>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>

#include "d3d12_replay.h"

using winrt::check_hresult;
using winrt::com_ptr;

static int material_reads;

static int read_material(const void* storage, UwpD3D12Target texture, void* rows, uint32_t pitch) {
    ++material_reads;
    if (texture.serial != 4 || pitch < texture.width * 4) return 0;
    for (uint32_t y = 0; y < texture.height; ++y)
        std::memcpy(static_cast<uint8_t*>(rows) + y * pitch,
                    static_cast<const uint8_t*>(storage) + y * texture.width * 4, texture.width * 4);
    return 1;
}

int wmain(int argc, wchar_t** argv) try {
    if (argc != 2 && argc != 3) return 1;
    const bool words = argc == 3 && std::wcscmp(argv[2], L"words") == 0;
    const bool constants = words || (argc == 3 && std::wcscmp(argv[2], L"constants") == 0);
    const bool blend = argc == 3 && std::wcscmp(argv[2], L"blend") == 0;
    const bool upload = argc == 3 && std::wcscmp(argv[2], L"upload") == 0;
    const bool cull = argc == 3 && std::wcscmp(argv[2], L"cull") == 0;
    const bool material = argc == 3 && std::wcscmp(argv[2], L"material") == 0;
    const bool texture = material || (argc == 3 && std::wcscmp(argv[2], L"texture") == 0);
    const bool depth = constants || blend || cull || texture || (argc == 3 && std::wcscmp(argv[2], L"depth") == 0);
    const bool indexed = argc == 3 && !depth && !upload;
    const bool degenerate = indexed && std::wcscmp(argv[2], L"degenerate") == 0;
    com_ptr<IDXGIFactory4> factory;
    check_hresult(CreateDXGIFactory2(0, IID_PPV_ARGS(factory.put())));
    com_ptr<IDXGIAdapter> warp;
    check_hresult(factory->EnumWarpAdapter(IID_PPV_ARGS(warp.put())));
    com_ptr<ID3D12Device> device;
    check_hresult(D3D12CreateDevice(warp.get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.put())));
    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    com_ptr<ID3D12CommandQueue> queue;
    check_hresult(device->CreateCommandQueue(&desc, IID_PPV_ARGS(queue.put())));
    check_hresult(attach_d3d12_replay(*device, *queue, argv[1]));

    constexpr UINT extent = 64;
    UwpD3D12Target const source{1, extent, extent, 0}, target{2, extent, extent, 0}, image_target{4, extent, extent, 0};
    constexpr UwpD3D12Rect full{0, 0, extent, extent}, crop{16, 16, 32, 32};
    UwpD3D12Draw packet{};
    packet.program = 1;
    std::memset(packet.vertex_key, 'a', 64);
    std::memset(packet.pixel_key, 'b', 64);
    packet.viewport[2] = packet.viewport[3] = static_cast<float>(extent);
    packet.viewport[5] = 1;
    packet.scissor = full;
    packet.count = 3;
    packet.instances = 1;
    packet.color_write_mask = 15;
    const uint16_t indices[] = {2, 0, 1};
    const uint16_t repeated_indices[] = {0, 0, 0};
    if (indexed) {
        packet.indices = degenerate ? repeated_indices : indices;
        packet.index_stride = static_cast<uint32_t>(sizeof indices[0]);
    }
    struct Vertex { float position[4], color[4]; };
    Vertex near_vertices[] = {
        {{-0.8f, -0.8f, 0.25f, 1}, {1, 0, 0, 1}},
        {{ 0.0f,  0.8f, 0.25f, 1}, {1, 0, 0, 1}},
        {{ 0.8f, -0.8f, 0.25f, 1}, {1, 0, 0, 1}},
    };
    Vertex far_vertices[] = {
        {{-0.8f, -0.8f, 0.75f, 1}, {0, 0, 1, 1}},
        {{ 0.0f,  0.8f, 0.75f, 1}, {0, 0, 1, 1}},
        {{ 0.8f, -0.8f, 0.75f, 1}, {0, 0, 1, 1}},
    };
    const Vertex far_strip[] = {
        {{-0.8f, -0.8f, 0.75f, 1}, {0, 0, 1, 1}},
        {{-0.8f,  0.8f, 0.75f, 1}, {0, 0, 1, 1}},
        {{ 0.8f, -0.8f, 0.75f, 1}, {0, 0, 1, 1}},
        {{ 0.8f,  0.8f, 0.75f, 1}, {0, 0, 1, 1}},
    };
    const uint16_t based_indices[] = {1, 2, 3};
    if (depth) {
        std::memset(packet.vertex_key, 'c', 64);
        std::memset(packet.pixel_key, 'd', 64);
        packet.attributes[0] = {UWP_VERTEX_RGBA32F, 0, 0};
        packet.attributes[1] = {UWP_VERTEX_RGBA32F, 0, offsetof(Vertex, color)};
        packet.streams[0] = {near_vertices, sizeof near_vertices, sizeof(Vertex), 0};
        packet.depth = {3, extent, extent, UWP_DEPTH32F};
        packet.depth_compare = UWP_COMPARE_LESS;
        packet.depth_write = 1;
        packet.indices = based_indices;
        packet.index_stride = sizeof based_indices[0];
        packet.first = UINT32_MAX;
    }
    const float vertex_constants[] = {0, 0, 0.75f, 0};
    const float pixel_constants[] = {1, 0, 1, 1};
    if (constants) {
        std::memset(packet.vertex_key, words ? '1' : 'e', 64);
        std::memset(packet.pixel_key, 'f', 64);
        packet.constants[0][3] = {vertex_constants, sizeof vertex_constants};
        packet.constants[1][24] = {pixel_constants, sizeof pixel_constants};
        for (auto& vertex : near_vertices) vertex.position[2] -= 0.75f;
        for (auto& vertex : far_vertices) vertex.position[2] -= 0.75f;
    }
    if (blend) {
        packet.blend = {1, UWP_BLEND_SRC_ALPHA, UWP_BLEND_INV_SRC_ALPHA, UWP_BLEND_ONE, UWP_BLEND_ZERO,
                        UWP_BLEND_ADD, UWP_BLEND_ADD};
        packet.color_write_mask = 13;
        for (auto& vertex : near_vertices) vertex.color[3] = 0.5f;
    }
    if (cull) {
        packet.cull = UWP_CULL_FRONT;
        packet.triangle_strip = 1;
    }
    uint32_t material_pixels[extent * extent]{};
    if (texture) {
        UwpD3D12Sampler sampler{};
        sampler.anisotropy = 1;
        for (auto& pixel : material_pixels) pixel = 0xff0000ff;
        uwp_d3d12_register_texture(12, image_target, material_pixels, read_material);
        uwp_d3d12_register_sampler(2, &sampler);
        std::memset(packet.pixel_key, '2', 64);
        packet.textures[1][5] = 12 | (2u << 20);
        for (auto& vertex : near_vertices) vertex.color[0] = 0;
    }
    float const image_color[] = {1, 0, 0, 1};
    float const clear[] = {0, 1, 0, 1};
    auto* batch = uwp_d3d12_begin();
    const int cleared = uwp_d3d12_clear(batch, source, clear, full)
        && (!depth || uwp_d3d12_clear_depth(batch, packet.depth, full, 1, 1, 0, 0))
        && (!texture || material || uwp_d3d12_clear(batch, image_target, image_color, full));
    int drawn = 0;
    if (cleared && upload) {
        constexpr uint32_t width = static_cast<uint32_t>(crop.width);
        constexpr uint32_t height = static_cast<uint32_t>(crop.height);
        constexpr uint32_t pitch = width * 4 + 16;
        uint8_t rows[height][pitch]{};
        for (auto& row : rows) {
            for (uint32_t x = 0; x < width; ++x) {
                row[x * 4] = 255;
                row[x * 4 + 3] = 255;
            }
        }
        drawn = uwp_d3d12_upload(batch, source, crop, rows, sizeof rows, pitch);
    } else if (cleared) {
        drawn = uwp_d3d12_draw(batch, source, &packet);
    }
    if (depth && drawn) {
        packet.streams[0].data = far_vertices;
        packet.first = 0;
        packet.indices = nullptr;
        if (cull) {
            packet.cull = UWP_CULL_BACK;
            packet.count = static_cast<uint32_t>(std::size(far_strip));
            packet.streams[0] = {far_strip, sizeof far_strip, sizeof(Vertex), 0};
        }
        drawn = uwp_d3d12_draw(batch, source, &packet);
    }
    const int copied = drawn && uwp_d3d12_copy(batch, source, target);
    const uint64_t draw_fence = uwp_d3d12_end(batch);
    if (!copied || !draw_fence) {
        std::printf("D3D12 recording failed (clear=%d draw=%d copy=%d HRESULT=0x%08x).\n",
                    cleared, drawn, copied, static_cast<unsigned>(d3d12_replay_error()));
        return 2;
    }
    // Drop the original target and pipeline before waiting for this submission.
    uwp_d3d12_release_texture(source.serial);
    if (depth) uwp_d3d12_release_texture(packet.depth.serial);
    if (texture) uwp_d3d12_release_texture(image_target.serial);
    uwp_d3d12_release_program(packet.program);
    if (!uwp_d3d12_publish(target, crop) || uwp_d3d12_fence_queued() <= draw_fence) return 3;
    if (!uwp_d3d12_fence_wait(uwp_d3d12_fence_queued(), 5000000000ull)) return 4;
    const auto frame = latest_d3d12_frame();
    if (!frame.texture || frame.format != DXGI_FORMAT_R8G8B8A8_UNORM
        || frame.uv[0] != 0.25f || frame.uv[1] != 0.25f || frame.uv[2] != 0.5f || frame.uv[3] != 0.5f) return 5;

    const auto image = frame.texture->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    UINT64 size = 0;
    device->GetCopyableFootprints(&image, 0, 1, 0, &layout, nullptr, nullptr, &size);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = size;
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    com_ptr<ID3D12Resource> readback;
    check_hresult(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(readback.put())));
    com_ptr<ID3D12CommandAllocator> allocator;
    check_hresult(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.put())));
    com_ptr<ID3D12GraphicsCommandList> list;
    check_hresult(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.get(), nullptr,
                                            IID_PPV_ARGS(list.put())));
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {frame.texture.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
    dst.pResource = readback.get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = layout;
    src.pResource = frame.texture.get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    check_hresult(list->Close());
    ID3D12CommandList* lists[] = {list.get()};
    queue->ExecuteCommandLists(1, lists);
    com_ptr<ID3D12Fence> fence;
    check_hresult(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.put())));
    check_hresult(queue->Signal(fence.get(), 1));
    winrt::handle wake{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    if (!wake) return 6;
    check_hresult(fence->SetEventOnCompletion(1, wake.get()));
    if (WaitForSingleObjectEx(wake.get(), 5000, FALSE) != WAIT_OBJECT_0) return 6;
    void* mapped = nullptr;
    const D3D12_RANGE read{0, static_cast<SIZE_T>(size)};
    check_hresult(readback->Map(0, &read, &mapped));
    const auto* pixels = static_cast<const uint8_t*>(mapped) + layout.Offset;
    const auto* center = pixels + (extent / 2) * layout.Footprint.RowPitch + (extent / 2) * 4;
    const bool clear_ok = pixels[0] == 0 && pixels[1] == 255 && pixels[2] == 0 && pixels[3] == 255;
    bool draw_ok = center[0] > 64 && center[2] > 64 && center[3] == 255;
    if (degenerate) draw_ok = std::memcmp(center, pixels, 4) == 0;
    if (depth || upload) draw_ok = center[0] == 255 && center[1] == 0 && center[2] == 0 && center[3] == 255;
    if (blend) draw_ok = (center[0] == 127 || center[0] == 128) && center[1] == 255 && center[2] == 0
        && (center[3] == 127 || center[3] == 128);
    if (cull) {
        const auto* second = pixels + (extent / 4) * layout.Footprint.RowPitch + (extent * 3 / 4) * 4;
        draw_ok = center[0] == 0 && center[1] == 0 && center[2] == 255 && center[3] == 255
            && std::memcmp(center, second, 4) == 0;
    }
    const D3D12_RANGE no_write{0, 0};
    readback->Unmap(0, &no_write);
    detach_d3d12_replay();
    if (!clear_ok || !draw_ok || material_reads != (material ? 1 : 0)) {
        std::printf("GPU readback failed (clear=%d draw=%d).\n", static_cast<int>(clear_ok), static_cast<int>(draw_ok));
        return 7;
    }
    const char* mode = material ? "CPU material texture" : texture ? "sampled render texture" : cull ? "culled triangle strip" : blend ? "blended and channel-masked"
        : words ? "dynamically indexed constant-bank" : constants ? "stage-specific constants and depth-tested"
        : depth ? "vertex input and depth-tested" : degenerate ? "degenerate indexed" : indexed ? "indexed" : "direct";
    if (upload)
        std::printf("D3D12 WARP: pitched texture upload, GPU copy, crop and target lifetime verified.\n");
    else
        std::printf("D3D12 WARP: %s DXIL draw, GPU copy, crop and target lifetime verified.\n", mode);
    return 0;
} catch (winrt::hresult_error const& error) {
    std::printf("D3D12 replay failed with HRESULT 0x%08x.\n", static_cast<unsigned>(error.code().value));
    return 8;
}
