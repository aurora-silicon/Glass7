/* SPDX-License-Identifier: MIT */
/*
 * Glass7 Render3D v2 — Freestanding Pure-Integer ARM64 Runtime D3D9 SM 2.0 -> AGX3B
 * Bytecode Compiler & 64-Entry SHA-256 LRU Cache.
 *
 * Target: Apple Silicon G15C (T6031 / AGX3B / HAL200).
 *
 * STRICT FREESTANDING C11:
 *   - ZERO float/double types (all IEEE-754 float constants encoded as uint32_t).
 *   - ZERO libc headers or external symbol calls (no memcpy/memset/chkstk/fltused).
 *   - Stack frames strictly < 2 KiB on ARM64 Windows COFF.
 */

#include "g7_3d_agx_shader.h"
#include "g7_3d_agx3b_emit.h"

/* ---- D3D9 SM 2.0 Bytecode Constants ---- */

#define D3DSIO_NOP      0x0000u
#define D3DSIO_MOV      0x0001u
#define D3DSIO_ADD      0x0002u
#define D3DSIO_SUB      0x0003u
#define D3DSIO_MAD      0x0004u
#define D3DSIO_MUL      0x0005u
#define D3DSIO_RCP      0x0006u
#define D3DSIO_RSQ      0x0007u
#define D3DSIO_DP3      0x0008u
#define D3DSIO_DP4      0x0009u
#define D3DSIO_MIN      0x000Au
#define D3DSIO_MAX      0x000Bu
#define D3DSIO_SLT      0x000Cu
#define D3DSIO_SGE      0x000Du
#define D3DSIO_EXP      0x000Eu
#define D3DSIO_LOG      0x000Fu
#define D3DSIO_LRP      0x0012u
#define D3DSIO_FRC      0x0013u
#define D3DSIO_DCL      0x001Fu
#define D3DSIO_ABS      0x0023u
#define D3DSIO_TEXKILL  0x0041u
#define D3DSIO_TEXLD    0x0042u
#define D3DSIO_DEF      0x0051u
#define D3DSIO_CMP      0x0058u
#define D3DSIO_DP2ADD   0x0059u
#define D3DSIO_COMMENT  0xFFFEu
#define D3DSIO_END      0xFFFFu

#define D3DSPR_TEMP      0u
#define D3DSPR_INPUT     1u
#define D3DSPR_CONST     2u
#define D3DSPR_TEXTURE   3u
#define D3DSPR_RASTOUT   4u
#define D3DSPR_ATTROUT   5u
#define D3DSPR_TEXCRDOUT 6u
#define D3DSPR_COLOROUT  8u
#define D3DSPR_SAMPLER   10u

#define D3DSPSM_NONE     0u
#define D3DSPSM_NEG      1u
#define D3DSPSM_ABS      11u
#define D3DSPSM_ABSNEG   12u

#define D3DSTT_2D        2u
#define D3DSTT_CUBE      3u

/* Render3D v2 canonical vertex declaration mask bits (render3d_abi.h) */
#define SM2_VDECL_POS      (UINT32_C(1) << 0)
#define SM2_VDECL_RHW      (UINT32_C(1) << 1)
#define SM2_VDECL_NORMAL   (UINT32_C(1) << 2)
#define SM2_VDECL_DIFFUSE  (UINT32_C(1) << 3)
#define SM2_VDECL_SPECULAR (UINT32_C(1) << 4)
#define SM2_VDECL_TEX0     (UINT32_C(1) << 5)

/* Pure-integer IEEE-754 float32 bit patterns */
#define F32_ZERO        UINT32_C(0x00000000)
#define F32_HALF        UINT32_C(0x3f000000) /* 0.5f */
#define F32_ONE         UINT32_C(0x3f800000) /* 1.0f */
#define F32_TWO         UINT32_C(0x40000000) /* 2.0f */
#define F32_NEG_ONE     UINT32_C(0xbf800000) /* -1.0f */
#define F32_255         UINT32_C(0x437f0000) /* 255.0f */
#define F32_INV255      UINT32_C(0x3b808081) /* 1.0f / 255.0f */
#define F32_SRGB_EPS    UINT32_C(0x358637bd) /* 1e-6f */
#define F32_SRGB_INVG   UINT32_C(0x3ed55555) /* 1.0f / 2.4f */
#define F32_SRGB_A      UINT32_C(0x3f870a3d) /* 1.055f */
#define F32_SRGB_B      UINT32_C(0xbd6147ae) /* -0.055f */
#define F32_SRGB_LIN    UINT32_C(0x414eb852) /* 12.92f */
#define F32_SRGB_THR    UINT32_C(0x3b4d2e1c) /* 0.0031308f */
#define F32_SIGN_BIT    UINT32_C(0x80000000)
#define F32_ABS_MASK    UINT32_C(0x7fffffff)
#define ZS_KILL_ALL     UINT32_C(0xffffff00)

/* Dedicated scratch half-registers (8 x 32-bit GPRs: h112..h126).
 * T7 (h126) is reserved across the entire PS body as the pixel kill word
 * (0 = alive, 0xFFFFFF00 = kill all samples). */
#define SCR_T0  UINT16_C(112)
#define SCR_T1  UINT16_C(114)
#define SCR_T2  UINT16_C(116)
#define SCR_T3  UINT16_C(118)
#define SCR_T4  UINT16_C(120)
#define SCR_T5  UINT16_C(122)
#define SCR_T6  UINT16_C(124)
#define SCR_T7  UINT16_C(126)

/* Max live vec4 slots in [h0..h110] = 14 vec4s (56 scalars = 112 halves). */
#define SM2_MAX_VEC4_SLOTS  14u
#define SM2_MAX_DEFS        16u
#define SM2_MAX_BC_WORDS    2048u

/* ---- Compact Compiler State (< 460 bytes on stack!) ---- */

typedef struct sm2_vdecl_layout {
    bool     has_rhw;
    bool     has_pos;
    bool     has_norm;
    bool     has_diff;
    bool     has_spec;
    uint32_t n_tex;
    uint32_t exp_pos;
    uint32_t exp_norm;
    uint32_t exp_diff;
    uint32_t exp_spec;
    uint32_t exp_tex;
    uint32_t pos_off;
    uint32_t norm_off;
    uint32_t diff_off;
    uint32_t spec_off;
    uint32_t tex_off[8];
} sm2_vdecl_layout_t;

typedef struct sm2_state {
    uint8_t  is_ps;
    uint8_t  slot_count;
    uint8_t  def_count;
    uint8_t  sampled_mask;
    uint8_t  has_texkill;
    uint8_t  vs_out_count; /* Number of VS output vec4s (incl. oPos) */
    uint8_t  ps_in_count;  /* Number of PS interpolated input vec4s */
    uint8_t  uses_cube;
    uint8_t  texld_total;
    uint8_t  texld_emitted;
    uint8_t  pad0[2];
    uint32_t vdecl_mask;
    uint32_t vertex_stride;
    uint32_t tex_mask;

    /* Vec4 slot indices (0..13, or 0xFF if unused) */
    uint8_t  r_slot[12];
    uint8_t  v_slot[8];      /* VS: v0..v7; PS: v0..v1 */
    uint8_t  t_slot[8];      /* PS: t0..t7 (packed 2-in-1 when .xy-only) */
    uint8_t  t_lane_off[8];  /* 0 or 2 for packed .xy-only PS t0..t7 */
    uint8_t  t_used[8];      /* 1 if PS t[i] declared/referenced */
    uint8_t  t_read_mask[8]; /* bitmask of components 0..3 read from PS t[i] */
    uint8_t  o_pos_slot;     /* VS oPos */
    uint8_t  o_d_slot[2];    /* VS oD0..oD1 */
    uint8_t  o_t_slot[4];    /* VS oT0..oT3 */
    uint8_t  o_c0_slot;      /* PS oC0 */

    /* Declarations metadata */
    uint8_t  v_usage[8];
    uint8_t  v_usage_idx[8];
    uint8_t  smp_dcl[8];   /* 0=none, 2=2D, 3=CUBE */
    uint8_t  ps_v_cf[2];   /* Base CF index for PS v0..v1 */
    uint8_t  ps_t_cf[8];   /* Base CF index for PS t0..t7 */

    /* Inline `def cN, x, y, z, w` constants */
    uint8_t  def_reg[SM2_MAX_DEFS];
    uint32_t def_val[SM2_MAX_DEFS][4];
} sm2_state_t;

/* Canonical vertex declaration decoder matching umd_r3d_build_vdecl_mask(). */
static void sm2_decode_vdecl_layout(uint32_t mask, uint32_t stride,
                                    sm2_vdecl_layout_t *out)
{
    uint32_t t, base, off;

    out->has_rhw  = (mask & SM2_VDECL_RHW) != 0u;
    out->has_pos  = (!out->has_rhw && (mask & SM2_VDECL_POS) != 0u);
    out->has_norm = (mask & SM2_VDECL_NORMAL) != 0u;
    out->has_diff = (mask & SM2_VDECL_DIFFUSE) != 0u;
    out->has_spec = (mask & SM2_VDECL_SPECULAR) != 0u;
    out->n_tex    = 0u;
    for (t = 0u; t < 8u; ++t) {
        out->tex_off[t] = 0u;
        if ((mask & (SM2_VDECL_TEX0 << t)) != 0u)
            out->n_tex++;
    }

    out->exp_pos  = out->has_rhw ? 16u : (out->has_pos ? 12u : 0u);
    out->exp_norm = out->has_norm ? 12u : 0u;
    out->exp_diff = out->has_diff ? 4u : 0u;
    out->exp_spec = out->has_spec ? 4u : 0u;
    out->exp_tex  = 8u;

    base = out->exp_pos + out->exp_norm + out->exp_diff + out->exp_spec + out->n_tex * 8u;
    if (stride > base) {
        uint32_t extra = stride - base;
        if (out->has_diff && extra == 12u) {
            out->exp_diff = 16u;
        } else if (out->has_pos && out->has_diff && extra == 16u) {
            out->exp_pos = 16u;
            out->exp_diff = 16u;
        } else if (out->n_tex > 0u && extra == out->n_tex * 4u) {
            out->exp_tex = 12u;
        } else if (out->n_tex > 0u && extra == out->n_tex * 8u) {
            out->exp_tex = 16u;
        } else if (out->has_pos && extra == 4u) {
            out->exp_pos = 16u;
        } else if (out->has_diff && out->n_tex > 0u && extra == 12u + out->n_tex * 8u) {
            out->exp_diff = 16u;
            out->exp_tex = 16u;
        } else if (out->has_pos && out->has_norm && out->has_diff && extra == 20u) {
            out->exp_pos = 16u;
            out->exp_norm = 16u;
            out->exp_diff = 16u;
        } else if (out->has_pos && out->n_tex > 0u && extra == 4u + out->n_tex * 8u) {
            out->exp_pos = 16u;
            out->exp_tex = 16u;
        }
    }

    off = 0u;
    out->pos_off = off;
    if (out->has_rhw || out->has_pos)
        off += out->exp_pos;
    out->norm_off = off;
    if (out->has_norm)
        off += out->exp_norm;
    out->diff_off = off;
    if (out->has_diff)
        off += out->exp_diff;
    out->spec_off = off;
    if (out->has_spec)
        off += out->exp_spec;
    for (t = 0u; t < 8u; ++t) {
        if ((mask & (SM2_VDECL_TEX0 << t)) != 0u) {
            out->tex_off[t] = off;
            off += out->exp_tex;
        }
    }
}

/* ---- Freestanding Helpers ---- */

static void mem_zero(void *dst, uint32_t n)
{
    uint8_t *p = (uint8_t *)dst;
    uint32_t i;
    for (i = 0u; i < n; ++i)
        p[i] = 0u;
}

static uint32_t d3d_reg_type(uint32_t tok)
{
    return ((tok >> 28u) & 0x7u) | ((tok >> 8u) & 0x18u);
}

static uint32_t d3d_reg_num(uint32_t tok)
{
    return tok & 0x7ffu;
}

static uint16_t slot_half(uint8_t slot, uint32_t comp)
{
    return (uint16_t)((uint32_t)slot * 8u + (comp & 3u) * 2u);
}

static int alloc_slot(sm2_state_t *st, uint8_t *slot_ref)
{
    if (*slot_ref != 0xffu)
        return 0;
    if (st->slot_count >= SM2_MAX_VEC4_SLOTS)
        return -1;
    *slot_ref = st->slot_count++;
    return 0;
}

static int expected_op_len(uint32_t op)
{
    switch (op) {
    case D3DSIO_NOP:     return 0;
    case D3DSIO_TEXKILL: return 1;
    case D3DSIO_DCL:
    case D3DSIO_MOV:
    case D3DSIO_RCP:
    case D3DSIO_RSQ:
    case D3DSIO_EXP:
    case D3DSIO_LOG:
    case D3DSIO_FRC:
    case D3DSIO_ABS:     return 2;
    case D3DSIO_ADD:
    case D3DSIO_SUB:
    case D3DSIO_MUL:
    case D3DSIO_DP3:
    case D3DSIO_DP4:
    case D3DSIO_MIN:
    case D3DSIO_MAX:
    case D3DSIO_SLT:
    case D3DSIO_SGE:
    case D3DSIO_TEXLD:   return 3;
    case D3DSIO_MAD:
    case D3DSIO_LRP:
    case D3DSIO_CMP:
    case D3DSIO_DP2ADD:  return 4;
    case D3DSIO_DEF:     return 5;
    default:             return -1;
    }
}

static int validate_dst_param(sm2_state_t *st, uint32_t tok, bool allow_const_def)
{
    uint32_t rt, rn, wmask, rmod;
    if ((tok & UINT32_C(0x80000000)) == 0u)
        return -1;
    if ((tok & (UINT32_C(1) << 13)) != 0u) /* relative addressing forbidden */
        return -1;
    wmask = (tok >> 16u) & 0xfu;
    if (wmask == 0u)
        return -1;
    rmod = (tok >> 20u) & 0xfu;
    /* Allow NONE (0), SATURATE (1), PARTIALPRECISION (2), SAT+PP (3). */
    if (rmod > 3u)
        return -1;

    rt = d3d_reg_type(tok);
    rn = d3d_reg_num(tok);

    if (allow_const_def) {
        if (rt != D3DSPR_CONST)
            return -1;
        if (rn >= (st->is_ps ? 32u : 256u))
            return -1;
        return 0;
    }

    if (rt == D3DSPR_TEMP) {
        if (rn >= 12u) return -1;
        return alloc_slot(st, &st->r_slot[rn]);
    }
    if (!st->is_ps) {
        if (rt == D3DSPR_RASTOUT) {
            if (rn != 0u) return -1; /* Only oPos supported */
            return alloc_slot(st, &st->o_pos_slot);
        }
        if (rt == D3DSPR_ATTROUT) {
            if (rn >= 2u) return -1;
            return alloc_slot(st, &st->o_d_slot[rn]);
        }
        if (rt == D3DSPR_TEXCRDOUT) {
            if (rn >= 4u) return -1;
            return alloc_slot(st, &st->o_t_slot[rn]);
        }
        return -1;
    } else {
        if (rt == D3DSPR_COLOROUT) {
            if (rn != 0u) return -1; /* Only RT0 oC0 */
            return alloc_slot(st, &st->o_c0_slot);
        }
        return -1;
    }
}

static int validate_src_param(sm2_state_t *st, uint32_t tok, bool is_sampler)
{
    uint32_t rt, rn, mod;
    if ((tok & UINT32_C(0x80000000)) == 0u)
        return -1;
    if ((tok & (UINT32_C(1) << 13)) != 0u) /* relative addressing forbidden */
        return -1;
    mod = (tok >> 24u) & 0xfu;
    if (mod != D3DSPSM_NONE && mod != D3DSPSM_NEG &&
        mod != D3DSPSM_ABS && mod != D3DSPSM_ABSNEG)
        return -1;

    rt = d3d_reg_type(tok);
    rn = d3d_reg_num(tok);

    if (is_sampler) {
        if (!st->is_ps || rt != D3DSPR_SAMPLER || rn >= 8u)
            return -1;
        if (st->smp_dcl[rn] == 0u)
            st->smp_dcl[rn] = D3DSTT_2D;
        st->sampled_mask |= (uint8_t)(1u << rn);
        return 0;
    }

    switch (rt) {
    case D3DSPR_TEMP:
        if (rn >= 12u) return -1;
        return alloc_slot(st, &st->r_slot[rn]);
    case D3DSPR_CONST:
        if (rn >= (st->is_ps ? 32u : 256u)) return -1;
        return 0;
    case D3DSPR_INPUT:
        if (st->is_ps) {
            if (rn >= 2u) return -1;
            return alloc_slot(st, &st->v_slot[rn]);
        } else {
            if (rn >= 8u) return -1;
            return alloc_slot(st, &st->v_slot[rn]);
        }
    case D3DSPR_TEXTURE:
        if (!st->is_ps || rn >= 8u) return -1;
        st->t_used[rn] = 1u;
        return 0;
    default:
        return -1;
    }
}

static void record_tex_src_reads(sm2_state_t *st, uint32_t tok, uint32_t comp_mask)
{
    uint32_t rt = d3d_reg_type(tok);
    uint32_t rn = d3d_reg_num(tok);
    uint32_t swz = (tok >> 16u) & 0xffu;
    uint32_t c;

    if (!st->is_ps || rt != D3DSPR_TEXTURE || rn >= 8u)
        return;
    st->t_used[rn] = 1u;
    for (c = 0u; c < 4u; ++c) {
        if ((comp_mask & (1u << c)) != 0u) {
            uint32_t sc = (swz >> (c * 2u)) & 3u;
            st->t_read_mask[rn] |= (uint8_t)(1u << sc);
        }
    }
}

/* ---- Pass 1: Strict Fail-Closed SM 2.0 Validation & Register Allocation ---- */

static int sm2_pass1_validate(sm2_state_t *st, const uint32_t *bc, uint32_t wc)
{
    uint32_t ver, pc;
    bool saw_end = false;

    if (bc == NULL || wc < 2u || wc > SM2_MAX_BC_WORDS)
        return -1;

    ver = bc[0];
    if (st->is_ps) {
        if ((ver >> 16u) != 0xffffu) return -1;
    } else {
        if ((ver >> 16u) != 0xfffeu) return -1;
    }
    if (((ver >> 8u) & 0xffu) != 2u || (ver & 0xffu) > 1u)
        return -1;

    pc = 1u;
    while (pc < wc) {
        uint32_t tok = bc[pc];
        uint32_t op = tok & 0xffffu;
        uint32_t ilen;
        int expect;

        if (op == D3DSIO_END) {
            if (tok != 0x0000ffffu)
                return -1;
            saw_end = true;
            break;
        }
        if (op == D3DSIO_COMMENT) {
            uint32_t clen = (tok >> 16u) & 0x7fffu;
            if (clen >= wc - pc)
                return -1;
            pc += 1u + clen;
            continue;
        }

        /* Reject predicated instructions and non-zero texld specific flags (texldp/texldb). */
        if ((tok & (UINT32_C(1) << 28)) != 0u)
            return -1;
        if (op == D3DSIO_TEXLD && (((tok >> 16u) & 0xffu) != 0u))
            return -1;

        ilen = (tok >> 24u) & 0xfu;
        expect = expected_op_len(op);
        if (expect < 0 || ilen != (uint32_t)expect)
            return -1;
        if (1u + ilen > wc - pc)
            return -1;

        if (op == D3DSIO_DCL) {
            uint32_t u_tok = bc[pc + 1u];
            uint32_t d_tok = bc[pc + 2u];
            uint32_t rt = d3d_reg_type(d_tok);
            uint32_t rn = d3d_reg_num(d_tok);

            if ((u_tok & UINT32_C(0x80000000)) == 0u ||
                (d_tok & UINT32_C(0x80000000)) == 0u ||
                (d_tok & (UINT32_C(1) << 13)) != 0u)
                return -1;

            if (!st->is_ps) {
                if (rt != D3DSPR_INPUT || rn >= 8u)
                    return -1;
                if (alloc_slot(st, &st->v_slot[rn]) != 0)
                    return -1;
                st->v_usage[rn] = (uint8_t)(u_tok & 0x1fu);
                st->v_usage_idx[rn] = (uint8_t)((u_tok >> 16u) & 0xfu);
            } else {
                if (rt == D3DSPR_INPUT) {
                    if (rn >= 2u) return -1;
                    if (alloc_slot(st, &st->v_slot[rn]) != 0) return -1;
                } else if (rt == D3DSPR_TEXTURE) {
                    if (rn >= 8u) return -1;
                    st->t_used[rn] = 1u;
                } else if (rt == D3DSPR_SAMPLER) {
                    uint32_t tt = (u_tok >> 27u) & 0xfu;
                    if (rn >= 8u) return -1;
                    if (tt != D3DSTT_2D && tt != D3DSTT_CUBE)
                        return -1;
                    st->smp_dcl[rn] = (uint8_t)tt;
                } else {
                    return -1;
                }
            }
        } else if (op == D3DSIO_DEF) {
            uint32_t d_tok = bc[pc + 1u];
            uint32_t rn;
            if (validate_dst_param(st, d_tok, true) != 0)
                return -1;
            if (st->def_count >= SM2_MAX_DEFS)
                return -1;
            rn = d3d_reg_num(d_tok);
            st->def_reg[st->def_count] = (uint8_t)rn;
            st->def_val[st->def_count][0] = bc[pc + 2u];
            st->def_val[st->def_count][1] = bc[pc + 3u];
            st->def_val[st->def_count][2] = bc[pc + 4u];
            st->def_val[st->def_count][3] = bc[pc + 5u];
            st->def_count++;
        } else if (op == D3DSIO_TEXKILL) {
            if (!st->is_ps)
                return -1;
            if (validate_src_param(st, bc[pc + 1u], false) != 0)
                return -1;
            record_tex_src_reads(st, bc[pc + 1u], 0x7u);
            st->has_texkill = 1u;
        } else if (op == D3DSIO_TEXLD) {
            uint32_t s_idx;
            bool is_cube;
            if (!st->is_ps)
                return -1;
            if (validate_dst_param(st, bc[pc + 1u], false) != 0 ||
                validate_src_param(st, bc[pc + 2u], false) != 0 ||
                validate_src_param(st, bc[pc + 3u], true) != 0)
                return -1;
            s_idx = d3d_reg_num(bc[pc + 3u]);
            is_cube = (st->smp_dcl[s_idx] == D3DSTT_CUBE);
            if (is_cube)
                st->uses_cube = 1u;
            record_tex_src_reads(st, bc[pc + 2u], is_cube ? 0x7u : 0x3u);
            if (st->texld_total < 255u)
                st->texld_total++;
        } else if (op != D3DSIO_NOP) {
            uint32_t s, wmask, rmask;
            if (validate_dst_param(st, bc[pc + 1u], false) != 0)
                return -1;
            wmask = (bc[pc + 1u] >> 16u) & 0xfu;
            for (s = 2u; s <= ilen; ++s) {
                if (validate_src_param(st, bc[pc + s], false) != 0)
                    return -1;
                if (op == D3DSIO_DP4)          rmask = 0xfu;
                else if (op == D3DSIO_DP3)     rmask = 0x7u;
                else if (op == D3DSIO_DP2ADD)  rmask = (s == 4u) ? 0x1u : 0x3u;
                else if (op == D3DSIO_RCP || op == D3DSIO_RSQ ||
                         op == D3DSIO_EXP || op == D3DSIO_LOG)
                                               rmask = 0x1u;
                else                           rmask = wmask;
                record_tex_src_reads(st, bc[pc + s], rmask);
            }
        }

        pc += 1u + ilen;
    }

    if (!saw_end)
        return -1;

    /* Allocate PS t0..t7 slots, packing .xy-only coordinates two per vec4 slot
     * so 8-stage PS (t0..t7 + r0..r7 + oC0) fits cleanly in 13 <= 14 vec4 slots. */
    if (st->is_ps) {
        uint32_t i;
        uint8_t open_xy_slot = 0xffu;
        for (i = 0u; i < 8u; ++i) {
            if (!st->t_used[i])
                continue;
            if ((st->t_read_mask[i] & 0xcu) != 0u) {
                if (alloc_slot(st, &st->t_slot[i]) != 0)
                    return -1;
                st->t_lane_off[i] = 0u;
            }
        }
        for (i = 0u; i < 8u; ++i) {
            if (!st->t_used[i] || (st->t_read_mask[i] & 0xcu) != 0u)
                continue;
            if (open_xy_slot == 0xffu) {
                if (alloc_slot(st, &st->t_slot[i]) != 0)
                    return -1;
                st->t_lane_off[i] = 0u;
                open_xy_slot = st->t_slot[i];
            } else {
                st->t_slot[i] = open_xy_slot;
                st->t_lane_off[i] = 2u;
                open_xy_slot = 0xffu;
            }
        }
    }

    /* Ensure mandatory outputs exist. */
    if (!st->is_ps) {
        if (st->o_pos_slot == 0xffu)
            return -1;
    } else {
        if (st->o_c0_slot == 0xffu)
            return -1;
    }

    return 0;
}

/* ---- Codegen Helpers: Load/Modify Source Component & Store Dest ---- */

static int find_inline_def(const sm2_state_t *st, uint32_t c_reg)
{
    uint32_t i;
    for (i = 0u; i < (uint32_t)st->def_count; ++i) {
        if ((uint32_t)st->def_reg[i] == c_reg)
            return (int)i;
    }
    return -1;
}

/* Materialize one scalar component `comp` (0..3) of SM 2.0 source token `tok`
 * (including swizzle, abs, neg) into `dst_h`. May clobber `tmp_h` (and
 * SCR_T0:SCR_T1 for constant loads). Never clobbers SCR_T7. */
static void load_src_comp(g7_agx3b_buf_t *b, const sm2_state_t *st,
                          uint32_t tok, uint32_t comp,
                          uint16_t dst_h, uint16_t tmp_h)
{
    uint32_t rt = d3d_reg_type(tok);
    uint32_t rn = d3d_reg_num(tok);
    uint32_t swz = (tok >> 16u) & 0xffu;
    uint32_t sc = (swz >> (comp * 2u)) & 3u;
    uint32_t mod = (tok >> 24u) & 0xfu;
    uint16_t src_h = 0u;
    bool loaded_into_dst = false;

    if (rt == D3DSPR_CONST) {
        int di = find_inline_def(st, rn);
        if (di >= 0) {
            uint32_t bits = st->def_val[di][sc];
            if (mod == D3DSPSM_ABS)    bits &= F32_ABS_MASK;
            if (mod == D3DSPSM_NEG)    bits ^= F32_SIGN_BIT;
            if (mod == D3DSPSM_ABSNEG) bits = (bits & F32_ABS_MASK) | F32_SIGN_BIT;
            g7_agx3b_emit_ldimm32(b, dst_h, bits);
            return;
        }
        /* Bounds-validated constant load from VS u16..u19 or PS u16..u19:
         * offset = rn * 16 + sc * 4 (<= 255*16 + 12 = 4092, strictly inside 4 KiB). */
        {
            uint16_t c_uni = st->is_ps ? UINT16_C(16) : UINT16_C(16);
            int16_t off = (int16_t)(rn * 16u + sc * 4u);
            g7_agx3b_emit_copy_u32(b, SCR_T0, c_uni);
            g7_agx3b_emit_copy_u32(b, SCR_T1, (uint16_t)(c_uni + 2u));
            g7_agx3b_emit_lddev_imm(b, dst_h, SCR_T0, off, 1u, 1u, 0u);
            g7_agx3b_emit_copy_r32(b, dst_h, dst_h, 1u);
            loaded_into_dst = true;
        }
    } else if (rt == D3DSPR_TEMP) {
        src_h = slot_half(st->r_slot[rn], sc);
    } else if (rt == D3DSPR_INPUT) {
        src_h = slot_half(st->v_slot[rn], sc);
    } else if (rt == D3DSPR_TEXTURE) {
        if ((st->t_read_mask[rn] & 0xcu) == 0u && sc >= 2u) {
            uint32_t bits = (sc == 3u) ? F32_ONE : F32_ZERO;
            if (mod == D3DSPSM_ABS)    bits &= F32_ABS_MASK;
            if (mod == D3DSPSM_NEG)    bits ^= F32_SIGN_BIT;
            if (mod == D3DSPSM_ABSNEG) bits = (bits & F32_ABS_MASK) | F32_SIGN_BIT;
            g7_agx3b_emit_ldimm32(b, dst_h, bits);
            return;
        }
        src_h = slot_half(st->t_slot[rn], (uint32_t)st->t_lane_off[rn] + sc);
    } else {
        b->err = -4;
        return;
    }

    if (!loaded_into_dst) {
        if (mod == D3DSPSM_NONE) {
            if (dst_h != src_h)
                g7_agx3b_emit_copy_r32(b, dst_h, src_h, 0u);
            return;
        }
        g7_agx3b_emit_copy_r32(b, dst_h, src_h, 0u);
    }

    if (mod == D3DSPSM_ABS) {
        g7_agx3b_emit_ldimm32(b, tmp_h, F32_ABS_MASK);
        g7_agx3b_emit_bit_and(b, dst_h, dst_h, tmp_h);
    } else if (mod == D3DSPSM_NEG) {
        g7_agx3b_emit_ldimm32(b, tmp_h, F32_SIGN_BIT);
        g7_agx3b_emit_bit_xor(b, dst_h, dst_h, tmp_h);
    } else if (mod == D3DSPSM_ABSNEG) {
        g7_agx3b_emit_ldimm32(b, tmp_h, F32_SIGN_BIT);
        g7_agx3b_emit_bit_or(b, dst_h, dst_h, tmp_h);
    }
}

static uint8_t dst_slot_for(const sm2_state_t *st, uint32_t tok)
{
    uint32_t rt = d3d_reg_type(tok);
    uint32_t rn = d3d_reg_num(tok);
    if (rt == D3DSPR_TEMP)      return st->r_slot[rn];
    if (rt == D3DSPR_RASTOUT)   return st->o_pos_slot;
    if (rt == D3DSPR_ATTROUT)   return st->o_d_slot[rn];
    if (rt == D3DSPR_TEXCRDOUT) return st->o_t_slot[rn];
    if (rt == D3DSPR_COLOROUT)  return st->o_c0_slot;
    return 0xffu;
}

static void emit_saturate_if_needed(g7_agx3b_buf_t *b, uint16_t reg_h,
                                    uint16_t zero_tmp_h, uint32_t dst_tok)
{
    if (((dst_tok >> 20u) & 1u) != 0u) {
        g7_agx3b_emit_ldimm32(b, zero_tmp_h, F32_ZERO);
        g7_agx3b_emit_fadd_mod(b, reg_h, reg_h, zero_tmp_h, G7_AGX3B_FMOD_SAT);
    }
}

/* ---- VS Prologue (Bounds-Clamped VB Fetch) & Epilogue (Y-flip + UVSW) ---- */

static void emit_vs_prologue(g7_agx3b_buf_t *b, const sm2_state_t *st)
{
    sm2_vdecl_layout_t vl;
    uint32_t i;

    sm2_decode_vdecl_layout(st->vdecl_mask, st->vertex_stride, &vl);

    /* Zero-initialize all allocated temp/output slots deterministically. */
    for (i = 0u; i < (uint32_t)st->slot_count; ++i) {
        uint32_t c;
        for (c = 0u; c < 4u; ++c) {
            uint32_t init = (c == 3u) ? F32_ONE : F32_ZERO;
            g7_agx3b_emit_ldimm32(b, slot_half((uint8_t)i, c), init);
        }
    }

    /* Load vb_va (u0..u3) -> T0:T1, vertex_stride (u24) -> T6, vertex_id -> T5. */
    g7_agx3b_emit_copy_u32(b, SCR_T0, 0u);
    g7_agx3b_emit_copy_u32(b, SCR_T1, 2u);
    g7_agx3b_emit_copy_u32(b, SCR_T6, 24u);
    g7_agx3b_emit_rld_vertex_id(b, SCR_T5, 1u);
    g7_agx3b_emit_copy_r32(b, SCR_T5, SCR_T5, 1u);

    /* Compute vertex byte base offset = vertex_id * stride in T5. */
    g7_agx3b_emit_imul(b, SCR_T5, SCR_T5, SCR_T6);

    /* For each declared VS input v[i], compute its exact canonical byte offset
     * (clamped to [0, stride - 4]) and load into its assigned vec4 slot. */
    for (i = 0u; i < 8u; ++i) {
        uint32_t usage, uidx, attr_off = 0u, attr_sz = 16u;
        bool is_d3dcolor = false;
        uint8_t slot = st->v_slot[i];
        uint32_t c;

        if (slot == 0xffu)
            continue;

        usage = st->v_usage[i];
        uidx = st->v_usage_idx[i];

        if (st->vertex_stride == 0u) {
            /* Legacy synthetic-test fallback when caller omits vertex_stride. */
            if (usage == 0u || usage == 9u) {
                attr_off = 0u;
                attr_sz = 16u;
            } else if (usage == 3u) {
                attr_off = (vl.has_pos || vl.has_rhw) ? 16u : 0u;
                attr_sz = 16u;
            } else if (usage == 10u && uidx == 0u) {
                attr_off = ((vl.has_pos || vl.has_rhw) ? 16u : 0u) + (vl.has_norm ? 16u : 0u);
                attr_sz = 16u;
                is_d3dcolor = false;
            } else if (usage == 10u && uidx == 1u) {
                attr_off = ((vl.has_pos || vl.has_rhw) ? 16u : 0u) + (vl.has_norm ? 16u : 0u) +
                           (vl.has_diff ? 4u : 0u);
                attr_sz = 4u;
                is_d3dcolor = true;
            } else if (usage == 5u) {
                attr_off = ((vl.has_pos || vl.has_rhw) ? 16u : 0u) + (vl.has_norm ? 16u : 0u) +
                           (vl.has_diff ? 16u : 0u) + (vl.has_spec ? 4u : 0u) + uidx * 16u;
                attr_sz = (vl.n_tex > 0u) ? 16u : 8u;
            } else {
                attr_off = i * 16u;
                attr_sz = 16u;
            }
        } else if (usage == 0u || usage == 9u) {
            /* POSITION / POSITIONT */
            attr_off = vl.pos_off;
            attr_sz = (vl.exp_pos != 0u) ? vl.exp_pos : 16u;
        } else if (usage == 3u) {
            /* NORMAL */
            attr_off = vl.norm_off;
            attr_sz = (vl.exp_norm != 0u) ? vl.exp_norm : 12u;
        } else if (usage == 10u && uidx == 0u) {
            /* COLOR0 (DIFFUSE): D3DCOLOR (4 B BGRA8) or FLOAT4 (16 B RGBA) */
            attr_off = vl.diff_off;
            attr_sz = (vl.exp_diff != 0u) ? vl.exp_diff : 16u;
            is_d3dcolor = (vl.has_diff && vl.exp_diff == 4u);
        } else if (usage == 10u && uidx == 1u) {
            /* COLOR1 (SPECULAR): D3DCOLOR (4 B BGRA8) */
            attr_off = vl.spec_off;
            attr_sz = 4u;
            is_d3dcolor = true;
        } else if (usage == 5u && uidx < 8u) {
            /* TEXCOORD[uidx]: FLOAT2/FLOAT3/FLOAT4 */
            attr_off = vl.tex_off[uidx];
            attr_sz = (vl.exp_tex != 0u) ? vl.exp_tex : 8u;
        } else {
            attr_off = i * 16u;
            attr_sz = 16u;
        }

        if (is_d3dcolor) {
            /* Clamp offset to (stride - 4), load u32 BGRA, unpack to RGBA f32. */
            g7_agx3b_emit_ldimm32(b, SCR_T2, 4u);
            g7_agx3b_emit_isub(b, SCR_T2, SCR_T6, SCR_T2); /* stride - 4 */
            g7_agx3b_emit_ldimm32(b, SCR_T3, attr_off);
            g7_agx3b_emit_isel(b, SCR_T3, SCR_T3, SCR_T2, SCR_T3, SCR_T2, G7_AGX3B_ICOND_ULT);
            g7_agx3b_emit_iadd(b, SCR_T3, SCR_T5, SCR_T3);
            g7_agx3b_emit_lddev_reg(b, SCR_T4, SCR_T0, SCR_T3, 1u, 1u, 0u);
            g7_agx3b_emit_copy_r32(b, SCR_T4, SCR_T4, 1u);

            /* Unpack BGRA8 (R=[23:16], G=[15:8], B=[7:0], A=[31:24]) * (1/255). */
            {
                static const uint32_t shifts[4] = { 16u, 8u, 0u, 24u };
                g7_agx3b_emit_ldimm32(b, SCR_T7, 0xffu);
                for (c = 0u; c < 4u; ++c) {
                    g7_agx3b_emit_ldimm32(b, SCR_T2, shifts[c]);
                    g7_agx3b_emit_lsr(b, SCR_T3, SCR_T4, SCR_T2);
                    g7_agx3b_emit_bit_and(b, SCR_T3, SCR_T3, SCR_T7);
                    g7_agx3b_emit_u32_to_f32(b, SCR_T3, SCR_T3);
                    g7_agx3b_emit_ldimm32(b, SCR_T2, F32_INV255);
                    g7_agx3b_emit_fmul(b, slot_half(slot, c), SCR_T3, SCR_T2);
                }
            }
        } else {
            /* Bounds-clamped per-component float load (always inside [0, stride - 4]). */
            uint32_t comps = attr_sz / 4u;
            if (comps > 4u) comps = 4u;
            g7_agx3b_emit_ldimm32(b, SCR_T7, 4u);
            g7_agx3b_emit_isub(b, SCR_T7, SCR_T6, SCR_T7); /* max_off = stride - 4 */
            for (c = 0u; c < comps; ++c) {
                uint32_t coff = attr_off + c * 4u;
                g7_agx3b_emit_ldimm32(b, SCR_T2, coff);
                g7_agx3b_emit_isel(b, SCR_T3, SCR_T2, SCR_T7, SCR_T2, SCR_T7, G7_AGX3B_ICOND_ULT);
                g7_agx3b_emit_iadd(b, SCR_T3, SCR_T5, SCR_T3);
                g7_agx3b_emit_lddev_reg(b, SCR_T4, SCR_T0, SCR_T3, 1u, 1u, 0u);
                g7_agx3b_emit_copy_r32(b, slot_half(slot, c), SCR_T4, 1u);
            }
        }
    }
}

static void emit_vs_epilogue(g7_agx3b_buf_t *b, sm2_state_t *st)
{
    uint16_t uvs_idx = 0u;
    uint32_t c, i;

    /* D3D9 clip-space Y-flip: oPos.y = -oPos.y (AGX viewport +Y is down). */
    g7_agx3b_emit_ldimm32(b, SCR_T6, F32_SIGN_BIT);
    g7_agx3b_emit_bit_xor(b, slot_half(st->o_pos_slot, 1u),
                          slot_half(st->o_pos_slot, 1u), SCR_T6);

    /* Emit oPos.xyzw -> UVS 0..3. Wait on slot 1 before re-staging stg0 so
     * the previous asynchronous uvsw(slot 1) finishes reading stg0 first! */
    for (c = 0u; c < 4u; ++c) {
        g7_agx3b_emit_stage_r32(b, 0u, slot_half(st->o_pos_slot, c),
                                (uvs_idx > 0u) ? 1u : 0u);
        g7_agx3b_emit_uvsw(b, 0u, uvs_idx++, 1u);
    }

    /* Emit oD0..oD1 */
    for (i = 0u; i < 2u; ++i) {
        if (st->o_d_slot[i] == 0xffu) continue;
        for (c = 0u; c < 4u; ++c) {
            g7_agx3b_emit_stage_r32(b, 0u, slot_half(st->o_d_slot[i], c), 1u);
            g7_agx3b_emit_uvsw(b, 0u, uvs_idx++, 1u);
        }
    }

    /* Emit oT0..oT3 */
    for (i = 0u; i < 4u; ++i) {
        if (st->o_t_slot[i] == 0xffu) continue;
        for (c = 0u; c < 4u; ++c) {
            g7_agx3b_emit_stage_r32(b, 0u, slot_half(st->o_t_slot[i], c), 1u);
            g7_agx3b_emit_uvsw(b, 0u, uvs_idx++, 1u);
        }
    }

    st->vs_out_count = (uint8_t)uvs_idx;
}

/* ---- PS Prologue (Perspective Varying Interpolation + Kill Init) ---- */

static void emit_ps_prologue(g7_agx3b_buf_t *b, sm2_state_t *st)
{
    uint32_t i, c;
    uint16_t cf = 1u;
    uint16_t last_cf = 0u;

    /* Open pixel entry gate at +0x0000 (mandatory first instruction on G15C). */
    g7_agx3b_emit_pixwait_entry(b);

    /* Zero-initialize allocated slots and kill accumulator SCR_T7 = 0 (alive). */
    for (i = 0u; i < (uint32_t)st->slot_count; ++i) {
        for (c = 0u; c < 4u; ++c) {
            uint32_t init = (c == 3u) ? F32_ONE : F32_ZERO;
            g7_agx3b_emit_ldimm32(b, slot_half((uint8_t)i, c), init);
        }
    }
    g7_agx3b_emit_ldimm32(b, SCR_T7, 0u);

    /* Compute exact final CF index emitted so kill_rcp (f46=1) fires on the
     * last interpolated scalar even when .xy-only t[i] skips cf+2, cf+3. */
    {
        uint16_t scan_cf = 1u;
        for (i = 0u; i < 2u; ++i) {
            if (st->v_slot[i] != 0xffu) {
                last_cf = (uint16_t)(scan_cf + 3u);
                scan_cf += 4u;
            }
        }
        for (i = 0u; i < 8u; ++i) {
            if (st->t_used[i] != 0u) {
                uint16_t ncomp = ((st->t_read_mask[i] & 0xcu) == 0u) ? 2u : 4u;
                last_cf = (uint16_t)(scan_cf + ncomp - 1u);
                scan_cf += 4u;
            }
        }
    }
    if (last_cf == 0u)
        return;

    /* Interpolate projective RHW (cf 0) -> reciprocal 1/W in SCR_T1 using
     * AGX3B hardware rhw_interp + persp_rcp + f32mul.ep4 (persp_mul), setting
     * kill_rcp (f46=1) on the final varying component just like Mesa. */
    g7_agx3b_emit_rhw_interp(b, SCR_T0);
    g7_agx3b_emit_persp_rcp(b, SCR_T1, SCR_T0);

    /* Interpolate used color varyings v0..v1 */
    for (i = 0u; i < 2u; ++i) {
        if (st->v_slot[i] == 0xffu) continue;
        st->ps_v_cf[i] = (uint8_t)cf;
        for (c = 0u; c < 4u; ++c) {
            uint16_t dh = slot_half(st->v_slot[i], c);
            uint16_t cur_cf = (uint16_t)(cf + c);
            g7_agx3b_emit_f32interp(b, dh, cur_cf, true);
            g7_agx3b_emit_persp_mul_ex(b, dh, dh, SCR_T1, cur_cf, cur_cf == last_cf);
        }
        cf += 4u;
        st->ps_in_count++;
    }

    /* Interpolate used texcoord varyings t0..t7 (4-float VIT stride; .xy-only
     * t[i] interpolates only cf+0, cf+1 into its packed half-slot). */
    for (i = 0u; i < 8u; ++i) {
        uint32_t ncomp;
        if (!st->t_used[i]) continue;
        st->ps_t_cf[i] = (uint8_t)cf;
        ncomp = ((st->t_read_mask[i] & 0xcu) == 0u) ? 2u : 4u;
        for (c = 0u; c < ncomp; ++c) {
            uint16_t dh = slot_half(st->t_slot[i], (uint32_t)st->t_lane_off[i] + c);
            uint16_t cur_cf = (uint16_t)(cf + c);
            g7_agx3b_emit_f32interp(b, dh, cur_cf, true);
            g7_agx3b_emit_persp_mul_ex(b, dh, dh, SCR_T1, cur_cf, cur_cf == last_cf);
        }
        cf += 4u;
        st->ps_in_count++;
    }
}

/* ---- PS Epilogue: Inline movmsk Alpha-Test + lldcol/lstcol 15-Factor Blend ---- */

/* Fixed epilogue register map (all SM 2.0 body temps are dead once oC0 is copied!). */
#define EP_SRC_R  UINT16_C(0)
#define EP_SRC_G  UINT16_C(2)
#define EP_SRC_B  UINT16_C(4)
#define EP_SRC_A  UINT16_C(6)
#define EP_DST_R  UINT16_C(8)
#define EP_DST_G  UINT16_C(10)
#define EP_DST_B  UINT16_C(12)
#define EP_DST_A  UINT16_C(14)
#define EP_BF_R   UINT16_C(16)
#define EP_BF_G   UINT16_C(18)
#define EP_BF_B   UINT16_C(20)
#define EP_BF_A   UINT16_C(22)
#define EP_SF_R   UINT16_C(24)
#define EP_SF_G   UINT16_C(26)
#define EP_SF_B   UINT16_C(28)
#define EP_SF_A   UINT16_C(30)
#define EP_DF_R   UINT16_C(32)
#define EP_DF_G   UINT16_C(34)
#define EP_DF_B   UINT16_C(36)
#define EP_DF_A   UINT16_C(38)
#define EP_RES_R  UINT16_C(40)
#define EP_RES_G  UINT16_C(42)
#define EP_RES_B  UINT16_C(44)
#define EP_RES_A  UINT16_C(46)
#define EP_BPACK  UINT16_C(48)
#define EP_BFACT  UINT16_C(50)
#define EP_ZERO   UINT16_C(52)
#define EP_ONE    UINT16_C(54)
#define EP_PACKED UINT16_C(56) /* 32-bit pair of packed U8 RGBA halves (h56, h57) */
#define EP_FSEL   UINT16_C(58) /* blend factor selector (0..14) */
#define EP_KWORD  UINT16_C(60) /* kill mask word (saved from SCR_T7) */
#define EP_SATM   UINT16_C(62) /* min(src.a, 1 - dst.a) */
#define EP_INVA   UINT16_C(64) /* 1 - src.a */
#define EP_INVDA  UINT16_C(66) /* 1 - dst.a */

static void emit_eval_blend_factor(g7_agx3b_buf_t *b, uint16_t fcode_h, uint16_t out_base_h)
{
    uint32_t c;
    /* Start with default 1.0 across all 4 channels. */
    for (c = 0u; c < 4u; ++c)
        g7_agx3b_emit_copy_r32(b, (uint16_t)(out_base_h + c * 2u), EP_ONE, 0u);

    /* 0: ZERO */
    g7_agx3b_emit_ldimm32(b, SCR_T0, 0u);
    for (c = 0u; c < 4u; ++c)
        g7_agx3b_emit_isel(b, (uint16_t)(out_base_h + c * 2u), fcode_h, SCR_T0,
                           EP_ZERO, (uint16_t)(out_base_h + c * 2u), G7_AGX3B_ICOND_EQ);

    /* 2: SRCCOLOR */
    g7_agx3b_emit_ldimm32(b, SCR_T0, 2u);
    for (c = 0u; c < 4u; ++c)
        g7_agx3b_emit_isel(b, (uint16_t)(out_base_h + c * 2u), fcode_h, SCR_T0,
                           (uint16_t)(EP_SRC_R + c * 2u),
                           (uint16_t)(out_base_h + c * 2u), G7_AGX3B_ICOND_EQ);

    /* 3: INVSRCCOLOR */
    g7_agx3b_emit_ldimm32(b, SCR_T0, 3u);
    for (c = 0u; c < 4u; ++c) {
        g7_agx3b_emit_fadd_mod(b, SCR_T1, EP_ONE, (uint16_t)(EP_SRC_R + c * 2u), G7_AGX3B_FMOD_S1_NEG);
        g7_agx3b_emit_isel(b, (uint16_t)(out_base_h + c * 2u), fcode_h, SCR_T0,
                           SCR_T1, (uint16_t)(out_base_h + c * 2u), G7_AGX3B_ICOND_EQ);
    }

    /* 4: SRCALPHA, 13: BOTHSRCALPHA */
    g7_agx3b_emit_ldimm32(b, SCR_T0, 4u);
    for (c = 0u; c < 4u; ++c)
        g7_agx3b_emit_isel(b, (uint16_t)(out_base_h + c * 2u), fcode_h, SCR_T0,
                           EP_SRC_A, (uint16_t)(out_base_h + c * 2u), G7_AGX3B_ICOND_EQ);
    g7_agx3b_emit_ldimm32(b, SCR_T0, 13u);
    for (c = 0u; c < 4u; ++c)
        g7_agx3b_emit_isel(b, (uint16_t)(out_base_h + c * 2u), fcode_h, SCR_T0,
                           EP_SRC_A, (uint16_t)(out_base_h + c * 2u), G7_AGX3B_ICOND_EQ);

    /* 5: INVSRCALPHA, 14: BOTHINVSRCALPHA */
    g7_agx3b_emit_ldimm32(b, SCR_T0, 5u);
    for (c = 0u; c < 4u; ++c)
        g7_agx3b_emit_isel(b, (uint16_t)(out_base_h + c * 2u), fcode_h, SCR_T0,
                           EP_INVA, (uint16_t)(out_base_h + c * 2u), G7_AGX3B_ICOND_EQ);
    g7_agx3b_emit_ldimm32(b, SCR_T0, 14u);
    for (c = 0u; c < 4u; ++c)
        g7_agx3b_emit_isel(b, (uint16_t)(out_base_h + c * 2u), fcode_h, SCR_T0,
                           EP_INVA, (uint16_t)(out_base_h + c * 2u), G7_AGX3B_ICOND_EQ);

    /* 6: DESTALPHA */
    g7_agx3b_emit_ldimm32(b, SCR_T0, 6u);
    for (c = 0u; c < 4u; ++c)
        g7_agx3b_emit_isel(b, (uint16_t)(out_base_h + c * 2u), fcode_h, SCR_T0,
                           EP_DST_A, (uint16_t)(out_base_h + c * 2u), G7_AGX3B_ICOND_EQ);

    /* 7: INVDESTALPHA */
    g7_agx3b_emit_ldimm32(b, SCR_T0, 7u);
    for (c = 0u; c < 4u; ++c)
        g7_agx3b_emit_isel(b, (uint16_t)(out_base_h + c * 2u), fcode_h, SCR_T0,
                           EP_INVDA, (uint16_t)(out_base_h + c * 2u), G7_AGX3B_ICOND_EQ);

    /* 8: DESTCOLOR */
    g7_agx3b_emit_ldimm32(b, SCR_T0, 8u);
    for (c = 0u; c < 4u; ++c)
        g7_agx3b_emit_isel(b, (uint16_t)(out_base_h + c * 2u), fcode_h, SCR_T0,
                           (uint16_t)(EP_DST_R + c * 2u),
                           (uint16_t)(out_base_h + c * 2u), G7_AGX3B_ICOND_EQ);

    /* 9: INVDESTCOLOR */
    g7_agx3b_emit_ldimm32(b, SCR_T0, 9u);
    for (c = 0u; c < 4u; ++c) {
        g7_agx3b_emit_fadd_mod(b, SCR_T1, EP_ONE, (uint16_t)(EP_DST_R + c * 2u), G7_AGX3B_FMOD_S1_NEG);
        g7_agx3b_emit_isel(b, (uint16_t)(out_base_h + c * 2u), fcode_h, SCR_T0,
                           SCR_T1, (uint16_t)(out_base_h + c * 2u), G7_AGX3B_ICOND_EQ);
    }

    /* 10: SRCALPHASAT = (min(src.a, 1 - dst.a), ..., 1.0) */
    g7_agx3b_emit_ldimm32(b, SCR_T0, 10u);
    for (c = 0u; c < 3u; ++c)
        g7_agx3b_emit_isel(b, (uint16_t)(out_base_h + c * 2u), fcode_h, SCR_T0,
                           EP_SATM, (uint16_t)(out_base_h + c * 2u), G7_AGX3B_ICOND_EQ);
    g7_agx3b_emit_isel(b, (uint16_t)(out_base_h + 6u), fcode_h, SCR_T0,
                       EP_ONE, (uint16_t)(out_base_h + 6u), G7_AGX3B_ICOND_EQ);

    /* 11: BLENDFACTOR */
    g7_agx3b_emit_ldimm32(b, SCR_T0, 11u);
    for (c = 0u; c < 4u; ++c)
        g7_agx3b_emit_isel(b, (uint16_t)(out_base_h + c * 2u), fcode_h, SCR_T0,
                           (uint16_t)(EP_BF_R + c * 2u),
                           (uint16_t)(out_base_h + c * 2u), G7_AGX3B_ICOND_EQ);

    /* 12: INVBLENDFACTOR */
    g7_agx3b_emit_ldimm32(b, SCR_T0, 12u);
    for (c = 0u; c < 4u; ++c) {
        g7_agx3b_emit_fadd_mod(b, SCR_T1, EP_ONE, (uint16_t)(EP_BF_R + c * 2u), G7_AGX3B_FMOD_S1_NEG);
        g7_agx3b_emit_isel(b, (uint16_t)(out_base_h + c * 2u), fcode_h, SCR_T0,
                           SCR_T1, (uint16_t)(out_base_h + c * 2u), G7_AGX3B_ICOND_EQ);
    }
}

static void emit_ps_epilogue(g7_agx3b_buf_t *b, const sm2_state_t *st)
{
    uint32_t c;

    /* Move oC0.rgba into SCR_T2..SCR_T5 first (avoid overlap if oC0 was slot 0),
     * save kill accumulator SCR_T7 -> EP_KWORD, then populate EP_SRC_R..A. */
    for (c = 0u; c < 4u; ++c)
        g7_agx3b_emit_copy_r32(b, (uint16_t)(SCR_T2 + c * 2u), slot_half(st->o_c0_slot, c), 0u);
    g7_agx3b_emit_copy_r32(b, EP_KWORD, SCR_T7, 0u);
    for (c = 0u; c < 4u; ++c)
        g7_agx3b_emit_copy_r32(b, (uint16_t)(EP_SRC_R + c * 2u), (uint16_t)(SCR_T2 + c * 2u), 0u);

    g7_agx3b_emit_ldimm32(b, EP_ZERO, F32_ZERO);
    g7_agx3b_emit_ldimm32(b, EP_ONE, F32_ONE);

    /* Load blend_pack (+0x38) and blend_factor (+0x3C) from draw_unif_va =
     * tex_table_va - 0x100 with a positive +0x38 immediate offset (avoiding
     * negative immediate offset ambiguity on G15C lddev). Zero 0x100000000 loads! */
    g7_agx3b_emit_copy_u32(b, SCR_T0, 0u);
    g7_agx3b_emit_copy_u32(b, SCR_T1, 2u);
    g7_agx3b_emit_ldimm32(b, SCR_T2, 0x100u);
    g7_agx3b_emit_ldimm32(b, SCR_T3, 1u);
    g7_agx3b_emit_ldimm32(b, SCR_T4, 0u);
    g7_agx3b_emit_isel(b, SCR_T3, SCR_T0, SCR_T2, SCR_T3, SCR_T4, G7_AGX3B_ICOND_ULT);
    g7_agx3b_emit_isub(b, SCR_T0, SCR_T0, SCR_T2);
    g7_agx3b_emit_isub(b, SCR_T1, SCR_T1, SCR_T3);
    g7_agx3b_emit_lddev_imm(b, EP_BPACK, SCR_T0, (int16_t)0x38, 3u, 1u, 0u);
    g7_agx3b_emit_copy_r32(b, EP_BPACK, EP_BPACK, 1u);

    /* Clamp src to [0, 1]. */
    for (c = 0u; c < 4u; ++c)
        g7_agx3b_emit_fadd_mod(b, (uint16_t)(EP_SRC_R + c * 2u),
                               (uint16_t)(EP_SRC_R + c * 2u), EP_ZERO, G7_AGX3B_FMOD_SAT);

    /* ---- 1. Inline D3D9 Alpha-Test + texkill -> movmsk ---- */
    /* a_u8 = u32(src.a * 255.0 + 0.5) in SCR_T2 */
    g7_agx3b_emit_ldimm32(b, SCR_T0, F32_255);
    g7_agx3b_emit_ldimm32(b, SCR_T1, F32_HALF);
    g7_agx3b_emit_ffma(b, SCR_T2, EP_SRC_A, SCR_T0, SCR_T1);
    g7_agx3b_emit_f32_to_u32(b, SCR_T2, SCR_T2);

    /* at_ref = (blend_pack >> 20) & 0xFF in SCR_T3 */
    g7_agx3b_emit_ldimm32(b, SCR_T0, 20u);
    g7_agx3b_emit_lsr(b, SCR_T3, EP_BPACK, SCR_T0);
    g7_agx3b_emit_ldimm32(b, SCR_T0, 0xffu);
    g7_agx3b_emit_bit_and(b, SCR_T3, SCR_T3, SCR_T0);

    /* at_func = (blend_pack >> 17) & 7 in SCR_T4 */
    g7_agx3b_emit_ldimm32(b, SCR_T0, 17u);
    g7_agx3b_emit_lsr(b, SCR_T4, EP_BPACK, SCR_T0);
    g7_agx3b_emit_ldimm32(b, SCR_T0, 7u);
    g7_agx3b_emit_bit_and(b, SCR_T4, SCR_T4, SCR_T0);

    /* Evaluate D3D9 compare func 0..7 -> SCR_T5 (1 = pass, 0 = fail). */
    g7_agx3b_emit_ldimm32(b, SCR_T5, 1u); /* default ALWAYS (7) */
    g7_agx3b_emit_ldimm32(b, SCR_T6, 0u);
    g7_agx3b_emit_ldimm32(b, SCR_T7, 1u);

    /* 0: NEVER -> 0 */
    g7_agx3b_emit_isel(b, SCR_T5, SCR_T4, SCR_T6, SCR_T6, SCR_T5, G7_AGX3B_ICOND_EQ);
    /* 1: LESS (a < ref) */
    g7_agx3b_emit_isel(b, SCR_T0, SCR_T2, SCR_T3, SCR_T7, SCR_T6, G7_AGX3B_ICOND_ULT);
    g7_agx3b_emit_ldimm32(b, SCR_T1, 1u);
    g7_agx3b_emit_isel(b, SCR_T5, SCR_T4, SCR_T1, SCR_T0, SCR_T5, G7_AGX3B_ICOND_EQ);
    /* 2: EQUAL (a == ref) */
    g7_agx3b_emit_isel(b, SCR_T0, SCR_T2, SCR_T3, SCR_T7, SCR_T6, G7_AGX3B_ICOND_EQ);
    g7_agx3b_emit_ldimm32(b, SCR_T1, 2u);
    g7_agx3b_emit_isel(b, SCR_T5, SCR_T4, SCR_T1, SCR_T0, SCR_T5, G7_AGX3B_ICOND_EQ);
    /* 3: LESSEQUAL (!(a > ref)) */
    g7_agx3b_emit_isel(b, SCR_T0, SCR_T2, SCR_T3, SCR_T6, SCR_T7, G7_AGX3B_ICOND_UGT);
    g7_agx3b_emit_ldimm32(b, SCR_T1, 3u);
    g7_agx3b_emit_isel(b, SCR_T5, SCR_T4, SCR_T1, SCR_T0, SCR_T5, G7_AGX3B_ICOND_EQ);
    /* 4: GREATER (a > ref) */
    g7_agx3b_emit_isel(b, SCR_T0, SCR_T2, SCR_T3, SCR_T7, SCR_T6, G7_AGX3B_ICOND_UGT);
    g7_agx3b_emit_ldimm32(b, SCR_T1, 4u);
    g7_agx3b_emit_isel(b, SCR_T5, SCR_T4, SCR_T1, SCR_T0, SCR_T5, G7_AGX3B_ICOND_EQ);
    /* 5: NOTEQUAL (!(a == ref)) */
    g7_agx3b_emit_isel(b, SCR_T0, SCR_T2, SCR_T3, SCR_T6, SCR_T7, G7_AGX3B_ICOND_EQ);
    g7_agx3b_emit_ldimm32(b, SCR_T1, 5u);
    g7_agx3b_emit_isel(b, SCR_T5, SCR_T4, SCR_T1, SCR_T0, SCR_T5, G7_AGX3B_ICOND_EQ);
    /* 6: GREATEREQUAL (!(a < ref)) */
    g7_agx3b_emit_isel(b, SCR_T0, SCR_T2, SCR_T3, SCR_T6, SCR_T7, G7_AGX3B_ICOND_ULT);
    g7_agx3b_emit_ldimm32(b, SCR_T1, 6u);
    g7_agx3b_emit_isel(b, SCR_T5, SCR_T4, SCR_T1, SCR_T0, SCR_T5, G7_AGX3B_ICOND_EQ);

    /* If at_en ((blend_pack >> 16) & 1) != 0 && pass == 0, set EP_KWORD = ZS_KILL_ALL. */
    g7_agx3b_emit_ldimm32(b, SCR_T0, 16u);
    g7_agx3b_emit_lsr(b, SCR_T1, EP_BPACK, SCR_T0);
    g7_agx3b_emit_bit_and(b, SCR_T1, SCR_T1, SCR_T7); /* at_en */
    g7_agx3b_emit_ldimm32(b, SCR_T2, ZS_KILL_ALL);
    g7_agx3b_emit_isel(b, SCR_T0, SCR_T5, SCR_T6, SCR_T2, EP_KWORD, G7_AGX3B_ICOND_EQ);
    g7_agx3b_emit_isel(b, EP_KWORD, SCR_T1, SCR_T6, EP_KWORD, SCR_T0, G7_AGX3B_ICOND_EQ);

    /* Emit AGX3B 1x coverage writeout matching Mesa (ffp_ps +0x0204..0x0240):
     *   cov = rld SR2 (1x pixel coverage)
     *   killed_word = ((cov << 4) | cov) << 4
     *   alive_word  = killed_word | (cov & 1)
     *   stg0 = (EP_KWORD == 0) ? alive_word : killed_word
     * Passing raw 0 to movmsk discards every pixel! */
    g7_agx3b_emit_ldimm32(b, SCR_T0, 0u);
    g7_agx3b_emit_rld_cov1x(b, SCR_T0, 4u);
    g7_agx3b_emit_copy_r32(b, SCR_T0, SCR_T0, 4u);
    g7_agx3b_emit_ldimm32(b, SCR_T1, 4u);
    g7_agx3b_emit_sll(b, SCR_T2, SCR_T0, SCR_T1);
    g7_agx3b_emit_bit_or(b, SCR_T2, SCR_T2, SCR_T0);
    g7_agx3b_emit_sll(b, SCR_T2, SCR_T2, SCR_T1);      /* killed_word */
    g7_agx3b_emit_ldimm32(b, SCR_T1, 1u);
    g7_agx3b_emit_bit_and(b, SCR_T3, SCR_T0, SCR_T1);
    g7_agx3b_emit_bit_or(b, SCR_T3, SCR_T2, SCR_T3);   /* alive_word */
    g7_agx3b_emit_ldimm32(b, SCR_T1, 0u);
    g7_agx3b_emit_isel(b, SCR_T0, EP_KWORD, SCR_T1, SCR_T3, SCR_T2, G7_AGX3B_ICOND_EQ);
    g7_agx3b_emit_stage_r32(b, 0u, SCR_T0, 0u);
    g7_agx3b_emit_pixwait(b, G7_AGX3B_PIX_CLASS_ZS, 0u);
    g7_agx3b_emit_movmsk(b, 1u);
    g7_agx3b_emit_pixrel(b, G7_AGX3B_PIX_CLASS_ZS, false);

    /* ---- 2. Tilebuffer Read (lldcol + normflt) ---- */
    g7_agx3b_emit_pixwait(b, G7_AGX3B_PIX_CLASS_COL_RD, 0u);
    g7_agx3b_emit_lldcol_rgba8(b, EP_PACKED);
    g7_agx3b_emit_normflt_2x(b, EP_DST_R, EP_PACKED, true);
    g7_agx3b_emit_normflt_2x(b, EP_DST_B, (uint16_t)(EP_PACKED + 1u), false);

    /* ---- 3. Inline 15-Factor / 5-Op Programmable D3D9 Blend ---- */
    /* Unpack blend_factor ARGB -> EP_BF_R..A */
    {
        static const uint32_t shifts[4] = { 16u, 8u, 0u, 24u };
        g7_agx3b_emit_ldimm32(b, SCR_T7, 0xffu);
        for (c = 0u; c < 4u; ++c) {
            g7_agx3b_emit_ldimm32(b, SCR_T0, shifts[c]);
            g7_agx3b_emit_lsr(b, SCR_T1, EP_BFACT, SCR_T0);
            g7_agx3b_emit_bit_and(b, SCR_T1, SCR_T1, SCR_T7);
            g7_agx3b_emit_u32_to_f32(b, SCR_T1, SCR_T1);
            g7_agx3b_emit_ldimm32(b, SCR_T0, F32_INV255);
            g7_agx3b_emit_fmul(b, (uint16_t)(EP_BF_R + c * 2u), SCR_T1, SCR_T0);
        }
    }

    /* Precompute 1 - src.a, 1 - dst.a, min(src.a, 1 - dst.a). */
    g7_agx3b_emit_fadd_mod(b, EP_INVA, EP_ONE, EP_SRC_A, G7_AGX3B_FMOD_S1_NEG);
    g7_agx3b_emit_fadd_mod(b, EP_INVDA, EP_ONE, EP_DST_A, G7_AGX3B_FMOD_S1_NEG);
    g7_agx3b_emit_fmin(b, EP_SATM, EP_SRC_A, EP_INVDA);

    /* b_src = (blend_pack >> 1) & 0xF -> evaluate SF */
    g7_agx3b_emit_ldimm32(b, SCR_T0, 1u);
    g7_agx3b_emit_lsr(b, EP_FSEL, EP_BPACK, SCR_T0);
    g7_agx3b_emit_ldimm32(b, SCR_T0, 0xfu);
    g7_agx3b_emit_bit_and(b, EP_FSEL, EP_FSEL, SCR_T0);
    emit_eval_blend_factor(b, EP_FSEL, EP_SF_R);

    /* b_dst = (blend_pack >> 5) & 0xF, overridden for BOTHSRCALPHA(13)/BOTHINVSRCALPHA(14) */
    g7_agx3b_emit_ldimm32(b, SCR_T0, 5u);
    g7_agx3b_emit_lsr(b, SCR_T2, EP_BPACK, SCR_T0);
    g7_agx3b_emit_ldimm32(b, SCR_T0, 0xfu);
    g7_agx3b_emit_bit_and(b, SCR_T2, SCR_T2, SCR_T0);
    g7_agx3b_emit_ldimm32(b, SCR_T0, 13u);
    g7_agx3b_emit_ldimm32(b, SCR_T1, 5u);
    g7_agx3b_emit_isel(b, SCR_T2, EP_FSEL, SCR_T0, SCR_T1, SCR_T2, G7_AGX3B_ICOND_EQ);
    g7_agx3b_emit_ldimm32(b, SCR_T0, 14u);
    g7_agx3b_emit_ldimm32(b, SCR_T1, 4u);
    g7_agx3b_emit_isel(b, EP_FSEL, EP_FSEL, SCR_T0, SCR_T1, SCR_T2, G7_AGX3B_ICOND_EQ);
    emit_eval_blend_factor(b, EP_FSEL, EP_DF_R);

    /* b_op = (blend_pack >> 9) & 7 in EP_FSEL */
    g7_agx3b_emit_ldimm32(b, SCR_T0, 9u);
    g7_agx3b_emit_lsr(b, EP_FSEL, EP_BPACK, SCR_T0);
    g7_agx3b_emit_ldimm32(b, SCR_T0, 7u);
    g7_agx3b_emit_bit_and(b, EP_FSEL, EP_FSEL, SCR_T0);

    /* blend_en = blend_pack & 1 in SCR_T7 */
    g7_agx3b_emit_ldimm32(b, SCR_T0, 1u);
    g7_agx3b_emit_bit_and(b, SCR_T7, EP_BPACK, SCR_T0);

    /* Combine per channel: ADD(0), SUB(1), REVSUB(2), MIN(3), MAX(4), clamp [0,1]. */
    for (c = 0u; c < 4u; ++c) {
        uint16_t sr = (uint16_t)(EP_SRC_R + c * 2u);
        uint16_t dr = (uint16_t)(EP_DST_R + c * 2u);
        uint16_t sf = (uint16_t)(EP_SF_R + c * 2u);
        uint16_t df = (uint16_t)(EP_DF_R + c * 2u);
        uint16_t rr = (uint16_t)(EP_RES_R + c * 2u);

        g7_agx3b_emit_fmul(b, SCR_T2, sr, sf); /* src * sf */
        g7_agx3b_emit_fmul(b, SCR_T3, dr, df); /* dst * df */

        /* Default 0: ADD */
        g7_agx3b_emit_fadd(b, rr, SCR_T2, SCR_T3);
        /* 1: SUB (src*sf - dst*df) */
        g7_agx3b_emit_fadd_mod(b, SCR_T4, SCR_T2, SCR_T3, G7_AGX3B_FMOD_S1_NEG);
        g7_agx3b_emit_ldimm32(b, SCR_T0, 1u);
        g7_agx3b_emit_isel(b, rr, EP_FSEL, SCR_T0, SCR_T4, rr, G7_AGX3B_ICOND_EQ);
        /* 2: REVSUB (dst*df - src*sf) */
        g7_agx3b_emit_fadd_mod(b, SCR_T4, SCR_T3, SCR_T2, G7_AGX3B_FMOD_S1_NEG);
        g7_agx3b_emit_ldimm32(b, SCR_T0, 2u);
        g7_agx3b_emit_isel(b, rr, EP_FSEL, SCR_T0, SCR_T4, rr, G7_AGX3B_ICOND_EQ);
        /* 3: MIN(src, dst) */
        g7_agx3b_emit_fmin(b, SCR_T4, sr, dr);
        g7_agx3b_emit_ldimm32(b, SCR_T0, 3u);
        g7_agx3b_emit_isel(b, rr, EP_FSEL, SCR_T0, SCR_T4, rr, G7_AGX3B_ICOND_EQ);
        /* 4: MAX(src, dst) */
        g7_agx3b_emit_fmax(b, SCR_T4, sr, dr);
        g7_agx3b_emit_ldimm32(b, SCR_T0, 4u);
        g7_agx3b_emit_isel(b, rr, EP_FSEL, SCR_T0, SCR_T4, rr, G7_AGX3B_ICOND_EQ);

        /* Saturate to [0, 1], then select src when blend_en == 0. */
        g7_agx3b_emit_fadd_mod(b, rr, rr, EP_ZERO, G7_AGX3B_FMOD_SAT);
        g7_agx3b_emit_ldimm32(b, SCR_T0, 0u);
        g7_agx3b_emit_isel(b, rr, SCR_T7, SCR_T0, sr, rr, G7_AGX3B_ICOND_EQ);
    }

    /* Optional linear -> sRGB write conversion on RGB (blend_pack bit 29,
     * D3DRS_SRGBWRITEENABLE). Uses clamped fmax(ch, 1e-6) before flog2 so 0.0
     * never produces NaN/Inf. */
    g7_agx3b_emit_ldimm32(b, SCR_T0, 29u);
    g7_agx3b_emit_lsr(b, SCR_T7, EP_BPACK, SCR_T0);
    g7_agx3b_emit_ldimm32(b, SCR_T0, 1u);
    g7_agx3b_emit_bit_and(b, SCR_T7, SCR_T7, SCR_T0);
    for (c = 0u; c < 3u; ++c) {
        uint16_t ch = (uint16_t)(EP_RES_R + c * 2u);
        g7_agx3b_emit_ldimm32(b, SCR_T0, F32_SRGB_EPS);
        g7_agx3b_emit_fmax(b, SCR_T1, ch, SCR_T0);
        g7_agx3b_emit_flog2(b, SCR_T1, SCR_T1);
        g7_agx3b_emit_ldimm32(b, SCR_T0, F32_SRGB_INVG);
        g7_agx3b_emit_fmul(b, SCR_T1, SCR_T1, SCR_T0);
        g7_agx3b_emit_fexp2(b, SCR_T1, SCR_T1);
        g7_agx3b_emit_ldimm32(b, SCR_T0, F32_SRGB_A);
        g7_agx3b_emit_ldimm32(b, SCR_T2, F32_SRGB_B);
        g7_agx3b_emit_ffma(b, SCR_T1, SCR_T0, SCR_T1, SCR_T2);
        g7_agx3b_emit_ldimm32(b, SCR_T0, F32_SRGB_LIN);
        g7_agx3b_emit_fmul(b, SCR_T2, ch, SCR_T0);
        g7_agx3b_emit_ldimm32(b, SCR_T0, F32_SRGB_THR);
        g7_agx3b_emit_fsel(b, SCR_T1, ch, SCR_T0, SCR_T2, SCR_T1, G7_AGX3B_FCOND_LE);
        g7_agx3b_emit_fadd_mod(b, SCR_T1, SCR_T1, EP_ZERO, G7_AGX3B_FMOD_SAT);
        g7_agx3b_emit_ldimm32(b, SCR_T0, 0u);
        g7_agx3b_emit_isel(b, ch, SCR_T7, SCR_T0, ch, SCR_T1, G7_AGX3B_ICOND_EQ);
    }

    /* Optional XRGB alpha = 1.0 enforcement (blend_pack bit 28). */
    g7_agx3b_emit_ldimm32(b, SCR_T0, 28u);
    g7_agx3b_emit_lsr(b, SCR_T1, EP_BPACK, SCR_T0);
    g7_agx3b_emit_ldimm32(b, SCR_T0, 1u);
    g7_agx3b_emit_bit_and(b, SCR_T1, SCR_T1, SCR_T0);
    g7_agx3b_emit_ldimm32(b, SCR_T2, 0u);
    g7_agx3b_emit_isel(b, EP_RES_A, SCR_T1, SCR_T2, EP_RES_A, EP_ONE, G7_AGX3B_ICOND_EQ);

    /* ---- 4. Per-Channel Color Write Mask (blend_pack bits [15:12]) ---- */
    g7_agx3b_emit_ldimm32(b, SCR_T0, 12u);
    g7_agx3b_emit_lsr(b, SCR_T1, EP_BPACK, SCR_T0);
    g7_agx3b_emit_ldimm32(b, SCR_T2, 0u);
    for (c = 0u; c < 4u; ++c) {
        g7_agx3b_emit_ldimm32(b, SCR_T0, (uint32_t)(1u << c));
        g7_agx3b_emit_bit_and(b, SCR_T3, SCR_T1, SCR_T0);
        g7_agx3b_emit_isel(b, (uint16_t)(EP_RES_R + c * 2u), SCR_T3, SCR_T2,
                           (uint16_t)(EP_DST_R + c * 2u),
                           (uint16_t)(EP_RES_R + c * 2u), G7_AGX3B_ICOND_EQ);
    }

    /* ---- 5. Tilebuffer Store (fltnorm + pixwait + lstcol + pixrel) ---- */
    g7_agx3b_emit_fltnorm_2x(b, EP_PACKED, EP_RES_R, EP_RES_G);
    g7_agx3b_emit_fltnorm_2x(b, (uint16_t)(EP_PACKED + 1u), EP_RES_B, EP_RES_A);
    g7_agx3b_emit_pixwait(b, G7_AGX3B_PIX_CLASS_COL_WR, 0u);
    g7_agx3b_emit_lstcol_rgba8(b, EP_PACKED);
    g7_agx3b_emit_pixrel(b, G7_AGX3B_PIX_CLASS_COL_RW, true);
}

/* ---- Pass 2: Emit SM 2.0 Straight-Line Instruction Body ---- */

static int sm2_pass2_emit(g7_agx3b_buf_t *b, sm2_state_t *st,
                          const uint32_t *bc, uint32_t wc)
{
    uint32_t pc = 1u;

    while (pc < wc && b->err == 0) {
        uint32_t tok = bc[pc];
        uint32_t op = tok & 0xffffu;
        uint32_t ilen;

        if (op == D3DSIO_END)
            break;
        if (op == D3DSIO_COMMENT) {
            pc += 1u + ((tok >> 16u) & 0x7fffu);
            continue;
        }
        ilen = (tok >> 24u) & 0xfu;

        if (op == D3DSIO_NOP || op == D3DSIO_DCL || op == D3DSIO_DEF) {
            pc += 1u + ilen;
            continue;
        }

        if (op == D3DSIO_TEXKILL) {
            uint32_t src_tok = bc[pc + 1u];
            uint32_t c;
            g7_agx3b_emit_ldimm32(b, SCR_T5, F32_ZERO);
            g7_agx3b_emit_ldimm32(b, SCR_T6, ZS_KILL_ALL);
            for (c = 0u; c < 3u; ++c) {
                load_src_comp(b, st, src_tok, c, SCR_T2, SCR_T3);
                g7_agx3b_emit_fsel(b, SCR_T7, SCR_T2, SCR_T5,
                                   SCR_T6, SCR_T7, G7_AGX3B_FCOND_LT);
            }
            pc += 1u + ilen;
            continue;
        }

        if (op == D3DSIO_TEXLD) {
            uint32_t dst_tok = bc[pc + 1u];
            uint32_t crd_tok = bc[pc + 2u];
            uint32_t smp_tok = bc[pc + 3u];
            uint8_t dslot = dst_slot_for(st, dst_tok);
            uint32_t wmask = (dst_tok >> 16u) & 0xfu;
            uint32_t s_idx = d3d_reg_num(smp_tok);
            bool is_cube = (st->smp_dcl[s_idx] == D3DSTT_CUBE);
            bool is_final;
            uint32_t c;

            st->texld_emitted++;
            is_final = (st->texld_emitted == st->texld_total);

            if (!is_cube) {
                /* Stage 2D (u, v) into stg0, stg2 on slot 1 using disjoint scratch
                 * regs, emit smp(slot=1, wait=1), and retire slot 1 before copying. */
                load_src_comp(b, st, crd_tok, 0u, SCR_T2, SCR_T6);
                load_src_comp(b, st, crd_tok, 1u, SCR_T3, SCR_T6);
                g7_agx3b_emit_stage_r32(b, 0u, SCR_T2, 0u);
                g7_agx3b_emit_stage_r32(b, 2u, SCR_T3, 0u);
                g7_agx3b_emit_smp_ex(b, SCR_T2, (uint8_t)s_idx, false, 1u, 1u, is_final);
                g7_agx3b_emit_copy_r32(b, SCR_T2, SCR_T2, 1u);
            } else {
                /* Hardware G15C AGX3B Cube Environment Map (CEM) projection matching
                 * g_ps20_cubemap instruction-for-instruction (preserves SCR_T7 kill word):
                 *   cem_calc(0) -> cem_rcp -> cem_calc(1..2) -> cem_finalize(0..1) ->
                 *   stage_cube_z -> smp(cube=true). */
                load_src_comp(b, st, crd_tok, 0u, SCR_T2, SCR_T6);
                load_src_comp(b, st, crd_tok, 1u, SCR_T3, SCR_T6);
                load_src_comp(b, st, crd_tok, 2u, SCR_T4, SCR_T6);
                g7_agx3b_emit_copy_r32(b, SCR_T0, SCR_T2, 0u); /* x */
                g7_agx3b_emit_copy_r32(b, SCR_T1, SCR_T3, 0u); /* y */
                g7_agx3b_emit_copy_r32(b, SCR_T2, SCR_T4, 0u); /* z */

                /* axis 0: SCR_T3 = major magnitude, SCR_T4 = packed cube face */
                g7_agx3b_emit_cem_calc(b, SCR_T3, SCR_T0, SCR_T1, SCR_T2, 0u);
                g7_agx3b_emit_cem_rcp(b, SCR_T3);
                /* axis 1/2: SCR_T5 = u_num, SCR_T6 = v_num */
                g7_agx3b_emit_cem_calc(b, SCR_T5, SCR_T0, SCR_T1, SCR_T2, 1u);
                g7_agx3b_emit_cem_calc(b, SCR_T6, SCR_T0, SCR_T1, SCR_T2, 2u);

                /* Native AGX3B CEM finalize directly stages stg0, stg2, then stg6 face */
                g7_agx3b_emit_cem_finalize(b, 0u, SCR_T3, SCR_T5, 1u);
                g7_agx3b_emit_cem_finalize(b, 1u, SCR_T3, SCR_T6, 1u);
                g7_agx3b_emit_pack_cube_face_stg(b, SCR_T4, 1u);

                g7_agx3b_emit_smp_ex(b, SCR_T2, (uint8_t)s_idx, true, 1u, 1u, is_final);
                g7_agx3b_emit_copy_r32(b, SCR_T2, SCR_T2, 1u);
            }
            for (c = 0u; c < 4u; ++c) {
                if ((wmask & (1u << c)) != 0u) {
                    uint16_t dh = slot_half(dslot, c);
                    g7_agx3b_emit_copy_r32(b, dh, (uint16_t)(SCR_T2 + c * 2u), 0u);
                    emit_saturate_if_needed(b, dh, SCR_T6, dst_tok);
                }
            }
            pc += 1u + ilen;
            continue;
        }

        /* Dot products & DP2ADD: compute single scalar result in SCR_T4, broadcast to wmask. */
        if (op == D3DSIO_DP3 || op == D3DSIO_DP4 || op == D3DSIO_DP2ADD) {
            uint32_t dst_tok = bc[pc + 1u];
            uint32_t s0_tok = bc[pc + 2u];
            uint32_t s1_tok = bc[pc + 3u];
            uint8_t dslot = dst_slot_for(st, dst_tok);
            uint32_t wmask = (dst_tok >> 16u) & 0xfu;
            uint32_t n = (op == D3DSIO_DP4) ? 4u : ((op == D3DSIO_DP3) ? 3u : 2u);
            uint32_t c;

            load_src_comp(b, st, s0_tok, 0u, SCR_T2, SCR_T6);
            load_src_comp(b, st, s1_tok, 0u, SCR_T3, SCR_T6);
            g7_agx3b_emit_fmul(b, SCR_T4, SCR_T2, SCR_T3);
            for (c = 1u; c < n; ++c) {
                load_src_comp(b, st, s0_tok, c, SCR_T2, SCR_T6);
                load_src_comp(b, st, s1_tok, c, SCR_T3, SCR_T6);
                g7_agx3b_emit_ffma(b, SCR_T4, SCR_T2, SCR_T3, SCR_T4);
            }
            if (op == D3DSIO_DP2ADD) {
                load_src_comp(b, st, bc[pc + 4u], 0u, SCR_T2, SCR_T6);
                g7_agx3b_emit_fadd(b, SCR_T4, SCR_T4, SCR_T2);
            }
            emit_saturate_if_needed(b, SCR_T4, SCR_T6, dst_tok);
            for (c = 0u; c < 4u; ++c) {
                if ((wmask & (1u << c)) != 0u)
                    g7_agx3b_emit_copy_r32(b, slot_half(dslot, c), SCR_T4, 0u);
            }
            pc += 1u + ilen;
            continue;
        }

        /* Scalar-replicated unary ops: RCP, RSQ, EXP, LOG (read component 0 of swizzle). */
        if (op == D3DSIO_RCP || op == D3DSIO_RSQ ||
            op == D3DSIO_EXP || op == D3DSIO_LOG) {
            uint32_t dst_tok = bc[pc + 1u];
            uint32_t s0_tok = bc[pc + 2u];
            uint8_t dslot = dst_slot_for(st, dst_tok);
            uint32_t wmask = (dst_tok >> 16u) & 0xfu;
            uint32_t c;

            load_src_comp(b, st, s0_tok, 0u, SCR_T2, SCR_T6);
            if (op == D3DSIO_RCP) {
                g7_agx3b_emit_frcp(b, SCR_T4, SCR_T2);
            } else if (op == D3DSIO_RSQ) {
                /* D3D9 RSQ uses |src| */
                g7_agx3b_emit_ldimm32(b, SCR_T6, F32_ABS_MASK);
                g7_agx3b_emit_bit_and(b, SCR_T2, SCR_T2, SCR_T6);
                g7_agx3b_emit_frsqrt(b, SCR_T4, SCR_T2);
            } else if (op == D3DSIO_EXP) {
                g7_agx3b_emit_fexp2(b, SCR_T4, SCR_T2);
            } else {
                /* D3D9 LOG uses log2(|src|) */
                g7_agx3b_emit_ldimm32(b, SCR_T6, F32_ABS_MASK);
                g7_agx3b_emit_bit_and(b, SCR_T2, SCR_T2, SCR_T6);
                g7_agx3b_emit_flog2(b, SCR_T4, SCR_T2);
            }
            emit_saturate_if_needed(b, SCR_T4, SCR_T6, dst_tok);
            for (c = 0u; c < 4u; ++c) {
                if ((wmask & (1u << c)) != 0u)
                    g7_agx3b_emit_copy_r32(b, slot_half(dslot, c), SCR_T4, 0u);
            }
            pc += 1u + ilen;
            continue;
        }

        /* Component-wise ALU ops: compute into temp results first (handles dst==src aliasing
         * with cross-channel swizzles safely!), then commit to dst wmask! */
        {
            uint32_t dst_tok = bc[pc + 1u];
            uint8_t dslot = dst_slot_for(st, dst_tok);
            uint32_t wmask = (dst_tok >> 16u) & 0xfu;
            /* Buffer up to 4 results in SCR_T2..SCR_T5? Wait: for 3-source ops
             * we need SCR_T2, SCR_T3, SCR_T4 per component; so check if dst aliases
             * any src. For non-aliasing (or identity swizzle), write directly!
             * For aliasing with swizzle, stage each component via scratch? Even better:
             * only evaluate the 1..4 active channels, and store results in SCR_T5?
             * Wait: we can check if dst aliases any src register; if it does AND
             * has >1 written channel, snapshot dst's 4 channels? No — snapshot is only
             * needed if dst==src, which uses 4 regs. Instead, let's emit directly when
             * dst doesn't overlap any src, and when it DOES overlap, use our safe
             * sequential-free approach: for `mov`/`add`/`sub`/`mul`/`mad`/`min`/`max`/
             * `slt`/`sge`/`cmp`/`lrp`/`frc`/`abs` we evaluate each component into a
             * temporary if needed, OR wait — we have up to 14 vec4 slots and usually
             * slot_count <= 13! If slot_count < 14, we have a full free vec4 temp slot
             * (`tmp_slot = slot_count`) right inside [h0..h110]!! */
            bool has_temp_vec4 = (st->slot_count < SM2_MAX_VEC4_SLOTS);
            uint8_t res_slot = has_temp_vec4 ? st->slot_count : dslot;
            uint32_t c;

            for (c = 0u; c < 4u; ++c) {
                uint16_t dh = slot_half(res_slot, c);
                if ((wmask & (1u << c)) == 0u)
                    continue;

                switch (op) {
                case D3DSIO_MOV:
                    load_src_comp(b, st, bc[pc + 2u], c, dh, SCR_T6);
                    break;
                case D3DSIO_ABS:
                    load_src_comp(b, st, bc[pc + 2u], c, SCR_T2, SCR_T6);
                    g7_agx3b_emit_ldimm32(b, SCR_T6, F32_ABS_MASK);
                    g7_agx3b_emit_bit_and(b, dh, SCR_T2, SCR_T6);
                    break;
                case D3DSIO_FRC:
                    load_src_comp(b, st, bc[pc + 2u], c, SCR_T2, SCR_T6);
                    g7_agx3b_emit_ffloor(b, SCR_T3, SCR_T2);
                    g7_agx3b_emit_fadd_mod(b, dh, SCR_T2, SCR_T3, G7_AGX3B_FMOD_S1_NEG);
                    break;
                case D3DSIO_ADD:
                    load_src_comp(b, st, bc[pc + 2u], c, SCR_T2, SCR_T6);
                    load_src_comp(b, st, bc[pc + 3u], c, SCR_T3, SCR_T6);
                    g7_agx3b_emit_fadd(b, dh, SCR_T2, SCR_T3);
                    break;
                case D3DSIO_SUB:
                    load_src_comp(b, st, bc[pc + 2u], c, SCR_T2, SCR_T6);
                    load_src_comp(b, st, bc[pc + 3u], c, SCR_T3, SCR_T6);
                    g7_agx3b_emit_fadd_mod(b, dh, SCR_T2, SCR_T3, G7_AGX3B_FMOD_S1_NEG);
                    break;
                case D3DSIO_MUL:
                    load_src_comp(b, st, bc[pc + 2u], c, SCR_T2, SCR_T6);
                    load_src_comp(b, st, bc[pc + 3u], c, SCR_T3, SCR_T6);
                    g7_agx3b_emit_fmul(b, dh, SCR_T2, SCR_T3);
                    break;
                case D3DSIO_MAD:
                    load_src_comp(b, st, bc[pc + 2u], c, SCR_T2, SCR_T6);
                    load_src_comp(b, st, bc[pc + 3u], c, SCR_T3, SCR_T6);
                    load_src_comp(b, st, bc[pc + 4u], c, SCR_T4, SCR_T6);
                    g7_agx3b_emit_ffma(b, dh, SCR_T2, SCR_T3, SCR_T4);
                    break;
                case D3DSIO_MIN:
                    load_src_comp(b, st, bc[pc + 2u], c, SCR_T2, SCR_T6);
                    load_src_comp(b, st, bc[pc + 3u], c, SCR_T3, SCR_T6);
                    g7_agx3b_emit_fmin(b, dh, SCR_T2, SCR_T3);
                    break;
                case D3DSIO_MAX:
                    load_src_comp(b, st, bc[pc + 2u], c, SCR_T2, SCR_T6);
                    load_src_comp(b, st, bc[pc + 3u], c, SCR_T3, SCR_T6);
                    g7_agx3b_emit_fmax(b, dh, SCR_T2, SCR_T3);
                    break;
                case D3DSIO_SLT:
                    load_src_comp(b, st, bc[pc + 2u], c, SCR_T2, SCR_T6);
                    load_src_comp(b, st, bc[pc + 3u], c, SCR_T3, SCR_T6);
                    g7_agx3b_emit_ldimm32(b, SCR_T4, F32_ONE);
                    g7_agx3b_emit_ldimm32(b, SCR_T5, F32_ZERO);
                    g7_agx3b_emit_fsel(b, dh, SCR_T2, SCR_T3, SCR_T4, SCR_T5, G7_AGX3B_FCOND_LT);
                    break;
                case D3DSIO_SGE:
                    load_src_comp(b, st, bc[pc + 2u], c, SCR_T2, SCR_T6);
                    load_src_comp(b, st, bc[pc + 3u], c, SCR_T3, SCR_T6);
                    g7_agx3b_emit_ldimm32(b, SCR_T4, F32_ONE);
                    g7_agx3b_emit_ldimm32(b, SCR_T5, F32_ZERO);
                    g7_agx3b_emit_fsel(b, dh, SCR_T2, SCR_T3, SCR_T4, SCR_T5, G7_AGX3B_FCOND_GE);
                    break;
                case D3DSIO_CMP:
                    /* D3D9 cmp dst, s0, s1, s2: (s0 >= 0.0) ? s1 : s2 */
                    load_src_comp(b, st, bc[pc + 2u], c, SCR_T2, SCR_T6);
                    load_src_comp(b, st, bc[pc + 3u], c, SCR_T3, SCR_T6);
                    load_src_comp(b, st, bc[pc + 4u], c, SCR_T4, SCR_T6);
                    g7_agx3b_emit_ldimm32(b, SCR_T5, F32_ZERO);
                    g7_agx3b_emit_fsel(b, dh, SCR_T2, SCR_T5, SCR_T3, SCR_T4, G7_AGX3B_FCOND_GE);
                    break;
                case D3DSIO_LRP:
                    /* D3D9 lrp dst, s0, s1, s2: s0 * s1 + (1 - s0) * s2 = s0 * (s1 - s2) + s2 */
                    load_src_comp(b, st, bc[pc + 2u], c, SCR_T2, SCR_T6);
                    load_src_comp(b, st, bc[pc + 3u], c, SCR_T3, SCR_T6);
                    load_src_comp(b, st, bc[pc + 4u], c, SCR_T4, SCR_T6);
                    g7_agx3b_emit_fadd_mod(b, SCR_T5, SCR_T3, SCR_T4, G7_AGX3B_FMOD_S1_NEG);
                    g7_agx3b_emit_ffma(b, dh, SCR_T2, SCR_T5, SCR_T4);
                    break;
                default:
                    return -1;
                }

                emit_saturate_if_needed(b, dh, SCR_T6, dst_tok);
            }

            if (has_temp_vec4) {
                for (c = 0u; c < 4u; ++c) {
                    if ((wmask & (1u << c)) != 0u)
                        g7_agx3b_emit_copy_r32(b, slot_half(dslot, c), slot_half(res_slot, c), 0u);
                }
            }
        }

        pc += 1u + ilen;
    }

    return b->err;
}

/* ---- Public SM 2.0 -> AGX3B Compiler Entry Point ---- */

int g7_3d_agx_compile_sm2(const uint32_t *bc_words, uint32_t word_count,
                          int is_ps, uint32_t vdecl_mask, uint32_t vertex_stride,
                          uint32_t tex_mask,
                          uint8_t *out_buf, uint32_t out_cap,
                          g7_3d_compiled_shader_t *out_meta)
{
    sm2_state_t st;
    g7_agx3b_buf_t eb;
    uint32_t total_bytes = 0u;
    uint32_t main_bytes = 0u;
    uint32_t i;
    uint8_t ps_v_mask = 0u;
    uint8_t ps_t_mask = 0u;

    if (bc_words == NULL || out_buf == NULL || out_meta == NULL)
        return -1;

    mem_zero(&st, (uint32_t)sizeof(st));
    st.is_ps = is_ps ? 1u : 0u;
    st.vdecl_mask = vdecl_mask;
    st.vertex_stride = vertex_stride;
    st.tex_mask = tex_mask;
    for (i = 0u; i < 12u; ++i) st.r_slot[i] = 0xffu;
    for (i = 0u; i < 8u; ++i)  { st.v_slot[i] = 0xffu; st.t_slot[i] = 0xffu; }
    st.o_pos_slot = 0xffu;
    st.o_d_slot[0] = 0xffu; st.o_d_slot[1] = 0xffu;
    for (i = 0u; i < 4u; ++i) st.o_t_slot[i] = 0xffu;
    st.o_c0_slot = 0xffu;

    if (sm2_pass1_validate(&st, bc_words, word_count) != 0)
        return -1;

    if (g7_agx3b_begin(&eb, out_buf, out_cap) != 0)
        return -2;

    if (!st.is_ps) {
        emit_vs_prologue(&eb, &st);
        if (sm2_pass2_emit(&eb, &st, bc_words, word_count) != 0)
            return -3;
        emit_vs_epilogue(&eb, &st);
    } else {
        emit_ps_prologue(&eb, &st);
        if (sm2_pass2_emit(&eb, &st, bc_words, word_count) != 0)
            return -3;
        emit_ps_epilogue(&eb, &st);
        for (i = 0u; i < 2u; ++i) {
            if (st.v_slot[i] != 0xffu)
                ps_v_mask |= (uint8_t)(1u << i);
        }
        for (i = 0u; i < 8u; ++i) {
            if (st.t_used[i] != 0u)
                ps_t_mask |= (uint8_t)(1u << i);
        }
    }

    if (g7_agx3b_finish(&eb, st.is_ps != 0u, st.sampled_mask != 0u,
                        &total_bytes, &main_bytes) != 0)
        return -4;

    (void)main_bytes;
    out_meta->code_bytes    = total_bytes;
    out_meta->entry_offset  = G7_AGX3B_ENTRY_OFFSET;
    out_meta->reg_count     = (uint32_t)((eb.max_half + 7u) & ~7u);
    if (out_meta->reg_count > 128u) out_meta->reg_count = 128u;
    if (out_meta->reg_count < 8u)   out_meta->reg_count = 8u;
    out_meta->output_count  = st.is_ps ? 1u : (uint32_t)st.vs_out_count;
    out_meta->sampled_mask  = (uint32_t)st.sampled_mask;
    out_meta->flags         = st.is_ps
                                  ? (G7_3D_CSH_FLAG_KILLS | G7_3D_CSH_FLAG_USES_BLEND |
                                     (st.uses_cube ? G7_3D_CSH_FLAG_USES_CUBE : 0u))
                                  : 0u;
    out_meta->ps_v_mask     = ps_v_mask;
    out_meta->ps_t_mask     = ps_t_mask;
    out_meta->staging_halfs = (st.is_ps && st.sampled_mask != 0u) ? 12u : 4u;
    out_meta->pad0          = 0u;
    return 0;
}

/* ---- Branchless Synthesized FFP Vertex Shader (Exact PS Varying Match) ---- */

/* Helper: load 1..4 f32 components from [vb_va + v_byte_base + attr_off] using
 * scoreboard slot 2 (decoupled from stage_r32/uvsw slot 1). Preserves SCR_T0,
 * SCR_T1, SCR_T5, SCR_T6. */
static void ffp_vs_load_f32_vec(g7_agx3b_buf_t *b, uint16_t dst_base_h,
                                uint32_t attr_off, uint32_t comps)
{
    uint32_t c;
    g7_agx3b_emit_ldimm32(b, SCR_T7, 4u);
    g7_agx3b_emit_isub(b, SCR_T7, SCR_T6, SCR_T7); /* max_off = stride - 4 */
    for (c = 0u; c < comps; ++c) {
        g7_agx3b_emit_ldimm32(b, SCR_T2, attr_off + c * 4u);
        g7_agx3b_emit_isel(b, SCR_T3, SCR_T2, SCR_T7, SCR_T2, SCR_T7, G7_AGX3B_ICOND_ULT);
        g7_agx3b_emit_iadd(b, SCR_T3, SCR_T5, SCR_T3);
        g7_agx3b_emit_lddev_reg(b, SCR_T4, SCR_T0, SCR_T3, 1u, 2u, 0u);
        g7_agx3b_emit_copy_r32(b, (uint16_t)(dst_base_h + c * 2u), SCR_T4, 2u);
    }
}

/* Helper: load D3DCOLOR (BGRA8 u32) at attr_off -> RGBA f32 into dst_base_h..+6. */
static void ffp_vs_load_d3dcolor(g7_agx3b_buf_t *b, uint16_t dst_base_h, uint32_t attr_off)
{
    static const uint32_t shifts[4] = { 16u, 8u, 0u, 24u };
    uint32_t c;
    g7_agx3b_emit_ldimm32(b, SCR_T2, 4u);
    g7_agx3b_emit_isub(b, SCR_T2, SCR_T6, SCR_T2);
    g7_agx3b_emit_ldimm32(b, SCR_T3, attr_off);
    g7_agx3b_emit_isel(b, SCR_T3, SCR_T3, SCR_T2, SCR_T3, SCR_T2, G7_AGX3B_ICOND_ULT);
    g7_agx3b_emit_iadd(b, SCR_T3, SCR_T5, SCR_T3);
    g7_agx3b_emit_lddev_reg(b, SCR_T4, SCR_T0, SCR_T3, 1u, 2u, 0u);
    g7_agx3b_emit_copy_r32(b, SCR_T4, SCR_T4, 2u);

    g7_agx3b_emit_ldimm32(b, SCR_T7, 0xffu);
    for (c = 0u; c < 4u; ++c) {
        g7_agx3b_emit_ldimm32(b, SCR_T2, shifts[c]);
        g7_agx3b_emit_lsr(b, SCR_T3, SCR_T4, SCR_T2);
        g7_agx3b_emit_bit_and(b, SCR_T3, SCR_T3, SCR_T7);
        g7_agx3b_emit_u32_to_f32(b, SCR_T3, SCR_T3);
        g7_agx3b_emit_ldimm32(b, SCR_T2, F32_INV255);
        g7_agx3b_emit_fmul(b, (uint16_t)(dst_base_h + c * 2u), SCR_T3, SCR_T2);
    }
}

static void ffp_vs_emit_vec4_uvs(g7_agx3b_buf_t *b, uint16_t src_base_h, uint16_t *uvs_idx)
{
    uint32_t c;
    for (c = 0u; c < 4u; ++c) {
        g7_agx3b_emit_stage_r32(b, 0u, (uint16_t)(src_base_h + c * 2u),
                                (*uvs_idx > 0u) ? 1u : 0u);
        g7_agx3b_emit_uvsw(b, 0u, (*uvs_idx)++, 1u);
    }
}

int g7_3d_agx_compile_ffp_vs(uint32_t vdecl_mask, uint32_t vertex_stride,
                             uint8_t out_v_mask, uint8_t out_t_mask,
                             uint8_t *out_buf, uint32_t out_cap,
                             g7_3d_compiled_shader_t *out_meta)
{
    sm2_vdecl_layout_t vl;
    g7_agx3b_buf_t eb;
    uint16_t uvs_idx = 0u;
    uint32_t total_bytes = 0u;
    uint32_t main_bytes = 0u;
    uint32_t i, c;

    if (out_buf == NULL || out_meta == NULL)
        return -1;
    if ((vdecl_mask & (SM2_VDECL_POS | SM2_VDECL_RHW)) == 0u)
        return -1;
    if (g7_agx3b_begin(&eb, out_buf, out_cap) != 0)
        return -2;

    sm2_decode_vdecl_layout(vdecl_mask, vertex_stride, &vl);

    /* SCR_T0:SCR_T1 = vb_va, SCR_T6 = vertex_stride, SCR_T5 = vertex_id * stride. */
    g7_agx3b_emit_copy_u32(&eb, SCR_T0, 0u);
    g7_agx3b_emit_copy_u32(&eb, SCR_T1, 2u);
    g7_agx3b_emit_copy_u32(&eb, SCR_T6, 24u);
    g7_agx3b_emit_rld_vertex_id(&eb, SCR_T5, 2u);
    g7_agx3b_emit_copy_r32(&eb, SCR_T5, SCR_T5, 2u);
    g7_agx3b_emit_imul(&eb, SCR_T5, SCR_T5, SCR_T6);

    /* 1. Compute oPos into h0..h6 (pure straight-line, zero control-flow). */
    if (vl.has_rhw) {
        ffp_vs_load_f32_vec(&eb, 0u, vl.pos_off, 4u);
        /* Load pass (rt_w, rt_h) from G7_3D_DATA_VA + G7_3D_DATA_PASS_UNIF_OFF (+0xC0). */
        g7_agx3b_emit_ldimm32(&eb, SCR_T2, 0x000000c0u);
        g7_agx3b_emit_ldimm32(&eb, SCR_T3, 0x00000044u);
        g7_agx3b_emit_lddev_imm(&eb, 8u, SCR_T2, 0, 3u, 2u, 0u);
        g7_agx3b_emit_copy_r32(&eb, 8u, 8u, 2u);

        g7_agx3b_emit_u32_to_f32(&eb, 8u, 8u);
        g7_agx3b_emit_u32_to_f32(&eb, 10u, 10u);
        g7_agx3b_emit_ldimm32(&eb, SCR_T2, F32_ONE);
        g7_agx3b_emit_fmax(&eb, 8u, 8u, SCR_T2);
        g7_agx3b_emit_fmax(&eb, 10u, 10u, SCR_T2);
        g7_agx3b_emit_frcp(&eb, 8u, 8u);
        g7_agx3b_emit_frcp(&eb, 10u, 10u);
        g7_agx3b_emit_ldimm32(&eb, SCR_T2, F32_TWO);
        g7_agx3b_emit_fmul(&eb, 8u, 8u, SCR_T2);   /* 2.0 / rt_w */
        g7_agx3b_emit_fmul(&eb, 10u, 10u, SCR_T2); /* 2.0 / rt_h */

        /* D3D9 pixel center (+0.5) -> NDC in [-1, 1] */
        g7_agx3b_emit_ldimm32(&eb, SCR_T2, F32_HALF);
        g7_agx3b_emit_ldimm32(&eb, SCR_T3, F32_NEG_ONE);
        g7_agx3b_emit_fadd(&eb, 0u, 0u, SCR_T2);
        g7_agx3b_emit_ffma(&eb, 0u, 0u, 8u, SCR_T3);
        g7_agx3b_emit_fadd(&eb, 2u, 2u, SCR_T2);
        g7_agx3b_emit_ffma(&eb, 2u, 2u, 10u, SCR_T3);

        /* inv_w = (p.w > 0.0) ? (1.0 / p.w) : 1.0 */
        g7_agx3b_emit_frcp(&eb, SCR_T2, 6u);
        g7_agx3b_emit_ldimm32(&eb, SCR_T3, F32_ZERO);
        g7_agx3b_emit_ldimm32(&eb, SCR_T4, F32_ONE);
        g7_agx3b_emit_fsel(&eb, 6u, 6u, SCR_T3, SCR_T2, SCR_T4, G7_AGX3B_FCOND_GT);
        g7_agx3b_emit_fmul(&eb, 0u, 0u, 6u);
        g7_agx3b_emit_fmul(&eb, 2u, 2u, 6u);
        g7_agx3b_emit_fmul(&eb, 4u, 4u, 6u);
    } else {
        /* Clip-space row-vector pos * WVP (c0..c3 at vs_const_va u16..u19). */
        uint32_t pcomps = (vl.exp_pos >= 16u) ? 4u : 3u;
        g7_agx3b_emit_ldimm32(&eb, 14u, F32_ONE);
        ffp_vs_load_f32_vec(&eb, 8u, vl.pos_off, pcomps);

        g7_agx3b_emit_copy_u32(&eb, SCR_T2, 16u);
        g7_agx3b_emit_copy_u32(&eb, SCR_T3, 18u);

        g7_agx3b_emit_lddev_imm(&eb, 16u, SCR_T2, 0, 15u, 2u, 0u);
        g7_agx3b_emit_copy_r32(&eb, 16u, 16u, 2u);
        for (c = 0u; c < 4u; ++c)
            g7_agx3b_emit_fmul(&eb, (uint16_t)(c * 2u), 8u, (uint16_t)(16u + c * 2u));

        for (i = 1u; i < 4u; ++i) {
            g7_agx3b_emit_lddev_imm(&eb, 16u, SCR_T2, (int16_t)(i * 16u), 15u, 2u, 0u);
            g7_agx3b_emit_copy_r32(&eb, 16u, 16u, 2u);
            for (c = 0u; c < 4u; ++c)
                g7_agx3b_emit_ffma(&eb, (uint16_t)(c * 2u), (uint16_t)(8u + i * 2u),
                                   (uint16_t)(16u + c * 2u), (uint16_t)(c * 2u));
        }

        /* D3D9 clip-space +Y up -> AGX viewport +Y down flip. */
        g7_agx3b_emit_ldimm32(&eb, SCR_T2, F32_SIGN_BIT);
        g7_agx3b_emit_bit_xor(&eb, 2u, 2u, SCR_T2);
    }
    ffp_vs_emit_vec4_uvs(&eb, 0u, &uvs_idx);

    /* 2. Emit exact PS-requested color varyings v0..v1 in PS CF order. */
    for (i = 0u; i < 2u; ++i) {
        if ((out_v_mask & (1u << i)) == 0u)
            continue;
        if (i == 0u && vl.has_diff) {
            if (vl.exp_diff >= 16u)
                ffp_vs_load_f32_vec(&eb, 0u, vl.diff_off, 4u);
            else
                ffp_vs_load_d3dcolor(&eb, 0u, vl.diff_off);
        } else if (i == 1u && vl.has_spec) {
            ffp_vs_load_d3dcolor(&eb, 0u, vl.spec_off);
        } else {
            uint32_t def_rgb = (i == 0u) ? F32_ONE : F32_ZERO;
            g7_agx3b_emit_ldimm32(&eb, 0u, def_rgb);
            g7_agx3b_emit_ldimm32(&eb, 2u, def_rgb);
            g7_agx3b_emit_ldimm32(&eb, 4u, def_rgb);
            g7_agx3b_emit_ldimm32(&eb, 6u, F32_ONE);
        }
        ffp_vs_emit_vec4_uvs(&eb, 0u, &uvs_idx);
    }

    /* 3. Emit exact PS-requested texcoord varyings t0..t7 in PS CF order. */
    for (i = 0u; i < 8u; ++i) {
        if ((out_t_mask & (1u << i)) == 0u)
            continue;
        g7_agx3b_emit_ldimm32(&eb, 0u, F32_ZERO);
        g7_agx3b_emit_ldimm32(&eb, 2u, F32_ZERO);
        g7_agx3b_emit_ldimm32(&eb, 4u, F32_ZERO);
        g7_agx3b_emit_ldimm32(&eb, 6u, F32_ONE);
        if ((vdecl_mask & (SM2_VDECL_TEX0 << i)) != 0u) {
            uint32_t comps = vl.exp_tex / 4u;
            if (comps < 2u) comps = 2u;
            if (comps > 4u) comps = 4u;
            ffp_vs_load_f32_vec(&eb, 0u, vl.tex_off[i], comps);
        }
        ffp_vs_emit_vec4_uvs(&eb, 0u, &uvs_idx);
    }

    if (g7_agx3b_finish(&eb, false, false, &total_bytes, &main_bytes) != 0)
        return -4;

    (void)main_bytes;
    out_meta->code_bytes    = total_bytes;
    out_meta->entry_offset  = G7_AGX3B_ENTRY_OFFSET;
    out_meta->reg_count     = (uint32_t)((eb.max_half + 7u) & ~7u);
    if (out_meta->reg_count > 128u) out_meta->reg_count = 128u;
    if (out_meta->reg_count < 8u)   out_meta->reg_count = 8u;
    out_meta->output_count  = (uint32_t)uvs_idx;
    out_meta->sampled_mask  = 0u;
    out_meta->flags         = 0u;
    out_meta->ps_v_mask     = 0u;
    out_meta->ps_t_mask     = 0u;
    out_meta->staging_halfs = 4u;
    out_meta->pad0          = 0u;
    return 0;
}

/* ---- Freestanding Pure-Integer SHA-256 (FIPS 180-4) ---- */

static const uint32_t g_sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t rotr32(uint32_t x, uint32_t n)
{
    return (x >> n) | (x << (32u - n));
}

static void sha256_transform(uint32_t h[8], const uint8_t blk[64])
{
    uint32_t w[64];
    uint32_t a, b, c, d, e, f, g, hh, i;

    for (i = 0u; i < 16u; ++i) {
        w[i] = ((uint32_t)blk[i * 4u + 0u] << 24u) |
               ((uint32_t)blk[i * 4u + 1u] << 16u) |
               ((uint32_t)blk[i * 4u + 2u] << 8u) |
               ((uint32_t)blk[i * 4u + 3u]);
    }
    for (i = 16u; i < 64u; ++i) {
        uint32_t s0 = rotr32(w[i - 15u], 7u) ^ rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
        uint32_t s1 = rotr32(w[i - 2u], 17u) ^ rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    a = h[0]; b = h[1]; c = h[2]; d = h[3];
    e = h[4]; f = h[5]; g = h[6]; hh = h[7];

    for (i = 0u; i < 64u; ++i) {
        uint32_t S1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = hh + S1 + ch + g_sha256_k[i] + w[i];
        uint32_t S0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;

        hh = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

typedef struct sha256_ctx {
    uint32_t h[8];
    uint8_t  buf[64];
    uint32_t buf_len;
    uint64_t total_bits;
} sha256_ctx_t;

static void sha256_init(sha256_ctx_t *ctx)
{
    ctx->h[0] = 0x6a09e667u; ctx->h[1] = 0xbb67ae85u;
    ctx->h[2] = 0x3c6ef372u; ctx->h[3] = 0xa54ff53au;
    ctx->h[4] = 0x510e527fu; ctx->h[5] = 0x9b05688cu;
    ctx->h[6] = 0x1f83d9abu; ctx->h[7] = 0x5be0cd19u;
    ctx->buf_len = 0u;
    ctx->total_bits = 0u;
}

static void sha256_update(sha256_ctx_t *ctx, const uint8_t *data, uint32_t len)
{
    uint32_t i;
    for (i = 0u; i < len; ++i) {
        ctx->buf[ctx->buf_len++] = data[i];
        ctx->total_bits += 8u;
        if (ctx->buf_len == 64u) {
            sha256_transform(ctx->h, ctx->buf);
            ctx->buf_len = 0u;
        }
    }
}

static void sha256_final(sha256_ctx_t *ctx, uint8_t out[32])
{
    uint64_t bits = ctx->total_bits;
    uint32_t i;

    ctx->buf[ctx->buf_len++] = 0x80u;
    if (ctx->buf_len > 56u) {
        while (ctx->buf_len < 64u)
            ctx->buf[ctx->buf_len++] = 0u;
        sha256_transform(ctx->h, ctx->buf);
        ctx->buf_len = 0u;
    }
    while (ctx->buf_len < 56u)
        ctx->buf[ctx->buf_len++] = 0u;
    for (i = 0u; i < 8u; ++i)
        ctx->buf[56u + i] = (uint8_t)((bits >> (56u - i * 8u)) & 0xffu);
    sha256_transform(ctx->h, ctx->buf);

    for (i = 0u; i < 8u; ++i) {
        out[i * 4u + 0u] = (uint8_t)((ctx->h[i] >> 24u) & 0xffu);
        out[i * 4u + 1u] = (uint8_t)((ctx->h[i] >> 16u) & 0xffu);
        out[i * 4u + 2u] = (uint8_t)((ctx->h[i] >> 8u) & 0xffu);
        out[i * 4u + 3u] = (uint8_t)(ctx->h[i] & 0xffu);
    }
}

void g7_3d_shader_sha256(const uint8_t *data, uint32_t len, uint8_t out[32])
{
    sha256_ctx_t ctx;
    if (out == NULL)
        return;
    sha256_init(&ctx);
    if (data != NULL && len > 0u)
        sha256_update(&ctx, data, len);
    sha256_final(&ctx, out);
}

/* ---- 64-Entry SHA-256 LRU Cache Implementation ---- */

static void compute_cache_key(const uint32_t *bc_words, uint32_t word_count,
                              int is_ps, uint32_t vdecl_mask, uint32_t vertex_stride,
                              uint32_t tex_mask, uint8_t key_out[32])
{
    sha256_ctx_t ctx;
    uint8_t hdr[20];
    uint32_t i;

    /* Pixel shader AGX3B code does not depend on vertex layout or stride;
     * zeroing both avoids redundant PS cache entries across vertex strides. */
    uint32_t k_vdecl  = is_ps ? 0u : vdecl_mask;
    uint32_t k_stride = is_ps ? 0u : vertex_stride;

    hdr[0]  = (uint8_t)(is_ps ? 1u : 0u);
    hdr[1]  = 0u; hdr[2] = 0u; hdr[3] = 0u;
    hdr[4]  = (uint8_t)(k_vdecl & 0xffu);
    hdr[5]  = (uint8_t)((k_vdecl >> 8u) & 0xffu);
    hdr[6]  = (uint8_t)((k_vdecl >> 16u) & 0xffu);
    hdr[7]  = (uint8_t)((k_vdecl >> 24u) & 0xffu);
    hdr[8]  = (uint8_t)(k_stride & 0xffu);
    hdr[9]  = (uint8_t)((k_stride >> 8u) & 0xffu);
    hdr[10] = (uint8_t)((k_stride >> 16u) & 0xffu);
    hdr[11] = (uint8_t)((k_stride >> 24u) & 0xffu);
    hdr[12] = (uint8_t)(tex_mask & 0xffu);
    hdr[13] = (uint8_t)((tex_mask >> 8u) & 0xffu);
    hdr[14] = (uint8_t)((tex_mask >> 16u) & 0xffu);
    hdr[15] = (uint8_t)((tex_mask >> 24u) & 0xffu);
    hdr[16] = (uint8_t)(word_count & 0xffu);
    hdr[17] = (uint8_t)((word_count >> 8u) & 0xffu);
    hdr[18] = (uint8_t)((word_count >> 16u) & 0xffu);
    hdr[19] = (uint8_t)((word_count >> 24u) & 0xffu);

    sha256_init(&ctx);
    sha256_update(&ctx, hdr, 20u);
    for (i = 0u; i < word_count; ++i) {
        uint8_t w[4];
        uint32_t v = bc_words[i];
        w[0] = (uint8_t)(v & 0xffu);
        w[1] = (uint8_t)((v >> 8u) & 0xffu);
        w[2] = (uint8_t)((v >> 16u) & 0xffu);
        w[3] = (uint8_t)((v >> 24u) & 0xffu);
        sha256_update(&ctx, w, 4u);
    }
    sha256_final(&ctx, key_out);
}

static void compute_ffp_vs_cache_key(uint32_t vdecl_mask, uint32_t vertex_stride,
                                     uint8_t out_v_mask, uint8_t out_t_mask,
                                     uint8_t key_out[32])
{
    sha256_ctx_t ctx;
    uint8_t hdr[16];

    hdr[0]  = 2u; /* Synthesized FFP VS namespace */
    hdr[1]  = out_v_mask;
    hdr[2]  = out_t_mask;
    hdr[3]  = 0u;
    hdr[4]  = (uint8_t)(vdecl_mask & 0xffu);
    hdr[5]  = (uint8_t)((vdecl_mask >> 8u) & 0xffu);
    hdr[6]  = (uint8_t)((vdecl_mask >> 16u) & 0xffu);
    hdr[7]  = (uint8_t)((vdecl_mask >> 24u) & 0xffu);
    hdr[8]  = (uint8_t)(vertex_stride & 0xffu);
    hdr[9]  = (uint8_t)((vertex_stride >> 8u) & 0xffu);
    hdr[10] = (uint8_t)((vertex_stride >> 16u) & 0xffu);
    hdr[11] = (uint8_t)((vertex_stride >> 24u) & 0xffu);
    hdr[12] = 0u; hdr[13] = 0u; hdr[14] = 0u; hdr[15] = 0u;

    sha256_init(&ctx);
    sha256_update(&ctx, hdr, 16u);
    sha256_final(&ctx, key_out);
}

static void copy_compiled_meta(g7_3d_compiled_shader_t *dst,
                               const g7_3d_compiled_shader_t *src)
{
    dst->code_bytes    = src->code_bytes;
    dst->entry_offset  = src->entry_offset;
    dst->reg_count     = src->reg_count;
    dst->output_count  = src->output_count;
    dst->sampled_mask  = src->sampled_mask;
    dst->flags         = src->flags;
    dst->ps_v_mask     = src->ps_v_mask;
    dst->ps_t_mask     = src->ps_t_mask;
    dst->staging_halfs = src->staging_halfs;
    dst->pad0          = 0u;
}

static int sha256_equal(const uint8_t a[32], const uint8_t b[32])
{
    uint32_t i, diff = 0u;
    for (i = 0u; i < 32u; ++i)
        diff |= (uint32_t)(a[i] ^ b[i]);
    return diff == 0u;
}

int g7_3d_shader_cache_init(g7_3d_shader_cache_t *cache,
                            uint8_t *arena, uint32_t arena_cap,
                            uint32_t slot_bytes)
{
    uint32_t max_e;
    if (cache == NULL || arena == NULL || slot_bytes < 1024u || (slot_bytes & 63u) != 0u)
        return -1;
    max_e = arena_cap / slot_bytes;
    if (max_e == 0u)
        return -1;
    if (max_e > G7_3D_SHADER_CACHE_ENTRIES)
        max_e = G7_3D_SHADER_CACHE_ENTRIES;

    mem_zero(cache, (uint32_t)sizeof(*cache));
    cache->arena = arena;
    cache->arena_cap = arena_cap;
    cache->slot_bytes = slot_bytes;
    cache->max_entries = max_e;
    return 0;
}

static int cache_probe_or_select_victim(g7_3d_shader_cache_t *cache,
                                        const uint8_t key[32],
                                        uint32_t *victim_out,
                                        int *found_free_out)
{
    uint32_t i, victim = 0u;
    uint32_t oldest_tick = UINT32_MAX;
    int found_free = 0;

    cache->tick++;
    for (i = 0u; i < cache->max_entries; ++i) {
        if (cache->entries[i].in_use != 0u &&
            sha256_equal(cache->entries[i].key_sha256, key)) {
            cache->entries[i].lru_tick = cache->tick;
            cache->hits++;
            *victim_out = i;
            return 1;
        }
    }

    cache->misses++;
    for (i = 0u; i < cache->max_entries; ++i) {
        if (cache->entries[i].in_use == 0u) {
            victim = i;
            found_free = 1;
            break;
        }
        if (cache->entries[i].lru_tick < oldest_tick) {
            oldest_tick = cache->entries[i].lru_tick;
            victim = i;
        }
    }
    *victim_out = victim;
    *found_free_out = found_free;
    return 0;
}

int g7_3d_shader_cache_get_or_compile(g7_3d_shader_cache_t *cache,
                                      const uint32_t *bc_words,
                                      uint32_t word_count,
                                      int is_ps,
                                      uint32_t vdecl_mask,
                                      uint32_t vertex_stride,
                                      uint32_t tex_mask,
                                      const uint8_t **out_code_ptr,
                                      uint32_t *out_slot_index,
                                      g7_3d_compiled_shader_t *out_meta,
                                      int *out_cache_hit)
{
    uint8_t key[32];
    uint32_t i, victim = 0u;
    int found_free = 0;
    uint8_t *slot_buf;
    g7_3d_compiled_shader_t meta;
    int rc;

    if (cache == NULL || cache->arena == NULL || cache->max_entries == 0u ||
        bc_words == NULL || word_count == 0u || word_count > SM2_MAX_BC_WORDS ||
        out_code_ptr == NULL || out_meta == NULL)
        return -1;

    compute_cache_key(bc_words, word_count, is_ps, vdecl_mask, vertex_stride, tex_mask, key);
    if (cache_probe_or_select_victim(cache, key, &victim, &found_free)) {
        *out_code_ptr = cache->arena + (uint32_t)cache->entries[victim].slot_index * cache->slot_bytes;
        if (out_slot_index != NULL)
            *out_slot_index = (uint32_t)cache->entries[victim].slot_index;
        copy_compiled_meta(out_meta, &cache->entries[victim].meta);
        if (out_cache_hit != NULL)
            *out_cache_hit = 1;
        return 0;
    }

    slot_buf = cache->arena + victim * cache->slot_bytes;
    mem_zero(&meta, (uint32_t)sizeof(meta));
    rc = g7_3d_agx_compile_sm2(bc_words, word_count, is_ps, vdecl_mask, vertex_stride,
                               tex_mask, slot_buf, cache->slot_bytes, &meta);
    if (rc != 0)
        return rc;

    if (!found_free)
        cache->evictions++;

    cache->entries[victim].in_use = 1u;
    cache->entries[victim].is_ps = is_ps ? 1u : 0u;
    cache->entries[victim].slot_index = (uint16_t)victim;
    cache->entries[victim].lru_tick = cache->tick;
    for (i = 0u; i < 32u; ++i)
        cache->entries[victim].key_sha256[i] = key[i];
    copy_compiled_meta(&cache->entries[victim].meta, &meta);

    *out_code_ptr = slot_buf;
    if (out_slot_index != NULL)
        *out_slot_index = victim;
    copy_compiled_meta(out_meta, &meta);
    if (out_cache_hit != NULL)
        *out_cache_hit = 0;
    return 0;
}

int g7_3d_shader_cache_get_or_compile_ffp_vs(g7_3d_shader_cache_t *cache,
                                             uint32_t vdecl_mask,
                                             uint32_t vertex_stride,
                                             uint8_t out_v_mask,
                                             uint8_t out_t_mask,
                                             const uint8_t **out_code_ptr,
                                             uint32_t *out_slot_index,
                                             g7_3d_compiled_shader_t *out_meta,
                                             int *out_cache_hit)
{
    uint8_t key[32];
    uint32_t i, victim = 0u;
    int found_free = 0;
    uint8_t *slot_buf;
    g7_3d_compiled_shader_t meta;
    int rc;

    if (cache == NULL || cache->arena == NULL || cache->max_entries == 0u ||
        out_code_ptr == NULL || out_meta == NULL)
        return -1;

    compute_ffp_vs_cache_key(vdecl_mask, vertex_stride, out_v_mask, out_t_mask, key);
    if (cache_probe_or_select_victim(cache, key, &victim, &found_free)) {
        *out_code_ptr = cache->arena + (uint32_t)cache->entries[victim].slot_index * cache->slot_bytes;
        if (out_slot_index != NULL)
            *out_slot_index = (uint32_t)cache->entries[victim].slot_index;
        copy_compiled_meta(out_meta, &cache->entries[victim].meta);
        if (out_cache_hit != NULL)
            *out_cache_hit = 1;
        return 0;
    }

    slot_buf = cache->arena + victim * cache->slot_bytes;
    mem_zero(&meta, (uint32_t)sizeof(meta));
    rc = g7_3d_agx_compile_ffp_vs(vdecl_mask, vertex_stride, out_v_mask, out_t_mask,
                                  slot_buf, cache->slot_bytes, &meta);
    if (rc != 0)
        return rc;

    if (!found_free)
        cache->evictions++;

    cache->entries[victim].in_use = 1u;
    cache->entries[victim].is_ps = 0u;
    cache->entries[victim].slot_index = (uint16_t)victim;
    cache->entries[victim].lru_tick = cache->tick;
    for (i = 0u; i < 32u; ++i)
        cache->entries[victim].key_sha256[i] = key[i];
    copy_compiled_meta(&cache->entries[victim].meta, &meta);

    *out_code_ptr = slot_buf;
    if (out_slot_index != NULL)
        *out_slot_index = victim;
    copy_compiled_meta(out_meta, &meta);
    if (out_cache_hit != NULL)
        *out_cache_hit = 0;
    return 0;
}
