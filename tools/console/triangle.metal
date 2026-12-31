// SPDX-License-Identifier: MIT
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
