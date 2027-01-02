/* SPDX-License-Identifier: MIT
 * Glass7 WDDM 1.1 Display/Cursor BAR2 Contract & Freestanding Pure-Integer Helpers.
 *
 * Strictly zero float/double (safe under -mno-sse -mno-mmx -mno-avx KMD builds
 * and standalone host verification).
 */
#ifndef G7_DISP_HELPERS_H
#define G7_DISP_HELPERS_H

#if defined(_KERNEL_MODE) && defined(_MSC_VER) && !defined(__clang__)
typedef signed char        int8_t;
typedef unsigned char      uint8_t;
typedef short              int16_t;
typedef unsigned short     uint16_t;
typedef int                int32_t;
typedef unsigned int       uint32_t;
typedef long long          int64_t;
typedef unsigned long long uint64_t;
#else
#include <stddef.h>
#include <stdint.h>
#endif

/* ---- BAR2 Direct DCP Display & Hardware Cursor Register Map (+0x680..+0x6AC) ---- */
#define G7_DISP_REG_CAPS          0x680u /* RO: G7_DISP_CAP_* | (refresh_hz << 16) */
#define G7_DISP_REG_PANEL_SIZE    0x684u /* RO: (panel_w & 0xFFFF) | ((panel_h & 0xFFFF) << 16) */
#define G7_DISP_REG_NOTCH_ROWS    0x688u /* RO: notch_rows */
#define G7_DISP_REG_VSYNC_SEQ     0x68Cu /* RO: low 32 bits of vblank_seq */
#define G7_DISP_REG_VSYNC_PHASE_US 0x690u /* RO: microseconds since last VSync edge */
#define G7_CUR_REG_CTRL           0x694u /* RW: cursor control & dimensions */
#define G7_CUR_REG_POS            0x698u /* RW: (INT16)x | ((UINT32)(UINT16)(INT16)y << 16) */
#define G7_CUR_REG_SLAB_LO        0x69Cu /* RW: 128 KiB 16 KiB-aligned cursor slab GPA [31:0] */
#define G7_CUR_REG_SLAB_HI        0x6A0u /* RW: 128 KiB 16 KiB-aligned cursor slab GPA [63:32] */
#define G7_CUR_REG_KICK           0x6A4u /* WO: monotonic seq to kick instant cursor-only DCP update */
#define G7_DISP_REG_PRI_PITCH     0x6A8u /* RW: active primary stride in bytes (64 B aligned) */
#define G7_DISP_REG_PRI_OFFSET    0x6ACu /* RW: active primary byte offset inside LFB (64 B aligned) */

#define G7_DISP_CAP_DIRECT_DCP    (1u << 0)
#define G7_DISP_CAP_HW_CURSOR     (1u << 1)
#define G7_DISP_CAP_XRGB_IS_ALPHA (1u << 2)
#define G7_DISP_CAP_VSYNC_PHASE   (1u << 3)
#define G7_DISP_CAP_HZ_SHIFT      16u
#define G7_DISP_CAP_HZ_MASK       0xFFFF0000u

#define G7_CUR_CTRL_VISIBLE       (1u << 0)
#define G7_CUR_CTRL_PREMULT       (1u << 1)
#define G7_CUR_CTRL_SLOT_SHIFT    2u
#define G7_CUR_CTRL_SLOT_MASK     (1u << 2)
#define G7_CUR_CTRL_SHAPE_DIRTY   (1u << 3)
#define G7_CUR_CTRL_W_SHIFT       8u
#define G7_CUR_CTRL_H_SHIFT       16u

/* 128 KiB double-buffered cursor slab = 2 x 64 KiB slots (128x128 BGRA8888, stride 512). */
#define G7_CUR_MAX_DIM            64u
#define G7_CUR_SURF_DIM           128u
#define G7_CUR_SURF_PAD           32u
#define G7_CUR_SURF_STRIDE        (G7_CUR_SURF_DIM * 4u) /* 512 bytes */
#define G7_CUR_SLOT_BYTES         (G7_CUR_SURF_DIM * G7_CUR_SURF_STRIDE) /* 65536 bytes */
#define G7_CUR_SLAB_BYTES         (G7_CUR_SLOT_BYTES * 2u) /* 131072 bytes */
#define G7_CUR_SLAB_ALIGN         16384u

#define G7_CUR_FMT_MONO           1u
#define G7_CUR_FMT_COLOR          2u
#define G7_CUR_FMT_MASKED_COLOR   4u

#define G7_EDID_BYTES             128u

static inline uint32_t g7_primary_stride(uint32_t width) {
    return (width * 4u + 63u) & ~63u;
}

static inline uint32_t g7_cursor_pack_pos(int32_t x, int32_t y) {
    if (x < -32768) x = -32768;
    if (x >  32767) x =  32767;
    if (y < -32768) y = -32768;
    if (y >  32767) y =  32767;
    return ((uint32_t)(uint16_t)(int16_t)x) |
           (((uint32_t)(uint16_t)(int16_t)y) << 16);
}

/* Pure integer 128-byte EDID v1.3 synthesizer with valid checksum, physical
 * dimensions in mm (254 PPI Retina scale), CVT-RB DTD1, and Monitor Range Limits.
 * Returns 1 on success, 0 on invalid parameters. */
static inline int g7_build_edid_v13(uint32_t w, uint32_t h, uint32_t max_hz,
                                    uint8_t out[G7_EDID_BYTES]) {
    if (!out || w < 640u || h < 480u || w > 4095u || h > 4095u)
        return 0;
    if (max_hz < 60u || max_hz > 240u)
        max_hz = 60u;

    for (uint32_t i = 0u; i < G7_EDID_BYTES; ++i)
        out[i] = 0u;

    /* Standard EDID header: 00 FF FF FF FF FF FF 00 */
    for (uint32_t i = 1u; i <= 6u; ++i)
        out[i] = 0xFFu;

    /* Manufacturer ID "APP" = (1<<10)|(16<<5)|16 = 0x0610 (big-endian), Product 0xA050. */
    out[8]  = 0x06u;
    out[9]  = 0x10u;
    out[10] = 0x50u;
    out[11] = 0xA0u;
    out[16] = 0u;   /* Week unspecified */
    out[17] = 36u;  /* Year = 1990 + 36 = 2026 */
    out[18] = 1u;   /* EDID version 1 */
    out[19] = 3u;   /* EDID revision 3 */

    /* Physical size in mm (~254 PPI Apple Retina panels: 3456px -> 346 mm, 3024px -> 302 mm;
     * 224 PPI for smaller Air/compact scales: keep aspect exact and mm in [100..2000]). */
    uint32_t ppi = (w >= 3000u) ? 254u : ((w >= 2500u) ? 224u : ((w >= 1700u) ? 127u : 96u));
    uint32_t width_mm  = (uint32_t)(((uint64_t)w * 254ull + (uint64_t)(ppi * 5u)) /
                                    ((uint64_t)ppi * 10ull));
    uint32_t height_mm = (uint32_t)(((uint64_t)h * 254ull + (uint64_t)(ppi * 5u)) /
                                    ((uint64_t)ppi * 10ull));
    if (width_mm < 100u)  width_mm = 100u;
    if (height_mm < 100u) height_mm = 100u;
    if (width_mm > 2000u) width_mm = 2000u;
    if (height_mm > 2000u) height_mm = 2000u;

    /* Basic display parameters (EDID 1.3) */
    out[20] = 0x80u; /* Digital input */
    out[21] = (uint8_t)((width_mm + 5u) / 10u);
    out[22] = (uint8_t)((height_mm + 5u) / 10u);
    out[23] = 120u;  /* Gamma 2.20 */
    out[24] = 0x0Au; /* RGB color display + Preferred Timing Mode in DTD1 */

    /* Stock sRGB chromaticity coordinates */
    static const uint8_t srgb[10] = {
        0xEEu, 0x91u, 0xA3u, 0x54u, 0x4Cu, 0x99u, 0x26u, 0x0Fu, 0x50u, 0x54u
    };
    for (uint32_t i = 0u; i < 10u; ++i)
        out[25u + i] = srgb[i];

    /* Standard timings unused (0x0101 pairs) */
    for (uint32_t i = 38u; i < 54u; ++i)
        out[i] = 0x01u;

    /* DTD1 at offset 54: CVT-RB timing (hblank=160, vblank=33).
     * EDID 1.3 stores pixel clock in 16-bit 10 kHz units (max 655.35 MHz).
     * Use max_hz when it fits in 16 bits, else fall back to 60 Hz (WDDM VidPN
     * + Monitor Range Limits still advertise the full max_hz refresh rate). */
    uint32_t hblank = 160u;
    uint32_t vblank = 33u;
    uint32_t hfront = 48u;
    uint32_t hsync  = 32u;
    uint32_t vfront = 3u;
    uint32_t vsync  = 6u;
    uint64_t pclk_hz = (uint64_t)(w + hblank) * (uint64_t)(h + vblank) * (uint64_t)max_hz;
    uint64_t pclk_10k = (pclk_hz + 5000ull) / 10000ull;
    if (pclk_10k > 65535ull) {
        pclk_hz = (uint64_t)(w + hblank) * (uint64_t)(h + vblank) * 60ull;
        pclk_10k = (pclk_hz + 5000ull) / 10000ull;
    }
    if (pclk_10k > 65535ull) {
        hblank = 80u;
        vblank = 20u;
        hfront = 24u;
        hsync  = 16u;
        pclk_hz = (uint64_t)(w + hblank) * (uint64_t)(h + vblank) * 60ull;
        pclk_10k = (pclk_hz + 5000ull) / 10000ull;
        if (pclk_10k > 65535ull)
            pclk_10k = 65535ull;
    }
    if (pclk_10k == 0ull)
        pclk_10k = 1ull;

    uint8_t *dtd = out + 54u;
    dtd[0]  = (uint8_t)(pclk_10k & 0xFFu);
    dtd[1]  = (uint8_t)((pclk_10k >> 8) & 0xFFu);
    dtd[2]  = (uint8_t)(w & 0xFFu);
    dtd[3]  = (uint8_t)(hblank & 0xFFu);
    dtd[4]  = (uint8_t)((((w >> 8) & 0x0Fu) << 4) | ((hblank >> 8) & 0x0Fu));
    dtd[5]  = (uint8_t)(h & 0xFFu);
    dtd[6]  = (uint8_t)(vblank & 0xFFu);
    dtd[7]  = (uint8_t)((((h >> 8) & 0x0Fu) << 4) | ((vblank >> 8) & 0x0Fu));
    dtd[8]  = (uint8_t)(hfront & 0xFFu);
    dtd[9]  = (uint8_t)(hsync & 0xFFu);
    dtd[10] = (uint8_t)(((vfront & 0x0Fu) << 4) | (vsync & 0x0Fu));
    dtd[11] = 0u;
    dtd[12] = (uint8_t)(width_mm & 0xFFu);
    dtd[13] = (uint8_t)(height_mm & 0xFFu);
    dtd[14] = (uint8_t)((((width_mm >> 8) & 0x0Fu) << 4) | ((height_mm >> 8) & 0x0Fu));
    dtd[15] = 0u;
    dtd[16] = 0u;
    dtd[17] = 0x1Eu; /* Digital separate sync, +H, +V */

    /* Descriptor 2 (offset 72): Monitor Range Limits (tag 0xFD) */
    uint8_t *rng = out + 72u;
    rng[3] = 0xFDu;
    rng[5] = 60u;
    rng[6] = (uint8_t)((max_hz <= 255u) ? max_hz : 255u);
    rng[7] = 30u;  /* Min H rate kHz */
    {
        uint64_t max_h_khz = ((uint64_t)(h + 33u) * (uint64_t)max_hz + 999ull) / 1000ull + 10ull;
        if (max_h_khz < 120ull) max_h_khz = 120ull;
        if (max_h_khz > 255ull) max_h_khz = 255ull;
        rng[8] = (uint8_t)max_h_khz;
        uint64_t max_pclk_10m = ((uint64_t)(w + 160u) * (uint64_t)(h + 33u) *
                                 (uint64_t)max_hz + 9999999ull) / 10000000ull;
        if (max_pclk_10m < 30ull) max_pclk_10m = 30ull;
        if (max_pclk_10m > 255ull) max_pclk_10m = 255ull;
        rng[9] = (uint8_t)max_pclk_10m;
    }
    rng[10] = 0x00u; /* Default GTF */
    rng[11] = 0x0Au;
    for (uint32_t i = 12u; i < 18u; ++i)
        rng[i] = 0x20u;

    /* Descriptor 3 (offset 90): Monitor Name (tag 0xFC) = "Apple Retina\n" */
    static const uint8_t name[13] = {
        'A','p','p','l','e',' ','R','e','t','i','n','a','\n'
    };
    uint8_t *nm = out + 90u;
    nm[3] = 0xFCu;
    for (uint32_t i = 0u; i < 13u; ++i)
        nm[5u + i] = name[i];

    /* Descriptor 4 (offset 108): Dummy descriptor (tag 0x10) */
    out[108u + 3u] = 0x10u;

    /* Extension count = 0 and checksum byte 127 */
    out[126u] = 0u;
    uint32_t sum = 0u;
    for (uint32_t i = 0u; i < G7_EDID_BYTES - 1u; ++i)
        sum += out[i];
    out[127u] = (uint8_t)((0x100u - (sum & 0xFFu)) & 0xFFu);
    return 1;
}

static inline void g7_cur_outline_inverted(uint8_t *slot,
                                           const uint64_t invert_rows[G7_CUR_MAX_DIM],
                                           uint32_t width, uint32_t height) {
    for (uint32_t row = 0u; row < height; ++row) {
        uint64_t bits = invert_rows[row];
        if (bits == 0ull)
            continue;
        for (uint32_t col = 0u; col < width; ++col) {
            if ((bits & (1ull << col)) == 0ull)
                continue;
            for (int32_t dr = -1; dr <= 1; ++dr) {
                for (int32_t dc = -1; dc <= 1; ++dc) {
                    int32_t nr = (int32_t)row + dr;
                    int32_t nc = (int32_t)col + dc;
                    if (nr < 0 || nc < 0 || (uint32_t)nr >= height || (uint32_t)nc >= width)
                        continue;
                    uint32_t *dst_px = (uint32_t *)(slot +
                        ((size_t)(G7_CUR_SURF_PAD + (uint32_t)nr) * G7_CUR_SURF_STRIDE) +
                        ((size_t)(G7_CUR_SURF_PAD + (uint32_t)nc) * 4u));
                    if (*dst_px == 0u)
                        *dst_px = 0xFFFFFFFFu;
                }
            }
        }
    }
}

/* Convert WDDM Color / Monochrome / MaskedColor pointer shape into a 64 KiB
 * 128x128 BGRA8888 cursor slot at origin (32, 32) with transparent zero border.
 * Matches AuroraSilicon/AppleDisplayCursorCore outline semantics for inverted pixels.
 * Returns 1 on success, 0 on invalid arguments/format. */
static inline int g7_cursor_convert_shape(uint32_t fmt_flags,
                                          const void *pixels,
                                          uint32_t width, uint32_t height,
                                          uint32_t pitch,
                                          uint32_t x_hot, uint32_t y_hot,
                                          uint8_t slot_out[G7_CUR_SLOT_BYTES]) {
    if (!pixels || !slot_out)
        return 0;
    if (width == 0u || height == 0u || width > G7_CUR_MAX_DIM || height > G7_CUR_MAX_DIM ||
        x_hot >= width || y_hot >= height)
        return 0;
    if (fmt_flags != G7_CUR_FMT_MONO &&
        fmt_flags != G7_CUR_FMT_COLOR &&
        fmt_flags != G7_CUR_FMT_MASKED_COLOR)
        return 0;

    if (fmt_flags == G7_CUR_FMT_MONO) {
        if (pitch < (width + 7u) / 8u)
            return 0;
    } else {
        if (pitch < width * 4u)
            return 0;
    }

    /* Zero entire 64 KiB slot (guarantees 32-px transparent border & no stale pixels). */
    {
        uint64_t *z = (uint64_t *)slot_out;
        for (uint32_t i = 0u; i < G7_CUR_SLOT_BYTES / 8u; ++i)
            z[i] = 0ull;
    }

    if (fmt_flags == G7_CUR_FMT_COLOR) {
        const uint8_t *src = (const uint8_t *)pixels;
        for (uint32_t row = 0u; row < height; ++row) {
            const uint32_t *srow = (const uint32_t *)(src + (size_t)row * pitch);
            uint32_t *drow = (uint32_t *)(slot_out +
                ((size_t)(G7_CUR_SURF_PAD + row) * G7_CUR_SURF_STRIDE) +
                ((size_t)G7_CUR_SURF_PAD * 4u));
            for (uint32_t col = 0u; col < width; ++col)
                drow[col] = srow[col];
        }
        return 1;
    }

    uint64_t invert_rows[G7_CUR_MAX_DIM];
    for (uint32_t i = 0u; i < G7_CUR_MAX_DIM; ++i)
        invert_rows[i] = 0ull;
    int has_invert = 0;

    if (fmt_flags == G7_CUR_FMT_MONO) {
        const uint8_t *and_plane = (const uint8_t *)pixels;
        const uint8_t *xor_plane = and_plane + (size_t)height * pitch;
        for (uint32_t row = 0u; row < height; ++row) {
            const uint8_t *and_row = and_plane + (size_t)row * pitch;
            const uint8_t *xor_row = xor_plane + (size_t)row * pitch;
            uint32_t *drow = (uint32_t *)(slot_out +
                ((size_t)(G7_CUR_SURF_PAD + row) * G7_CUR_SURF_STRIDE) +
                ((size_t)G7_CUR_SURF_PAD * 4u));
            for (uint32_t col = 0u; col < width; ++col) {
                uint8_t bit = (uint8_t)(0x80u >> (col & 7u));
                uint8_t a = (and_row[col >> 3] & bit) ? 1u : 0u;
                uint8_t x = (xor_row[col >> 3] & bit) ? 1u : 0u;
                if (a == 0u && x == 0u) {
                    drow[col] = 0xFF000000u;
                } else if (a == 0u && x != 0u) {
                    drow[col] = 0xFFFFFFFFu;
                } else if (a != 0u && x != 0u) {
                    drow[col] = 0xFF000000u;
                    invert_rows[row] |= (1ull << col);
                    has_invert = 1;
                }
            }
        }
    } else {
        /* G7_CUR_FMT_MASKED_COLOR */
        const uint8_t *src = (const uint8_t *)pixels;
        for (uint32_t row = 0u; row < height; ++row) {
            const uint32_t *srow = (const uint32_t *)(src + (size_t)row * pitch);
            uint32_t *drow = (uint32_t *)(slot_out +
                ((size_t)(G7_CUR_SURF_PAD + row) * G7_CUR_SURF_STRIDE) +
                ((size_t)G7_CUR_SURF_PAD * 4u));
            for (uint32_t col = 0u; col < width; ++col) {
                uint32_t raw = srow[col];
                uint8_t mask = (uint8_t)(raw >> 24);
                if (mask == 0u) {
                    drow[col] = (raw & 0x00FFFFFFu) | 0xFF000000u;
                } else if ((raw & 0x00FFFFFFu) != 0u) {
                    drow[col] = 0xFF000000u;
                    invert_rows[row] |= (1ull << col);
                    has_invert = 1;
                }
            }
        }
    }

    if (has_invert)
        g7_cur_outline_inverted(slot_out, invert_rows, width, height);
    return 1;
}

typedef uint64_t __attribute__((aligned(1))) g7_u64_unaligned_t;

/* Fast 128-bit (2x64-bit) exact content fingerprint over 4 KiB aperture pages.
 * Unrolled 32 B/iter (4 QWORDs) for fast x86-64 JIT execution with zero false negatives. */
static inline void g7_2d_hash_pages(uint8_t *const *aperture,
                                    uint32_t first_page,
                                    uint32_t byte_off,
                                    uint32_t total_bytes,
                                    uint64_t *out_lo,
                                    uint64_t *out_hi) {
    uint64_t h0 = 0xCBF29CE484222325ULL ^ (uint64_t)total_bytes;
    uint64_t h1 = 0x9E3779B97F4A7C15ULL ^ ((uint64_t)total_bytes << 32);
    uint32_t done = 0u;
    uint32_t pg = first_page;
    uint32_t off = byte_off;

    while (done < total_bytes) {
        uint32_t chunk = 4096u - off;
        if (chunk > total_bytes - done)
            chunk = total_bytes - done;
        const uint8_t *p = aperture[pg] + off;
        uint32_t rem = chunk;

        while (rem >= 32u) {
            uint64_t w0 = *(const g7_u64_unaligned_t *)(p + 0u);
            uint64_t w1 = *(const g7_u64_unaligned_t *)(p + 8u);
            uint64_t w2 = *(const g7_u64_unaligned_t *)(p + 16u);
            uint64_t w3 = *(const g7_u64_unaligned_t *)(p + 24u);
            h0 = (h0 ^ w0) * 0x100000001B3ULL;
            h1 = (h1 ^ w1) * 0x100000001B3ULL;
            h0 = (h0 ^ w2) * 0x100000001B3ULL;
            h1 = (h1 ^ w3) * 0x100000001B3ULL;
            p += 32u;
            rem -= 32u;
        }
        while (rem >= 8u) {
            uint64_t w = *(const g7_u64_unaligned_t *)p;
            h0 = (h0 ^ w) * 0x100000001B3ULL;
            h1 = (h1 ^ (w >> 13) ^ (w << 51)) * 0x100000001B3ULL;
            p += 8u;
            rem -= 8u;
        }
        while (rem > 0u) {
            uint64_t b = (uint64_t)(*p++);
            h0 = (h0 ^ b) * 0x100000001B3ULL;
            h1 = (h1 ^ (b << 24)) * 0x100000001B3ULL;
            rem--;
        }

        done += chunk;
        pg++;
        off = 0u;
    }

    h0 ^= h1 >> 31;
    h1 ^= h0 >> 29;
    *out_lo = h0;
    *out_hi = h1;
}

#endif /* G7_DISP_HELPERS_H */
