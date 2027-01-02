/* SPDX-License-Identifier: MIT */
/*
 * Glass7 Render3D v2 — Freestanding Pure-Integer ARM64 AGX3B Instruction Emitter.
 *
 * Target: Apple Silicon G15C (T6031 / AGX3B / HAL200).
 * Every instruction bitfield matches Aurora Mesa's AGX3b.xml / agx3_*_core
 * encoders byte-for-byte and is verified against agx3b_disassemble_instr().
 *
 * STRICT FREESTANDING C11:
 *   - ZERO float/double types or FP/NEON instructions.
 *   - ZERO libc headers (<stdint.h>, <stddef.h>, <stdbool.h> only).
 *   - Stack frames strictly < 2 KiB, zero _fltused, zero __chkstk.
 */
#ifndef G7_3D_AGX3B_EMIT_H
#define G7_3D_AGX3B_EMIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* G15C AGX3B code container geometry (hardware-authentic 0x340 lead -> 0x3c0 entry). */
#define G7_AGX3B_CONTAINER_LEAD        UINT32_C(0x340)
#define G7_AGX3B_BLOCK_HDR_SIZE        UINT32_C(0x040)
#define G7_AGX3B_CONST_PROG_SIZE       UINT32_C(0x040)
#define G7_AGX3B_ENTRY_OFFSET          UINT32_C(0x3c0)
#define G7_AGX3B_STOP_WORD             UINT32_C(0x0000000e)
#define G7_AGX3B_MAX_REG_HALF          UINT16_C(126) /* 64 32-bit GPRs: h0..h126 even */

/* Float compare conditions matching AGX3B fsel (enum agx_fcond). */
#define G7_AGX3B_FCOND_EQ              0u
#define G7_AGX3B_FCOND_LT              1u
#define G7_AGX3B_FCOND_GT              2u
#define G7_AGX3B_FCOND_GE              5u
#define G7_AGX3B_FCOND_LE              6u

/* Integer compare conditions matching AGX3B isel (enum agx3_isel_icond). */
#define G7_AGX3B_ICOND_ULT             1u
#define G7_AGX3B_ICOND_UGT             2u
#define G7_AGX3B_ICOND_EQ              4u
#define G7_AGX3B_ICOND_SLT             5u
#define G7_AGX3B_ICOND_SGT             6u

/* Float ALU modifier flags for f32add_mod. */
#define G7_AGX3B_FMOD_S0_ABS           (UINT32_C(1) << 0)
#define G7_AGX3B_FMOD_S0_NEG           (UINT32_C(1) << 1)
#define G7_AGX3B_FMOD_S1_ABS           (UINT32_C(1) << 2)
#define G7_AGX3B_FMOD_S1_NEG           (UINT32_C(1) << 3)
#define G7_AGX3B_FMOD_SAT              (UINT32_C(1) << 4)

/* Pixel writeout wait/release classes (G15C HAL200). */
#define G7_AGX3B_PIX_CLASS_ZS          UINT32_C(1)
#define G7_AGX3B_PIX_CLASS_COL_WR      UINT32_C(4)
#define G7_AGX3B_PIX_CLASS_COL_RD      UINT32_C(8)
#define G7_AGX3B_PIX_CLASS_COL_RW      UINT32_C(12)

typedef struct g7_agx3b_buf {
    uint8_t *base;      /* Start of code container buffer */
    uint32_t cap;       /* Total capacity of container buffer in bytes */
    uint32_t code_off;  /* Byte offset where AGX3B main instructions start (0x3c0) */
    uint32_t pos;       /* Current write cursor relative to base */
    uint16_t max_half;  /* Highest half-register index touched + 2 */
    int32_t  err;       /* 0 on OK, < 0 on overflow or invalid operand */
} g7_agx3b_buf_t;

/* Initialize emitter inside caller's container buffer (must be >= 0x400 B). */
int g7_agx3b_begin(g7_agx3b_buf_t *b, uint8_t *out_buf, uint32_t out_cap);

/* Emit terminal 0x0000000e stop, pad to 64 B, and write G15C 0x340 lead +
 * block header + constant program. Returns 0 on success, < 0 on error. */
int g7_agx3b_finish(g7_agx3b_buf_t *b, bool is_fragment, bool is_sampled,
                    uint32_t *out_total_bytes, uint32_t *out_main_bytes);

/* ---- Control & Moves ---- */
void g7_agx3b_emit_nop(g7_agx3b_buf_t *b);
void g7_agx3b_emit_end(g7_agx3b_buf_t *b);
void g7_agx3b_emit_ldimm32(g7_agx3b_buf_t *b, uint16_t dst_h, uint32_t imm);
void g7_agx3b_emit_copy_u32(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t uni_h);
void g7_agx3b_emit_copy_r32(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src_h,
                            uint8_t wait_slot);
void g7_agx3b_emit_stage_r32(g7_agx3b_buf_t *b, uint16_t stg_h, uint16_t src_h,
                             uint8_t wait_slot);

/* ---- Integer 32-bit ALU ---- */
void g7_agx3b_emit_iadd(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h);
void g7_agx3b_emit_iadd_imm8(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint8_t imm);
void g7_agx3b_emit_isub(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h);
void g7_agx3b_emit_imul(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h);
void g7_agx3b_emit_imadd(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t m0_h,
                         uint16_t m1_h, uint16_t add_h);
void g7_agx3b_emit_bit_and(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h);
void g7_agx3b_emit_bit_or(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h);
void g7_agx3b_emit_bit_xor(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h);
void g7_agx3b_emit_bit_not(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h);
void g7_agx3b_emit_sll(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h);
void g7_agx3b_emit_lsr(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h);
void g7_agx3b_emit_asr(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h);
void g7_agx3b_emit_isel(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t c0_h,
                        uint16_t c1_h, uint16_t t_h, uint16_t f_h, uint8_t icond);

/* ---- Float 32-bit ALU & Conversions ---- */
void g7_agx3b_emit_fadd(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h);
void g7_agx3b_emit_fadd_mod(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h,
                            uint16_t s1_h, uint32_t fmods);
void g7_agx3b_emit_fmul(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h);
void g7_agx3b_emit_ffma(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t m0_h,
                        uint16_t m1_h, uint16_t add_h);
void g7_agx3b_emit_fmin(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h);
void g7_agx3b_emit_fmax(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t s0_h, uint16_t s1_h);
void g7_agx3b_emit_fsel(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t c0_h,
                        uint16_t c1_h, uint16_t t_h, uint16_t f_h, uint8_t fcond);
void g7_agx3b_emit_frcp(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src_h);
void g7_agx3b_emit_frsqrt(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src_h);
void g7_agx3b_emit_ffloor(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src_h);
void g7_agx3b_emit_flog2(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src_h);
void g7_agx3b_emit_fexp2(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src_h);
void g7_agx3b_emit_u32_to_f32(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src_h);
void g7_agx3b_emit_i32_to_f32(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src_h);
void g7_agx3b_emit_f32_to_u32(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src_h);
void g7_agx3b_emit_f32_to_i32(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src_h);

/* ---- System Regs, Device Loads, Varyings, Sampling, Tilebuffer & Coverage ---- */
void g7_agx3b_emit_rld_vertex_id(g7_agx3b_buf_t *b, uint16_t dst_h, uint8_t slot);
void g7_agx3b_emit_rld_cov1x(g7_agx3b_buf_t *b, uint16_t dst_h, uint8_t slot);
void g7_agx3b_emit_lddev_reg(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t base64_h,
                             uint16_t idx32_h, uint8_t mask, uint8_t slot,
                             uint8_t wait_mask);
void g7_agx3b_emit_lddev_imm(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t base64_h,
                             int16_t byte_off, uint8_t mask, uint8_t slot,
                             uint8_t wait_mask);
void g7_agx3b_emit_uvsw(g7_agx3b_buf_t *b, uint16_t stg_h, uint16_t uvs_idx,
                        uint8_t wait_mask);
void g7_agx3b_emit_rhw_interp(g7_agx3b_buf_t *b, uint16_t dst_h);
void g7_agx3b_emit_persp_rcp(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src_h);
void g7_agx3b_emit_f32interp(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t cf_idx,
                             bool perspective);
void g7_agx3b_emit_persp_mul_ex(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t raw_h,
                                uint16_t rcp_h, uint16_t cf_idx, bool kill_rcp);
void g7_agx3b_emit_persp_mul(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t raw_h,
                             uint16_t rcp_h, uint16_t cf_idx);
void g7_agx3b_emit_cem_calc(g7_agx3b_buf_t *b, uint16_t dst_h,
                            uint16_t x_h, uint16_t y_h, uint16_t z_h,
                            uint8_t axis);
void g7_agx3b_emit_cem_rcp(g7_agx3b_buf_t *b, uint16_t val_h);
void g7_agx3b_emit_cem_finalize(g7_agx3b_buf_t *b, uint8_t component,
                                uint16_t rcp_h, uint16_t axis_h, uint8_t slot);
void g7_agx3b_emit_pack_cube_face_stg(g7_agx3b_buf_t *b, uint16_t face_h,
                                      uint8_t slot);
void g7_agx3b_emit_smp_ex(g7_agx3b_buf_t *b, uint16_t dst_h, uint8_t tex_smp_idx,
                          bool is_cube, uint8_t slot, uint8_t wait_slot,
                          bool is_final);
void g7_agx3b_emit_smp(g7_agx3b_buf_t *b, uint16_t dst_h, uint8_t tex_smp_idx,
                       bool is_cube, uint8_t slot, uint8_t wait_slot);
void g7_agx3b_emit_pixwait_entry(g7_agx3b_buf_t *b);
void g7_agx3b_emit_pixwait(g7_agx3b_buf_t *b, uint32_t pix_class, uint8_t wait_mask);
void g7_agx3b_emit_pixrel(g7_agx3b_buf_t *b, uint32_t pix_class, bool is_last);
void g7_agx3b_emit_lldcol_rgba8(g7_agx3b_buf_t *b, uint16_t dst_h);
void g7_agx3b_emit_normflt_2x(g7_agx3b_buf_t *b, uint16_t dst_h, uint16_t src16_h,
                              bool wait_slot6);
void g7_agx3b_emit_fltnorm_2x(g7_agx3b_buf_t *b, uint16_t dst16_h,
                              uint16_t s0_h, uint16_t s1_h);
void g7_agx3b_emit_lstcol_rgba8(g7_agx3b_buf_t *b, uint16_t src_h);
void g7_agx3b_emit_movmsk(g7_agx3b_buf_t *b, uint8_t wait_slot1);

#if defined(__cplusplus)
}
#endif

#endif /* G7_3D_AGX3B_EMIT_H */
