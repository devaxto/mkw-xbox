// UWP MKW host: platform/guest smokes, Game commit budget, then D3D12 present loop.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Core.h>

#include "d3d12_pipeline.h"
#if defined(MKW_UWP_RUNTIME)
#include "uwp_fb.h"
#endif

using namespace winrt;
using namespace Windows::ApplicationModel::Core;
using namespace Windows::UI::Core;

namespace {
constexpr size_t kChunk = 64ull << 20;
constexpr UINT BufferCount = 2;
constexpr UINT Width = 1280, Height = 720;
constexpr DXGI_FORMAT Format = DXGI_FORMAT_R8G8B8A8_UNORM;
using FrameTimes = std::array<double, 60>;

extern "C" int uwp_plat_smoke(char *out, size_t cap);
extern "C" int uwp_guest_layout_smoke(char *out, size_t cap);
extern "C" int uwp_sync_smoke(char *out, size_t cap);
extern "C" int uwp_fs_smoke(char const *local_dir, char *out, size_t cap);
extern "C" int uwp_dump_smoke(char const *local_dir, char *out, size_t cap);
extern "C" int uwp_boot_exefs(char const *local_dir, char *out, size_t cap);
extern "C" void uwp_boot_exefs_release(void);
#if defined(MKW_UWP_RUNTIME)
extern "C" int uwp_rt_run(char const *exefs, char const *romfs, char const *profile);
extern "C" char const *uwp_rt_last_report(void);
static std::atomic<int> g_rt_alive{0};
static std::atomic<uint64_t> g_guest_presents{0};
static std::thread g_rt_thread;
#endif

#if defined(MKW_UWP_RUNTIME)
extern "C" void uwp_on_guest_present(uint64_t frame) {
    g_guest_presents.store(frame, std::memory_order_relaxed);
}
#endif

void write_report(std::string const& text, DWORD disposition) {
    try {
        auto const folder = Windows::Storage::ApplicationData::Current().LocalFolder().Path();
        auto const path = folder + L"\\host-report.txt";
        DWORD const access = disposition == CREATE_ALWAYS ? GENERIC_WRITE : FILE_APPEND_DATA;
        handle file{CreateFile2(path.c_str(), access, FILE_SHARE_READ, disposition, nullptr)};
        if (file.get() == INVALID_HANDLE_VALUE) {
            file.detach();
            return;
        }
        DWORD written = 0;
        WriteFile(file.get(), text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    } catch (...) {
    }
}

bool write_boot() {
    char smoke[512]{};
    char guest[768]{};
    char sync[256]{};
    char fs[128]{};
    char dump[2048]{};
    char boot[4096]{};
    auto const folder = Windows::Storage::ApplicationData::Current().LocalFolder().Path();
    std::string localDir = to_string(folder);
    int const smokeOk = uwp_plat_smoke(smoke, sizeof smoke);
    int const guestOk = uwp_guest_layout_smoke(guest, sizeof guest);
    int const syncOk = uwp_sync_smoke(sync, sizeof sync);
    int const fsOk = uwp_fs_smoke(localDir.c_str(), fs, sizeof fs);
    int const dumpOk = uwp_dump_smoke(localDir.c_str(), dump, sizeof dump);
    // Prefer loose ExeFS (decompressed); fall back to raw entries inside the .nup.
    int const bootOk = uwp_boot_exefs(localDir.c_str(), boot, sizeof boot);
    std::ostringstream report;
    report << "host=xbox-mkw-bringup\n"
           << "phase=boot\n"
           << "mkw_uwp_native=1\n"
           << "dump_pc_nup=E:/mariokartiteworld/Mario Kart World + Update 1.8.0/Mario Kart World + Update 1.8.0.nup\n"
           << "app_memory_limit_bytes=" << Windows::System::MemoryManager::AppMemoryUsageLimit() << '\n'
           << "app_memory_usage_bytes=" << Windows::System::MemoryManager::AppMemoryUsage() << '\n'
           << smoke << guest << sync << fs << dump << boot;
    if (!smokeOk) report << "uwp_plat_smoke_ok=0\n";
    if (!guestOk) report << "guest_layout_smoke_ok=0\n";
    if (!syncOk) report << "uwp_sync_smoke_ok=0\n";
    if (!fsOk) report << "uwp_fs_smoke_ok=0\n";
    if (!dumpOk) report << "dump_nup_ok=0\n";
    if (!bootOk) report << "boot_exefs_ok=0\n";
    write_report(report.str(), CREATE_ALWAYS);
#if defined(MKW_UWP_RUNTIME)
    if (bootOk) {
        // Smoke map occupies desktop guest VA; free it so the real loader can reserve it.
        uwp_boot_exefs_release();
        write_report("boot_exefs_released=1\n", OPEN_ALWAYS);
        char const *exefs = "D:\\DevelopmentFiles\\mkw\\exefs";
        char const *romfs = "D:\\DevelopmentFiles\\mkw\\mkw.nup";
        std::string profile = localDir + "\\profile";
        write_report("phase=runtime\nmkw_gpu=null\nrt_thread=starting\n", OPEN_ALWAYS);
        g_rt_alive = 1;
        g_rt_thread = std::thread([exefs, romfs, profile]() {
            write_report("rt_thread=running\n", OPEN_ALWAYS);
            uwp_rt_run(exefs, romfs, profile.c_str());
            if (char const *rt = uwp_rt_last_report()) write_report(rt, OPEN_ALWAYS);
            write_report("rt_thread=exited\n", OPEN_ALWAYS);
            g_rt_alive = 0;
        });
        g_rt_thread.detach();
    }
#endif
    return bootOk != 0;
}

void write_commit_budget(CoreDispatcher const& dispatcher) {
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    size_t const gran = info.dwAllocationGranularity ? info.dwAllocationGranularity : 65536;
    size_t const chunk = (kChunk + gran - 1) / gran * gran;

    std::vector<void*> blocks;
    size_t committed = 0;
    DWORD fail = 0;
    for (;;) {
        dispatcher.ProcessEvents(CoreProcessEventsOption::ProcessAllIfPresent);
        uint64_t const before = Windows::System::MemoryManager::AppMemoryUsage();
        uint64_t const limit = Windows::System::MemoryManager::AppMemoryUsageLimit();
        if (before + chunk > limit) break;
        void* block = VirtualAllocFromApp(nullptr, chunk, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!block) {
            fail = GetLastError();
            break;
        }
        auto* bytes = static_cast<volatile unsigned char*>(block);
        for (size_t off = 0; off < chunk; off += 4096) {
            bytes[off] = 1;
            if ((off & ((1u << 20) - 1)) == 0) {
                dispatcher.ProcessEvents(CoreProcessEventsOption::ProcessAllIfPresent);
            }
        }
        blocks.push_back(block);
        committed += chunk;
    }

    std::ostringstream report;
    report << "phase=memory_commit\n"
           << "commit_chunk_bytes=" << chunk << '\n'
           << "commit_blocks=" << blocks.size() << '\n'
           << "commit_total_bytes=" << committed << '\n'
           << "commit_fail_win32=" << fail << '\n'
           << "app_memory_usage_after_bytes=" << Windows::System::MemoryManager::AppMemoryUsage() << '\n';
    for (void* block : blocks) VirtualFree(block, 0, MEM_RELEASE);
    dispatcher.ProcessEvents(CoreProcessEventsOption::ProcessAllIfPresent);
    report << "freed=1\n"
           << "app_memory_usage_freed_bytes=" << Windows::System::MemoryManager::AppMemoryUsage() << '\n';
    write_report(report.str(), OPEN_ALWAYS);
}

struct Frame {
    com_ptr<ID3D12Resource> buffer;
    com_ptr<ID3D12CommandAllocator> allocator;
    com_ptr<ID3D12GraphicsCommandList> commands;
    UINT64 submitted = 0;
};

struct Renderer {
    char const* stage = "init";
    com_ptr<ID3D12Device> device;
    com_ptr<ID3D12CommandQueue> queue;
    com_ptr<IDXGISwapChain3> swap;
    com_ptr<ID3D12DescriptorHeap> heap;
    com_ptr<ID3D12RootSignature> root;
    com_ptr<ID3D12PipelineState> pipeline;
#if defined(MKW_UWP_RUNTIME)
    com_ptr<ID3D12RootSignature> blitRoot;
    com_ptr<ID3D12PipelineState> blitPipeline;
    com_ptr<ID3D12DescriptorHeap> srvHeap;
    com_ptr<ID3D12Resource> guestTex;
    com_ptr<ID3D12Resource> guestUpload;
    uint64_t guestFbSeq = 0;
    bool guestFbReady = false;
#endif
    com_ptr<ID3D12Fence> fence;
    handle ready{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    UINT descriptorSize = 0;
    UINT64 fenceValue = 0;
    Frame frames[BufferCount]{};

    D3D12_CPU_DESCRIPTOR_HANDLE target(UINT index) const {
        auto handle = heap->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<SIZE_T>(index) * descriptorSize;
        return handle;
    }

    void open(CoreWindow const& window) {
        stage = "D3D12CreateDevice";
        check_hresult(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.put())));
        D3D12_COMMAND_QUEUE_DESC queueDesc{};
        queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        stage = "CreateCommandQueue";
        check_hresult(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.put())));

        stage = "CreateDXGIFactory2";
        com_ptr<IDXGIFactory4> factory;
        check_hresult(CreateDXGIFactory2(0, IID_PPV_ARGS(factory.put())));

        DXGI_SWAP_CHAIN_DESC1 swapDesc{};
        swapDesc.Width = Width;
        swapDesc.Height = Height;
        swapDesc.Format = Format;
        swapDesc.SampleDesc.Count = 1;
        swapDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        swapDesc.BufferCount = BufferCount;
        swapDesc.Scaling = DXGI_SCALING_STRETCH;
        swapDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        swapDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        com_ptr<IDXGISwapChain1> firstSwap;
        stage = "CreateSwapChainForCoreWindow";
        auto windowIdentity = window.as<::IUnknown>();
        check_hresult(factory->CreateSwapChainForCoreWindow(
            queue.get(), windowIdentity.get(), &swapDesc, nullptr, firstSwap.put()));
        swap = firstSwap.as<IDXGISwapChain3>();

        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.NumDescriptors = BufferCount;
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        check_hresult(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(heap.put())));
        descriptorSize = device->GetDescriptorHandleIncrementSize(heapDesc.Type);
        stage = "Create DXIL graphics pipeline";
        check_hresult(create_triangle_pipeline(*device, Format, root, pipeline));
#if defined(MKW_UWP_RUNTIME)
        // Soft-present resources are created lazily on the first published guest frame so the
        // splash triangle path stays identical to 0.4.13 until then.
#endif

        for (UINT index = 0; index < BufferCount; ++index) {
            auto& frame = frames[index];
            check_hresult(swap->GetBuffer(index, IID_PPV_ARGS(frame.buffer.put())));
            device->CreateRenderTargetView(frame.buffer.get(), nullptr, target(index));
            check_hresult(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(frame.allocator.put())));
            check_hresult(device->CreateCommandList(
                0, D3D12_COMMAND_LIST_TYPE_DIRECT, frame.allocator.get(), pipeline.get(), IID_PPV_ARGS(frame.commands.put())));
            check_hresult(frame.commands->Close());
        }
        stage = "CreateFence";
        check_hresult(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.put())));
    }

    void wait_for_gpu(UINT64 submitted) {
        UINT64 const completed = fence->GetCompletedValue();
        if (completed == UINT64_MAX) throw_hresult(DXGI_ERROR_DEVICE_REMOVED);
        if (completed >= submitted) return;
        check_hresult(fence->SetEventOnCompletion(submitted, ready.get()));
        DWORD const status = WaitForSingleObjectEx(ready.get(), 5000, FALSE);
        if (status == WAIT_FAILED) throw_last_error();
        if (status != WAIT_OBJECT_0) throw_hresult(HRESULT_FROM_WIN32(ERROR_TIMEOUT));
    }

#if defined(MKW_UWP_RUNTIME)
    void ensure_blit_resources() {
        if (guestTex) return;
        stage = "Create soft-present blit pipeline";
        check_hresult(create_blit_pipeline(*device, Format, blitRoot, blitPipeline));
        D3D12_DESCRIPTOR_HEAP_DESC srvDesc{};
        srvDesc.NumDescriptors = 1;
        srvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        srvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        check_hresult(device->CreateDescriptorHeap(&srvDesc, IID_PPV_ARGS(srvHeap.put())));

        D3D12_HEAP_PROPERTIES defaultHeap{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC texDesc{};
        texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        texDesc.Width = UWP_FB_W;
        texDesc.Height = UWP_FB_H;
        texDesc.DepthOrArraySize = 1;
        texDesc.MipLevels = 1;
        texDesc.Format = Format;
        texDesc.SampleDesc.Count = 1;
        texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        check_hresult(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(guestTex.put())));

        UINT64 uploadBytes = 0;
        device->GetCopyableFootprints(&texDesc, 0, 1, 0, nullptr, nullptr, nullptr, &uploadBytes);
        D3D12_HEAP_PROPERTIES uploadHeap{D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC uploadDesc{};
        uploadDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        uploadDesc.Width = uploadBytes;
        uploadDesc.Height = 1;
        uploadDesc.DepthOrArraySize = 1;
        uploadDesc.MipLevels = 1;
        uploadDesc.SampleDesc.Count = 1;
        uploadDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        check_hresult(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &uploadDesc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(guestUpload.put())));

        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = Format;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(guestTex.get(), &view, srvHeap->GetCPUDescriptorHandleForHeapStart());
        write_report("soft_present=ready\n", OPEN_ALWAYS);
    }

    bool upload_guest_fb(ID3D12GraphicsCommandList* commands) {
        // Static: a 3.6 MiB stack temporary overflowed and hung Present on Xbox.
        static uint8_t pixels[UWP_FB_W * UWP_FB_H * 4];
        uint64_t seq = guestFbSeq;
        if (!uwp_fb_take(pixels, UWP_FB_W * 4, &seq)) return guestFbReady;
        ensure_blit_resources();
        // Upload buffer is shared across frames — idle the GPU before rewriting it.
        wait_for_gpu(fenceValue);
        guestFbSeq = seq;

        D3D12_RESOURCE_DESC texDesc = guestTex->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT numRows = 0;
        UINT64 rowBytes = 0, total = 0;
        device->GetCopyableFootprints(&texDesc, 0, 1, 0, &footprint, &numRows, &rowBytes, &total);
        void* mapped = nullptr;
        check_hresult(guestUpload->Map(0, nullptr, &mapped));
        auto* dst = static_cast<uint8_t*>(mapped);
        for (UINT y = 0; y < numRows; y++) {
            memcpy(dst + footprint.Offset + (size_t)y * footprint.Footprint.RowPitch,
                pixels + (size_t)y * UWP_FB_W * 4, UWP_FB_W * 4);
        }
        guestUpload->Unmap(0, nullptr);

        D3D12_RESOURCE_BARRIER toCopy{};
        toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy.Transition = {guestTex.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            guestFbReady ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_COPY_DEST};
        if (guestFbReady) commands->ResourceBarrier(1, &toCopy);

        D3D12_TEXTURE_COPY_LOCATION dstLoc{};
        dstLoc.pResource = guestTex.get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dstLoc.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION srcLoc{};
        srcLoc.pResource = guestUpload.get();
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        srcLoc.PlacedFootprint = footprint;
        commands->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

        D3D12_RESOURCE_BARRIER toSrv = toCopy;
        toSrv.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        toSrv.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        commands->ResourceBarrier(1, &toSrv);
        guestFbReady = true;
        return true;
    }
#endif

    void present() {
        UINT const index = swap->GetCurrentBackBufferIndex();
        auto& frame = frames[index];
        wait_for_gpu(frame.submitted);
        stage = "Reset / record frame";
        auto* commands = frame.commands.get();
        check_hresult(frame.allocator->Reset());
        check_hresult(commands->Reset(frame.allocator.get(), pipeline.get()));

#if defined(MKW_UWP_RUNTIME)
        bool const have_fb = upload_guest_fb(commands);
#endif

        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {frame.buffer.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET};
        commands->ResourceBarrier(1, &barrier);
#if defined(MKW_UWP_RUNTIME)
        uint64_t const guest_n = g_guest_presents.load(std::memory_order_relaxed);
        float clear[4];
        if (have_fb) {
            clear[0] = clear[1] = clear[2] = 0.f;
            clear[3] = 1.f;
        } else if (guest_n == 0) {
            clear[0] = 0.02f;
            clear[1] = 0.35f;
            clear[2] = 0.12f;
            clear[3] = 1.0f;
        } else {
            unsigned band = static_cast<unsigned>((guest_n / 60u) % 6u);
            float const hues[6][3] = {
                {0.85f, 0.12f, 0.18f}, {0.90f, 0.45f, 0.08f}, {0.15f, 0.55f, 0.20f},
                {0.08f, 0.35f, 0.85f}, {0.35f, 0.15f, 0.75f}, {0.70f, 0.15f, 0.55f},
            };
            clear[0] = hues[band][0];
            clear[1] = hues[band][1];
            clear[2] = hues[band][2];
            clear[3] = 1.0f;
        }
#else
        float const clear[] = {0.02f, 0.35f, 0.12f, 1.0f};
#endif
        auto const rtv = target(index);
        commands->ClearRenderTargetView(rtv, clear, 0, nullptr);
        commands->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        D3D12_VIEWPORT const viewport{0.0f, 0.0f, static_cast<float>(Width), static_cast<float>(Height), 0.0f, 1.0f};
        D3D12_RECT const scissors{0, 0, Width, Height};
        commands->RSSetViewports(1, &viewport);
        commands->RSSetScissorRects(1, &scissors);
#if defined(MKW_UWP_RUNTIME)
        if (have_fb) {
            commands->SetPipelineState(blitPipeline.get());
            commands->SetGraphicsRootSignature(blitRoot.get());
            ID3D12DescriptorHeap* heaps[] = {srvHeap.get()};
            commands->SetDescriptorHeaps(1, heaps);
            commands->SetGraphicsRootDescriptorTable(0, srvHeap->GetGPUDescriptorHandleForHeapStart());
            commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            commands->DrawInstanced(3, 1, 0, 0);
        } else if (guest_n == 0)
#endif
        {
            commands->SetPipelineState(pipeline.get());
            commands->SetGraphicsRootSignature(root.get());
            commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            commands->DrawInstanced(3, 1, 0, 0);
        }

        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        commands->ResourceBarrier(1, &barrier);
        check_hresult(commands->Close());

        ID3D12CommandList* submitted[] = {commands};
        queue->ExecuteCommandLists(1, submitted);
        HRESULT const result = swap->Present(1, 0);
        check_hresult(queue->Signal(fence.get(), ++fenceValue));
        frame.submitted = fenceValue;
        stage = "Present";
        check_hresult(result);
    }

    void drain() { wait_for_gpu(fenceValue); }
};

struct App : implements<App, IFrameworkViewSource, IFrameworkView> {
    CoreWindow window{nullptr};
    CoreWindow::Closed_revoker closedEvent;
    CoreWindow::VisibilityChanged_revoker visibilityEvent;
    std::unique_ptr<Renderer> renderer;
    bool closed = false;
    bool visible = true;
    bool booted = false;
    bool presented = false;
    bool exefsMapped = false;
    FrameTimes frameTimes{};
    std::size_t sampleCount = 0;

    IFrameworkView CreateView() { return *this; }
    void Initialize(CoreApplicationView const&) {}
    void Load(hstring const&) {}
    void Uninitialize() { renderer.reset(); }

    void SetWindow(CoreWindow const& value) {
        window = value;
        closedEvent = window.Closed(auto_revoke, [this](auto&&, auto&&) { closed = true; });
        visibilityEvent =
            window.VisibilityChanged(auto_revoke, [this](auto&&, VisibilityChangedEventArgs const& args) {
                visible = args.Visible();
            });
        window.Activate();
        visible = window.Visible();
    }

    void Run() {
        auto const dispatcher = window.Dispatcher();
        try {
            while (!closed) {
                dispatcher.ProcessEvents(visible ? CoreProcessEventsOption::ProcessAllIfPresent
                                                 : CoreProcessEventsOption::ProcessOneAndAllPending);
                if (!visible || closed) continue;

                if (!booted) {
                    booted = true;
                    exefsMapped = write_boot();
                    // Keep the Game 5 GiB headroom for guest modules — skip the old commit stress once ExeFS is mapped.
                    if (!exefsMapped) write_commit_budget(dispatcher);
                    else write_report("phase=memory_commit\ncommit_skipped=exefs_mapped\n", OPEN_ALWAYS);
                }

                if (!renderer) {
                    renderer = std::make_unique<Renderer>();
                    renderer->open(window);
                    write_report("dxil_pipeline=ok\n", OPEN_ALWAYS);
                }

                auto const start = std::chrono::steady_clock::now();
                renderer->present();
#if defined(MKW_UWP_RUNTIME)
                {
                    static uint64_t lastGuest;
                    uint64_t guest = g_guest_presents.load(std::memory_order_relaxed);
                    if (guest != lastGuest && (guest < 8 || (guest % 300) == 0)) {
                        lastGuest = guest;
                        std::ostringstream line;
                        line << "guest_presents=" << guest << '\n';
                        write_report(line.str(), OPEN_ALWAYS);
                    }
                }
#endif
                if (!presented) {
                    presented = true;
                    write_report("first_present=ok\n", OPEN_ALWAYS);
                    continue;
                }
                if (sampleCount < frameTimes.size()) {
                    frameTimes[sampleCount++] =
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                    if (sampleCount == frameTimes.size()) {
                        double sum = 0;
                        double maxMs = 0;
                        for (double ms : frameTimes) {
                            sum += ms;
                            if (ms > maxMs) maxMs = ms;
                        }
                        std::ostringstream report;
                        report << "present_sample_count=" << frameTimes.size() << '\n'
                               << "present_mean_ms=" << (sum / frameTimes.size()) << '\n'
                               << "present_max_ms=" << maxMs << '\n';
#if defined(MKW_UWP_RUNTIME)
                        report << "rt_alive=" << g_rt_alive.load() << '\n'
                               << "guest_presents=" << g_guest_presents.load() << '\n';
                        if (char const *rt = uwp_rt_last_report()) report << rt;
#endif
                        write_report(report.str(), OPEN_ALWAYS);
                    }
                }
            }
            if (renderer) renderer->drain();
        } catch (hresult_error const& error) {
            char const* stage = renderer ? renderer->stage : "Process window events";
            std::ostringstream failure;
            failure << "failed_stage=" << stage << '\n'
                    << "hresult=0x" << std::hex << static_cast<uint32_t>(error.code().value) << '\n';
            write_report(failure.str(), OPEN_ALWAYS);
        }
    }
};
}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    winrt::init_apartment();
    CoreApplication::Run(winrt::make<App>());
    return 0;
}
