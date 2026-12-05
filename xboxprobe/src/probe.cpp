// Present a synthetic frame through the UWP CoreWindow and D3D12.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <memory>
#include <numeric>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Gaming.Input.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.System.Profile.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Popups.h>

#include "d3d12_pipeline.h"

using namespace winrt;
using namespace Windows::ApplicationModel::Core;
using namespace Windows::Gaming::Input;
using namespace Windows::UI::Core;
using namespace Windows::UI::Popups;

namespace {
constexpr UINT BufferCount = 2;
constexpr UINT Width = 1280, Height = 720;
using FrameTimes = std::array<double, 120>;
constexpr DXGI_FORMAT Format = DXGI_FORMAT_R8G8B8A8_UNORM;

void write_report(std::string_view text, DWORD disposition) noexcept {
    try {
        auto const folder = Windows::Storage::ApplicationData::Current().LocalFolder().Path();
        auto const path = folder + L"\\graphics-report.txt";
        DWORD const access = disposition == CREATE_ALWAYS ? GENERIC_WRITE : FILE_APPEND_DATA;
        handle file{CreateFile2(path.c_str(), access, FILE_SHARE_READ, disposition, nullptr)};
        if (file.get() == INVALID_HANDLE_VALUE) {
            file.detach();
            return;
        }
        DWORD written = 0;
        WriteFile(file.get(), text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    } catch (...) {
        // Diagnostic storage is optional. The frame and failure dialog still run.
    }
}

void write_frame_times(FrameTimes times) {
    std::sort(times.begin(), times.end());
    std::ostringstream report;
    report << "present_sample_count=" << times.size() << '\n'
           << "present_mean_ms=" << std::accumulate(times.begin(), times.end(), 0.0) / times.size() << '\n'
           << "present_p95_ms=" << times[(times.size() * 95 + 99) / 100 - 1] << '\n'
           << "present_max_ms=" << times.back() << '\n';
    write_report(report.str(), OPEN_ALWAYS);
}

// Commit as many 64 MiB blocks as the Game package allows (after present timings, so activation is done).
void write_commit_budget() {
    constexpr size_t chunkTarget = 64ull << 20;
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    size_t const gran = info.dwAllocationGranularity ? info.dwAllocationGranularity : 65536;
    size_t const chunk = (chunkTarget + gran - 1) / gran * gran;
    std::vector<void*> blocks;
    size_t committed = 0;
    DWORD fail = 0;
    for (;;) {
        uint64_t const before = Windows::System::MemoryManager::AppMemoryUsage();
        uint64_t const limit = Windows::System::MemoryManager::AppMemoryUsageLimit();
        if (before + chunk > limit) break;
        void* block = VirtualAllocFromApp(nullptr, chunk, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!block) {
            fail = GetLastError();
            break;
        }
        auto* bytes = static_cast<volatile unsigned char*>(block);
        for (size_t off = 0; off < chunk; off += 4096) bytes[off] = 1;
        blocks.push_back(block);
        committed += chunk;
    }
    std::ostringstream report;
    report << "commit_chunk_bytes=" << chunk << '\n'
           << "commit_blocks=" << blocks.size() << '\n'
           << "commit_total_bytes=" << committed << '\n'
           << "commit_fail_win32=" << fail << '\n'
           << "commit_usage_after_bytes=" << Windows::System::MemoryManager::AppMemoryUsage() << '\n';
    for (void* block : blocks) VirtualFree(block, 0, MEM_RELEASE);
    report << "commit_freed=1\n";
    write_report(report.str(), OPEN_ALWAYS);
}

void write_capabilities(ID3D12Device& device, IDXGIFactory4& factory) {
    std::ostringstream report;
    auto const version = Windows::System::Profile::AnalyticsInfo::VersionInfo();
    report << "device_family=" << to_string(version.DeviceFamily()) << '\n'
           << "device_family_version=" << to_string(version.DeviceFamilyVersion()) << '\n';

    D3D_FEATURE_LEVEL const candidates[] = {D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0,
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D12_FEATURE_DATA_FEATURE_LEVELS levels{ARRAYSIZE(candidates), candidates, {}};
    HRESULT const levelsResult = device.CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &levels, sizeof(levels));
    if (SUCCEEDED(levelsResult)) {
        report << "feature_level=0x" << std::hex << levels.MaxSupportedFeatureLevel << std::dec << '\n';
    } else {
        report << "feature_level_hresult=0x" << std::hex << levelsResult << std::dec << '\n';
    }

    // Earlier runtimes return E_INVALIDARG for shader-model values they do not recognize.
    D3D12_FEATURE_DATA_SHADER_MODEL model{};
    HRESULT modelResult = E_INVALIDARG;
    for (unsigned candidate = 0x67; candidate >= 0x60; --candidate) {
        model.HighestShaderModel = static_cast<D3D_SHADER_MODEL>(candidate);
        modelResult = device.CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model));
        if (modelResult != E_INVALIDARG) {
            break;
        }
    }
    if (SUCCEEDED(modelResult)) {
        report << "shader_model=0x" << std::hex << model.HighestShaderModel << std::dec << '\n';
    } else {
        report << "shader_model_hresult=0x" << std::hex << modelResult << std::dec << '\n';
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    HRESULT const optionsResult = device.CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options));
    if (SUCCEEDED(optionsResult)) {
        report << "resource_binding_tier=" << options.ResourceBindingTier << '\n'
               << "tiled_resources_tier=" << options.TiledResourcesTier << '\n';
    } else {
        report << "resource_options_hresult=0x" << std::hex << optionsResult << std::dec << '\n';
    }

    com_ptr<IDXGIAdapter3> adapter;
    HRESULT const adapterResult = factory.EnumAdapterByLuid(device.GetAdapterLuid(), IID_PPV_ARGS(adapter.put()));
    if (SUCCEEDED(adapterResult)) {
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        HRESULT const budgetResult = adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info);
        if (SUCCEEDED(budgetResult)) {
            report << "dxgi_local_budget_bytes=" << info.Budget << '\n'
                   << "dxgi_local_usage_bytes=" << info.CurrentUsage << '\n';
        } else {
            report << "dxgi_local_budget_hresult=0x" << std::hex << budgetResult << std::dec << '\n';
        }
    } else {
        report << "dxgi_adapter_hresult=0x" << std::hex << adapterResult << std::dec << '\n';
    }
    report << "app_memory_limit_bytes=" << Windows::System::MemoryManager::AppMemoryUsageLimit() << '\n'
           << "app_memory_usage_bytes=" << Windows::System::MemoryManager::AppMemoryUsage() << '\n';
    try {
        auto const level = Windows::System::MemoryManager::AppMemoryUsageLevel();
        report << "app_memory_usage_level=" << static_cast<int>(level) << '\n';
    } catch (...) {
        report << "app_memory_usage_level=unavailable\n";
    }
    write_report(report.str(), OPEN_ALWAYS);
}

struct Renderer {
    com_ptr<ID3D12Device> device;
    com_ptr<ID3D12CommandQueue> queue;
    com_ptr<IDXGISwapChain3> swap;
    com_ptr<ID3D12DescriptorHeap> heap;
    struct Frame {
        com_ptr<ID3D12Resource> buffer;
        com_ptr<ID3D12CommandAllocator> allocator;
        com_ptr<ID3D12GraphicsCommandList> commands;
        UINT64 submitted = 0;
    };
    Frame frames[BufferCount];
    com_ptr<ID3D12RootSignature> root;
    com_ptr<ID3D12PipelineState> pipeline;
    com_ptr<ID3D12Fence> fence;
    handle ready{CreateEventExW(nullptr, nullptr, 0, EVENT_MODIFY_STATE | SYNCHRONIZE)};
    UINT64 fenceValue = 0;
    UINT descriptorSize = 0;
    char const* stage = "CreateEventExW";

    D3D12_CPU_DESCRIPTOR_HANDLE target(UINT index) const {
        auto slot = heap->GetCPUDescriptorHandleForHeapStart();
        slot.ptr += static_cast<SIZE_T>(index) * descriptorSize;
        return slot;
    }

    void open(CoreWindow const& window) {
        if (!ready) {
            throw_last_error();
        }
        stage = "D3D12CreateDevice";
        check_hresult(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.put())));
        D3D12_COMMAND_QUEUE_DESC queueDesc{};
        queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        stage = "CreateCommandQueue";
        check_hresult(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.put())));

        stage = "CreateDXGIFactory2";
        com_ptr<IDXGIFactory4> factory;
        check_hresult(CreateDXGIFactory2(0, IID_PPV_ARGS(factory.put())));
        try {
            write_capabilities(*device, *factory);
        } catch (hresult_error const&) {
            write_report("capabilities=unavailable\n", OPEN_ALWAYS);
        }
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

        stage = "CreateDescriptorHeap / GetBuffer";
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.NumDescriptors = BufferCount;
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        check_hresult(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(heap.put())));
        descriptorSize = device->GetDescriptorHandleIncrementSize(heapDesc.Type);
        stage = "Create DXIL graphics pipeline";
        check_hresult(create_triangle_pipeline(*device, Format, root, pipeline));
        write_report("dxil_pipeline=ok\n", OPEN_ALWAYS);

        stage = "Create per-buffer frame resources";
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
        stage = "Wait for GPU fence";
        UINT64 const completed = fence->GetCompletedValue();
        if (completed == UINT64_MAX) throw_hresult(DXGI_ERROR_DEVICE_REMOVED);
        if (completed >= submitted) return;

        check_hresult(fence->SetEventOnCompletion(submitted, ready.get()));
        DWORD const status = WaitForSingleObjectEx(ready.get(), 5000, FALSE);
        if (status == WAIT_FAILED) throw_last_error();
        if (status != WAIT_OBJECT_0) throw_hresult(HRESULT_FROM_WIN32(ERROR_TIMEOUT));
        if (fence->GetCompletedValue() == UINT64_MAX) throw_hresult(DXGI_ERROR_DEVICE_REMOVED);
    }

    void present(bool pressed) {
        UINT const index = swap->GetCurrentBackBufferIndex();
        auto& frame = frames[index];
        // Reuse an allocator only when this buffer's prior submission has completed.
        wait_for_gpu(frame.submitted);
        stage = "Reset / record frame";
        auto* commands = frame.commands.get();
        check_hresult(frame.allocator->Reset());
        check_hresult(commands->Reset(frame.allocator.get(), pipeline.get()));

        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {frame.buffer.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET};
        commands->ResourceBarrier(1, &barrier);
        float const blue[] = {0.05f, 0.18f, 0.42f, 1.0f};
        float const green[] = {0.06f, 0.58f, 0.22f, 1.0f};
        auto const rtv = target(index);
        commands->ClearRenderTargetView(rtv, pressed ? green : blue, 0, nullptr);
        commands->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        D3D12_VIEWPORT const viewport{0.0f, 0.0f, static_cast<float>(Width), static_cast<float>(Height), 0.0f, 1.0f};
        D3D12_RECT const scissors{0, 0, Width, Height};
        commands->RSSetViewports(1, &viewport);
        commands->RSSetScissorRects(1, &scissors);
        commands->SetGraphicsRootSignature(root.get());
        commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        commands->DrawInstanced(3, 1, 0, 0);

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

    void pause() noexcept {
        // A suspend callback has a deadline. Checking the fence here avoids
        // leaving a pending event registration across a suspend timeout.
        ULONGLONG const deadline = GetTickCount64() + 100;
        while (fence->GetCompletedValue() < fenceValue) {
            if (GetTickCount64() >= deadline) {
                write_report("suspend_gpu=busy\n", OPEN_ALWAYS);
                return;
            }
            Sleep(1);
        }
        if (fence->GetCompletedValue() == UINT64_MAX) {
            write_report("suspend_gpu=device_removed\n", OPEN_ALWAYS);
            return;
        }
        write_report("suspend_gpu=idle\n", OPEN_ALWAYS);
    }
};

bool a_pressed() {
    for (auto const& pad : Gamepad::Gamepads()) {
        if ((pad.GetCurrentReading().Buttons & GamepadButtons::A) != GamepadButtons::None) {
            return true;
        }
    }
    return false;
}

struct App : implements<App, IFrameworkViewSource, IFrameworkView> {
    CoreWindow window{nullptr};
    std::unique_ptr<Renderer> renderer;
    CoreWindow::Closed_revoker closedEvent;
    CoreWindow::VisibilityChanged_revoker visibilityEvent;
    CoreApplication::Suspending_revoker suspendingEvent;
    CoreApplication::Resuming_revoker resumingEvent;
    bool closed = false;
    bool visible = true;
    bool suspended = false;
    bool checkDeviceOnResume = false;
    bool recoveredDevice = false;

    IFrameworkView CreateView() { return *this; }

    void Initialize(CoreApplicationView const&) {}

    void on_suspending() {
        suspended = true;
        write_report("lifecycle=suspending\n", OPEN_ALWAYS);
        if (renderer && renderer->fence) renderer->pause();
    }

    void on_resuming() {
        suspended = false;
        checkDeviceOnResume = true;
        write_report("lifecycle=resuming\n", OPEN_ALWAYS);
    }

    void Load(hstring const&) {}

    void Uninitialize() {
        resumingEvent.revoke();
        suspendingEvent.revoke();
        renderer.reset();
    }

    void render_frame() {
        if (!renderer) {
            renderer = std::make_unique<Renderer>();
            renderer->open(window);
        }
        try {
            if (checkDeviceOnResume) {
                checkDeviceOnResume = false;
                renderer->stage = "Validate D3D12 device after resume";
                if (FAILED(renderer->device->GetDeviceRemovedReason())) {
                    throw_hresult(DXGI_ERROR_DEVICE_REMOVED);
                }
            }
            renderer->stage = "Read controller";
            renderer->present(a_pressed());
        } catch (hresult_error const& error) {
            if (recoveredDevice || !recoverable_device_error(error.code().value)) throw;
            recoveredDevice = true;
            write_report("device_recovery=started\n", OPEN_ALWAYS);
            renderer.reset();   // Release the old swap chain before using the same CoreWindow again.
            renderer = std::make_unique<Renderer>();
            renderer->open(window);
            renderer->stage = "Present after device recovery";
            renderer->present(a_pressed());
            write_report("device_recovery=ok\n", OPEN_ALWAYS);
        }
    }

    void SetWindow(CoreWindow const& value) {
        window = value;
        closedEvent = window.Closed(auto_revoke, [this](auto const&, auto const&) { closed = true; });
        visibilityEvent = window.VisibilityChanged(auto_revoke, [this](auto const&, VisibilityChangedEventArgs const& args) {
            visible = args.Visible();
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
    }

    void Run() {
        write_report("probe_start\n", CREATE_ALWAYS);
        FrameTimes frameTimes{};
        std::size_t sampleCount = 0;
        auto const dispatcher = window.Dispatcher();
        try {
            while (!closed) {
                dispatcher.ProcessEvents(visible && !suspended ? CoreProcessEventsOption::ProcessAllIfPresent
                                                               : CoreProcessEventsOption::ProcessOneAndAllPending);
                if (visible && !suspended && !closed) {
                    if (sampleCount == frameTimes.size()) {
                        render_frame();
                    } else {
                        // Start-up and device re-creation are separate from steady-state frame timings.
                        bool const hadRenderer = renderer != nullptr;
                        bool const hadRecovered = recoveredDevice;
                        auto const start = std::chrono::steady_clock::now();
                        render_frame();
                        if (!hadRenderer || hadRecovered != recoveredDevice) {
                            if (!hadRenderer) write_report("first_present=ok\n", OPEN_ALWAYS);
                            continue;
                        }
                        auto const elapsed = std::chrono::steady_clock::now() - start;
                        frameTimes[sampleCount] = std::chrono::duration<double, std::milli>(elapsed).count();
                        if (++sampleCount == frameTimes.size()) {
                            write_frame_times(frameTimes);
                            write_commit_budget();
                        }
                    }
                }
            }
            if (renderer && renderer->fence) renderer->drain();
        } catch (hresult_error const& error) {
            char const* stage = renderer ? renderer->stage : "Process window events";
            std::ostringstream failure;
            failure << "failed_stage=" << stage << '\n'
                    << "hresult=0x" << std::hex << static_cast<uint32_t>(error.code().value) << '\n';
            write_report(failure.str(), OPEN_ALWAYS);
            auto const message = to_hstring(stage) + L"\n" + error.message();
            auto dialog = MessageDialog(message, L"Xbox D3D12 Probe");
            auto operation = dialog.ShowAsync();
            while (!closed && operation.Status() == Windows::Foundation::AsyncStatus::Started) {
                dispatcher.ProcessEvents(CoreProcessEventsOption::ProcessOneAndAllPending);
            }
        }
    }
};
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    winrt::init_apartment();
    CoreApplication::Run(winrt::make<App>());
    return 0;
}
