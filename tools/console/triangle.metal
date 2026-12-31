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
