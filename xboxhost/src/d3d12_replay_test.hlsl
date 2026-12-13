// The WARP test submits overlapping triangles with positions and colors from vertex streams.
struct Interpolants {
    float4 position : SV_Position;
    float4 color : TEXCOORD0;
};

Interpolants vertex_main(float4 position : TEXCOORD0, float4 color : TEXCOORD1) {
    Interpolants output;
    output.position = position;
    output.color = color;
    return output;
}

float4 pixel_main(Interpolants input) : SV_Target {
    return input.color;
}
