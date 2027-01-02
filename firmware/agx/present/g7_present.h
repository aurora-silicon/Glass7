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

/* ============================================================================
 * Aura EL2 Direct Zero-Copy DCP Scanout & Hardware Cursor HVC ABI
 * Shared bit-for-bit with Aura EL2 (hv_csm_ctl) and Glass7 WDDM.
 * Strict freestanding C11: zero floating-point, zero libc, zero heap.
 * ============================================================================ */

#define G7_CSM_CTL_CAP_PROMOTION_120    (UINT64_C(1) << 7)
#define G7_CSM_CTL_CAP_DISPLAY_ZEROCOPY (UINT64_C(1) << 8)
#define G7_CSM_CTL_CAP_DISPLAY_CURSOR   (UINT64_C(1) << 9)
#define G7_CSM_CTL_CAP_DISPLAY_ASYNC    (UINT64_C(1) << 10)

#define G7_CSM_CTL_OP_DISPLAY_INIT       UINT64_C(11)
#define G7_CSM_CTL_OP_DISPLAY_PRESENT    UINT64_C(12)
#define G7_CSM_CTL_OP_DISPLAY_STATS      UINT64_C(13)
#define G7_CSM_CTL_OP_DISPLAY_MAP_ARENA  UINT64_C(14)
#define G7_CSM_CTL_OP_DISPLAY_COMMIT     UINT64_C(15)
#define G7_CSM_CTL_OP_DISPLAY_GET_CAPS   UINT64_C(16)
#define G7_CSM_CTL_OP_DISPLAY_VSYNC_INFO UINT64_C(17)

#define G7_DCP_ARENA_LFB                UINT32_C(0)
#define G7_DCP_ARENA_G7_2D_POOL         UINT32_C(1)
#define G7_DCP_ARENA_CURSOR_SLAB        UINT32_C(2)

#define G7_DCP_COMMIT_VERSION           UINT32_C(1)
#define G7_DCP_COMMIT_PRI_UPD           (UINT32_C(1) << 0)
#define G7_DCP_COMMIT_CUR_UPD           (UINT32_C(1) << 1)
#define G7_DCP_COMMIT_SYNC_WAIT         (UINT32_C(1) << 2)
#define G7_DCP_COMMIT_POLL_ONLY         (UINT32_C(1) << 3)
#define G7_DCP_COMMIT_CPU_DIRTY_CLEAN   (UINT32_C(1) << 4)
#define G7_DCP_COMMIT_CURSOR_CLEAN      (UINT32_C(1) << 5)
#define G7_DCP_COMMIT_RESTORE_GOP       (UINT32_C(1) << 6)

#define G7_DCP_FMT_BGRA8888             UINT32_C(0)
#define G7_DCP_FMT_L10R                 UINT32_C(1)

#define G7_DCP_CS_BT709                 UINT16_C(2)
#define G7_DCP_CS_P3_D65                UINT16_C(12)

#define G7_DCP_ALPHA_STRAIGHT           UINT8_C(0)
#define G7_DCP_ALPHA_PREMULT            UINT8_C(1)

/* OP_DISPLAY_GET_CAPS disp_caps (x3 >> 32) */
#define G7_DCP_CAP_BGRA8                (UINT32_C(1) << 0)
#define G7_DCP_CAP_CURSOR               (UINT32_C(1) << 1)
#define G7_DCP_CAP_XRGB_IS_ALPHA_QUIRK  (UINT32_C(1) << 2)
#define G7_DCP_CAP_ASYNC_IRQ_DRIVEN     (UINT32_C(1) << 3)
#define G7_DCP_CAP_V14                  (UINT32_C(1) << 4)
#define G7_DCP_CAP_V27                  (UINT32_C(1) << 5)
#define G7_DCP_CAP_V27_3                (UINT32_C(1) << 6)

/* OP_DISPLAY_VSYNC_INFO state_flags (x3) */
#define G7_DCP_STATE_MASK               UINT32_C(0xF)
#define G7_DCP_STATE_OFF                UINT32_C(0)
#define G7_DCP_STATE_INIT               UINT32_C(1)
#define G7_DCP_STATE_ACTIVE             UINT32_C(2)
#define G7_DCP_STATE_FAILED             UINT32_C(3)
#define G7_DCP_STATE_SWAP_INFLIGHT      (UINT32_C(1) << 4)
#define G7_DCP_STATE_PENDING_COMMIT     (UINT32_C(1) << 5)

/* Cursor double-buffered 128 KiB padded slab geometry (2 x 64 KiB slots). */
#define G7_DCP_CUR_CANVAS_DIM           UINT32_C(128)
#define G7_DCP_CUR_CANVAS_PITCH         UINT32_C(512)
#define G7_DCP_CUR_CANVAS_PAD           UINT32_C(32)
#define G7_DCP_CUR_GLYPH_MAX            UINT32_C(64)
#define G7_DCP_CUR_SLOT_BYTES           UINT32_C(65536)
#define G7_DCP_CUR_SLAB_BYTES           UINT32_C(131072)
#define G7_DCP_MIN_RECT_DIM             UINT32_C(32)
#define G7_DCP_SCALE_MIN_Q8_DEFAULT     UINT32_C(128)   /* 0.5x */
#define G7_DCP_SCALE_MAX_Q8_DEFAULT     UINT32_C(1024)  /* 4.0x */

struct hv_csm_display_rect {
    uint32_t x, y, w, h;
};

struct hv_csm_display_commit_desc {
    uint32_t version;           /* +0x00: 1 */
    uint32_t flags;             /* +0x04: G7_DCP_COMMIT_* */
    uint32_t pri_arena_id;      /* +0x08: 0=LFB, 1=G7_2D_POOL */
    uint32_t pri_format;        /* +0x0C: 0=BGRA8888, 1=L10R */
    uint64_t pri_offset;        /* +0x10: byte offset inside pri_arena_id */
    uint32_t pri_surf_w;        /* +0x18: surface width px */
    uint32_t pri_surf_h;        /* +0x1C: surface height px */
    uint32_t pri_pitch;         /* +0x20: stride bytes */
    uint16_t pri_colorspace;    /* +0x24: 12=P3_D65, 2=BT709 */
    uint16_t pri_dirty_y0;      /* +0x26: inclusive dirty start row */
    uint16_t pri_dirty_y1;      /* +0x28: exclusive dirty end row */
    uint16_t pri_rsvd;          /* +0x2A: 0 */
    struct hv_csm_display_rect pri_src; /* +0x2C (16 B) */
    struct hv_csm_display_rect pri_dst; /* +0x3C (16 B) */
    uint32_t cur_arena_id;      /* +0x4C: 2=CURSOR_SLAB */
    uint32_t cur_offset;        /* +0x50: slot * 65536 */
    uint16_t cur_surf_w;        /* +0x54: 128 */
    uint16_t cur_surf_h;        /* +0x56: 128 */
    uint16_t cur_pitch;         /* +0x58: 512 */
    uint8_t  cur_visible;       /* +0x5A: 0/1 */
    uint8_t  cur_alpha_mode;    /* +0x5B: 0=STRAIGHT, 1=PREMULT */
    struct hv_csm_display_rect cur_src; /* +0x5C (16 B) */
    struct hv_csm_display_rect cur_dst; /* +0x6C (16 B) */
    uint32_t reserved;          /* +0x7C: 0 */
};
_Static_assert(sizeof(struct hv_csm_display_commit_desc) == 128u,
               "hv_csm_display_commit_desc must be exactly 128 bytes");
_Static_assert(offsetof(struct hv_csm_display_commit_desc, pri_offset) == 0x10u,
               "pri_offset must sit at +0x10");
_Static_assert(offsetof(struct hv_csm_display_commit_desc, pri_colorspace) == 0x24u,
               "pri_colorspace must sit at +0x24");
_Static_assert(offsetof(struct hv_csm_display_commit_desc, pri_src) == 0x2Cu,
               "pri_src must sit at +0x2C");
_Static_assert(offsetof(struct hv_csm_display_commit_desc, pri_dst) == 0x3Cu,
               "pri_dst must sit at +0x3C");
_Static_assert(offsetof(struct hv_csm_display_commit_desc, cur_arena_id) == 0x4Cu,
               "cur_arena_id must sit at +0x4C");
_Static_assert(offsetof(struct hv_csm_display_commit_desc, cur_visible) == 0x5Au,
               "cur_visible must sit at +0x5A");
_Static_assert(offsetof(struct hv_csm_display_commit_desc, cur_src) == 0x5Cu,
               "cur_src must sit at +0x5C");
_Static_assert(offsetof(struct hv_csm_display_commit_desc, cur_dst) == 0x6Cu,
               "cur_dst must sit at +0x6C");
_Static_assert(offsetof(struct hv_csm_display_commit_desc, reserved) == 0x7Cu,
               "reserved must sit at +0x7C");

static inline void g7_dcp_norm_scale_bounds(uint32_t min_scale_q8,
                                            uint32_t max_scale_q8,
                                            uint32_t *min_out,
                                            uint32_t *max_out)
{
    uint32_t mn = (min_scale_q8 >= G7_DCP_SCALE_MIN_Q8_DEFAULT &&
                   min_scale_q8 <= G7_DCP_SCALE_MAX_Q8_DEFAULT)
                      ? min_scale_q8 : G7_DCP_SCALE_MIN_Q8_DEFAULT;
    uint32_t mx = (max_scale_q8 >= mn &&
                   max_scale_q8 <= G7_DCP_SCALE_MAX_Q8_DEFAULT)
                      ? max_scale_q8 : G7_DCP_SCALE_MAX_Q8_DEFAULT;
    if (mn > mx) {
        mn = G7_DCP_SCALE_MIN_Q8_DEFAULT;
        mx = G7_DCP_SCALE_MAX_Q8_DEFAULT;
    }
    *min_out = mn;
    *max_out = mx;
}

/* Compute aspect-preserving DCP hardware primary destination rect.
 * Full-panel aspect modes (panel_w x panel_h or (panel_w/2) x (panel_h/2))
 * target {0, 0, panel_w, panel_h}; all other modes route strictly below the
 * notch inside {0, notch_rows, panel_w, panel_h - notch_rows}.
 * Clamps scale strictly inside [min_scale_q8, max_scale_q8] (default [0.5x, 4.0x])
 * and enforces >= 32x32. Returns 1 on success, 0 if invalid/unsatisfiable. */
static inline int g7_dcp_compute_primary_dst(uint32_t src_w, uint32_t src_h,
                                             uint32_t panel_w, uint32_t panel_h,
                                             uint32_t notch_rows,
                                             uint32_t min_scale_q8,
                                             uint32_t max_scale_q8,
                                             struct hv_csm_display_rect *dst_out)
{
    uint32_t mn, mx;
    uint32_t vp_x = 0u, vp_y = 0u, vp_w = panel_w, vp_h = panel_h;
    uint32_t fit_w, fit_h, dw, dh;
    uint64_t max_dw64, max_dh64;
    int full_panel;

    if (!dst_out || src_w < G7_DCP_MIN_RECT_DIM || src_h < G7_DCP_MIN_RECT_DIM ||
        panel_w < G7_DCP_MIN_RECT_DIM || panel_h < G7_DCP_MIN_RECT_DIM ||
        notch_rows >= panel_h || (panel_h - notch_rows) < G7_DCP_MIN_RECT_DIM)
        return 0;

    g7_dcp_norm_scale_bounds(min_scale_q8, max_scale_q8, &mn, &mx);

    full_panel = (notch_rows == 0u) ||
                 (src_w == panel_w && src_h == panel_h) ||
                 (src_w == (panel_w >> 1) && src_h == (panel_h >> 1)) ||
                 ((uint64_t)src_w * (uint64_t)panel_h ==
                  (uint64_t)src_h * (uint64_t)panel_w);
    if (!full_panel) {
        vp_y = notch_rows;
        vp_h = panel_h - notch_rows;
    }

    max_dw64 = ((uint64_t)src_w * (uint64_t)mx) >> 8;
    max_dh64 = ((uint64_t)src_h * (uint64_t)mx) >> 8;
    fit_w = (max_dw64 < (uint64_t)vp_w) ? (uint32_t)max_dw64 : vp_w;
    fit_h = (max_dh64 < (uint64_t)vp_h) ? (uint32_t)max_dh64 : vp_h;
    if (fit_w < G7_DCP_MIN_RECT_DIM || fit_h < G7_DCP_MIN_RECT_DIM)
        return 0;

    dw = fit_w;
    dh = fit_h;
    if ((uint64_t)src_w * (uint64_t)fit_h <= (uint64_t)src_h * (uint64_t)fit_w)
        dw = (uint32_t)(((uint64_t)src_w * (uint64_t)fit_h) / (uint64_t)src_h);
    else
        dh = (uint32_t)(((uint64_t)src_h * (uint64_t)fit_w) / (uint64_t)src_w);

    if (dw < G7_DCP_MIN_RECT_DIM || dh < G7_DCP_MIN_RECT_DIM ||
        dw > vp_w || dh > vp_h)
        return 0;
    if ((uint64_t)dw * UINT64_C(256) < (uint64_t)src_w * (uint64_t)mn ||
        (uint64_t)dh * UINT64_C(256) < (uint64_t)src_h * (uint64_t)mn ||
        (uint64_t)dw * UINT64_C(256) > (uint64_t)src_w * (uint64_t)mx ||
        (uint64_t)dh * UINT64_C(256) > (uint64_t)src_h * (uint64_t)mx)
        return 0;

    dst_out->x = vp_x + ((vp_w - dw) >> 1);
    dst_out->y = vp_y + ((vp_h - dh) >> 1);
    dst_out->w = dw;
    dst_out->h = dh;
    return 1;
}

/* Compute crash-proof Layer-1/3 hardware cursor geometry over the 128x128
 * padded cursor canvas (glyph at (32, 32), 32 px transparent border on all
 * 4 sides). Shifts cur_src into padding so cur_src >= 32x32 inside [0,128]^2,
 * transforms through pri_dst, clamps strictly inside pri_dst, >= 32x32, and
 * within [min_scale_q8, max_scale_q8]. Sets *visible_out = 0 if clipped empty
 * or unsatisfiable (never emits an out-of-spec DCP rect). */
static inline void g7_dcp_compute_cursor_geom(int32_t cur_x, int32_t cur_y,
                                              uint32_t cur_w, uint32_t cur_h,
                                              uint8_t req_visible,
                                              uint32_t pri_w, uint32_t pri_h,
                                              const struct hv_csm_display_rect *pri_dst,
                                              uint32_t min_scale_q8,
                                              uint32_t max_scale_q8,
                                              uint8_t *visible_out,
                                              struct hv_csm_display_rect *src_out,
                                              struct hv_csm_display_rect *dst_out)
{
    uint32_t mn, mx;
    int32_t vis_x0, vis_x1, vis_y0, vis_y1;
    int32_t lo_x, hi_x, lo_y, hi_y;
    int32_t pl, pr, pt, pb;
    uint32_t need_w, need_h, pw, ph;
    int32_t sx, sy;
    uint32_t dx0, dy0, dw, dh, min_dw, max_dw, min_dh, max_dh;

    if (visible_out) *visible_out = 0u;
    if (src_out) *src_out = (struct hv_csm_display_rect){0u, 0u, 0u, 0u};
    if (dst_out) *dst_out = (struct hv_csm_display_rect){0u, 0u, 0u, 0u};

    if (!visible_out || !src_out || !dst_out || !pri_dst || !req_visible ||
        cur_w == 0u || cur_h == 0u ||
        cur_w > G7_DCP_CUR_GLYPH_MAX || cur_h > G7_DCP_CUR_GLYPH_MAX ||
        pri_w < G7_DCP_MIN_RECT_DIM || pri_h < G7_DCP_MIN_RECT_DIM ||
        pri_dst->w < G7_DCP_MIN_RECT_DIM || pri_dst->h < G7_DCP_MIN_RECT_DIM)
        return;

    g7_dcp_norm_scale_bounds(min_scale_q8, max_scale_q8, &mn, &mx);

    vis_x0 = (cur_x > 0) ? cur_x : 0;
    vis_y0 = (cur_y > 0) ? cur_y : 0;
    vis_x1 = cur_x + (int32_t)cur_w;
    vis_y1 = cur_y + (int32_t)cur_h;
    if (vis_x1 > (int32_t)pri_w) vis_x1 = (int32_t)pri_w;
    if (vis_y1 > (int32_t)pri_h) vis_y1 = (int32_t)pri_h;
    if (vis_x0 >= vis_x1 || vis_y0 >= vis_y1)
        return;

    /* Required source span so both cur_src >= 32 and scaled cur_dst >= 32. */
    need_w = (uint32_t)(((uint64_t)G7_DCP_MIN_RECT_DIM * (uint64_t)pri_w +
                         (uint64_t)pri_dst->w - UINT64_C(1)) / (uint64_t)pri_dst->w);
    need_h = (uint32_t)(((uint64_t)G7_DCP_MIN_RECT_DIM * (uint64_t)pri_h +
                         (uint64_t)pri_dst->h - UINT64_C(1)) / (uint64_t)pri_dst->h);
    if (need_w < G7_DCP_MIN_RECT_DIM) need_w = G7_DCP_MIN_RECT_DIM;
    if (need_h < G7_DCP_MIN_RECT_DIM) need_h = G7_DCP_MIN_RECT_DIM;
    if (need_w > G7_DCP_CUR_CANVAS_DIM || need_h > G7_DCP_CUR_CANVAS_DIM)
        return;

    /* Valid guest bounds that lie inside both [0, pri] and the 128x128 canvas. */
    lo_x = cur_x - (int32_t)G7_DCP_CUR_CANVAS_PAD;
    if (lo_x < 0) lo_x = 0;
    hi_x = cur_x + (int32_t)(G7_DCP_CUR_CANVAS_DIM - G7_DCP_CUR_CANVAS_PAD);
    if (hi_x > (int32_t)pri_w) hi_x = (int32_t)pri_w;

    lo_y = cur_y - (int32_t)G7_DCP_CUR_CANVAS_PAD;
    if (lo_y < 0) lo_y = 0;
    hi_y = cur_y + (int32_t)(G7_DCP_CUR_CANVAS_DIM - G7_DCP_CUR_CANVAS_PAD);
    if (hi_y > (int32_t)pri_h) hi_y = (int32_t)pri_h;

    pl = vis_x0;
    pr = vis_x1;
    if ((uint32_t)(pr - pl) < need_w) {
        int32_t def = (int32_t)need_w - (pr - pl);
        int32_t add_r = hi_x - pr;
        if (add_r > def) add_r = def;
        if (add_r > 0) { pr += add_r; def -= add_r; }
        int32_t add_l = pl - lo_x;
        if (add_l > def) add_l = def;
        if (add_l > 0) { pl -= add_l; def -= add_l; }
    }

    pt = vis_y0;
    pb = vis_y1;
    if ((uint32_t)(pb - pt) < need_h) {
        int32_t def = (int32_t)need_h - (pb - pt);
        int32_t add_b = hi_y - pb;
        if (add_b > def) add_b = def;
        if (add_b > 0) { pb += add_b; def -= add_b; }
        int32_t add_t = pt - lo_y;
        if (add_t > def) add_t = def;
        if (add_t > 0) { pt -= add_t; def -= add_t; }
    }

    if (pl < lo_x || pr > hi_x || pt < lo_y || pb > hi_y || pr <= pl || pb <= pt)
        return;

    pw = (uint32_t)(pr - pl);
    ph = (uint32_t)(pb - pt);
    sx = (int32_t)G7_DCP_CUR_CANVAS_PAD + pl - cur_x;
    sy = (int32_t)G7_DCP_CUR_CANVAS_PAD + pt - cur_y;
    if (pw < G7_DCP_MIN_RECT_DIM || ph < G7_DCP_MIN_RECT_DIM ||
        sx < 0 || sy < 0 ||
        (uint32_t)sx + pw > G7_DCP_CUR_CANVAS_DIM ||
        (uint32_t)sy + ph > G7_DCP_CUR_CANVAS_DIM)
        return;

    /* Transform [pl, pr) x [pt, pb) through primary scale and clamp strictly. */
    dx0 = pri_dst->x + (uint32_t)(((uint64_t)(uint32_t)pl * (uint64_t)pri_dst->w) / (uint64_t)pri_w);
    dy0 = pri_dst->y + (uint32_t)(((uint64_t)(uint32_t)pt * (uint64_t)pri_dst->h) / (uint64_t)pri_h);
    dw  = (uint32_t)(((uint64_t)pw * (uint64_t)pri_dst->w + (uint64_t)(pri_w >> 1)) / (uint64_t)pri_w);
    dh  = (uint32_t)(((uint64_t)ph * (uint64_t)pri_dst->h + (uint64_t)(pri_h >> 1)) / (uint64_t)pri_h);

    min_dw = (uint32_t)(((uint64_t)pw * (uint64_t)mn + UINT64_C(255)) >> 8);
    if (min_dw < G7_DCP_MIN_RECT_DIM) min_dw = G7_DCP_MIN_RECT_DIM;
    max_dw = (uint32_t)(((uint64_t)pw * (uint64_t)mx) >> 8);
    min_dh = (uint32_t)(((uint64_t)ph * (uint64_t)mn + UINT64_C(255)) >> 8);
    if (min_dh < G7_DCP_MIN_RECT_DIM) min_dh = G7_DCP_MIN_RECT_DIM;
    max_dh = (uint32_t)(((uint64_t)ph * (uint64_t)mx) >> 8);

    if (min_dw > max_dw || min_dh > max_dh)
        return;
    if (dw < min_dw) dw = min_dw;
    if (dw > max_dw) dw = max_dw;
    if (dh < min_dh) dh = min_dh;
    if (dh > max_dh) dh = max_dh;

    if (dw > pri_dst->w || dh > pri_dst->h)
        return;
    if (dx0 < pri_dst->x) dx0 = pri_dst->x;
    if (dx0 + dw > pri_dst->x + pri_dst->w) dx0 = pri_dst->x + pri_dst->w - dw;
    if (dy0 < pri_dst->y) dy0 = pri_dst->y;
    if (dy0 + dh > pri_dst->y + pri_dst->h) dy0 = pri_dst->y + pri_dst->h - dh;

    /* Final hard DCP safety assertions. */
    if (dw < G7_DCP_MIN_RECT_DIM || dh < G7_DCP_MIN_RECT_DIM ||
        dx0 < pri_dst->x || dx0 + dw > pri_dst->x + pri_dst->w ||
        dy0 < pri_dst->y || dy0 + dh > pri_dst->y + pri_dst->h ||
        (uint64_t)dw * UINT64_C(256) < (uint64_t)pw * (uint64_t)mn ||
        (uint64_t)dw * UINT64_C(256) > (uint64_t)pw * (uint64_t)mx ||
        (uint64_t)dh * UINT64_C(256) < (uint64_t)ph * (uint64_t)mn ||
        (uint64_t)dh * UINT64_C(256) > (uint64_t)ph * (uint64_t)mx)
        return;

    *visible_out = 1u;
    src_out->x = (uint32_t)sx;
    src_out->y = (uint32_t)sy;
    src_out->w = pw;
    src_out->h = ph;
    dst_out->x = dx0;
    dst_out->y = dy0;
    dst_out->w = dw;
    dst_out->h = dh;
}

static inline void g7_dcp_build_restore_gop_desc(struct hv_csm_display_commit_desc *desc)
{
    uint32_t *words = (uint32_t *)(void *)desc;
    size_t i;
    if (!desc) return;
    for (i = 0u; i < sizeof(*desc) / sizeof(uint32_t); ++i)
        words[i] = 0u;
    desc->version = G7_DCP_COMMIT_VERSION;
    desc->flags   = G7_DCP_COMMIT_RESTORE_GOP | G7_DCP_COMMIT_SYNC_WAIT;
}
#endif
