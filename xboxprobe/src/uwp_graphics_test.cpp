// Validate the packaged DXIL and the pipeline with the Windows software adapter.
#include <windows.h>
#include <dxgi1_4.h>
#include <cstdio>

#include "d3d12_pipeline.h"

int main() {
    winrt::com_ptr<IDXGIFactory4> factory;
    winrt::com_ptr<IDXGIAdapter> adapter;
    winrt::com_ptr<ID3D12Device> device;
    winrt::com_ptr<ID3D12RootSignature> root;
    winrt::com_ptr<ID3D12PipelineState> pipeline;
    HRESULT code = CreateDXGIFactory2(0, IID_PPV_ARGS(factory.put()));
    if (SUCCEEDED(code)) code = factory->EnumWarpAdapter(IID_PPV_ARGS(adapter.put()));
    if (SUCCEEDED(code)) code = D3D12CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.put()));
    if (SUCCEEDED(code)) code = create_triangle_pipeline(*device, DXGI_FORMAT_R8G8B8A8_UNORM, root, pipeline);
    if (FAILED(code)) {
        std::fprintf(stderr, "D3D12 WARP pipeline validation failed: 0x%08lx\n", static_cast<unsigned long>(code));
        return 1;
    }
    std::puts("D3D12 WARP: root signature and DXIL graphics pipeline created");
    return 0;
}
