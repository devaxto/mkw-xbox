// Record GPU work into bounded in-flight batches. All resources referenced by a
// command list stay alive until its fence completes.
#define NOMINMAX
#include <windows.h>

#include "d3d12_replay.h"
#include "d3d12_pipeline.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace {
using winrt::com_ptr;

struct Target {
    UwpD3D12Target desc;
    com_ptr<ID3D12Resource> image;
    com_ptr<ID3D12DescriptorHeap> rtv;
    bool written = false;
};

struct Program {
    std::array<com_ptr<ID3D12PipelineState>, 2> variants;
    std::array<bool, 2> tried{};
};

struct Flight {
    com_ptr<ID3D12CommandAllocator> allocator;
    com_ptr<ID3D12GraphicsCommandList> commands;
    uint64_t fence = 0;
    std::vector<std::shared_ptr<Target>> targets;
    std::vector<com_ptr<ID3D12Resource>> images;
    std::vector<com_ptr<ID3D12PipelineState>> pipelines;
    com_ptr<ID3D12Resource> upload;
    uint64_t upload_size = 0, upload_cursor = 0;
};

struct Replay {
    com_ptr<ID3D12Device> device;
    com_ptr<ID3D12CommandQueue> queue;
    com_ptr<ID3D12Fence> fence;
    com_ptr<ID3D12RootSignature> root;
    std::array<Flight, 3> flights;
    std::unordered_map<uint64_t, std::shared_ptr<Target>> targets;
    std::unordered_map<uint64_t, Program> programs;
    std::wstring shader_dir;
    D3D12GuestFrame frame{};
    size_t next_flight = 0;
    bool lost = false;
};

std::mutex replay_lock;
std::unique_ptr<Replay> replay;
uint64_t last_queued = 0;
thread_local HRESULT last_error = S_OK;

DXGI_FORMAT color_format(bool srgb) { return srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM; }

com_ptr<ID3D12Resource> color_image(Replay& gpu, UwpD3D12Target shape, bool render_target) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = shape.width;
    desc.Height = shape.height;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    desc.SampleDesc.Count = 1;
    desc.Flags = render_target ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE;
    auto state = render_target ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    com_ptr<ID3D12Resource> image;
    last_error = gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                                      IID_PPV_ARGS(image.put()));
    if (FAILED(last_error)) return {};
    return image;
}

bool valid_target(UwpD3D12Target t) {
    return t.serial && t.width && t.height && t.width <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION
           && t.height <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
}

bool same_shape(UwpD3D12Target a, UwpD3D12Target b) {
    return a.width == b.width && a.height == b.height && a.srgb == b.srgb;
}

std::shared_ptr<Target> find_target(Replay& gpu, UwpD3D12Target desc, bool create) {
    if (!valid_target(desc)) return {};
    auto found = gpu.targets.find(desc.serial);
    if (found != gpu.targets.end()) return same_shape(found->second->desc, desc) ? found->second : nullptr;
    if (!create) return {};
    auto target = std::make_shared<Target>();
    target->desc = desc;
    target->image = color_image(gpu, desc, true);
    if (!target->image) return {};
    const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    last_error = gpu.device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(target->rtv.put()));
    if (FAILED(last_error)) return {};
    D3D12_RENDER_TARGET_VIEW_DESC view{};
    view.Format = color_format(desc.srgb != 0);
    view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    gpu.device->CreateRenderTargetView(target->image.get(), &view, target->rtv->GetCPUDescriptorHandleForHeapStart());
    gpu.targets.emplace(desc.serial, target);
    return target;
}

void transition(ID3D12GraphicsCommandList& commands, ID3D12Resource& resource,
                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {&resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    commands.ResourceBarrier(1, &barrier);
}

void copy_surface(ID3D12GraphicsCommandList& commands, Target& src, ID3D12Resource& dst, D3D12_RESOURCE_STATES state) {
    transition(commands, *src.image, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(commands, dst, state, D3D12_RESOURCE_STATE_COPY_DEST);
    commands.CopyResource(&dst, src.image.get());
    transition(commands, dst, D3D12_RESOURCE_STATE_COPY_DEST, state);
    transition(commands, *src.image, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
}

D3D12_RECT bounded_rect(UwpD3D12Rect r, UwpD3D12Target t) {
    return {
        static_cast<LONG>(std::clamp<int64_t>(r.x, 0, t.width)),
        static_cast<LONG>(std::clamp<int64_t>(r.y, 0, t.height)),
        static_cast<LONG>(std::clamp<int64_t>(int64_t{r.x} + r.width, 0, t.width)),
        static_cast<LONG>(std::clamp<int64_t>(int64_t{r.y} + r.height, 0, t.height)),
    };
}

bool wait(ID3D12Fence& fence, uint64_t value, uint64_t timeout_ns) {
    const uint64_t start = GetTickCount64();
    const uint64_t ms = timeout_ns / 1000000 + (timeout_ns % 1000000 != 0);
    for (;;) {
        const uint64_t completed = fence.GetCompletedValue();
        if (completed == UINT64_MAX) return false;
        if (completed >= value) return true;
        if (timeout_ns != UINT64_MAX && GetTickCount64() - start >= ms) return false;
        Sleep(1);
    }
}

std::vector<uint8_t> read_shader(std::wstring const& dir, char const (&key)[65]) {
    if (key[64] != '\0' || !std::all_of(key, key + 64, [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        })) return {};
    std::wstring path = dir + L"\\" + std::wstring(key, key + 64) + L".dxil";
    HANDLE raw = CreateFile2(path.c_str(), GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING, nullptr);
    if (raw == INVALID_HANDLE_VALUE) return {};
    winrt::handle file{raw};
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.get(), &size) || size.QuadPart <= 0 || size.QuadPart > (16 << 20)) return {};
    auto count = static_cast<DWORD>(size.QuadPart);
    std::vector<uint8_t> bytes(count);
    DWORD got = 0;
    if (!ReadFile(file.get(), bytes.data(), count, &got, nullptr) || got != count) return {};
    return bytes;
}

com_ptr<ID3D12PipelineState> draw_pipeline(Replay& gpu, UwpD3D12Draw const& draw, UwpD3D12Target target) {
    auto& entry = gpu.programs[draw.program];
    size_t index = target.srgb != 0;
    if (!entry.tried[index]) {
        entry.tried[index] = true;
        auto vs = read_shader(gpu.shader_dir, draw.vertex_key);
        auto ps = read_shader(gpu.shader_dir, draw.pixel_key);
        last_error = vs.empty() || ps.empty() ? HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)
            : create_color_pipeline(*gpu.device, color_format(target.srgb != 0), *gpu.root,
                                    {vs.data(), vs.size()}, {ps.data(), ps.size()}, entry.variants[index]);
    }
    return entry.variants[index];
}

bool upload_indices(Replay& gpu, Flight& flight, UwpD3D12Draw const& draw, D3D12_INDEX_BUFFER_VIEW& view) {
    if (draw.index_stride != 2 && draw.index_stride != 4) return false;
    const uint64_t bytes = uint64_t{draw.count} * draw.index_stride;
    if (!bytes || bytes > UINT32_MAX) return false;
    uint64_t offset = (flight.upload_cursor + 3) & ~uint64_t{3};
    if (offset > flight.upload_size || bytes > flight.upload_size - offset) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        // Grow on demand. An old buffer stays with commands that already reference it.
        desc.Width = std::bit_ceil(std::max<uint64_t>(D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT,
                                                     std::max(bytes, flight.upload_size + 1)));
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        com_ptr<ID3D12Resource> upload;
        last_error = gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                        IID_PPV_ARGS(upload.put()));
        if (FAILED(last_error)) return false;
        if (flight.upload) flight.images.push_back(std::move(flight.upload));
        flight.upload = std::move(upload);
        flight.upload_size = desc.Width;
        flight.upload_cursor = offset = 0;
    }
    constexpr D3D12_RANGE no_read{0, 0};
    void* data = nullptr;
    last_error = flight.upload->Map(0, &no_read, &data);
    if (FAILED(last_error)) return false;
    std::memcpy(static_cast<uint8_t*>(data) + offset, draw.indices, static_cast<size_t>(bytes));
    const D3D12_RANGE written{static_cast<SIZE_T>(offset), static_cast<SIZE_T>(offset + bytes)};
    flight.upload->Unmap(0, &written);
    flight.upload_cursor = offset + bytes;
    view.BufferLocation = flight.upload->GetGPUVirtualAddress() + offset;
    view.SizeInBytes = static_cast<UINT>(bytes);
    view.Format = draw.index_stride == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
    return true;
}
}

struct UwpD3D12Batch {
    std::unique_lock<std::mutex> lock{replay_lock};
    Replay* gpu = replay.get();
    Flight* flight = nullptr;
    std::vector<std::shared_ptr<Target>> written;
    std::optional<D3D12GuestFrame> pending_frame;
};

HRESULT attach_d3d12_replay(ID3D12Device& device, ID3D12CommandQueue& queue, wchar_t const* shader_dir) {
    std::lock_guard lock{replay_lock};
    auto gpu = std::make_unique<Replay>();
    gpu->device.copy_from(&device);
    gpu->queue.copy_from(&queue);
    gpu->shader_dir = shader_dir;
    HRESULT hr = device.CreateFence(last_queued, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(gpu->fence.put()));
    if (FAILED(hr)) return hr;
    D3D12_ROOT_PARAMETER indices{};
    indices.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    indices.Constants = {0, 1, 2};
    indices.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    D3D12_ROOT_SIGNATURE_DESC root{1, &indices, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    hr = create_root_signature(device, root, gpu->root);
    if (FAILED(hr)) return hr;
    for (auto& flight : gpu->flights) {
        hr = device.CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(flight.allocator.put()));
        if (FAILED(hr)) return hr;
        hr = device.CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, flight.allocator.get(), nullptr,
                                      IID_PPV_ARGS(flight.commands.put()));
        if (FAILED(hr)) return hr;
        hr = flight.commands->Close();
        if (FAILED(hr)) return hr;
    }
    replay = std::move(gpu);
    return S_OK;
}

void detach_d3d12_replay() {
    std::lock_guard lock{replay_lock};
    if (replay && !replay->lost) (void)wait(*replay->fence, last_queued, 5000000000ull);
    replay.reset();
}

UwpD3D12Batch *uwp_d3d12_begin() {
    auto batch = std::make_unique<UwpD3D12Batch>();
    auto* gpu = batch->gpu;
    if (!gpu || gpu->lost) return nullptr;
    auto& flight = gpu->flights[gpu->next_flight++ % gpu->flights.size()];
    if (!wait(*gpu->fence, flight.fence, 5000000000ull)) return nullptr;
    flight.targets.clear();
    flight.images.clear();
    flight.pipelines.clear();
    flight.upload_cursor = 0;
    if (FAILED(flight.allocator->Reset()) || FAILED(flight.commands->Reset(flight.allocator.get(), nullptr)))
        return nullptr;
    batch->flight = &flight;
    return batch.release();
}

uint64_t uwp_d3d12_end(UwpD3D12Batch *owned) {
    std::unique_ptr<UwpD3D12Batch> batch{owned};
    if (!batch) return uwp_d3d12_fence_queued();
    auto& f = *batch->flight;
    auto& gpu = *batch->gpu;
    if (FAILED(f.commands->Close())) return 0;
    ID3D12CommandList* lists[] = {f.commands.get()};
    gpu.queue->ExecuteCommandLists(1, lists);
    if (FAILED(gpu.queue->Signal(gpu.fence.get(), last_queued + 1))) {
        gpu.lost = true;
        return 0;
    }
    f.fence = ++last_queued;
    for (auto const& target : batch->written) target->written = true;
    if (batch->pending_frame) gpu.frame = std::move(*batch->pending_frame);
    return f.fence;
}

static bool written_in_batch(UwpD3D12Batch& batch, const std::shared_ptr<Target>& target) {
    return target && (target->written || std::find(batch.written.begin(), batch.written.end(), target) != batch.written.end());
}

int uwp_d3d12_clear(UwpD3D12Batch *batch, UwpD3D12Target desc, const float rgba[4], UwpD3D12Rect rect) {
    if (!batch || !rgba || !std::all_of(rgba, rgba + 4, [](float value) { return std::isfinite(value); })) return 0;
    auto area = bounded_rect(rect, desc);
    if (area.left >= area.right || area.top >= area.bottom) return 1;
    auto target = find_target(*batch->gpu, desc, true);
    if (!target) return 0;
    batch->flight->targets.push_back(target);
    batch->written.push_back(target);
    auto rtv = target->rtv->GetCPUDescriptorHandleForHeapStart();
    batch->flight->commands->ClearRenderTargetView(rtv, rgba, 1, &area);
    return 1;
}

int uwp_d3d12_copy(UwpD3D12Batch *batch, UwpD3D12Target src, UwpD3D12Target dst) {
    if (!batch || src.serial == dst.serial || !same_shape(src, dst)) return 0;
    auto& gpu = *batch->gpu;
    auto source = find_target(gpu, src, false);
    if (!written_in_batch(*batch, source)) return 0;
    auto target = find_target(gpu, dst, true);
    if (!target) return 0;
    batch->flight->targets.push_back(source);
    batch->flight->targets.push_back(target);
    batch->written.push_back(target);
    copy_surface(*batch->flight->commands, *source, *target->image, D3D12_RESOURCE_STATE_RENDER_TARGET);
    return 1;
}

int uwp_d3d12_draw(UwpD3D12Batch *batch, UwpD3D12Target desc, const UwpD3D12Draw *draw) {
    if (!batch || !draw || !draw->count || !draw->instances || !draw->program) return 0;
    auto scissor = bounded_rect(draw->scissor, desc);
    if (scissor.left >= scissor.right || scissor.top >= scissor.bottom) return 1;
    auto const* v = draw->viewport;
    if (!std::all_of(v, v + 6, [](float value) { return std::isfinite(value); })
        || v[2] <= 0 || v[3] <= 0 || v[4] < 0 || v[5] > 1 || v[4] > v[5]
        || v[0] < D3D12_VIEWPORT_BOUNDS_MIN || v[1] < D3D12_VIEWPORT_BOUNDS_MIN
        || v[0] + v[2] > D3D12_VIEWPORT_BOUNDS_MAX || v[1] + v[3] > D3D12_VIEWPORT_BOUNDS_MAX) return 0;
    D3D12_VIEWPORT viewport{v[0], v[1], v[2], v[3], v[4], v[5]};
    auto& gpu = *batch->gpu;
    auto pipeline = draw_pipeline(gpu, *draw, desc);
    if (!pipeline) return 0;
    auto target = find_target(gpu, desc, true);
    if (!target) return 0;
    D3D12_INDEX_BUFFER_VIEW indicesView{};
    if (draw->indices && !upload_indices(gpu, *batch->flight, *draw, indicesView)) return 0;
    batch->flight->targets.push_back(target);
    batch->flight->pipelines.push_back(pipeline);
    batch->written.push_back(target);
    auto& commands = *batch->flight->commands;
    auto rtv = target->rtv->GetCPUDescriptorHandleForHeapStart();
    commands.OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    commands.SetGraphicsRootSignature(gpu.root.get());
    commands.SetPipelineState(pipeline.get());
    commands.RSSetViewports(1, &viewport);
    commands.RSSetScissorRects(1, &scissor);
    commands.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    // The SPIRV-Cross vertex info supplies the original NVN start indices.
    uint32_t const indices[2] = {draw->first, draw->base_instance};
    commands.SetGraphicsRoot32BitConstants(0, 2, indices, 0);
    if (draw->indices) {
        commands.IASetIndexBuffer(&indicesView);
        commands.DrawIndexedInstanced(draw->count, draw->instances, 0, 0, 0);
    } else {
        commands.DrawInstanced(draw->count, draw->instances, 0, 0);
    }
    return 1;
}

int uwp_d3d12_publish(UwpD3D12Target desc, UwpD3D12Rect crop) {
    std::unique_ptr<UwpD3D12Batch> batch{uwp_d3d12_begin()};
    if (!batch) return 0;
    auto& gpu = *batch->gpu;
    auto source = find_target(gpu, desc, false);
    auto area = bounded_rect(crop, desc);
    if (!source || !source->written || area.left >= area.right || area.top >= area.bottom) {
        uwp_d3d12_end(batch.release());
        return 0;
    }
    const float w = static_cast<float>(desc.width), h = static_cast<float>(desc.height);
    D3D12GuestFrame frame{nullptr, color_format(desc.srgb != 0),
        {static_cast<float>(area.left) / w, static_cast<float>(area.top) / h,
         static_cast<float>(area.right - area.left) / w, static_cast<float>(area.bottom - area.top) / h}};
    auto snapshot = gpu.frame.texture;
    // A renderer that has leased a frame can still be recording its blit.
    // Keep that image and crop paired when the next present changes metadata.
    if (!snapshot || snapshot->GetDesc().Width != desc.width || snapshot->GetDesc().Height != desc.height
        || gpu.frame.format != frame.format || !std::equal(frame.uv, frame.uv + 4, gpu.frame.uv))
        snapshot = color_image(gpu, desc, false);
    if (!snapshot) {
        uwp_d3d12_end(batch.release());
        return 0;
    }
    batch->flight->targets.push_back(source);
    batch->flight->images.push_back(snapshot);
    copy_surface(*batch->flight->commands, *source, *snapshot, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    frame.texture = std::move(snapshot);
    batch->pending_frame = std::move(frame);
    return uwp_d3d12_end(batch.release()) != 0;
}

D3D12GuestFrame latest_d3d12_frame() {
    std::lock_guard lock{replay_lock};
    return replay && !replay->lost ? replay->frame : D3D12GuestFrame{};
}

HRESULT d3d12_replay_error() { return last_error; }

void uwp_d3d12_release_texture(uint64_t serial) {
    std::lock_guard lock{replay_lock};
    if (replay) replay->targets.erase(serial);
}

void uwp_d3d12_release_program(uint64_t serial) {
    std::lock_guard lock{replay_lock};
    if (replay) replay->programs.erase(serial);
}

uint64_t uwp_d3d12_fence_queued() {
    std::lock_guard lock{replay_lock};
    return last_queued;
}

uint64_t uwp_d3d12_fence_done() {
    std::lock_guard lock{replay_lock};
    if (!replay || replay->lost) return last_queued;
    return std::min(last_queued, replay->fence->GetCompletedValue());
}

int uwp_d3d12_fence_wait(uint64_t value, uint64_t timeout_ns) {
    com_ptr<ID3D12Fence> fence;
    {
        std::lock_guard lock{replay_lock};
        if (value > last_queued) return 0;
        if (!replay || replay->lost) return 1;
        fence = replay->fence;
    }
    return wait(*fence, value, timeout_ns);
}
