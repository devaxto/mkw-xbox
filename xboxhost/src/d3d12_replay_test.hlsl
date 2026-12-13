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
#ifdef TEST_WORDS
ByteAddressBuffer words : register(t8);
#endif

Interpolants vertex_main(float4 position : TEXCOORD0, float4 color : TEXCOORD1) {
    Interpolants output;
#if defined(TEST_WORDS)
    uint bytes;
    words.GetDimensions(bytes);
    if (bytes == 16) position += asfloat(words.Load4(0));
#elif defined(TEST_CONSTANTS)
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
