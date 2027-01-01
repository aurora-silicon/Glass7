// SPDX-License-Identifier: MIT
// Failure modes for the pinned V3 SM2 path:
// - Flipping clip-space Y (unlike legacy screen-space) mirrors geometry.
// - Omitting the per-draw clip XY scale in VS or using z!=0 / w!=1 misplaces or
//   clips primitives.
// - Dividing diffuse/add by 255 instead of 256, dropping smooth color
//   interpolation, or letting fragment alpha drift from 1.0 breaks exact
//   BGRA8Unorm coverage matching against expected ARGB.
#include <metal_stdlib>
using namespace metal;

vertex float4 g7_vertex(uint i [[vertex_id]], constant uint *xy [[buffer(0)]]) {
    float2 xy16 = float2(xy[i] & 65535u, xy[i] >> 16);
    // Metal's viewport has the opposite Y direction from the AGX encoder.
    return float4((xy16 / 1024.0f - 1.0f) * float2(1, -1), 0.5f, 1);
}

fragment float4 g7_color(constant uint &argb [[buffer(0)]]) {
    return float4((argb >> 16) & 255, (argb >> 8) & 255, argb & 255, 255) / 255.0f;
}

struct G7Sm2Out {
    float4 position [[position]];
    float4 color;
};

vertex G7Sm2Out g7_sm2_vertex(uint i [[vertex_id]],
                              constant uint *xy [[buffer(0)]],
                              constant uint &diffuse [[buffer(1)]],
                              constant uint2 &scale [[buffer(2)]]) {
    G7Sm2Out out;
    // Clip-space XY is already Y-up; apply the per-draw XY scale here.
    float2 clip = float2(xy[i] & 65535u, xy[i] >> 16) / 1024.0f - 1.0f;
    out.position = float4(clip * (float2(scale) / 256.0f), 0.0f, 1.0f);
    out.color = float4(float3((diffuse >> 16) & 255u,
                              (diffuse >> 8) & 255u,
                              diffuse & 255u) / 256.0f,
                       1.0f);
    return out;
}

fragment float4 g7_sm2_color(G7Sm2Out in [[stage_in]],
                             constant uint &add [[buffer(0)]]) {
    float3 delta = float3((add >> 16) & 255u, (add >> 8) & 255u, add & 255u) / 256.0f;
    return float4(saturate(in.color.rgb + delta), 1.0f);
}

// One thread per 32 pixels. A separate error plane catches any output
// outside the two allowed values, including a corrupt background.
kernel void g7_coverage(texture2d<float, access::read> target [[texture(0)]],
                        device uint *words [[buffer(0)]],
                        constant uint &argb [[buffer(1)]],
                        uint id [[thread_position_in_grid]]) {
    uint bits = 0, bad = 0;
    for (uint b = 0; b < 32; ++b) {
        uint4 px = uint4(round(target.read(uint2((id % 4) * 32 + b, id / 4)) * 255.0f));
        uint value = (px.a << 24) | (px.r << 16) | (px.g << 8) | px.b;
        if (value == argb) bits |= 1u << b;
        else if (value != 0) bad |= 1u << b;
    }
    words[id] = bits;
    words[id + 512] = bad;
}
