// Present a synthetic frame through the UWP CoreWindow and D3D12.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <numeric>
#include <sstream>
#include <string_view>

#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Gaming.Input.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.System.Profile.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Popups.h>

using namespace winrt;
using namespace Windows::ApplicationModel::Core;
using namespace Windows::Gaming::Input;
using namespace Windows::UI::Core;
using namespace Windows::UI::Popups;

namespace {
constexpr UINT BufferCount = 2;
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
    report << "app_memory_limit_bytes=" << Windows::System::MemoryManager::AppMemoryUsageLimit() << '\n';
    write_report(report.str(), OPEN_ALWAYS);
}

struct Renderer {
    com_ptr<ID3D12Device> device;
    com_ptr<ID3D12CommandQueue> queue;
    com_ptr<IDXGISwapChain3> swap;
    com_ptr<ID3D12DescriptorHeap> heap;
    com_ptr<ID3D12Resource> buffers[BufferCount];
    com_ptr<ID3D12CommandAllocator> allocator;
    com_ptr<ID3D12GraphicsCommandList> commands;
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
        swapDesc.Width = 1280;
        swapDesc.Height = 720;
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
        for (UINT index = 0; index < BufferCount; ++index) {
            check_hresult(swap->GetBuffer(index, IID_PPV_ARGS(buffers[index].put())));
            device->CreateRenderTargetView(buffers[index].get(), nullptr, target(index));
        }

        stage = "CreateCommandAllocator / CreateCommandList / CreateFence";
        check_hresult(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.put())));
        check_hresult(device->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.get(), nullptr, IID_PPV_ARGS(commands.put())));
        check_hresult(commands->Close());
        check_hresult(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.put())));
    }

    void present(bool pressed) {
        stage = "Reset / record frame";
        check_hresult(allocator->Reset());
        check_hresult(commands->Reset(allocator.get(), nullptr));
        UINT const index = swap->GetCurrentBackBufferIndex();

        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {buffers[index].get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET};
        commands->ResourceBarrier(1, &barrier);
        float const blue[] = {0.05f, 0.18f, 0.42f, 1.0f};
        float const green[] = {0.06f, 0.58f, 0.22f, 1.0f};
        commands->ClearRenderTargetView(target(index), pressed ? green : blue, 0, nullptr);
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        commands->ResourceBarrier(1, &barrier);
        check_hresult(commands->Close());

        stage = "Present";
        ID3D12CommandList* submitted[] = {commands.get()};
        queue->ExecuteCommandLists(1, submitted);
        check_hresult(swap->Present(1, 0));
        stage = "Wait for GPU fence";
        check_hresult(queue->Signal(fence.get(), ++fenceValue));
        check_hresult(fence->SetEventOnCompletion(fenceValue, ready.get()));
        DWORD const status = WaitForSingleObjectEx(ready.get(), 5000, FALSE);
        if (status == WAIT_FAILED) {
            throw_last_error();
        }
        if (status != WAIT_OBJECT_0) {
            throw_hresult(HRESULT_FROM_WIN32(ERROR_TIMEOUT));
        }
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
    CoreWindow::Closed_revoker closedEvent;
    CoreWindow::VisibilityChanged_revoker visibilityEvent;
    bool closed = false;
    bool visible = true;

    IFrameworkView CreateView() { return *this; }
    void Initialize(CoreApplicationView const&) {}
    void Load(hstring const&) {}
    void Uninitialize() {}

    void SetWindow(CoreWindow const& value) {
        window = value;
        closedEvent = window.Closed(auto_revoke, [this](auto const&, auto const&) { closed = true; });
        visibilityEvent = window.VisibilityChanged(auto_revoke, [this](auto const&, VisibilityChangedEventArgs const& args) {
            visible = args.Visible();
        });
        window.Activate();
        visible = window.Visible();
    }

    void Run() {
        write_report("probe_start\n", CREATE_ALWAYS);
        Renderer renderer;
        FrameTimes frameTimes{};
        std::size_t sampleCount = 0;
        auto const dispatcher = window.Dispatcher();
        try {
            renderer.open(window);
            while (!closed) {
                dispatcher.ProcessEvents(visible ? CoreProcessEventsOption::ProcessAllIfPresent
                                                  : CoreProcessEventsOption::ProcessOneAndAllPending);
                if (visible && !closed) {
                    renderer.stage = "Read controller";
                    bool const pressed = a_pressed();
                    if (sampleCount == frameTimes.size()) {
                        renderer.present(pressed);
                    } else {
                        auto const start = std::chrono::steady_clock::now();
                        renderer.present(pressed);
                        auto const elapsed = std::chrono::steady_clock::now() - start;
                        frameTimes[sampleCount] = std::chrono::duration<double, std::milli>(elapsed).count();
                        if (++sampleCount == 1) {
                            write_report("first_present=ok\n", OPEN_ALWAYS);
                        }
                        if (sampleCount == frameTimes.size()) {
                            write_frame_times(frameTimes);
                        }
                    }
                }
            }
        } catch (hresult_error const& error) {
            std::ostringstream failure;
            failure << "failed_stage=" << renderer.stage << '\n'
                    << "hresult=0x" << std::hex << static_cast<uint32_t>(error.code().value) << '\n';
            write_report(failure.str(), OPEN_ALWAYS);
            auto const message = to_hstring(renderer.stage) + L"\n" + error.message();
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
