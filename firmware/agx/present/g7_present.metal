// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

struct Present {
    uint srcWidth, srcHeight, srcPitch;
    uint dstWidth, dstHeight, dstPitch;
    uint dstX, dstY, firstRow, rowCount;
};

kernel void g7_present(device const uint *src [[buffer(0)]],
                       device uint *dst [[buffer(1)]],
                       constant Present &p [[buffer(2)]],
                       uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= p.dstWidth || gid.y >= p.rowCount)
        return;
    uint y = gid.y + p.firstRow;
    uint col = gid.x * p.srcWidth / p.dstWidth;
    uint row = y * p.srcHeight / p.dstHeight;
    uint bgr = src[row * p.srcPitch + col];
    dst[(p.dstY + y) * p.dstPitch + p.dstX + gid.x] =
        0xc0000000u | ((bgr & 0xff0000u) << 6) |
        ((bgr & 0xff00u) << 4) | ((bgr & 0xffu) << 2);
}
