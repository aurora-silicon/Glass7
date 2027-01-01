// SPDX-License-Identifier: MIT
#ifndef G7_PRESENT_H
#define G7_PRESENT_H
#include <stddef.h>
#include <stdint.h>

// Fixed-width GPU interface. All dimensions and strides are in pixels.
struct g7_present {
    uint32_t src_width, src_height, src_pitch;
    uint32_t dst_width, dst_height, dst_pitch;
    uint32_t dst_x, dst_y, first_row, row_count;
};
_Static_assert(sizeof(struct g7_present) == 40, "invalid GPU parameter block");

// Fit the source to a centered rectangle. Dirty source rows are [first, end).
// Buffers include all row padding. Refuse downscaling in this initial path.
static inline int g7_present_region(struct g7_present *out,
                                    uint32_t w, uint32_t h, uint32_t pitch, size_t src_bytes,
                                    uint32_t panel_w, uint32_t panel_h, uint32_t stride, size_t dst_bytes,
                                    uint32_t first, uint32_t end)
{
    if (!out || !w || !h || w > panel_w || h > panel_h || pitch < w || stride < panel_w ||
        pitch > 16384 || stride > 16384 || panel_h > 4096 || first >= end || end > h ||
        src_bytes / 4 < (size_t)h * pitch || dst_bytes / 4 < (size_t)panel_h * stride)
        return 0;
    uint32_t dw = panel_w, dh = panel_h;
    if (w * panel_h <= h * panel_w)
        dw = w * panel_h / h;
    else
        dh = h * panel_w / w;
    uint32_t y0 = (first * dh + h - 1) / h;
    uint32_t y1 = (end * dh + h - 1) / h;
    *out = (struct g7_present){w, h, pitch, dw, dh, stride,
                               (panel_w - dw) / 2, (panel_h - dh) / 2, y0, y1 - y0};
    return 1;
}
#endif
