// UWP MKW host: D3D12 present loop and platform/guest smokes.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Core.h>

#include "../../runtime/input/input.h"
#include "../../runtime/input/uwp_input.h"
#include "d3d12_pipeline.h"
#if defined(MKW_UWP_RUNTIME)
#include "d3d12_replay.h"
#endif

using namespace winrt;
using namespace Windows::ApplicationModel::Core;
using namespace Windows::UI::Core;

namespace {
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
extern "C" int uwp_rt_run(char const *exefs, char const *romfs, char const *profile, char const *gpu);
extern "C" char const *uwp_rt_last_report(void);
constexpr wchar_t ShaderDirectory[] = L"D:\\DevelopmentFiles\\mkw\\dxil";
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
    static std::mutex report_mutex;
    std::lock_guard lock{report_mutex};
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

void write_boot(bool d3d12) {
#if !defined(MKW_UWP_RUNTIME)
    (void)d3d12;
#endif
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
    report << "phase=boot\n"
           << "app_memory_limit_bytes=" << Windows::System::MemoryManager::AppMemoryUsageLimit() << '\n'
           << "app_memory_usage_bytes=" << Windows::System::MemoryManager::AppMemoryUsage() << '\n'
           << smoke << guest << sync << fs << dump << boot;
    if (!smokeOk) report << "uwp_plat_smoke_ok=0\n";
    if (!guestOk) report << "guest_layout_smoke_ok=0\n";
    if (!syncOk) report << "uwp_sync_smoke_ok=0\n";
    if (!fsOk) report << "uwp_fs_smoke_ok=0\n";
    if (!dumpOk) report << "dump_nup_ok=0\n";
    if (!bootOk) report << "boot_exefs_ok=0\n";
    write_report(report.str(), OPEN_ALWAYS);
    if (bootOk) {
        // The smoke map is only needed for the diagnostic.
        uwp_boot_exefs_release();
        write_report("boot_exefs_released=1\n", OPEN_ALWAYS);
#if defined(MKW_UWP_RUNTIME)
        char const *exefs = "D:\\DevelopmentFiles\\mkw\\exefs";
        char const *romfs = "D:\\DevelopmentFiles\\mkw\\mkw.nup";
        char const *gpu = d3d12 ? "d3d12" : "null";
        std::string profile = localDir + "\\profile";
        write_report(std::string("phase=runtime\nmkw_gpu=") + gpu + "\nrt_thread=starting\n", OPEN_ALWAYS);
        g_rt_alive = 1;
        g_rt_thread = std::thread([exefs, romfs, profile, gpu]() {
            write_report("rt_thread=running\n", OPEN_ALWAYS);
            uwp_rt_run(exefs, romfs, profile.c_str(), gpu);
            if (char const *rt = uwp_rt_last_report()) write_report(rt, OPEN_ALWAYS);
            write_report("rt_thread=exited\n", OPEN_ALWAYS);
            g_rt_alive = 0;
        });
        g_rt_thread.detach();
#endif
    }
}

struct Frame {
    com_ptr<ID3D12Resource> buffer;
    com_ptr<ID3D12CommandAllocator> allocator;
    com_ptr<ID3D12GraphicsCommandList> commands;
    com_ptr<ID3D12Resource> guestTexture;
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
    com_ptr<ID3D12DescriptorHeap> guestViews;
    com_ptr<ID3D12RootSignature> blitRoot;
    com_ptr<ID3D12PipelineState> blitPipeline;
    UINT guestViewSize = 0;
#endif
    com_ptr<ID3D12Fence> fence;
    handle ready{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    UINT descriptorSize = 0;
    UINT64 fenceValue = 0;
    Frame frames[BufferCount]{};
    bool d3d12Replay = false;

    ~Renderer() {
#if defined(MKW_UWP_RUNTIME)
        if (d3d12Replay) detach_d3d12_replay();
#endif
    }

#if defined(MKW_UWP_RUNTIME)
    void open_guest_replay() {
        std::wstring reportPath = std::wstring(ShaderDirectory) + L"\\dxil-report.json";
        HANDLE file = CreateFile2(reportPath.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ, OPEN_EXISTING, nullptr);
        if (file == INVALID_HANDLE_VALUE) return;
        CloseHandle(file);
        stage = "Create D3D12 guest replay";
        check_hresult(create_blit_pipeline(*device, Format, blitRoot, blitPipeline));
        const D3D12_DESCRIPTOR_HEAP_DESC views{
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, BufferCount, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0
        };
        check_hresult(device->CreateDescriptorHeap(&views, IID_PPV_ARGS(guestViews.put())));
        guestViewSize = device->GetDescriptorHandleIncrementSize(views.Type);
        check_hresult(attach_d3d12_replay(*device, *queue, ShaderDirectory));
        d3d12Replay = true;
    }

    void record_guest_frame(Frame& frame, UINT index, ID3D12GraphicsCommandList& commands) {
        if (!d3d12Replay) return;
        auto source = latest_d3d12_frame();
        if (!source.texture) return;
        frame.guestTexture = std::move(source.texture);
        auto cpu = guestViews->GetCPUDescriptorHandleForHeapStart();
        auto gpu = guestViews->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += static_cast<SIZE_T>(index) * guestViewSize;
        gpu.ptr += static_cast<UINT64>(index) * guestViewSize;
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = source.format;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(frame.guestTexture.get(), &view, cpu);
        ID3D12DescriptorHeap* heaps[] = {guestViews.get()};
        commands.SetDescriptorHeaps(1, heaps);
        commands.SetPipelineState(blitPipeline.get());
        commands.SetGraphicsRootSignature(blitRoot.get());
        commands.SetGraphicsRootDescriptorTable(0, gpu);
        commands.SetGraphicsRoot32BitConstants(1, 4, source.uv, 0);
        commands.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        commands.DrawInstanced(3, 1, 0, 0);
    }
#endif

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
#if defined(MKW_UWP_RUNTIME)
        open_guest_replay();
#endif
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

    void present(bool padA) {
        UINT const index = swap->GetCurrentBackBufferIndex();
        auto& frame = frames[index];
        stage = "Wait for back buffer";
        wait_for_gpu(frame.submitted);
        frame.guestTexture = nullptr;
        stage = "Reset / record frame";
        auto* commands = frame.commands.get();
        check_hresult(frame.allocator->Reset());
        check_hresult(commands->Reset(frame.allocator.get(), pipeline.get()));

        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {frame.buffer.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET};
        commands->ResourceBarrier(1, &barrier);
#if defined(MKW_UWP_RUNTIME)
        (void)padA;
        float const clear[4] = {0, 0, 0, 1};
#else
        float const clear[4] = {0.02f, padA ? 0.62f : 0.35f, 0.12f, 1.0f};
#endif
        auto const rtv = target(index);
        commands->ClearRenderTargetView(rtv, clear, 0, nullptr);
        commands->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        D3D12_VIEWPORT const viewport{0.0f, 0.0f, static_cast<float>(Width), static_cast<float>(Height), 0.0f, 1.0f};
        D3D12_RECT const scissors{0, 0, Width, Height};
        commands->RSSetViewports(1, &viewport);
        commands->RSSetScissorRects(1, &scissors);
#if defined(MKW_UWP_RUNTIME)
        record_guest_frame(frame, index, *commands);
#else
        commands->SetGraphicsRootSignature(root.get());
        commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        commands->DrawInstanced(3, 1, 0, 0);
#endif

        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        commands->ResourceBarrier(1, &barrier);
        check_hresult(commands->Close());

        ID3D12CommandList* submitted[] = {commands};
        queue->ExecuteCommandLists(1, submitted);
        HRESULT const result = swap->Present(1, 0);
        stage = "Signal GPU fence";
        check_hresult(queue->Signal(fence.get(), ++fenceValue));
        frame.submitted = fenceValue;
        stage = "Present";
        check_hresult(result);
    }

    void drain() { wait_for_gpu(fenceValue); }

    void pause() {
        ULONGLONG const deadline = GetTickCount64() + 100;
        // Avoid leaving a pending event registration when the suspend deadline expires.
        UINT64 completed = fence->GetCompletedValue();
        while (completed < fenceValue && GetTickCount64() < deadline) {
            Sleep(1);
            completed = fence->GetCompletedValue();
        }
        if (completed == UINT64_MAX) write_report("suspend_gpu=device_removed\n", OPEN_ALWAYS);
        else if (completed < fenceValue) write_report("suspend_gpu=busy\n", OPEN_ALWAYS);
        else write_report("suspend_gpu=idle\n", OPEN_ALWAYS);
    }
};

struct App : implements<App, IFrameworkViewSource, IFrameworkView> {
    CoreWindow window{nullptr};
    CoreWindow::Closed_revoker closedEvent;
    CoreWindow::VisibilityChanged_revoker visibilityEvent;
    CoreWindow::Activated_revoker activationEvent;
    CoreApplication::Suspending_revoker suspendingEvent;
    CoreApplication::Resuming_revoker resumingEvent;
    std::unique_ptr<Renderer> renderer;
    bool closed = false;
    bool visible = true;
    bool focused = true;
    bool suspended = false;
    bool checkDeviceOnResume = false;
    bool recoveredDevice = false;
    bool presented = false;
    FrameTimes frameTimes{};
    std::size_t sampleCount = 0;

    IFrameworkView CreateView() { return *this; }
    void Initialize(CoreApplicationView const&) {}
    void Load(hstring const&) {}
    void Uninitialize() {
        resumingEvent.revoke();
        suspendingEvent.revoke();
        uwp_pad_set_active(0);
        renderer.reset();
    }

    void update_input_focus() { uwp_pad_set_active(visible && focused && !closed && !suspended); }

    void on_suspending() {
        suspended = true;
        update_input_focus();
        write_report("lifecycle=suspending\n", OPEN_ALWAYS);
        if (renderer && renderer->fence) renderer->pause();
    }

    void on_resuming() {
        suspended = false;
        checkDeviceOnResume = true;
        recoveredDevice = false;
        update_input_focus();
        write_report("lifecycle=resuming\n", OPEN_ALWAYS);
    }

    void SetWindow(CoreWindow const& value) {
        window = value;
        closedEvent = window.Closed(auto_revoke, [this](auto&&, auto&&) {
            closed = true;
            update_input_focus();
        });
        visibilityEvent =
            window.VisibilityChanged(auto_revoke, [this](auto&&, VisibilityChangedEventArgs const& args) {
                visible = args.Visible();
                update_input_focus();
            });
        activationEvent =
            window.Activated(auto_revoke, [this](auto&&, WindowActivatedEventArgs const& args) {
                focused = args.WindowActivationState() != CoreWindowActivationState::Deactivated;
                update_input_focus();
            });
        auto const dispatcher = window.Dispatcher();
        auto const weak = get_weak();
        suspendingEvent = CoreApplication::Suspending(auto_revoke,
            [dispatcher, weak](auto const&, Windows::ApplicationModel::SuspendingEventArgs const& args) {
                if (dispatcher.HasThreadAccess()) {
                    if (auto self = weak.get()) self->on_suspending();
                    return;
                }
                auto const deferral = args.SuspendingOperation().GetDeferral();
                try {
                    dispatcher.RunAsync(CoreDispatcherPriority::High, [weak, deferral] {
                        if (auto self = weak.get()) self->on_suspending();
                        deferral.Complete();
                    });
                } catch (hresult_error const&) {
                    deferral.Complete();
                }
            });
        resumingEvent = CoreApplication::Resuming(auto_revoke, [dispatcher, weak](auto const&, auto const&) {
            if (dispatcher.HasThreadAccess()) {
                if (auto self = weak.get()) self->on_resuming();
                return;
            }
            dispatcher.RunAsync(CoreDispatcherPriority::High, [weak] {
                if (auto self = weak.get()) self->on_resuming();
            });
        });
        window.Activate();
        visible = window.Visible();
        update_input_focus();
    }

#if !defined(MKW_UWP_RUNTIME)
    uint32_t reportedPads = UINT32_MAX;
    uint32_t heldShoulders = 0;

    bool read_probe_pads() {
        uint32_t generation;
        uint32_t const connected = uwp_pad_update(&generation);
        if (connected != reportedPads) {
            reportedPads = connected;
            write_report("gamepad_mask=" + std::to_string(connected) + "\n", OPEN_ALWAYS);
        }
        bool padA = false;
        uint32_t shoulders = 0;
        for (int player = 0; player < INPUT_MAX_PLAYERS; ++player) {
            uint32_t const bit = 1u << player;
            UwpPadReading reading{};
            if (!(connected & bit) || !uwp_pad_read(player, &reading)) continue;
            padA = padA || reading.down[PAD_SOUTH];
            if (!reading.down[PAD_R]) continue;
            shoulders |= bit;
            if (heldShoulders & bit) continue;
            bool const started = uwp_pad_rumble(player, 32768, 32768, 200, 1) != 0;
            write_report("gamepad_" + std::to_string(player + 1) + "_rumble=" + (started ? "ok\n" : "fail\n"),
                         OPEN_ALWAYS);
        }
        heldShoulders = shoulders;
        return padA;
    }
#endif

    bool present_frame(bool padA) {
        try {
            if (checkDeviceOnResume) {
                checkDeviceOnResume = false;
                renderer->stage = "Validate D3D12 device after resume";
                if (FAILED(renderer->device->GetDeviceRemovedReason())) throw_hresult(DXGI_ERROR_DEVICE_REMOVED);
            }
            renderer->present(padA);
            return true;
        } catch (hresult_error const& error) {
            if (recoveredDevice || !recoverable_device_error(error.code().value)) throw;
            recoveredDevice = true;
            write_report("device_recovery=started\n", OPEN_ALWAYS);
            renderer.reset();   // Release the old swap chain before using the same CoreWindow again.
            renderer = std::make_unique<Renderer>();
            renderer->open(window);
            renderer->present(padA);
            write_report("device_recovery=ok\n", OPEN_ALWAYS);
            return false;
        }
    }

    void Run() {
        auto const dispatcher = window.Dispatcher();
        write_report("host=xbox-mkw-bringup\nmkw_uwp_native=1\n", CREATE_ALWAYS);
        try {
            while (!closed) {
                dispatcher.ProcessEvents(visible && !suspended ? CoreProcessEventsOption::ProcessAllIfPresent
                                                               : CoreProcessEventsOption::ProcessOneAndAllPending);
                if (!visible || suspended || closed) continue;

                if (!renderer) {
                    renderer = std::make_unique<Renderer>();
                    renderer->open(window);
                    write_report("dxil_pipeline=ok\n", OPEN_ALWAYS);
                }

                auto const start = std::chrono::steady_clock::now();
                bool padA = false;
#if !defined(MKW_UWP_RUNTIME)
                padA = read_probe_pads();
#endif
                bool const steadyFrame = present_frame(padA);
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
                    // Report D3D12 startup before touching optional game files.
                    write_boot(renderer->d3d12Replay);
                    continue;
                }
                if (steadyFrame && sampleCount < frameTimes.size()) {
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
