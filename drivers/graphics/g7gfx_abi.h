/*
 * Glass7 Shared NT 6.0-6.3 AMD64 Guest Graphics ABI & Safety Bounds
 *
 * Targets Windows Vista SP2 (6.0), Windows 7 SP1 (6.1),
 * and Windows 8.1 (6.3) x64 Workstation under AuroraCsm.
 *
 * Architectural boundary:
 * - Guest display functions use Win32 Display/GDI APIs over each edition's
 *   intact inbox/PnP display stack (vgapnp/vga/framebuf XDDM on Vista/7;
 *   basicdisplay/basicrender WDDM 1.2 on Windows 8.1).
 * - AuroraCsm emulated PCI 00:02.0 (VEN_1234&DEV_1111) exposes VBE 3.0 modes
 *   backed by a 16 MiB baseline LFB (32 MiB on J516c native panel overlay),
 *   max host scanout 4096x2400, 32-bpp XRGB8888 zero-copy fast path, and
 *   16-bpp RGB565 RenderBuf safely bounded to <= 1280x1024.
 * - AGX acceleration and Apple DCP panel ownership remain strictly separated
 *   from guest display functions. GPU identity is never faked.
 */
#ifndef GLASS7_G7GFX_ABI_H
#define GLASS7_G7GFX_ABI_H

#include <stdint.h>

#define G7GFX_TOOL_VERSION         "1.0"

/* Verified AuroraCsm aperture and scanout limits */
#define G7GFX_MIN_WIDTH            640u
#define G7GFX_MIN_HEIGHT           480u
#define G7GFX_MAX_WIDTH            4096u
#define G7GFX_MAX_HEIGHT           2400u
#define G7GFX_MAX_16BPP_WIDTH      1280u
#define G7GFX_MAX_16BPP_HEIGHT     1024u

#define G7GFX_BASE_LFB_BYTES       0x01000000u /* 16 MiB baseline AuroraCsm */
#define G7GFX_PANEL_LFB_BYTES      0x02000000u /* 32 MiB J516c panel overlay */
#define G7GFX_MAX_APERTURE_BYTES   0x04000000u /* 64 MiB hard safety cap */

/* J516c Retina half-scale (2x integer) and native geometries */
#define G7GFX_J516C_HALF_W         1728u
#define G7GFX_J516C_HALF_H         1117u
#define G7GFX_J516C_NATIVE_W       3456u
#define G7GFX_J516C_NATIVE_H       2234u

/* Default bounded noninteractive exercise limits */
#define G7GFX_EXERCISE_DEF_MAX_W   1920u
#define G7GFX_EXERCISE_DEF_MAX_H   1200u
#define G7GFX_EXERCISE_DEF_HOLD_MS 3000u
#define G7GFX_EXERCISE_MAX_HOLD_MS 10000u
#define G7GFX_EXERCISE_MAX_CANDS   64u

/* Interactive confirmation timeout bounds */
#define G7GFX_TEST_DEF_TIMEOUT_S   15u
#define G7GFX_TEST_MIN_TIMEOUT_S   3u
#define G7GFX_TEST_MAX_TIMEOUT_S   60u

/* Common exit codes */
#define G7GFX_EXIT_PASS            0u
#define G7GFX_EXIT_FAIL            1u
#define G7GFX_EXIT_USAGE_OR_IO     2u
#define G7GFX_EXIT_UNSUPPORTED_OS  10u

/* Distinct noninteractive exercise error codes (10..70) */
#define G7GFX_EX_SAFE_MODE            11u
#define G7GFX_EX_NO_PRIMARY           12u
#define G7GFX_EX_INBOX_MISSING        13u
#define G7GFX_EX_QUERY_CURRENT        14u
#define G7GFX_EX_NO_SUITABLE_MODE     15u
#define G7GFX_EX_NO_DIRECT_COLOR      16u
#define G7GFX_EX_CDS_TEST_FAILED      20u
#define G7GFX_EX_CDS_SWITCH_FAILED    21u
#define G7GFX_EX_CDS_SWITCH_RESTART   22u
#define G7GFX_EX_LIVE_GDI_QUERY       30u
#define G7GFX_EX_LIVE_GDI_MISMATCH    31u
#define G7GFX_EX_LIVE_ENUM_MISMATCH   32u
#define G7GFX_EX_LIVE_METRIC_MISMATCH 33u
#define G7GFX_EX_PROBE_WND_FAIL       40u
#define G7GFX_EX_PROBE_GEOM_MISMATCH  41u
#define G7GFX_EX_PROBE_BG_MISMATCH    42u
#define G7GFX_EX_PROBE_WRITE_FAIL     43u
#define G7GFX_EX_PROBE_PIXEL_MISMATCH 44u
#define G7GFX_EX_HOLD_DRIFT           50u
#define G7GFX_EX_RESTORE_CDS_FAIL     60u
#define G7GFX_EX_RESTORE_GDI_MISMATCH 61u
#define G7GFX_EX_RESTORE_ENUM_MISMATCH 62u
#define G7GFX_EX_PERSIST_DETECTED     63u
#define G7GFX_EX_REVERT_ALSO_FAILED   70u

/* Aperture classification tokens */
#define G7GFX_AP_OK_16M            0u
#define G7GFX_AP_REQUIRES_32M      1u
#define G7GFX_AP_OVER_32M          2u
#define G7GFX_AP_OVER_64M          3u

static inline uint32_t
g7gfx_bpp_rank(uint32_t bpp)
{
    if (bpp == 32u) {
        return 3u;
    }
    if (bpp == 24u) {
        return 2u;
    }
    if (bpp == 16u) {
        return 1u;
    }
    return 0u;
}

static inline uint32_t
g7gfx_hz_rank(uint32_t hz)
{
    if (hz == 60u) {
        return 3u;
    }
    if (hz > 1u && hz <= 75u) {
        return 2u;
    }
    if (hz <= 1u) {
        return 1u;
    }
    return 0u;
}

static inline uint64_t
g7gfx_frame_bytes(uint32_t width, uint32_t height, uint32_t bpp)
{
    uint64_t bytes_per_pixel = (uint64_t)((bpp + 7u) / 8u);
    return (uint64_t)width * (uint64_t)height * bytes_per_pixel;
}

static inline uint32_t
g7gfx_aperture_class(uint64_t bytes)
{
    if (bytes <= (uint64_t)G7GFX_BASE_LFB_BYTES) {
        return G7GFX_AP_OK_16M;
    }
    if (bytes <= (uint64_t)G7GFX_PANEL_LFB_BYTES) {
        return G7GFX_AP_REQUIRES_32M;
    }
    if (bytes <= (uint64_t)G7GFX_MAX_APERTURE_BYTES) {
        return G7GFX_AP_OVER_32M;
    }
    return G7GFX_AP_OVER_64M;
}

static inline int
g7gfx_mode_in_bounds(uint32_t width, uint32_t height, uint32_t bpp,
                     uint32_t max_w, uint32_t max_h, uint32_t max_aperture_bytes)
{
    uint64_t total_bytes;

    if (g7gfx_bpp_rank(bpp) == 0u) {
        return 0;
    }
    if (max_w > G7GFX_MAX_WIDTH) {
        max_w = G7GFX_MAX_WIDTH;
    }
    if (max_h > G7GFX_MAX_HEIGHT) {
        max_h = G7GFX_MAX_HEIGHT;
    }
    if (max_aperture_bytes > G7GFX_MAX_APERTURE_BYTES) {
        max_aperture_bytes = G7GFX_MAX_APERTURE_BYTES;
    }
    if (width < G7GFX_MIN_WIDTH || width > max_w || (width & 7u) != 0u) {
        return 0;
    }
    if (height < G7GFX_MIN_HEIGHT || height > max_h) {
        return 0;
    }
    if (bpp == 16u &&
        (width > G7GFX_MAX_16BPP_WIDTH || height > G7GFX_MAX_16BPP_HEIGHT)) {
        return 0;
    }
    total_bytes = g7gfx_frame_bytes(width, height, bpp);
    if (total_bytes == 0u || total_bytes > (uint64_t)max_aperture_bytes) {
        return 0;
    }
    return 1;
}

static inline uint32_t
g7gfx_chan_diff(uint32_t a, uint32_t b)
{
    return (a >= b) ? (a - b) : (b - a);
}

static inline int
g7gfx_color_matches(uint32_t expected, uint32_t actual, int bpp)
{
    if (actual == 0xFFFFFFFFu) {
        return 0;
    }
    if (bpp >= 24) {
        return actual == expected;
    }
    /* 16-bpp RGB565 quantizes 8-bit channels by up to 8 levels per channel. */
    if (g7gfx_chan_diff(expected & 0xFFu, actual & 0xFFu) > 8u ||
        g7gfx_chan_diff((expected >> 8) & 0xFFu, (actual >> 8) & 0xFFu) > 8u ||
        g7gfx_chan_diff((expected >> 16) & 0xFFu, (actual >> 16) & 0xFFu) > 8u) {
        return 0;
    }
    return 1;
}

#endif /* GLASS7_G7GFX_ABI_H */
