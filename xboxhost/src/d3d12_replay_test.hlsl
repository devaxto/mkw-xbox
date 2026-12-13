// The WARP test submits overlapping triangles with positions and colors from vertex streams.
struct Interpolants {
    float4 position : SV_Position;
    float4 color : TEXCOORD0;
};

#ifdef TEST_CONSTANTS
cbuffer DrawConstants : register(b7) {
    float4 parameters;
};
#endif

Interpolants vertex_main(float4 position : TEXCOORD0, float4 color : TEXCOORD1) {
    Interpolants output;
#ifdef TEST_CONSTANTS
    position += parameters;
#endif
    output.position = position;
    output.color = color;
    return output;
}

float4 pixel_main(Interpolants input) : SV_Target {
#ifdef TEST_CONSTANTS
    return input.color * parameters;
#else
    return input.color;
#endif
}
