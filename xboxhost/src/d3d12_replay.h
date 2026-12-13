// The UI and NVN replay submit to the same Direct3D queue.
#pragma once

#include <d3d12.h>
#include <winrt/base.h>

#include "../../runtime/platform/uwp_d3d12.h"

struct D3D12GuestFrame {
    winrt::com_ptr<ID3D12Resource> texture;
    DXGI_FORMAT format;
    float uv[4];  // Offset and scale for the NVN window crop.
};

HRESULT attach_d3d12_replay(ID3D12Device& device, ID3D12CommandQueue& queue, wchar_t const* shader_dir);
void detach_d3d12_replay();
D3D12GuestFrame latest_d3d12_frame();
HRESULT d3d12_replay_error();
