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

struct DepthTarget {
    UwpD3D12Depth desc;
    com_ptr<ID3D12Resource> image;
    com_ptr<ID3D12DescriptorHeap> dsv;
    bool initialized = false;
};

struct VertexElement {
    uint32_t format, stream, offset, divisor;
    bool operator==(VertexElement const&) const = default;
};

struct BlendKey {
    D3D12_BLEND src_rgb = D3D12_BLEND_ONE, dst_rgb = D3D12_BLEND_ZERO;
    D3D12_BLEND src_alpha = D3D12_BLEND_ONE, dst_alpha = D3D12_BLEND_ZERO;
    D3D12_BLEND_OP op_rgb = D3D12_BLEND_OP_ADD, op_alpha = D3D12_BLEND_OP_ADD;
    uint8_t mask = D3D12_COLOR_WRITE_ENABLE_ALL;
    bool enabled = false;
    bool operator==(BlendKey const&) const = default;
};

struct PipelineKey {
    DXGI_FORMAT color, depth;
    uint32_t depth_compare, depth_write;
    std::array<VertexElement, UWP_D3D12_VERTEX_SLOTS> elements{};
    BlendKey blend{};
    D3D12_CULL_MODE cull = D3D12_CULL_MODE_NONE;
    bool front_ccw = false;
    bool operator==(PipelineKey const&) const = default;
};

enum class InputKind : uint16_t { Constant = 0, Texture = 0x4000, Words = 0x8000 };

struct ShaderInput {
    uint16_t shader_register, slot;
    InputKind kind;
};

constexpr size_t max_stage_inputs = 2 * UWP_D3D12_CONSTANT_BANKS + UWP_D3D12_TEXTURE_SLOTS;

struct PipelineVariant {
    PipelineKey key;
    com_ptr<ID3D12PipelineState> pipeline;
    com_ptr<ID3D12RootSignature> root;
    std::array<std::vector<ShaderInput>, UWP_D3D12_GRAPHICS_STAGES> inputs;
    HRESULT error = HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
};

constexpr UINT descriptor_page_size = 1024;
struct DescriptorPage {
    com_ptr<ID3D12DescriptorHeap> heap;
    UINT used = 0;
};

struct DescriptorPages {
    std::vector<DescriptorPage> pages;
    size_t current = 0;
};

struct Flight {
    com_ptr<ID3D12CommandAllocator> allocator;
    com_ptr<ID3D12GraphicsCommandList> commands;
    uint64_t fence = 0;
    std::vector<std::shared_ptr<Target>> targets;
    std::vector<std::shared_ptr<DepthTarget>> depths;
    std::vector<com_ptr<ID3D12Resource>> images;
    std::vector<com_ptr<ID3D12PipelineState>> pipelines;
    std::vector<com_ptr<ID3D12RootSignature>> roots;
    DescriptorPages views, samplers;
    com_ptr<ID3D12Resource> upload;
    uint64_t upload_size = 0, upload_cursor = 0;
};

struct TextureRegistration {
    UwpD3D12Target desc;
    const void* storage;
    UwpTextureReader reader;
};

struct Replay {
    com_ptr<ID3D12Device> device;
    com_ptr<ID3D12CommandQueue> queue;
    com_ptr<ID3D12Fence> fence;
    com_ptr<ID3D12RootSignature> root;
    std::array<Flight, 3> flights;
    std::unordered_map<uint64_t, std::shared_ptr<Target>> targets;
    std::unordered_map<uint64_t, std::shared_ptr<DepthTarget>> depths;
    std::unordered_map<uint32_t, TextureRegistration> textures;
    std::unordered_map<uint32_t, D3D12_SAMPLER_DESC> samplers;
    std::unordered_map<uint64_t, std::vector<PipelineVariant>> programs;
    std::wstring shader_dir;
    D3D12GuestFrame frame{};
    size_t next_flight = 0;
    UINT view_increment = 0, sampler_increment = 0;
    bool lost = false;
};

std::mutex replay_lock;
std::unique_ptr<Replay> replay;
uint64_t last_queued = 0;
thread_local HRESULT last_error = S_OK;

DXGI_FORMAT color_format(bool srgb) { return srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM; }

com_ptr<ID3D12Resource> surface_image(Replay& gpu, uint32_t width, uint32_t height, DXGI_FORMAT format,
        D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Flags = flags;
    com_ptr<ID3D12Resource> image;
    last_error = gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                                      IID_PPV_ARGS(image.put()));
    if (FAILED(last_error)) return {};
    return image;
}

com_ptr<ID3D12Resource> color_image(Replay& gpu, UwpD3D12Target shape, bool render_target) {
    return surface_image(gpu, shape.width, shape.height, DXGI_FORMAT_R8G8B8A8_TYPELESS,
        render_target ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE,
        render_target ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
}

DXGI_FORMAT depth_format(uint32_t format) {
    switch (format) {
    case UWP_DEPTH16: return DXGI_FORMAT_D16_UNORM;
    case UWP_DEPTH24_STENCIL8: return DXGI_FORMAT_D24_UNORM_S8_UINT;
    case UWP_DEPTH32F: return DXGI_FORMAT_D32_FLOAT;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

std::shared_ptr<DepthTarget> find_depth(Replay& gpu, UwpD3D12Depth desc, bool create) {
    DXGI_FORMAT format = depth_format(desc.format);
    if (!desc.serial || !desc.width || !desc.height || format == DXGI_FORMAT_UNKNOWN
        || desc.width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || desc.height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION) return {};
    auto found = gpu.depths.find(desc.serial);
    if (found != gpu.depths.end()) {
        const auto& d = found->second->desc;
        return d.width == desc.width && d.height == desc.height && d.format == desc.format ? found->second : nullptr;
    }
    if (!create) return {};
    auto target = std::make_shared<DepthTarget>();
    target->desc = desc;
    target->image = surface_image(gpu, desc.width, desc.height, format,
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    if (!target->image) return {};
    const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    last_error = gpu.device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(target->dsv.put()));
    if (FAILED(last_error)) return {};
    gpu.device->CreateDepthStencilView(target->image.get(), nullptr, target->dsv->GetCPUDescriptorHandleForHeapStart());
    gpu.depths.emplace(desc.serial, target);
    return target;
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

std::vector<uint8_t> read_shader(std::wstring const& dir, char const (&key)[65],
                                 wchar_t const* extension = L".dxil", int64_t max_size = 16 << 20) {
    if (key[64] != '\0' || !std::all_of(key, key + 64, [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        })) return {};
    std::wstring path = dir + L"\\" + std::wstring(key, key + 64) + extension;
    HANDLE raw = CreateFile2(path.c_str(), GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING, nullptr);
    if (raw == INVALID_HANDLE_VALUE) return {};
    winrt::handle file{raw};
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.get(), &size) || size.QuadPart <= 0 || size.QuadPart > max_size) return {};
    auto count = static_cast<DWORD>(size.QuadPart);
    std::vector<uint8_t> bytes(count);
    DWORD got = 0;
    if (!ReadFile(file.get(), bytes.data(), count, &got, nullptr) || got != count) return {};
    return bytes;
}

bool read_shader_inputs(Replay const& gpu, char const (&key)[65], std::vector<ShaderInput>& inputs) {
    auto bytes = read_shader(gpu.shader_dir, key, L".cbv", 4 + 4 * max_stage_inputs);
    // Older shader packs can still create pipelines that have no descriptor inputs.
    if (bytes.empty()) return true;
    if (bytes.size() < 4 || (bytes.size() - 4) % 4) return false;
    const bool texture_views = !std::memcmp(bytes.data(), "CBV3", 4);
    const bool word_views = texture_views || !std::memcmp(bytes.data(), "CBV2", 4);
    if (!word_views && std::memcmp(bytes.data(), "CBV1", 4)) return false;
    uint16_t previous = 0;
    uint32_t seen_banks[2]{};
    for (size_t i = 4; i < bytes.size(); i += 4) {
        uint16_t reg = static_cast<uint16_t>(bytes[i] | (bytes[i + 1] << 8));
        uint16_t encoded = static_cast<uint16_t>(bytes[i + 2] | (bytes[i + 3] << 8));
        const auto kind = static_cast<InputKind>(encoded & 0xc000);
        const auto slot = static_cast<uint16_t>(encoded & 0x3fff);
        if (reg <= previous) return false;
        if (kind == InputKind::Texture) {
            if (!texture_views || slot >= UWP_D3D12_TEXTURE_SLOTS) return false;
        } else {
            const bool words = kind == InputKind::Words;
            if ((words ? !word_views : kind != InputKind::Constant)
                || slot >= UWP_D3D12_CONSTANT_BANKS || (seen_banks[words] & (1u << slot))) return false;
            seen_banks[words] |= 1u << slot;
        }
        inputs.push_back({reg, slot, kind});
        previous = reg;
    }
    return true;
}

HRESULT create_replay_root(ID3D12Device& device, PipelineVariant const* variant,
                           com_ptr<ID3D12RootSignature>& root) {
    std::array<D3D12_ROOT_PARAMETER, 1 + 2 * UWP_D3D12_GRAPHICS_STAGES> params{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 1, 2};
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    UINT count = 1;
    D3D12_DESCRIPTOR_RANGE ranges[UWP_D3D12_GRAPHICS_STAGES][max_stage_inputs]{};
    D3D12_DESCRIPTOR_RANGE samplers[UWP_D3D12_GRAPHICS_STAGES][max_stage_inputs]{};
    constexpr D3D12_SHADER_VISIBILITY visibility[] = {D3D12_SHADER_VISIBILITY_VERTEX, D3D12_SHADER_VISIBILITY_PIXEL};
    if (variant) {
        for (size_t stage = 0; stage < variant->inputs.size(); ++stage) {
            auto const& inputs = variant->inputs[stage];
            if (inputs.empty()) continue;
            UINT range_count = 0, sampler_count = 0;
            for (auto const& input : inputs) {
                const auto type = input.kind == InputKind::Constant ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
                ranges[stage][range_count] = {type, 1, input.shader_register, 0, range_count};
                ++range_count;
                if (input.kind == InputKind::Texture) {
                    samplers[stage][sampler_count] = {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, input.shader_register, 0, sampler_count};
                    ++sampler_count;
                }
            }
            auto& param = params[count++];
            param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            param.DescriptorTable = {range_count, ranges[stage]};
            param.ShaderVisibility = visibility[stage];
            if (sampler_count) {
                auto& sampler = params[count++];
                sampler.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                sampler.DescriptorTable = {sampler_count, samplers[stage]};
                sampler.ShaderVisibility = visibility[stage];
            }
        }
    }
    const D3D12_ROOT_SIGNATURE_DESC signature{count, params.data(), 0, nullptr,
        D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    return create_root_signature(device, signature, root);
}

D3D12_BLEND alpha_factor(uint8_t factor) {
    // The alpha slot accepts the scalar equivalents of color factors.
    switch (factor) {
    case UWP_BLEND_SRC_COLOR: return D3D12_BLEND_SRC_ALPHA;
    case UWP_BLEND_INV_SRC_COLOR: return D3D12_BLEND_INV_SRC_ALPHA;
    case UWP_BLEND_DST_COLOR: return D3D12_BLEND_DEST_ALPHA;
    case UWP_BLEND_INV_DST_COLOR: return D3D12_BLEND_INV_DEST_ALPHA;
    case UWP_BLEND_SRC_ALPHA_SAT: return D3D12_BLEND_ONE;
    default: return static_cast<D3D12_BLEND>(factor);
    }
}

bool blend_state(UwpD3D12Draw const& draw, BlendKey& key) {
    if (draw.color_write_mask > D3D12_COLOR_WRITE_ENABLE_ALL) return false;
    key.mask = draw.color_write_mask;
    auto const& blend = draw.blend;
    if (!blend.enabled) return true;
    const auto valid = [](uint8_t factor) { return factor >= UWP_BLEND_ZERO && factor <= UWP_BLEND_SRC_ALPHA_SAT; };
    if (!valid(blend.src_rgb) || !valid(blend.dst_rgb) || !valid(blend.src_alpha) || !valid(blend.dst_alpha)
        || blend.op_rgb < UWP_BLEND_ADD || blend.op_rgb > UWP_BLEND_MAX
        || blend.op_alpha < UWP_BLEND_ADD || blend.op_alpha > UWP_BLEND_MAX) return false;
    key.enabled = true;
    key.src_rgb = static_cast<D3D12_BLEND>(blend.src_rgb);
    key.dst_rgb = static_cast<D3D12_BLEND>(blend.dst_rgb);
    key.src_alpha = alpha_factor(blend.src_alpha);
    key.dst_alpha = alpha_factor(blend.dst_alpha);
    key.op_rgb = static_cast<D3D12_BLEND_OP>(blend.op_rgb);
    key.op_alpha = static_cast<D3D12_BLEND_OP>(blend.op_alpha);
    return true;
}

constexpr std::array<std::pair<DXGI_FORMAT, uint32_t>, UWP_VERTEX_RGB10A2 + 1> vertex_formats{{
    {DXGI_FORMAT_UNKNOWN, 0},
    {DXGI_FORMAT_R32_FLOAT, 4}, {DXGI_FORMAT_R32G32_FLOAT, 8}, {DXGI_FORMAT_R32G32B32_FLOAT, 12}, {DXGI_FORMAT_R32G32B32A32_FLOAT, 16},
    {DXGI_FORMAT_R16_FLOAT, 2}, {DXGI_FORMAT_R16G16_FLOAT, 4}, {DXGI_FORMAT_R16G16B16A16_FLOAT, 8},
    {DXGI_FORMAT_R8_UNORM, 1}, {DXGI_FORMAT_R8G8_UNORM, 2}, {DXGI_FORMAT_R8G8B8A8_UNORM, 4},
    {DXGI_FORMAT_R8_SNORM, 1}, {DXGI_FORMAT_R8G8_SNORM, 2}, {DXGI_FORMAT_R8G8B8A8_SNORM, 4},
    {DXGI_FORMAT_R16_UNORM, 2}, {DXGI_FORMAT_R16G16_UNORM, 4}, {DXGI_FORMAT_R16G16B16A16_UNORM, 8},
    {DXGI_FORMAT_R16_SNORM, 2}, {DXGI_FORMAT_R16G16_SNORM, 4}, {DXGI_FORMAT_R16G16B16A16_SNORM, 8},
    {DXGI_FORMAT_R10G10B10A2_UNORM, 4},
}};

PipelineVariant const* draw_pipeline(Replay& gpu, UwpD3D12Draw const& draw, PipelineKey const& key) {
    auto& variants = gpu.programs[draw.program];
    auto existing = std::find_if(variants.begin(), variants.end(), [&](auto const& variant) { return variant.key == key; });
    if (existing != variants.end()) {
        last_error = existing->error;
        return existing->pipeline ? &*existing : nullptr;
    }
    PipelineVariant entry{};
    entry.key = key;
    auto vs = read_shader(gpu.shader_dir, draw.vertex_key);
    auto ps = read_shader(gpu.shader_dir, draw.pixel_key);
    if (!vs.empty() && !ps.empty()) {
        if (!read_shader_inputs(gpu, draw.vertex_key, entry.inputs[0])
            || !read_shader_inputs(gpu, draw.pixel_key, entry.inputs[1])) {
            entry.error = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        } else if (entry.inputs[0].empty() && entry.inputs[1].empty()) {
            entry.root = gpu.root;
            entry.error = S_OK;
        } else {
            entry.error = create_replay_root(*gpu.device, &entry, entry.root);
        }
    }
    if (SUCCEEDED(entry.error)) {
        auto state = color_pipeline_desc(key.color, *entry.root, {vs.data(), vs.size()}, {ps.data(), ps.size()});
        D3D12_INPUT_ELEMENT_DESC layout[UWP_D3D12_VERTEX_SLOTS]{};
        UINT size = 0;
        for (UINT i = 0; i < key.elements.size(); ++i) {
            auto const& e = key.elements[i];
            if (!e.format) continue;
            auto classification = e.divisor ? D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA
                                             : D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
            layout[size++] = {"TEXCOORD", i, vertex_formats[e.format].first, e.stream, e.offset, classification, e.divisor};
        }
        state.InputLayout = {layout, size};
        state.RasterizerState.CullMode = key.cull;
        state.RasterizerState.FrontCounterClockwise = key.front_ccw;
        state.DSVFormat = key.depth;
        state.DepthStencilState.DepthEnable = key.depth_compare != UWP_COMPARE_DISABLED;
        state.DepthStencilState.DepthFunc = key.depth_compare ? static_cast<D3D12_COMPARISON_FUNC>(key.depth_compare)
                                                             : D3D12_COMPARISON_FUNC_ALWAYS;
        state.DepthStencilState.DepthWriteMask = key.depth_write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
        auto& blend = state.BlendState.RenderTarget[0];
        blend.BlendEnable = key.blend.enabled;
        blend.SrcBlend = key.blend.src_rgb;
        blend.DestBlend = key.blend.dst_rgb;
        blend.SrcBlendAlpha = key.blend.src_alpha;
        blend.DestBlendAlpha = key.blend.dst_alpha;
        blend.BlendOp = key.blend.op_rgb;
        blend.BlendOpAlpha = key.blend.op_alpha;
        blend.RenderTargetWriteMask = key.blend.mask;
        entry.error = gpu.device->CreateGraphicsPipelineState(&state, IID_PPV_ARGS(entry.pipeline.put()));
    }
    last_error = entry.error;
    variants.push_back(std::move(entry));
    return variants.back().pipeline ? &variants.back() : nullptr;
}

D3D12_GPU_VIRTUAL_ADDRESS upload_rows(Replay& gpu, Flight& flight, const void* src, uint64_t width,
                                      uint64_t src_pitch, uint64_t dst_pitch, uint32_t rows, uint64_t alignment,
                                      UwpTextureReader reader = nullptr, UwpD3D12Target texture = {}) {
    const uint64_t allocation = dst_pitch * rows;
    if (!width || !allocation || allocation > UINT32_MAX || !src) return 0;
    uint64_t offset = (flight.upload_cursor + alignment - 1) & ~(alignment - 1);
    if (offset > flight.upload_size || allocation > flight.upload_size - offset) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        // Grow on demand. An old buffer stays with commands that already reference it.
        desc.Width = std::bit_ceil(std::max<uint64_t>(D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT,
                                                     std::max(allocation, flight.upload_size + 1)));
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        com_ptr<ID3D12Resource> upload;
        last_error = gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                        IID_PPV_ARGS(upload.put()));
        if (FAILED(last_error)) return 0;
        if (flight.upload) flight.images.push_back(std::move(flight.upload));
        flight.upload = std::move(upload);
        flight.upload_size = desc.Width;
        flight.upload_cursor = offset = 0;
    }
    constexpr D3D12_RANGE no_read{0, 0};
    void* data = nullptr;
    last_error = flight.upload->Map(0, &no_read, &data);
    if (FAILED(last_error)) return 0;
    auto* out = static_cast<uint8_t*>(data) + offset;
    auto const* in = static_cast<uint8_t const*>(src);
    // Decode directly into the mapped upload buffer, without a second full-size image.
    if (reader && !reader(src, texture, out, static_cast<uint32_t>(dst_pitch))) {
        flight.upload->Unmap(0, nullptr);
        return 0;
    }
    for (uint32_t row = 0; !reader && row < rows; ++row) {
        auto* line = out + row * dst_pitch;
        std::memcpy(line, in + row * src_pitch, static_cast<size_t>(width));
        if (dst_pitch > width) std::memset(line + width, 0, static_cast<size_t>(dst_pitch - width));
    }
    const D3D12_RANGE written{static_cast<SIZE_T>(offset), static_cast<SIZE_T>(offset + allocation)};
    flight.upload->Unmap(0, &written);
    flight.upload_cursor = offset + allocation;
    return flight.upload->GetGPUVirtualAddress() + offset;
}

D3D12_GPU_VIRTUAL_ADDRESS upload_bytes(Replay& gpu, Flight& flight, const void* src, uint64_t bytes,
                                       uint64_t alignment = 4, uint64_t padded_size = 0) {
    return upload_rows(gpu, flight, src, bytes, bytes, std::max(bytes, padded_size), 1, alignment);
}

struct DrawTables {
    ID3D12DescriptorHeap* heaps[2]{};
    D3D12_GPU_DESCRIPTOR_HANDLE table[2 * UWP_D3D12_GRAPHICS_STAGES]{};
    UINT table_count = 0;
    std::vector<std::shared_ptr<Target>> sampled;
};

struct Descriptors {
    ID3D12DescriptorHeap* heap = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
    UINT increment = 0;

    void next() { cpu.ptr += increment; gpu.ptr += increment; }
};

Descriptors descriptor_space(Replay& gpu, DescriptorPages& arena, UINT count, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT increment) {
    if (arena.current < arena.pages.size() && arena.pages[arena.current].used + count > descriptor_page_size) ++arena.current;
    if (arena.current == arena.pages.size()) {
        D3D12_DESCRIPTOR_HEAP_DESC desc{type, descriptor_page_size, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        DescriptorPage page;
        last_error = gpu.device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(page.heap.put()));
        if (FAILED(last_error)) return {};
        arena.pages.push_back(std::move(page));
    }
    auto& page = arena.pages[arena.current];
    Descriptors result{page.heap.get(), page.heap->GetCPUDescriptorHandleForHeapStart(),
                       page.heap->GetGPUDescriptorHandleForHeapStart(), increment};
    result.cpu.ptr += SIZE_T{page.used} * increment;
    result.gpu.ptr += UINT64{page.used} * increment;
    page.used += count;
    return result;
}

int upload_texture(Replay& gpu, Flight& flight, std::vector<std::shared_ptr<Target>>& written,
                    UwpD3D12Target desc, UwpD3D12Rect area,
                     const void *data, uint64_t size, uint64_t row_pitch, UwpTextureReader reader) {
    if (!data || !valid_target(desc) || area.x < 0 || area.y < 0 || area.width <= 0 || area.height <= 0
        || int64_t{area.x} + area.width > desc.width || int64_t{area.y} + area.height > desc.height) return 0;
    const auto width = static_cast<uint32_t>(area.width), height = static_cast<uint32_t>(area.height);
    const uint32_t row_bytes = width * 4;
    if (size < row_bytes || row_pitch < row_bytes || (row_pitch % 4)
        || (size - row_bytes) / row_pitch < height - 1) return 0;
    const uint32_t alignment = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    const uint32_t pitch = (row_bytes + alignment - 1) & ~(alignment - 1);
    auto target = find_target(gpu, desc, true);
    if (!target) return 0;
    const auto address = upload_rows(gpu, flight, data, row_bytes, row_pitch, pitch, height,
                                     D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, reader, desc);
    if (!address) return 0;
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = flight.upload.get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = {address - src.pResource->GetGPUVirtualAddress(),
                          {DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, pitch}};
    dst.pResource = target->image.get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    auto& commands = *flight.commands;
    transition(commands, *target->image, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
    commands.CopyTextureRegion(&dst, static_cast<UINT>(area.x), static_cast<UINT>(area.y), 0, &src, nullptr);
    transition(commands, *target->image, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
    flight.targets.push_back(target);
    written.push_back(target);
    return 1;
}

struct TextureSample {
    std::shared_ptr<Target> target;
    D3D12_SAMPLER_DESC const* sampler;
};

std::optional<TextureSample> texture_sample(Replay& gpu, Flight& flight, uint64_t handle, uint64_t color,
                                            std::vector<std::shared_ptr<Target>>& written) {
    if (handle > UINT32_MAX) return {};
    auto texture = gpu.textures.find(static_cast<uint32_t>(handle) & 0xfffff);
    auto sampler = gpu.samplers.find(static_cast<uint32_t>(handle >> 20));
    if (texture == gpu.textures.end() || sampler == gpu.samplers.end() || texture->second.desc.serial == color) return {};
    auto const& source = texture->second;
    auto desc = source.desc;
    auto target = find_target(gpu, desc, false);
    if (!target || (!target->written && std::find(written.begin(), written.end(), target) == written.end())) {
        if (!source.reader || !source.storage) return {};
        const UwpD3D12Rect area{0, 0, static_cast<int32_t>(desc.width), static_cast<int32_t>(desc.height)};
        const uint64_t pitch = uint64_t{desc.width} * 4;
        if (!upload_texture(gpu, flight, written, desc, area, source.storage, pitch * desc.height, pitch, source.reader))
            return {};
        target = written.back();
    }
    return TextureSample{std::move(target), &sampler->second};
}

bool upload_draw_inputs(Replay& gpu, Flight& flight, PipelineVariant const& pipeline, uint64_t color,
                        std::vector<std::shared_ptr<Target>>& written, UwpD3D12Draw const& draw, DrawTables& tables) {
    UINT view_count = 0;
    std::vector<TextureSample> samples;
    for (size_t stage = 0; stage < pipeline.inputs.size(); ++stage) {
        auto const& inputs = pipeline.inputs[stage];
        view_count += static_cast<UINT>(inputs.size());
        for (auto const& input : inputs) {
            if (input.kind != InputKind::Texture) continue;
            auto sample = texture_sample(gpu, flight, draw.textures[stage][input.slot], color, written);
            if (!sample) return false;
            samples.push_back(std::move(*sample));
        }
    }
    if (!view_count) return true;
    auto views = descriptor_space(gpu, flight.views, view_count, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, gpu.view_increment);
    if (!views.heap) return false;
    tables.heaps[0] = views.heap;
    Descriptors samplers;
    if (!samples.empty()) {
        samplers = descriptor_space(gpu, flight.samplers, static_cast<UINT>(samples.size()),
                                    D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, gpu.sampler_increment);
        if (!samplers.heap) return false;
        tables.heaps[1] = samplers.heap;
    }
    size_t texture_index = 0;
    for (size_t stage = 0; stage < pipeline.inputs.size(); ++stage) {
        auto const& inputs = pipeline.inputs[stage];
        if (inputs.empty()) continue;
        tables.table[tables.table_count++] = views.gpu;
        if (std::any_of(inputs.begin(), inputs.end(), [](auto const& input) { return input.kind == InputKind::Texture; }))
            tables.table[tables.table_count++] = samplers.gpu;
        struct UploadedBank { ID3D12Resource* resource; D3D12_GPU_VIRTUAL_ADDRESS address; };
        UploadedBank copies[UWP_D3D12_CONSTANT_BANKS]{};
        for (auto const& input : inputs) {
            if (input.kind == InputKind::Texture) {
                auto& sample = samples[texture_index++];
                D3D12_SHADER_RESOURCE_VIEW_DESC view{};
                view.Format = color_format(sample.target->desc.srgb != 0);
                view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                view.Texture2D.MipLevels = 1;
                gpu.device->CreateShaderResourceView(sample.target->image.get(), &view, views.cpu);
                gpu.device->CreateSampler(sample.sampler, samplers.cpu);
                if (std::find(tables.sampled.begin(), tables.sampled.end(), sample.target) == tables.sampled.end())
                    tables.sampled.push_back(std::move(sample.target));
                views.next();
                samplers.next();
                continue;
            }
            auto bank = draw.constants[stage][input.slot];
            auto& copy = copies[input.slot];
            constexpr uint32_t alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
            constexpr uint32_t max_size = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16;
            if (bank.size && (!bank.data || bank.size > max_size)) {
                last_error = E_INVALIDARG;
                return false;
            }
            const uint32_t size = (bank.size + alignment - 1) & ~(alignment - 1);
            if (bank.size && !copy.resource) {
                copy.address = upload_bytes(gpu, flight, bank.data, bank.size, alignment, size);
                if (!copy.address) return false;
                copy.resource = flight.upload.get();
            }
            if (input.kind == InputKind::Words) {
                const uint32_t words = bank.size / 4u;
                D3D12_SHADER_RESOURCE_VIEW_DESC view{};
                view.Format = DXGI_FORMAT_R32_TYPELESS;
                view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                view.Buffer.NumElements = std::max(1u, words);
                view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                ID3D12Resource* resource = words ? copy.resource : nullptr;
                if (resource) view.Buffer.FirstElement = (copy.address - resource->GetGPUVirtualAddress()) / sizeof(uint32_t);
                gpu.device->CreateShaderResourceView(resource, &view, views.cpu);
            } else {
                const D3D12_CONSTANT_BUFFER_VIEW_DESC view{copy.address, size};
                gpu.device->CreateConstantBufferView(bank.size ? &view : nullptr, views.cpu);
            }
            views.next();
        }
    }
    return true;
}

bool upload_indices(Replay& gpu, Flight& flight, UwpD3D12Draw const& draw, D3D12_INDEX_BUFFER_VIEW& view) {
    if (draw.index_stride != 2 && draw.index_stride != 4) return false;
    const uint64_t bytes = uint64_t{draw.count} * draw.index_stride;
    view.BufferLocation = upload_bytes(gpu, flight, draw.indices, bytes);
    view.SizeInBytes = static_cast<UINT>(bytes);
    view.Format = draw.index_stride == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
    return view.BufferLocation != 0;
}

bool upload_vertex_streams(Replay& gpu, Flight& flight, UwpD3D12Draw& draw, PipelineKey& key,
                           D3D12_VERTEX_BUFFER_VIEW (&views)[UWP_D3D12_VERTEX_SLOTS],
                           std::vector<uint32_t>& rebased) {
    uint32_t ends[UWP_D3D12_VERTEX_SLOTS]{};
    bool has_attributes = false;
    for (size_t i = 0; i < key.elements.size(); ++i) {
        auto const& a = draw.attributes[i];
        if (!a.format) continue;
        if (a.format >= vertex_formats.size() || a.stream >= UWP_D3D12_VERTEX_SLOTS) return false;
        auto const& s = draw.streams[a.stream];
        auto bytes = vertex_formats[a.format].second;
        if (!s.data || !s.stride || s.stride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES
            || a.offset > s.stride || bytes > s.stride - a.offset) return false;
        key.elements[i] = {a.format, a.stream, a.offset, s.divisor};
        ends[a.stream] = std::max(ends[a.stream], a.offset + bytes);
        has_attributes = true;
    }
    if (!has_attributes) return true;

    uint32_t last_vertex = draw.count - 1;
    const uint32_t start_vertex = draw.indices ? 0 : draw.first;
    if (draw.indices) {
        // D3D's IA consumes the same indices that the DXIL sees as vertex IDs.
        // Apply NVN's signed base to the uploaded indices when vertex inputs are bound.
        if (draw.index_stride != 2 && draw.index_stride != 4) return false;
        const int32_t base = std::bit_cast<int32_t>(draw.first);
        if (base) rebased.resize(draw.count);
        last_vertex = 0;
        auto* source = static_cast<uint8_t const*>(draw.indices);
        for (uint32_t i = 0; i < draw.count; ++i) {
            uint32_t index = 0;
            std::memcpy(&index, source + size_t{i} * draw.index_stride, draw.index_stride);
            int64_t final = int64_t{index} + base;
            if (final < 0 || final > UINT32_MAX) return false;
            last_vertex = std::max(last_vertex, static_cast<uint32_t>(final));
            if (base) rebased[i] = static_cast<uint32_t>(final);
        }
        if (base) {
            draw.indices = rebased.data();
            draw.index_stride = sizeof(uint32_t);
        }
        draw.first = 0;
    }
    for (size_t i = 0; i < UWP_D3D12_VERTEX_SLOTS; ++i) {
        if (!ends[i]) continue;
        auto const& s = draw.streams[i];
        uint64_t offset = uint64_t{s.divisor ? draw.base_instance : start_vertex} * s.stride;
        uint32_t last = s.divisor ? (draw.instances - 1) / s.divisor : last_vertex;
        uint64_t bytes = uint64_t{last} * s.stride + ends[i];
        if (offset > s.size || bytes > s.size - offset || bytes > UINT32_MAX) return false;
        auto addr = upload_bytes(gpu, flight, static_cast<uint8_t const*>(s.data) + offset, bytes);
        if (!addr) return false;
        views[i] = {addr, static_cast<UINT>(bytes), s.stride};
    }
    return true;
}
}

struct UwpD3D12Batch {
    std::unique_lock<std::mutex> lock{replay_lock};
    Replay* gpu = replay.get();
    Flight* flight = nullptr;
    std::vector<std::shared_ptr<Target>> written;
    std::vector<std::shared_ptr<DepthTarget>> cleared_depths;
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
    gpu->view_increment = device.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    gpu->sampler_increment = device.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    hr = create_replay_root(device, nullptr, gpu->root);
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
    flight.depths.clear();
    flight.images.clear();
    flight.pipelines.clear();
    flight.roots.clear();
    for (auto* arena : {&flight.views, &flight.samplers}) {
        arena->current = 0;
        for (auto& page : arena->pages) page.used = 0;
    }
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
    for (auto const& depth : batch->cleared_depths) depth->initialized = true;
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

int uwp_d3d12_clear_depth(UwpD3D12Batch *batch, UwpD3D12Depth desc, UwpD3D12Rect rect,
                          int clear_depth, float depth, int clear_stencil, uint8_t stencil) {
    if (!batch || (!clear_depth && !clear_stencil)) return 0;
    if (clear_depth && (!std::isfinite(depth) || depth < 0 || depth > 1)) return 0;
    if (clear_stencil && desc.format != UWP_DEPTH24_STENCIL8) return 0;
    auto area = bounded_rect(rect, {desc.serial, desc.width, desc.height, 0});
    if (area.left >= area.right || area.top >= area.bottom) return 1;
    auto target = find_depth(*batch->gpu, desc, true);
    if (!target) return 0;
    batch->flight->depths.push_back(target);
    if (clear_depth && !area.left && !area.top && static_cast<uint32_t>(area.right) == desc.width
        && static_cast<uint32_t>(area.bottom) == desc.height) batch->cleared_depths.push_back(target);
    auto flags = static_cast<D3D12_CLEAR_FLAGS>((clear_depth ? D3D12_CLEAR_FLAG_DEPTH : 0)
                                               | (clear_stencil ? D3D12_CLEAR_FLAG_STENCIL : 0));
    batch->flight->commands->ClearDepthStencilView(target->dsv->GetCPUDescriptorHandleForHeapStart(),
                                                   flags, clear_depth ? depth : 0, stencil, 1, &area);
    return 1;
}

int uwp_d3d12_upload(UwpD3D12Batch *batch, UwpD3D12Target desc, UwpD3D12Rect area,
                     const void *data, uint64_t size, uint64_t row_pitch) {
    return batch && upload_texture(*batch->gpu, *batch->flight, batch->written, desc, area, data, size, row_pitch, nullptr);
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
    std::shared_ptr<DepthTarget> depth;
    PipelineKey key{color_format(desc.srgb != 0), DXGI_FORMAT_UNKNOWN, draw->depth_compare, draw->depth_write};
    constexpr D3D12_CULL_MODE cull_modes[] = {D3D12_CULL_MODE_NONE, D3D12_CULL_MODE_FRONT, D3D12_CULL_MODE_BACK};
    if (draw->cull > UWP_CULL_BACK || !blend_state(*draw, key.blend)) return 0;
    key.cull = cull_modes[draw->cull];
    key.front_ccw = draw->front_ccw != 0;
    if (draw->depth_compare != UWP_COMPARE_DISABLED) {
        if (draw->depth_compare > UWP_COMPARE_ALWAYS || draw->depth.width != desc.width
            || draw->depth.height != desc.height) return 0;
        depth = find_depth(gpu, draw->depth, false);
        if (!depth || (!depth->initialized && std::find(batch->cleared_depths.begin(),
            batch->cleared_depths.end(), depth) == batch->cleared_depths.end())) return 0;
        key.depth = depth_format(draw->depth.format);
    }
    UwpD3D12Draw effective = *draw;
    D3D12_VERTEX_BUFFER_VIEW views[UWP_D3D12_VERTEX_SLOTS]{};
    std::vector<uint32_t> rebased;
    if (!upload_vertex_streams(gpu, *batch->flight, effective, key, views, rebased)) return 0;
    auto pipeline = draw_pipeline(gpu, effective, key);
    if (!pipeline) return 0;
    DrawTables inputs;
    if (!upload_draw_inputs(gpu, *batch->flight, *pipeline, desc.serial, batch->written, effective, inputs)) return 0;
    auto target = find_target(gpu, desc, true);
    if (!target) return 0;
    D3D12_INDEX_BUFFER_VIEW indicesView{};
    if (effective.indices && !upload_indices(gpu, *batch->flight, effective, indicesView)) return 0;
    batch->flight->targets.push_back(target);
    batch->flight->pipelines.push_back(pipeline->pipeline);
    if (inputs.table_count) batch->flight->roots.push_back(pipeline->root);
    batch->written.push_back(target);
    auto& commands = *batch->flight->commands;
    constexpr auto sampled_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    for (auto const& sample : inputs.sampled) {
        batch->flight->targets.push_back(sample);
        transition(commands, *sample->image, D3D12_RESOURCE_STATE_RENDER_TARGET, sampled_state);
    }
    auto rtv = target->rtv->GetCPUDescriptorHandleForHeapStart();
    D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
    if (depth) {
        batch->flight->depths.push_back(depth);
        dsv = depth->dsv->GetCPUDescriptorHandleForHeapStart();
    }
    commands.OMSetRenderTargets(1, &rtv, FALSE, depth ? &dsv : nullptr);
    commands.SetGraphicsRootSignature(pipeline->root.get());
    commands.SetPipelineState(pipeline->pipeline.get());
    if (inputs.table_count) {
        commands.SetDescriptorHeaps(inputs.heaps[1] ? 2 : 1, inputs.heaps);
        for (UINT table = 0; table < inputs.table_count; ++table)
            commands.SetGraphicsRootDescriptorTable(table + 1, inputs.table[table]);
    }
    commands.RSSetViewports(1, &viewport);
    commands.RSSetScissorRects(1, &scissor);
    commands.IASetPrimitiveTopology(effective.triangle_strip ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP
                                                            : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    // The SPIRV-Cross vertex info supplies the original NVN start indices.
    uint32_t const indices[2] = {effective.first, effective.base_instance};
    commands.SetGraphicsRoot32BitConstants(0, 2, indices, 0);
    if (std::any_of(key.elements.begin(), key.elements.end(), [](auto const& element) { return element.format != 0; }))
        commands.IASetVertexBuffers(0, UWP_D3D12_VERTEX_SLOTS, views);
    if (effective.indices) {
        commands.IASetIndexBuffer(&indicesView);
        commands.DrawIndexedInstanced(effective.count, effective.instances, 0, 0, 0);
    } else {
        commands.DrawInstanced(effective.count, effective.instances, 0, 0);
    }
    for (auto const& sample : inputs.sampled)
        transition(commands, *sample->image, sampled_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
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

void uwp_d3d12_register_texture(uint32_t id, UwpD3D12Target texture, const void* storage, UwpTextureReader reader) {
    std::lock_guard lock{replay_lock};
    if (!replay || id >= (1u << 20)) return;
    if (valid_target(texture)) replay->textures[id] = {texture, storage, reader};
    else replay->textures.erase(id);
}

void uwp_d3d12_register_sampler(uint32_t id, const UwpD3D12Sampler* sampler) {
    std::lock_guard lock{replay_lock};
    if (!replay || id >= (1u << 12)) return;
    constexpr D3D12_TEXTURE_ADDRESS_MODE modes[] = {D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_MIRROR, D3D12_TEXTURE_ADDRESS_MODE_BORDER,
        D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE};
    if (!sampler || std::any_of(sampler->address, sampler->address + 3, [](auto mode) { return mode > UWP_TEX_MIRROR_ONCE; })
        || !std::isfinite(sampler->lod_min) || !std::isfinite(sampler->lod_max) || !std::isfinite(sampler->lod_bias)
        || sampler->lod_max < sampler->lod_min
        || !std::all_of(sampler->border, sampler->border + 4, [](float value) { return std::isfinite(value); })) {
        replay->samplers.erase(id);
        return;
    }
    D3D12_SAMPLER_DESC desc{};
    const auto filter = [](uint8_t linear) { return linear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT; };
    desc.Filter = sampler->anisotropy > 1 ? D3D12_FILTER_ANISOTROPIC
        : D3D12_ENCODE_BASIC_FILTER(filter(sampler->linear_min), filter(sampler->linear_mag),
                                   filter(sampler->linear_mip), D3D12_FILTER_REDUCTION_TYPE_STANDARD);
    desc.AddressU = modes[sampler->address[0]];
    desc.AddressV = modes[sampler->address[1]];
    desc.AddressW = modes[sampler->address[2]];
    desc.MipLODBias = std::clamp(sampler->lod_bias, -16.0f, 15.99f);
    desc.MaxAnisotropy = std::clamp<UINT>(sampler->anisotropy, 1, 16);
    desc.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    std::copy(sampler->border, sampler->border + 4, desc.BorderColor);
    desc.MinLOD = sampler->lod_min;
    desc.MaxLOD = sampler->lod_max;
    replay->samplers[id] = desc;
}

void uwp_d3d12_release_texture(uint64_t serial) {
    std::lock_guard lock{replay_lock};
    if (replay) {
        replay->targets.erase(serial);
        replay->depths.erase(serial);
    }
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
