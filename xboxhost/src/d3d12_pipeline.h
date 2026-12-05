#pragma once

#include <d3d12.h>
#include <dxgi.h>
#include <winrt/base.h>

#include "triangle_vs.h"
#include "triangle_ps.h"

inline bool recoverable_device_error(HRESULT result) {
    return result == DXGI_ERROR_DEVICE_REMOVED || result == DXGI_ERROR_DEVICE_RESET;
}

inline HRESULT create_triangle_pipeline(ID3D12Device& device, DXGI_FORMAT format,
                                        winrt::com_ptr<ID3D12RootSignature>& root,
                                        winrt::com_ptr<ID3D12PipelineState>& pipeline) {
    D3D12_ROOT_SIGNATURE_DESC signature{};
    winrt::com_ptr<ID3DBlob> blob;
    HRESULT result = D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), nullptr);
    if (FAILED(result)) return result;
    result = device.CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(root.put()));
    if (FAILED(result)) return result;

    D3D12_GRAPHICS_PIPELINE_STATE_DESC state{};
    state.pRootSignature = root.get();
    state.VS = {TriangleVS, sizeof TriangleVS};
    state.PS = {TrianglePS, sizeof TrianglePS};
    auto& blend = state.BlendState.RenderTarget[0];
    blend.SrcBlend = blend.SrcBlendAlpha = D3D12_BLEND_ONE;
    blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_ZERO;
    blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    blend.LogicOp = D3D12_LOGIC_OP_NOOP;
    blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    state.SampleMask = UINT_MAX;
    state.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    state.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    state.RasterizerState.DepthClipEnable = TRUE;
    state.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    state.DepthStencilState.FrontFace = state.DepthStencilState.BackFace = {
        D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS
    };
    state.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    state.NumRenderTargets = 1;
    state.RTVFormats[0] = format;
    state.SampleDesc.Count = 1;
    return device.CreateGraphicsPipelineState(&state, IID_PPV_ARGS(pipeline.put()));
}
