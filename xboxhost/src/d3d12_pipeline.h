#pragma once

#include <d3d12.h>
#include <dxgi.h>
#include <winrt/base.h>

#include "triangle_vs.h"
#include "triangle_ps.h"
#include "blit_vs.h"
#include "blit_ps.h"

inline bool recoverable_device_error(HRESULT result) {
    return result == DXGI_ERROR_DEVICE_REMOVED || result == DXGI_ERROR_DEVICE_RESET;
}

inline HRESULT create_root_signature(ID3D12Device& device, D3D12_ROOT_SIGNATURE_DESC const& signature,
                                     winrt::com_ptr<ID3D12RootSignature>& root) {
    winrt::com_ptr<ID3DBlob> blob;
    HRESULT result = D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), nullptr);
    if (FAILED(result)) return result;
    return device.CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(root.put()));
}

inline D3D12_GRAPHICS_PIPELINE_STATE_DESC color_pipeline_desc(
        DXGI_FORMAT format, ID3D12RootSignature& root, D3D12_SHADER_BYTECODE vertex, D3D12_SHADER_BYTECODE pixel) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC state{};
    state.pRootSignature = &root;
    state.VS = vertex;
    state.PS = pixel;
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
    return state;
}

inline HRESULT create_color_pipeline(ID3D12Device& device, DXGI_FORMAT format, ID3D12RootSignature& root,
                                     D3D12_SHADER_BYTECODE vertex, D3D12_SHADER_BYTECODE pixel,
                                     winrt::com_ptr<ID3D12PipelineState>& pipeline) {
    auto state = color_pipeline_desc(format, root, vertex, pixel);
    return device.CreateGraphicsPipelineState(&state, IID_PPV_ARGS(pipeline.put()));
}

inline HRESULT create_triangle_pipeline(ID3D12Device& device, DXGI_FORMAT format,
                                        winrt::com_ptr<ID3D12RootSignature>& root,
                                        winrt::com_ptr<ID3D12PipelineState>& pipeline) {
    D3D12_ROOT_SIGNATURE_DESC signature{};
    HRESULT hr = create_root_signature(device, signature, root);
    if (FAILED(hr)) return hr;
    return create_color_pipeline(device, format, *root, {TriangleVS, sizeof TriangleVS},
                                 {TrianglePS, sizeof TrianglePS}, pipeline);
}

inline HRESULT create_blit_pipeline(ID3D12Device& device, DXGI_FORMAT format,
                                    winrt::com_ptr<ID3D12RootSignature>& root,
                                    winrt::com_ptr<ID3D12PipelineState>& pipeline) {
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER parameters[2]{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[0].DescriptorTable = {1, &range};
    parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[1].Constants = {0, 0, 4};
    parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;

    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC signature{2, parameters, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    HRESULT hr = create_root_signature(device, signature, root);
    if (FAILED(hr)) return hr;
    return create_color_pipeline(device, format, *root, {BlitVS, sizeof BlitVS},
                                 {BlitPS, sizeof BlitPS}, pipeline);
}
