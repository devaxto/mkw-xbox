// Present the GPU-rendered NVN window crop to the Xbox swapchain.
struct Vertex {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

Texture2D guest_tex : register(t0);
SamplerState guest_samp : register(s0);
cbuffer Crop : register(b0) {
    float2 uv_offset;
    float2 uv_scale;
};

Vertex vertex_main(uint index : SV_VertexID) {
    // Standard fullscreen triangle in clip space.
    float2 pos = float2((index << 1) & 2, index & 2);
    Vertex v;
    v.position = float4(pos * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    v.uv = uv_offset + pos * uv_scale;
    return v;
}

float4 pixel_main(Vertex v) : SV_Target {
    return guest_tex.Sample(guest_samp, v.uv);
}
