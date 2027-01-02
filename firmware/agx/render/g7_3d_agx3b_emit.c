/* SPDX-License-Identifier: MIT */
/*
 * Glass7 Render3D v2 — Freestanding Pure-Integer ARM64 AGX3B Instruction Emitter.
 *
 * STRICT FREESTANDING C11:
 *   - ZERO float/double types or FP/NEON instructions.
 *   - ZERO libc headers or external symbol calls (no memcpy/memset/chkstk).
 */

#include "g7_3d_agx3b_emit.h"

/* ---- Freestanding Byte Helpers (no libc dependencies) ---- */

static void emit_zero(uint8_t *dst, uint32_t n)
{
    uint32_t i;
    for (i = 0u; i < n; ++i)
        dst[i] = 0u;
}

static void emit_copy(uint8_t *dst, const uint8_t *src, uint32_t n)
{
    uint32_t i;
    for (i = 0u; i < n; ++i)
        dst[i] = src[i];
}

static void emit_st_le16(uint8_t *dst, uint16_t v)
{
    dst[0] = (uint8_t)(v & 0xffu);
    dst[1] = (uint8_t)((v >> 8u) & 0xffu);
}

static void emit_st_le32(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t)(v & 0xffu);
    dst[1] = (uint8_t)((v >> 8u) & 0xffu);
    dst[2] = (uint8_t)((v >> 16u) & 0xffu);
    dst[3] = (uint8_t)((v >> 24u) & 0xffu);
}

static int valid_r32(uint16_t h)
{
    return (h <= G7_AGX3B_MAX_REG_HALF) && ((h & 1u) == 0u);
}

static int valid_r16(uint16_t h)
{
    return h <= (uint16_t)(G7_AGX3B_MAX_REG_HALF + 1u);
}

static void track_half(g7_agx3b_buf_t *b, uint16_t h, uint16_t width_halfs)
{
    uint16_t end = (uint16_t)(h + width_halfs);
    if (end > b->max_half)
        b->max_half = end;
}

static uint8_t *emit_reserve(g7_agx3b_buf_t *b, uint32_t n)
{
    uint8_t *p;
    if (b == NULL || b->err != 0)
        return NULL;
    if (n > b->cap || b->pos > b->cap - n) {
        b->err = -2;
        return NULL;
    }
    p = b->base + b->pos;
    b->pos += n;
    return p;
}

static int emit_bytes(g7_agx3b_buf_t *b, const uint8_t *src, uint32_t n)
{
    uint8_t *dst = emit_reserve(b, n);
    if (dst == NULL)
        return -1;
    emit_copy(dst, src, n);
    return 0;
}

/* ---- G15C AGX3B Code Container Builder (0x340 lead -> 0x3c0 entry) ---- */

static const uint8_t g_g15c_helper_terminal[16] = {
    0xf7u, 0x03u, 0xaau, 0x00u, 0x8fu, 0x02u, 0x54u, 0x01u,
    0x06u, 0x00u, 0x06u, 0x00u, 0x06u, 0x00u, 0x06u, 0x00u,
};

static void fill_nop06(uint8_t *dst, uint32_t n)
{
    uint32_t i;
    for (i = 0u; i + 2u <= n; i += 2u) {
        dst[i + 0u] = 0x06u;
        dst[i + 1u] = 0x00u;
    }
}

static void fill_g15c_helper_table(uint8_t *img, uint32_t base_off)
{
    /* G15C has 10 cores/cluster => 10 helper slots (0xa0..0x10) + 2 terminals. */
    uint32_t i;
    for (i = 0u; i < 10u; ++i) {
        uint8_t *rec = img + base_off + i * 0x10u;
        emit_zero(rec, 0x10u);
        rec[0] = 0x0fu;
        rec[2] = 0x54u;
        rec[3] = (uint8_t)((10u - i) * 0x10u);
        rec[10] = 0x06u;
        rec[12] = 0x06u;
        rec[14] = 0x06u;
    }
    emit_copy(img + base_off + 10u * 0x10u, g_g15c_helper_terminal, 16u);
    emit_copy(img + base_off + 11u * 0x10u, g_g15c_helper_terminal, 16u);
}

int g7_agx3b_begin(g7_agx3b_buf_t *b, uint8_t *out_buf, uint32_t out_cap)
{
    if (b == NULL || out_buf == NULL || out_cap < G7_AGX3B_ENTRY_OFFSET + 64u)
        return -1;
    b->base = out_buf;
    b->cap = out_cap;
    b->code_off = G7_AGX3B_ENTRY_OFFSET;
    b->pos = G7_AGX3B_ENTRY_OFFSET;
    b->max_half = 8u;
    b->err = 0;
    return 0;
}

int g7_agx3b_finish(g7_agx3b_buf_t *b, bool is_fragment, bool is_sampled,
                    uint32_t *out_total_bytes, uint32_t *out_main_bytes)
{
    uint32_t main_bytes;
    uint32_t padded_main;
    uint32_t block_size;
    uint32_t total_size;
    uint8_t *img;
    uint8_t *cprog;

    if (b == NULL || b->err != 0)
        return -1;

    g7_agx3b_emit_end(b);
    if (b->err != 0)
        return b->err;

    main_bytes = b->pos - b->code_off;
    padded_main = (main_bytes + 63u) & ~63u;
    block_size = G7_AGX3B_BLOCK_HDR_SIZE + G7_AGX3B_CONST_PROG_SIZE + padded_main;
    total_size = G7_AGX3B_CONTAINER_LEAD + block_size;
    if (total_size > b->cap) {
        b->err = -2;
        return -2;
    }

    img = b->base;

    /* Zero tail padding after stop word inside code block. */
    if (total_size > b->pos)
        emit_zero(img + b->pos, total_size - b->pos);

    /* 1. G15C 0x340 container lead. */
    emit_st_le32(img + 0x000u, G7_AGX3B_CONTAINER_LEAD);
    emit_zero(img + 0x004u, 0x03cu);
    fill_nop06(img + 0x040u, 0x1c0u);
    fill_g15c_helper_table(img, 0x100u);
    emit_copy(img + 0x200u, img + 0x100u, 0x100u);
    fill_nop06(img + 0x300u, 0x040u);

    /* 2. CODE block header at +0x340 (64 B). */
    emit_st_le32(img + G7_AGX3B_CONTAINER_LEAD, block_size);
    emit_zero(img + G7_AGX3B_CONTAINER_LEAD + 4u, G7_AGX3B_BLOCK_HDR_SIZE - 4u);

    /* 3. Constant program at +0x380 (64 B). */
    cprog = img + G7_AGX3B_CONTAINER_LEAD + G7_AGX3B_BLOCK_HDR_SIZE;
    fill_nop06(cprog, G7_AGX3B_CONST_PROG_SIZE);
    if (!is_fragment) {
        cprog[0] = 0x03u; cprog[1] = 0x00u; cprog[2] = 0x07u; cprog[3] = 0x00u;
        cprog[4] = 0x02u; cprog[5] = 0x00u; cprog[6] = 0x00u; cprog[7] = 0x00u;
        cprog[8] = 0x60u; cprog[9] = 0x00u; cprog[10] = 0x0eu; cprog[11] = 0x00u;
        cprog[12] = 0x00u; cprog[13] = 0x00u;
    } else if (is_sampled) {
        cprog[0] = 0x03u; cprog[1] = 0x00u; cprog[2] = 0x07u; cprog[3] = 0x00u;
        cprog[4] = 0x02u; cprog[5] = 0x00u; cprog[6] = 0x00u; cprog[7] = 0x00u;
        cprog[8] = 0x20u; cprog[9] = 0x00u; cprog[10] = 0x0eu; cprog[11] = 0x00u;
        cprog[12] = 0x00u; cprog[13] = 0x00u;
    } else {
        cprog[0] = 0x0eu; cprog[1] = 0x00u; cprog[2] = 0x00u; cprog[3] = 0x00u;
    }

    if (out_total_bytes != NULL)
        *out_total_bytes = total_size;
    if (out_main_bytes != NULL)
        *out_main_bytes = main_bytes;
    return 0;
}

/* ---- Control & Moves ---- */

void g7_agx3b_emit_nop(g7_agx3b_buf_t *b)
{
    static const uint8_t ins[2] = { 0x06u, 0x00u };
    (void)emit_bytes(b, ins, 2u);
}

void g7_agx3b_emit_end(g7_agx3b_buf_t *b)
{
    static const uint8_t ins[4] = { 0x0eu, 0x00u, 0x00u, 0x00u };
    (void)emit_bytes(b, ins, 4u);
}

void g7_agx3b_emit_ldimm32(g7_agx3b_buf_t *b, uint16_t dst_h, uint32_t imm)
{
    uint8_t ins[8];
    uint16_t w0, w1, w2, w3;

    if (!valid_r32(dst_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u);

    if (dst_h < 32u && imm < 128u) {
        ins[0] = (uint8_t)(0x0cu | ((dst_h >> 1u) << 4u));
        ins[1] = (uint8_t)imm;
        (void)emit_bytes(b, ins, 2u);
        return;
    }

    w0 = (uint16_t)(0x800cu | (((dst_h >> 1u) & 0xfu) << 4u) | ((imm & 0x7fu) << 8u));
    w1 = (uint16_t)(0x0002u | (((dst_h >> 5u) & 0x3u) << 6u) |
                    (((dst_h >> 7u) & 0x1u) << 3u) | (((imm >> 25u) & 0x7fu) << 9u));
    w2 = (uint16_t)((((imm >> 7u) & 0xfu) << 1u) | (((imm >> 11u) & 0x3u) << 10u));
    w3 = (uint16_t)(((imm >> 13u) & 0xfu) | (((imm >> 17u) & 0xffu) << 4u));
    emit_st_le16(&ins[0], w0);
    emit_st_le16(&ins[2], w1);
    emit_st_le16(&ins[4], w2);
    emit_st_le16(&ins[6], w3);
    (void)emit_bytes(b, ins, 8u);
}

void g7_agx3b_emit_copy_u32(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t uni_h)
{
    uint8_t ins[4] = { 0x0bu, 0x00u, 0x01u, 0x08u };
    if (!valid_r32(dst_h) || uni_h >= 64u || (uni_h & 1u) != 0u) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u);
    ins[0] |= (uint8_t)((dst_h & 0x1eu) << 3u);
    ins[1] |= (uint8_t)(uni_h & 0x7eu);
    ins[2] |= (uint8_t)((dst_h & 0x60u) << 1u);
    (void)emit_bytes(b, ins, 4u);
}

void g7_agx3b_emit_copy_r32(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src_h,
                            uint8_t wait_slot)
{
    uint8_t ins[4] = { 0x0bu, 0x00u, 0x01u, 0x00u };
    if (!valid_r32(dst_h) || !valid_r32(src_h) || wait_slot > 6u) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u);
    track_half(b, src_h, 2u);
    ins[0] |= (uint8_t)((dst_h & 0x1eu) << 3u);
    ins[1] |= (uint8_t)(src_h & 0x7eu);
    ins[2] |= (uint8_t)((dst_h & 0x60u) << 1u);
    ins[3] |= (uint8_t)((wait_slot & 7u) << 5u);
    (void)emit_bytes(b, ins, 4u);
}

void g7_agx3b_emit_stage_r32(g7_agx3b_buf_t *b, uint16_t stg_h, uint16_t src_h,
                             uint8_t wait_slot)
{
    /* copy staging_reg (slot=1), 4-byte compact form (stg_h < 32 even). */
    uint8_t ins[4] = { 0x0bu, 0x00u, 0x21u, 0x04u };
    if (stg_h >= 32u || (stg_h & 1u) != 0u || !valid_r32(src_h) || wait_slot > 6u) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, src_h, 2u);
    ins[0] |= (uint8_t)((stg_h & 0x1eu) << 3u);
    ins[1] |= (uint8_t)(src_h & 0x7eu);
    ins[3] |= (uint8_t)((wait_slot & 7u) << 5u);
    (void)emit_bytes(b, ins, 4u);
}

/* ---- Integer 32-bit ALU ---- */

void g7_agx3b_emit_iadd(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h)
{
    uint8_t ins[10] = { 0x9fu, 0x01u, 0x54u, 0x00u, 0x02u, 0x00u, 0x00u, 0xa8u, 0x11u, 0x05u };
    if (!valid_r32(dst_h) || !valid_r32(s0_h) || !valid_r32(s1_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u); track_half(b, s0_h, 2u); track_half(b, s1_h, 2u);
    ins[3] = (uint8_t)dst_h;
    ins[5] |= (uint8_t)((s0_h & 0x7eu) << 1u);
    ins[6] |= (uint8_t)((s0_h >> 7u) | ((s1_h & 0x3eu) << 2u));
    ins[7] |= (uint8_t)(s1_h >> 6u);
    (void)emit_bytes(b, ins, 10u);
}

void g7_agx3b_emit_iadd_imm8(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint8_t imm)
{
    uint8_t ins[10] = { 0x9fu, 0x01u, 0x54u, 0x00u, 0x02u, 0x00u, 0x00u, 0x88u, 0x11u, 0x04u };
    if (!valid_r32(dst_h) || !valid_r32(s0_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u); track_half(b, s0_h, 2u);
    ins[3] = (uint8_t)dst_h;
    ins[5] |= (uint8_t)((imm & 0x7fu) << 1u);
    ins[6] |= (uint8_t)((imm >> 7u) | ((s0_h & 0x3eu) << 2u));
    ins[7] |= (uint8_t)(s0_h >> 6u);
    (void)emit_bytes(b, ins, 10u);
}

void g7_agx3b_emit_isub(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h)
{
    uint8_t ins[10] = { 0x1fu, 0x01u, 0x54u, 0x00u, 0x02u, 0x00u, 0x00u, 0xa8u, 0x11u, 0x05u };
    if (!valid_r32(dst_h) || !valid_r32(s0_h) || !valid_r32(s1_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u); track_half(b, s0_h, 2u); track_half(b, s1_h, 2u);
    ins[3] = (uint8_t)dst_h;
    ins[5] |= (uint8_t)((s0_h & 0x7eu) << 1u);
    ins[6] |= (uint8_t)((s0_h >> 7u) | ((s1_h & 0x3eu) << 2u));
    ins[7] |= (uint8_t)(s1_h >> 6u);
    (void)emit_bytes(b, ins, 10u);
}

void g7_agx3b_emit_imul(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h)
{
    uint8_t ins[12] = { 0x9fu, 0x00u, 0x54u, 0x00u, 0x02u, 0x00u,
                        0x00u, 0x00u, 0xd0u, 0x20u, 0x0au, 0x00u };
    if (!valid_r32(dst_h) || !valid_r32(s0_h) || !valid_r32(s1_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u); track_half(b, s0_h, 2u); track_half(b, s1_h, 2u);
    ins[3] = (uint8_t)dst_h;
    ins[5] |= (uint8_t)((s0_h & 0x7eu) << 1u);
    ins[6] |= (uint8_t)((s0_h >> 7u) | ((s1_h & 0x3eu) << 2u));
    ins[7] |= (uint8_t)(s1_h >> 6u);
    (void)emit_bytes(b, ins, 12u);
}

void g7_agx3b_emit_imadd(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t m0_h,
                         uint16_t m1_h, uint16_t add_h)
{
    uint8_t ins[12] = { 0x9fu, 0x00u, 0x54u, 0x00u, 0x02u, 0x00u,
                        0x00u, 0x00u, 0xd0u, 0x21u, 0x2au, 0x00u };
    if (!valid_r32(dst_h) || !valid_r32(m0_h) || !valid_r32(m1_h) || !valid_r32(add_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u); track_half(b, m0_h, 2u);
    track_half(b, m1_h, 2u); track_half(b, add_h, 2u);
    ins[3] = (uint8_t)dst_h;
    ins[5] |= (uint8_t)((m0_h & 0x7eu) << 1u);
    ins[6] |= (uint8_t)((m0_h >> 7u) | ((m1_h & 0x3eu) << 2u));
    ins[7] |= (uint8_t)((m1_h >> 6u) | ((add_h & 0x1eu) << 3u));
    ins[8] |= (uint8_t)(add_h >> 5u);
    (void)emit_bytes(b, ins, 12u);
}

static void emit_bitop2(g7_agx3b_buf_t *b, const uint8_t canon[10],
                        uint16_t dst_h, uint16_t s0_h, uint16_t s1_h)
{
    uint8_t ins[10];
    if (!valid_r32(dst_h) || !valid_r32(s0_h) || !valid_r32(s1_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u); track_half(b, s0_h, 2u); track_half(b, s1_h, 2u);
    emit_copy(ins, canon, 10u);
    ins[0] |= (uint8_t)((dst_h & 0x1eu) << 3u);
    ins[1] |= (uint8_t)(s0_h & 0x7eu);
    ins[2] |= (uint8_t)((dst_h & 0x60u) << 1u);
    ins[3] |= (uint8_t)(s1_h & 0x7eu);
    (void)emit_bytes(b, ins, 10u);
}

void g7_agx3b_emit_bit_and(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h)
{
    static const uint8_t c[10] = { 0x0bu, 0x01u, 0x07u, 0x01u, 0x00u,
                                   0x00u, 0x00u, 0x00u, 0x00u, 0x00u };
    emit_bitop2(b, c, dst_h, s0_h, s1_h);
}

void g7_agx3b_emit_bit_or(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h)
{
    static const uint8_t c[10] = { 0x0bu, 0x01u, 0x07u, 0x01u, 0x02u,
                                   0x08u, 0x00u, 0x00u, 0x00u, 0x00u };
    emit_bitop2(b, c, dst_h, s0_h, s1_h);
}

void g7_agx3b_emit_bit_xor(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h)
{
    static const uint8_t c[10] = { 0x0bu, 0x01u, 0x06u, 0x01u, 0x02u,
                                   0x08u, 0x00u, 0x00u, 0x00u, 0x00u };
    emit_bitop2(b, c, dst_h, s0_h, s1_h);
}

void g7_agx3b_emit_bit_not(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h)
{
    uint8_t ins[10] = { 0x0bu, 0x01u, 0x06u, 0x00u, 0x01u,
                        0x08u, 0x00u, 0x00u, 0x00u, 0x00u };
    if (!valid_r32(dst_h) || !valid_r32(s0_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u); track_half(b, s0_h, 2u);
    ins[0] |= (uint8_t)((dst_h & 0x1eu) << 3u);
    ins[1] |= (uint8_t)(s0_h & 0x7eu);
    ins[2] |= (uint8_t)((dst_h & 0x60u) << 1u);
    (void)emit_bytes(b, ins, 10u);
}

void g7_agx3b_emit_sll(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h)
{
    uint8_t ins[12] = { 0x27u, 0x00u, 0x54u, 0x00u, 0x02u, 0x00u,
                        0x00u, 0x00u, 0xf0u, 0x10u, 0x05u, 0x00u };
    if (!valid_r32(dst_h) || !valid_r32(s0_h) || !valid_r32(s1_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u); track_half(b, s0_h, 2u); track_half(b, s1_h, 2u);
    ins[3] = (uint8_t)dst_h;
    ins[5] |= (uint8_t)((s0_h & 0x7eu) << 1u);
    ins[6] |= (uint8_t)((s0_h >> 7u) | ((s1_h & 0x3eu) << 2u));
    ins[7] |= (uint8_t)(s1_h >> 6u);
    (void)emit_bytes(b, ins, 12u);
}

void g7_agx3b_emit_lsr(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h)
{
    uint8_t ins[12] = { 0xa7u, 0x00u, 0x54u, 0x00u, 0x02u, 0x00u,
                        0x00u, 0x00u, 0xf0u, 0x10u, 0x05u, 0x00u };
    if (!valid_r32(dst_h) || !valid_r32(s0_h) || !valid_r32(s1_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u); track_half(b, s0_h, 2u); track_half(b, s1_h, 2u);
    ins[3] = (uint8_t)dst_h;
    ins[5] |= (uint8_t)((s0_h & 0x7eu) << 1u);
    ins[6] |= (uint8_t)((s0_h >> 7u) | ((s1_h & 0x3eu) << 2u));
    ins[7] |= (uint8_t)(s1_h >> 6u);
    (void)emit_bytes(b, ins, 12u);
}

void g7_agx3b_emit_asr(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h)
{
    uint8_t ins[10] = { 0xa7u, 0x01u, 0x54u, 0x00u, 0x02u,
                        0x00u, 0x00u, 0x18u, 0xe2u, 0x00u };
    if (!valid_r32(dst_h) || !valid_r32(s0_h) || !valid_r32(s1_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u); track_half(b, s0_h, 2u); track_half(b, s1_h, 2u);
    ins[3] = (uint8_t)dst_h;
    ins[5] |= (uint8_t)((s0_h & 0x7eu) << 1u);
    ins[6] |= (uint8_t)((s0_h >> 7u) | ((s1_h & 0x3eu) << 2u));
    ins[7] |= (uint8_t)(s1_h >> 6u);
    (void)emit_bytes(b, ins, 10u);
}

void g7_agx3b_emit_isel(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t c0_h,
                        uint16_t c1_h, uint16_t t_h, uint16_t f_h, uint8_t icond)
{
    /* AGX3B isel ep=27: ins[1]=0x01, ins[3]=0x01 (zero source hints/kills),
     * ins[4]=0x02/0x06 and ins[8]=0x00 select live GPR bank (f72=2, f89=2). */
    uint8_t ins[10] = { 0x02u, 0x01u, 0x07u, 0x01u, 0x02u,
                        0x00u, 0x05u, 0x00u, 0x00u, 0x00u };
    if (!valid_r32(dst_h) || !valid_r32(c0_h) || !valid_r32(c1_h) ||
        !valid_r32(t_h) || !valid_r32(f_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    switch (icond) {
    case G7_AGX3B_ICOND_ULT: ins[4] = 0x02u; ins[6] = 0x05u; break;
    case G7_AGX3B_ICOND_UGT: ins[4] = 0x02u; ins[6] = 0x04u; break;
    case G7_AGX3B_ICOND_EQ:  ins[4] = 0x06u; ins[6] = 0x07u; break;
    case G7_AGX3B_ICOND_SLT: ins[4] = 0x02u; ins[6] = 0x07u; break;
    case G7_AGX3B_ICOND_SGT: ins[4] = 0x02u; ins[6] = 0x06u; break;
    default:
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u); track_half(b, c0_h, 2u); track_half(b, c1_h, 2u);
    track_half(b, t_h, 2u); track_half(b, f_h, 2u);
    ins[0] |= (uint8_t)((dst_h & 0x1eu) << 3u);
    ins[1] |= (uint8_t)(c0_h & 0x7eu);
    ins[2] |= (uint8_t)((dst_h & 0x60u) << 1u);
    ins[3] |= (uint8_t)(c1_h & 0x7eu);
    ins[5] |= (uint8_t)(t_h & 0x7eu);
    ins[9] |= (uint8_t)(f_h & 0x7eu);
    (void)emit_bytes(b, ins, 10u);
}

/* ---- Float 32-bit ALU & Conversions ---- */

void g7_agx3b_emit_fadd(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h)
{
    uint8_t ins[4] = { 0x09u, 0x01u, 0x00u, 0x01u };
    if (!valid_r32(dst_h) || !valid_r32(s0_h) || !valid_r32(s1_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u); track_half(b, s0_h, 2u); track_half(b, s1_h, 2u);
    ins[0] |= (uint8_t)((dst_h & 0x1eu) << 3u);
    ins[1] |= (uint8_t)(s1_h & 0x7eu);
    ins[2] |= (uint8_t)((dst_h & 0x60u) << 1u);
    ins[3] |= (uint8_t)(s0_h & 0x7eu);
    (void)emit_bytes(b, ins, 4u);
}

void g7_agx3b_emit_fadd_mod(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h,
                            uint16_t s1_h, uint32_t fmods)
{
    uint8_t ins[10] = { 0x09u, 0x01u, 0x04u, 0x01u, 0x02u,
                        0x00u, 0x00u, 0x00u, 0x00u, 0x00u };
    if (!valid_r32(dst_h) || !valid_r32(s0_h) || !valid_r32(s1_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u); track_half(b, s0_h, 2u); track_half(b, s1_h, 2u);
    ins[0] |= (uint8_t)((dst_h & 0x1eu) << 3u);
    ins[1] |= (uint8_t)(s1_h & 0x7eu);
    ins[2] |= (uint8_t)((dst_h & 0x60u) << 1u);
    ins[3] |= (uint8_t)(s0_h & 0x7eu);
    if ((fmods & G7_AGX3B_FMOD_S0_NEG) != 0u) ins[5] |= 0x08u;
    if ((fmods & G7_AGX3B_FMOD_S1_NEG) != 0u) ins[6] |= 0x02u;
    if ((fmods & G7_AGX3B_FMOD_SAT)    != 0u) ins[7] |= 0x02u;
    if ((fmods & G7_AGX3B_FMOD_S1_ABS) != 0u) ins[8] |= 0x01u;
    if ((fmods & G7_AGX3B_FMOD_S0_ABS) != 0u) ins[8] |= 0x02u;
    (void)emit_bytes(b, ins, 10u);
}

void g7_agx3b_emit_fmul(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h)
{
    uint8_t ins[4] = { 0x09u, 0x01u, 0x01u, 0x01u };
    if (!valid_r32(dst_h) || !valid_r32(s0_h) || !valid_r32(s1_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u); track_half(b, s0_h, 2u); track_half(b, s1_h, 2u);
    ins[0] |= (uint8_t)((dst_h & 0x1eu) << 3u);
    ins[1] |= (uint8_t)(s1_h & 0x7eu);
    ins[2] |= (uint8_t)((dst_h & 0x60u) << 1u);
    ins[3] |= (uint8_t)(s0_h & 0x7eu);
    (void)emit_bytes(b, ins, 4u);
}

void g7_agx3b_emit_ffma(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t m0_h,
                        uint16_t m1_h, uint16_t add_h)
{
    uint8_t ins[6] = { 0x09u, 0x01u, 0x06u, 0x01u, 0x00u, 0x00u };
    if (!valid_r32(dst_h) || !valid_r32(m0_h) || !valid_r32(m1_h) || !valid_r32(add_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u); track_half(b, m0_h, 2u);
    track_half(b, m1_h, 2u); track_half(b, add_h, 2u);
    ins[0] |= (uint8_t)((dst_h & 0x1eu) << 3u);
    ins[1] |= (uint8_t)(m1_h & 0x7eu);
    ins[2] |= (uint8_t)((dst_h & 0x60u) << 1u);
    ins[3] |= (uint8_t)(m0_h & 0x7eu);
    ins[5] |= (uint8_t)(add_h & 0x7eu);
    (void)emit_bytes(b, ins, 6u);
}

void g7_agx3b_emit_fmin(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h)
{
    uint8_t ins[6] = { 0x02u, 0x01u, 0x06u, 0x01u, 0x01u, 0x00u };
    if (!valid_r32(dst_h) || !valid_r32(s0_h) || !valid_r32(s1_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u); track_half(b, s0_h, 2u); track_half(b, s1_h, 2u);
    ins[0] |= (uint8_t)((dst_h & 0x1eu) << 3u);
    ins[1] |= (uint8_t)(s0_h & 0x7eu);
    ins[2] |= (uint8_t)((dst_h & 0x60u) << 1u);
    ins[3] |= (uint8_t)(s1_h & 0x7eu);
    (void)emit_bytes(b, ins, 6u);
}

void g7_agx3b_emit_fmax(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h)
{
    uint8_t ins[6] = { 0x02u, 0x01u, 0x06u, 0x01u, 0x00u, 0x00u };
    if (!valid_r32(dst_h) || !valid_r32(s0_h) || !valid_r32(s1_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u); track_half(b, s0_h, 2u); track_half(b, s1_h, 2u);
    ins[0] |= (uint8_t)((dst_h & 0x1eu) << 3u);
    ins[1] |= (uint8_t)(s0_h & 0x7eu);
    ins[2] |= (uint8_t)((dst_h & 0x60u) << 1u);
    ins[3] |= (uint8_t)(s1_h & 0x7eu);
    (void)emit_bytes(b, ins, 6u);
}

void g7_agx3b_emit_fsel(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t c0_h,
                        uint16_t c1_h, uint16_t t_h, uint16_t f_h, uint8_t fcond)
{
    uint8_t ins[10] = { 0x02u, 0x01u, 0x07u, 0x01u, 0x02u,
                        0x00u, 0x03u, 0x00u, 0x00u, 0x00u };
    if (!valid_r32(dst_h) || !valid_r32(c0_h) || !valid_r32(c1_h) ||
        !valid_r32(t_h) || !valid_r32(f_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    switch (fcond) {
    case G7_AGX3B_FCOND_EQ: ins[4] = 0x06u; ins[6] = 0x00u; break;
    case G7_AGX3B_FCOND_LT: ins[4] = 0x02u; ins[6] = 0x03u; break;
    case G7_AGX3B_FCOND_GT: ins[4] = 0x02u; ins[6] = 0x02u; break;
    case G7_AGX3B_FCOND_GE: ins[4] = 0x06u; ins[6] = 0x02u; break;
    case G7_AGX3B_FCOND_LE: ins[4] = 0x06u; ins[6] = 0x03u; break;
    default:
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u); track_half(b, c0_h, 2u); track_half(b, c1_h, 2u);
    track_half(b, t_h, 2u); track_half(b, f_h, 2u);
    ins[0] |= (uint8_t)((dst_h & 0x1eu) << 3u);
    ins[1] |= (uint8_t)(c0_h & 0x7eu);
    ins[2] |= (uint8_t)((dst_h & 0x60u) << 1u);
    ins[3] |= (uint8_t)(c1_h & 0x7eu);
    ins[5] |= (uint8_t)(t_h & 0x7eu);
    ins[9] |= (uint8_t)(f_h & 0x7eu);
    (void)emit_bytes(b, ins, 10u);
}

static void emit_funop10(g7_agx3b_buf_t *b, const uint8_t canon[10],
                         uint16_t dst_h, uint16_t src_h)
{
    uint8_t ins[10];
    if (!valid_r32(dst_h) || !valid_r32(src_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u); track_half(b, src_h, 2u);
    emit_copy(ins, canon, 10u);
    ins[3] |= (uint8_t)dst_h;
    ins[5] |= (uint8_t)((src_h & 0x7eu) << 1u);
    (void)emit_bytes(b, ins, 10u);
}

void g7_agx3b_emit_frcp(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src_h)
{
    static const uint8_t c[10] = { 0xafu, 0x00u, 0x54u, 0x00u, 0x02u,
                                   0x00u, 0x00u, 0x48u, 0x20u, 0x00u };
    emit_funop10(b, c, dst_h, src_h);
}

void g7_agx3b_emit_frsqrt(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src_h)
{
    static const uint8_t c[10] = { 0xafu, 0x01u, 0x54u, 0x00u, 0x02u,
                                   0x00u, 0x90u, 0x40u, 0x00u, 0x00u };
    emit_funop10(b, c, dst_h, src_h);
}

void g7_agx3b_emit_ffloor(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src_h)
{
    static const uint8_t c[10] = { 0x2fu, 0x00u, 0x54u, 0x00u, 0x02u,
                                   0x00u, 0x90u, 0x40u, 0x02u, 0x00u };
    emit_funop10(b, c, dst_h, src_h);
}

void g7_agx3b_emit_flog2(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src_h)
{
    static const uint8_t c[10] = { 0x2fu, 0x02u, 0x54u, 0x00u, 0x02u,
                                   0x00u, 0x90u, 0x40u, 0x00u, 0x00u };
    emit_funop10(b, c, dst_h, src_h);
}

void g7_agx3b_emit_fexp2(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src_h)
{
    static const uint8_t c[10] = { 0xafu, 0x02u, 0x54u, 0x00u, 0x02u,
                                   0x00u, 0x90u, 0x40u, 0x00u, 0x00u };
    emit_funop10(b, c, dst_h, src_h);
}

void g7_agx3b_emit_u32_to_f32(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src_h)
{
    uint8_t ins[8] = { 0xa7u, 0x07u, 0x54u, 0x00u, 0x02u, 0x00u, 0x8cu, 0x20u };
    if (!valid_r32(dst_h) || !valid_r32(src_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u); track_half(b, src_h, 2u);
    ins[3] |= (uint8_t)dst_h;
    ins[5] |= (uint8_t)((src_h & 0x7eu) << 1u);
    (void)emit_bytes(b, ins, 8u);
}

void g7_agx3b_emit_i32_to_f32(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src_h)
{
    uint8_t ins[8] = { 0xa7u, 0x07u, 0x54u, 0x00u, 0x02u, 0x00u, 0x8cu, 0x60u };
    if (!valid_r32(dst_h) || !valid_r32(src_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u); track_half(b, src_h, 2u);
    ins[3] |= (uint8_t)dst_h;
    ins[5] |= (uint8_t)((src_h & 0x7eu) << 1u);
    (void)emit_bytes(b, ins, 8u);
}

void g7_agx3b_emit_f32_to_u32(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src_h)
{
    static const uint8_t c[10] = { 0x27u, 0x07u, 0x54u, 0x00u, 0x02u,
                                   0x00u, 0x94u, 0x08u, 0x02u, 0x00u };
    emit_funop10(b, c, dst_h, src_h);
}

void g7_agx3b_emit_f32_to_i32(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src_h)
{
    static const uint8_t c[10] = { 0x27u, 0x07u, 0x54u, 0x00u, 0x02u,
                                   0x00u, 0x94u, 0x48u, 0x03u, 0x00u };
    emit_funop10(b, c, dst_h, src_h);
}

/* ---- System Regs, Device Loads, Varyings, Sampling, Tilebuffer & Coverage ---- */

void g7_agx3b_emit_rld_vertex_id(g7_agx3b_buf_t *b, uint16_t dst_h, uint8_t slot)
{
    /* rld dst32, SR51 (0xdd), slot 1 or 2. */
    uint8_t ins[4] = { 0x0cu, 0xddu, 0x10u, 0x06u };
    if (!valid_r32(dst_h) || slot < 1u || slot > 2u) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u);
    ins[0] |= (uint8_t)((dst_h & 0x1eu) << 3u);
    ins[2] |= (uint8_t)((dst_h & 0x60u) << 1u);
    if (slot == 2u)
        ins[3] = 0x26u;
    (void)emit_bytes(b, ins, 4u);
}

void g7_agx3b_emit_rld_cov1x(g7_agx3b_buf_t *b, uint16_t dst_h, uint8_t slot)
{
    /* rld dst16 (even half), SR2 (get_coverage_1x_agx3), slot 1..6.
     * Caller should clear upper half (ldimm32 dst_h, 0) before invoking. */
    uint8_t ins[4] = { 0x04u, 0x84u, 0x10u, 0x06u };
    if (!valid_r32(dst_h) || slot < 1u || slot > 6u) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u);
    ins[0] |= (uint8_t)((dst_h & 0x1eu) << 3u);
    ins[2] |= (uint8_t)((dst_h & 0x60u) << 1u);
    ins[3] |= (uint8_t)(((slot - 1u) & 7u) << 5u);
    (void)emit_bytes(b, ins, 4u);
}

void g7_agx3b_emit_lddev_reg(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t base64_h,
                             uint16_t idx32_h, uint8_t mask, uint8_t slot,
                             uint8_t wait_mask)
{
    /* 14-byte AGX3B lddev: GPR64 base + GPR32 byte offset, W32, mask=1 or 15. */
    uint8_t ins[14] = { 0x67u, 0x00u, 0x54u, 0x00u, 0x00u, 0x00u, 0x20u,
                        0x00u, 0x11u, 0x00u, 0x00u, 0x40u, 0x62u, 0x00u };
    uint8_t sl;
    uint16_t span = (mask == 15u) ? 8u : 2u;
    if (!valid_r32(dst_h) || !valid_r32(base64_h) || !valid_r32(idx32_h) ||
        (uint16_t)(dst_h + span) > 128u || (uint16_t)(base64_h + 4u) > 128u ||
        (mask != 1u && mask != 15u) || slot < 1u || slot > 6u || wait_mask >= 64u) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, span);
    track_half(b, base64_h, 4u);
    track_half(b, idx32_h, 2u);
    if (mask == 15u)
        ins[8] |= 0x06u;
    ins[1] |= (uint8_t)((wait_mask & 0x0fu) << 4u);
    ins[2] |= (uint8_t)((wait_mask >> 4u) & 0x03u);
    ins[3] |= (uint8_t)dst_h;
    ins[4] |= (uint8_t)(base64_h >> 1u);
    ins[5] |= (uint8_t)(idx32_h >> 1u);
    sl = (uint8_t)(slot - 1u);
    ins[8] |= (uint8_t)((sl & 0x03u) << 6u);
    ins[9] |= (uint8_t)((sl >> 2u) & 0x01u);
    (void)emit_bytes(b, ins, 14u);
}

void g7_agx3b_emit_lddev_imm(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t base64_h,
                             int16_t byte_off, uint8_t mask, uint8_t slot,
                             uint8_t wait_mask)
{
    /* 14-byte AGX3B lddev: GPR64 base + signed 16-bit byte_off, W32, mask=1/3/15. */
    uint8_t ins[14] = { 0x67u, 0x00u, 0x54u, 0x00u, 0x00u, 0x00u, 0x00u,
                        0x00u, 0x11u, 0x00u, 0x00u, 0x40u, 0x22u, 0x00u };
    uint16_t uoff = (uint16_t)byte_off;
    uint8_t sl;
    uint16_t span = (mask == 15u) ? 8u : ((mask == 3u) ? 4u : 2u);
    if (!valid_r32(dst_h) || !valid_r32(base64_h) ||
        (uint16_t)(dst_h + span) > 128u || (uint16_t)(base64_h + 4u) > 128u ||
        (mask != 1u && mask != 3u && mask != 15u) || slot < 1u || slot > 6u || wait_mask >= 64u) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, span);
    track_half(b, base64_h, 4u);
    if (mask == 3u)       ins[8] |= 0x08u;
    else if (mask == 15u) ins[8] |= 0x06u;
    ins[1] |= (uint8_t)((wait_mask & 0x0fu) << 4u);
    ins[2] |= (uint8_t)((wait_mask >> 4u) & 0x03u);
    ins[3] |= (uint8_t)dst_h;
    ins[4] |= (uint8_t)(base64_h >> 1u);
    sl = (uint8_t)(slot - 1u);
    ins[8] |= (uint8_t)((sl & 0x03u) << 6u);
    ins[9] |= (uint8_t)(((sl >> 2u) & 0x01u) | ((uoff & 0x07u) << 5u));
    ins[10] |= (uint8_t)((uoff >> 3u) & 0xffu);
    ins[11] |= (uint8_t)((uoff >> 11u) & 0x1fu);
    (void)emit_bytes(b, ins, 14u);
}

void g7_agx3b_emit_uvsw(g7_agx3b_buf_t *b, uint16_t stg_h, uint16_t uvs_idx,
                        uint8_t wait_mask)
{
    uint8_t ins[8] = { 0x57u, 0x06u, 0x54u, 0x00u, 0x00u, 0x40u, 0x48u, 0x00u };
    if (stg_h >= 32u || (stg_h & 1u) != 0u || uvs_idx >= 64u || wait_mask >= 64u) {
        if (b != NULL) b->err = -3;
        return;
    }
    ins[1] |= (uint8_t)((wait_mask & 0x0fu) << 4u);
    ins[2] |= (uint8_t)((wait_mask >> 4u) & 0x03u);
    ins[3] |= (uint8_t)stg_h;
    ins[4] |= (uint8_t)((uvs_idx & 0x07u) << 5u);
    ins[5] |= (uint8_t)((uvs_idx >> 3u) & 0x07u);
    (void)emit_bytes(b, ins, 8u);
}

void g7_agx3b_emit_rhw_interp(g7_agx3b_buf_t *b, uint16_t dst_h)
{
    /* AGX3B projective RHW interpolation (cf 0, f11=1, f54=1), matching Mesa
     * agx3_vary_projective_rhw / ffp_ps +0x06. */
    uint8_t ins[10] = { 0x2fu, 0x05u, 0x54u, 0x00u, 0x03u,
                        0x00u, 0x04u, 0x02u, 0x10u, 0x00u };
    if (!valid_r32(dst_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u);
    ins[3] = (uint8_t)dst_h;
    (void)emit_bytes(b, ins, 10u);
}

void g7_agx3b_emit_persp_rcp(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src_h)
{
    /* AGX3B perspective reciprocal (f11=1, f42=6, f43=2, f57=1), matching Mesa
     * agx_persp_rcp_agx3 / ffp_ps +0x10. */
    uint8_t ins[10] = { 0xafu, 0x00u, 0x54u, 0x00u, 0x03u,
                        0x00u, 0x00u, 0x48u, 0x20u, 0x01u };
    if (!valid_r32(dst_h) || !valid_r32(src_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u);
    track_half(b, src_h, 2u);
    ins[3] = (uint8_t)dst_h;
    ins[5] = (uint8_t)((src_h & 0x7eu) << 1u);
    ins[6] = (uint8_t)(src_h >> 7u);
    (void)emit_bytes(b, ins, 10u);
}

void g7_agx3b_emit_f32interp(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t cf_idx,
                             bool perspective)
{
    uint8_t ins[10] = { 0x2fu, 0x05u, 0x54u, 0x00u, 0x02u,
                        0x00u, 0x00u, 0x02u, 0x10u, 0x00u };
    if (!valid_r32(dst_h) || cf_idx >= 64u) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u);
    if (perspective)
        ins[4] = 0x03u;
    ins[3] |= (uint8_t)dst_h;
    ins[5] |= (uint8_t)((cf_idx & 0x3fu) << 1u);
    (void)emit_bytes(b, ins, 10u);
}

void g7_agx3b_emit_persp_mul_ex(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t raw_h,
                                uint16_t rcp_h, uint16_t cf_idx, bool kill_rcp)
{
    /* AGX3B f32mul.ep4 perspective divide (raw_h * rcp_h with varying index cf_idx,
     * setting f46=1 on final divide to release rcp_h), matching Mesa agx3_fltnorm_core.c. */
    uint8_t ins[8] = { 0x09u, 0x01u, (uint8_t)(kill_rcp ? 0x3fu : 0x2fu), 0x01u,
                       0x00u, 0x00u, 0x00u, 0x00u };
    if (!valid_r32(dst_h) || !valid_r32(raw_h) || !valid_r32(rcp_h) || cf_idx >= 64u) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u);
    track_half(b, raw_h, 2u);
    track_half(b, rcp_h, 2u);
    ins[0] |= (uint8_t)((dst_h & 0x1eu) << 3u);
    ins[1] |= (uint8_t)(raw_h & 0x7eu);
    ins[2] |= (uint8_t)((dst_h & 0x60u) << 1u);
    ins[3] |= (uint8_t)(rcp_h & 0x7eu);
    ins[5]  = (uint8_t)(cf_idx & 0x3fu);
    (void)emit_bytes(b, ins, 8u);
}

void g7_agx3b_emit_persp_mul(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t raw_h,
                             uint16_t rcp_h, uint16_t cf_idx)
{
    g7_agx3b_emit_persp_mul_ex(b, dst_h, raw_h, rcp_h, cf_idx, false);
}

void g7_agx3b_emit_cem_calc(g7_agx3b_buf_t *b, uint16_t dst_h,
                            uint16_t x_h, uint16_t y_h, uint16_t z_h,
                            uint8_t axis)
{
    /* 12-byte AGX3B Cube Environment Map projection (cem_calc ep0):
     *   axis=0: dst_h = major-axis magnitude, dst_h+2 = packed cube face index
     *   axis=1: dst_h = face U numerator
     *   axis=2: dst_h = face V numerator
     * Matches Mesa agx3_tex_cube_cem_calc_to(AGX_ISA_ENCODING_AGX3B, ...). */
    uint8_t ins[12] = { 0x17u, 0x01u, 0x54u, 0x00u, 0x03u, 0x00u,
                        0x01u, 0x02u, 0x54u, 0x21u, 0x92u, 0x00u };
    if (!valid_r32(dst_h) || !valid_r32(x_h) || !valid_r32(y_h) || !valid_r32(z_h) ||
        axis > 2u || (axis == 0u && (uint16_t)(dst_h + 4u) > 128u)) {
        if (b != NULL) b->err = -3;
        return;
    }
    if (axis == 2u) {
        ins[6] = 0x00u;
        ins[7] = 0x00u;
        ins[8] = 0x50u;
    }
    track_half(b, dst_h, (axis == 0u) ? 4u : 2u);
    track_half(b, x_h, 2u);
    track_half(b, y_h, 2u);
    track_half(b, z_h, 2u);
    ins[3]  = (uint8_t)(dst_h >> 1u);
    ins[5] |= (uint8_t)(x_h & 0x7eu);
    ins[6] |= (uint8_t)((y_h & 0x7eu) << 1u);
    ins[7] |= (uint8_t)((z_h & 0x3eu) << 2u);
    ins[8] |= (uint8_t)((z_h >> 6u) & 0x01u);
    ins[11] = (uint8_t)(axis << 2u);
    (void)emit_bytes(b, ins, 12u);
}

void g7_agx3b_emit_cem_rcp(g7_agx3b_buf_t *b, uint16_t val_h)
{
    /* 10-byte AGX3B in-place Cube CEM reciprocal matching Mesa
     * agx3_tex_cube_cem_rcp_to(AGX_ISA_ENCODING_AGX3B, val_h) byte-for-byte. */
    uint8_t ins[10] = { 0xafu, 0x00u, 0x54u, 0x00u, 0x03u,
                        0x00u, 0x10u, 0x48u, 0x20u, 0x00u };
    if (!valid_r32(val_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, val_h, 2u);
    ins[3] = (uint8_t)val_h;
    ins[5] = (uint8_t)((val_h & 0x7eu) << 1u);
    (void)emit_bytes(b, ins, 10u);
}

void g7_agx3b_emit_cem_finalize(g7_agx3b_buf_t *b, uint8_t component,
                                uint16_t rcp_h, uint16_t axis_h, uint8_t slot)
{
    /* 12-byte AGX3B hardware Cube CEM finalize FMA staging directly to stg0
     * (component=0) or stg2 (component=1) on `slot` (1..6), matching Mesa
     * agx3_tex_cube_cem_finalize_to(AGX_ISA_ENCODING_AGX3B, ...) byte-for-byte. */
    uint8_t ins[12] = { 0x09u, 0x01u, 0x2eu, 0x81u, 0x23u, 0xa0u,
                        0x42u, 0x00u, 0x00u, 0x02u, 0x02u, 0x00u };
    if (component > 1u || !valid_r32(rcp_h) || !valid_r32(axis_h) ||
        slot < 1u || slot > 6u) {
        if (b != NULL) b->err = -3;
        return;
    }
    if (component == 1u) {
        ins[0] = 0x19u;
        ins[2] = 0x3eu;
        ins[3] = 0x01u;
    }
    track_half(b, rcp_h, 2u);
    track_half(b, axis_h, 2u);
    ins[1] |= (uint8_t)(axis_h & 0x7eu);
    ins[3] |= (uint8_t)(rcp_h & 0x7eu);
    ins[9]  = (uint8_t)(0x02u | (((slot - 1u) & 0x07u) << 2u));
    (void)emit_bytes(b, ins, 12u);
}

void g7_agx3b_emit_pack_cube_face_stg(g7_agx3b_buf_t *b, uint16_t face_h,
                                      uint8_t slot)
{
    /* 12-byte AGX3B pack_smpir (f5=6, f74=10, src_discard=0): stages CEM packed
     * cube face into sampler bank half 6 on `slot` (1..6), matching Mesa
     * agx3_tex_stage_cube_z(AGX_ISA_ENCODING_AGX3B, ..., false, false). */
    uint8_t ins[12] = { 0x17u, 0x05u, 0x54u, 0x06u, 0x00u, 0x00u,
                        0x00u, 0x04u, 0x70u, 0xc0u, 0x00u, 0x00u };
    if (!valid_r32(face_h) || slot < 1u || slot > 6u) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, face_h, 2u);
    ins[5]  = (uint8_t)((face_h & 0x7eu) << 1u);
    ins[6]  = (uint8_t)(face_h >> 7u);
    ins[9] |= (uint8_t)(((slot - 1u) & 0x07u) << 2u);
    (void)emit_bytes(b, ins, 12u);
}

void g7_agx3b_emit_smp_ex(g7_agx3b_buf_t *b, uint16_t dst_h, uint8_t tex_smp_idx,
                          bool is_cube, uint8_t slot, uint8_t wait_slot,
                          bool is_final)
{
    /* 14-byte AGX3B smp: 2D or Cube, coords staged at stg0/stg2 (plus stg6 face
     * for Cube via cem_calc + cem_finalize + pack_cube_face_stg), HAL200 tex/smp
     * heap pointers at u0..u3 / u4..u7, mask=0xf W32.
     * Per Mesa agx3_tex_encode_sample() & g_ps20_multitex/cubemap witnesses:
     *   - ins[12] = 0x01 is mandatory on EVERY smp instruction.
     *   - ins[8] bit 0 (0x01) is f156 (sample_group_end): set ONLY on final sample.
     *   - ins[3] bit 7 (0x80) is f147=2 (final) and bit 5 (0x20) is coord_kill:
     *     set ONLY on final sample (0x18 non-final, 0xb8 final). */
    uint8_t ins[14] = { 0x05u, 0x80u, 0x0cu, 0x18u, 0x30u, 0x00u, 0x00u,
                        0x00u, 0x00u, 0x00u, 0x10u, 0x00u, 0x01u, 0x00u };
    uint8_t sl;
    if (!valid_r32(dst_h) || (uint16_t)(dst_h + 8u) > 128u ||
        tex_smp_idx >= 8u || slot < 1u || slot > 6u || wait_slot > 6u) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 8u);
    ins[0] |= (uint8_t)((dst_h & 0x3eu) << 2u);
    ins[2] |= (uint8_t)(dst_h & 0x40u);
    if (is_final) {
        ins[3] |= 0xa0u; /* coord_kill (0x20) + f147=2 final (0x80) -> 0xb8 */
        ins[8] |= 0x01u; /* f156=1 sample_group_end */
    }
    if ((tex_smp_idx & 1u) != 0u) { ins[8] |= 0x80u; ins[9] |= 0x01u; }
    if ((tex_smp_idx & 2u) != 0u) { ins[1] |= 0x08u; ins[4] |= 0x01u; }
    if ((tex_smp_idx & 4u) != 0u) { ins[1] |= 0x10u; ins[4] |= 0x02u; }
    if (is_cube)
        ins[6] |= 0x10u;
    ins[4] |= (uint8_t)((wait_slot & 1u) << 7u);
    ins[5] |= (uint8_t)((wait_slot >> 1u) & 0x03u);
    sl = (uint8_t)(slot - 1u);
    ins[5] |= (uint8_t)(((sl & 0x07u) << 2u) | ((sl & 0x07u) << 5u));
    (void)emit_bytes(b, ins, 14u);
}

void g7_agx3b_emit_smp(g7_agx3b_buf_t *b, uint16_t dst_h, uint8_t tex_smp_idx,
                       bool is_cube, uint8_t slot, uint8_t wait_slot)
{
    g7_agx3b_emit_smp_ex(b, dst_h, tex_smp_idx, is_cube, slot, wait_slot, true);
}

void g7_agx3b_emit_pixwait_entry(g7_agx3b_buf_t *b)
{
    static const uint8_t ins[6] = { 0x87u, 0x02u, 0x54u, 0x00u, 0x06u, 0x00u };
    (void)emit_bytes(b, ins, 6u);
}

void g7_agx3b_emit_pixwait(g7_agx3b_buf_t *b, uint32_t pix_class, uint8_t wait_mask)
{
    uint8_t ins[6] = { 0x87u, 0x02u, 0x54u, 0x00u, 0x00u, 0x00u };
    if (wait_mask >= 64u) {
        if (b != NULL) b->err = -3;
        return;
    }
    switch (pix_class) {
    case G7_AGX3B_PIX_CLASS_ZS:     ins[3] = 0x01u; ins[4] = 0x00u; break;
    case G7_AGX3B_PIX_CLASS_COL_WR: ins[3] = 0x04u; ins[4] = 0x08u; break;
    case G7_AGX3B_PIX_CLASS_COL_RD: ins[3] = 0x08u; ins[4] = 0x08u; break;
    case G7_AGX3B_PIX_CLASS_COL_RW: ins[3] = 0x0cu; ins[4] = 0x08u; break;
    default:
        if (b != NULL) b->err = -3;
        return;
    }
    ins[1] |= (uint8_t)((wait_mask & 0x0fu) << 4u);
    ins[2] |= (uint8_t)((wait_mask >> 4u) & 0x03u);
    (void)emit_bytes(b, ins, 6u);
}

void g7_agx3b_emit_pixrel(g7_agx3b_buf_t *b, uint32_t pix_class, bool is_last)
{
    uint8_t ins[6] = { 0x07u, 0x02u, 0x54u, 0x00u, 0x00u, 0x00u };
    if (pix_class == G7_AGX3B_PIX_CLASS_ZS && !is_last) {
        ins[3] = 0x01u;
        ins[4] = 0x00u;
    } else if (pix_class == G7_AGX3B_PIX_CLASS_COL_RW && is_last) {
        ins[3] = 0x0cu;
        ins[4] = 0x02u;
    } else {
        if (b != NULL) b->err = -3;
        return;
    }
    (void)emit_bytes(b, ins, 6u);
}

void g7_agx3b_emit_lldcol_rgba8(g7_agx3b_buf_t *b, uint16_t dst_h)
{
    /* lldcol W8, mask=0xf, slot=6, sample=1x -> writes 2 half-regs [dst_h, dst_h+1]. */
    uint8_t ins[12] = { 0x67u, 0x0eu, 0x54u, 0x00u, 0x00u, 0x00u,
                        0x01u, 0xceu, 0x02u, 0x00u, 0x00u, 0x00u };
    if (!valid_r32(dst_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 2u);
    ins[3] |= (uint8_t)dst_h;
    (void)emit_bytes(b, ins, 12u);
}

void g7_agx3b_emit_normflt_2x(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src16_h,
                              bool wait_slot6)
{
    /* normflt 2x U8 -> 2x f32 [dst_h, dst_h+2] from 16-bit half src16_h. */
    uint8_t ins[8] = { 0x17u, 0x04u, 0x54u, 0x00u, 0x00u, 0x00u, 0x14u, 0xeau };
    if (!valid_r32(dst_h) || (uint16_t)(dst_h + 4u) > 128u || !valid_r16(src16_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst_h, 4u);
    track_half(b, src16_h, 1u);
    if (wait_slot6)
        ins[2] |= 0x02u;
    ins[3] |= (uint8_t)dst_h;
    ins[5] |= (uint8_t)((src16_h & 0x7fu) << 1u);
    (void)emit_bytes(b, ins, 8u);
}

void g7_agx3b_emit_fltnorm_2x(g7_agx3b_buf_t *b, uint16_t dst16_h,
                              uint16_t s0_h, uint16_t s1_h)
{
    /* fltnorm 2x f32 (s0_h, s1_h) -> 16-bit half dst16_h (U8 UNORM). */
    uint8_t ins[10] = { 0x97u, 0x04u, 0x54u, 0x00u, 0x02u,
                        0x00u, 0x02u, 0x54u, 0x44u, 0xc2u };
    if (!valid_r16(dst16_h) || !valid_r32(s0_h) || !valid_r32(s1_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, dst16_h, 1u);
    track_half(b, s0_h, 2u);
    track_half(b, s1_h, 2u);
    ins[3] |= (uint8_t)dst16_h;
    ins[5] |= (uint8_t)((s0_h & 0x7eu) << 1u);
    ins[6] |= (uint8_t)((s1_h & 0x3eu) << 2u);
    ins[7] |= (uint8_t)((s1_h >> 6u) & 0x01u);
    (void)emit_bytes(b, ins, 10u);
}

void g7_agx3b_emit_lstcol_rgba8(g7_agx3b_buf_t *b, uint16_t src_h)
{
    /* lstcol W8, mask=0xf, sample=1x from 2 half-regs [src_h, src_h+1]. */
    uint8_t ins[12] = { 0xe7u, 0x06u, 0x54u, 0x00u, 0x00u, 0x00u,
                        0x01u, 0x4eu, 0x00u, 0x00u, 0x00u, 0x00u };
    if (!valid_r32(src_h)) {
        if (b != NULL) b->err = -3;
        return;
    }
    track_half(b, src_h, 2u);
    ins[3] |= (uint8_t)src_h;
    (void)emit_bytes(b, ins, 12u);
}

void g7_agx3b_emit_movmsk(g7_agx3b_buf_t *b, uint8_t wait_slot1)
{
    /* movmsk value=stg0, slot=1, wait_mask = wait_slot1 ? 1 : 0. */
    uint8_t ins[6] = { 0x57u, 0x04u, 0x54u, 0x00u, 0x00u, 0x01u };
    if (wait_slot1 != 0u)
        ins[1] = 0x14u;
    (void)emit_bytes(b, ins, 6u);
}
