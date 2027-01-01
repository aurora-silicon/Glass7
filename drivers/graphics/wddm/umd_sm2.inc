/* SPDX-License-Identifier: MIT
 * Translate vs_1_1 / vs_2_0 / ps_1_1..ps_1_4 / ps_2_0 once. The rasterizer and
 * native program specializer consume the same typed operations and operand
 * metadata. */

#define UMD_SM2_PS1X_TEMP_MAX 4u
#define UMD_SM2_PS1X_TEX_BASE 4u
_Static_assert(UMD_SM2_PS1X_TEX_BASE + UMD_SM2_MAX_PS_TEX <= UMD_SM2_MAX_TEMPS,
               "ps_1_x tN remap must fit within UMD_SM2_MAX_TEMPS");

/* ---- Small Bit & Scalar Helpers ---- */

static inline BOOLEAN umd_sm2_const_bit_get(const UINT32 bits[8], UINT reg) {
    if (!bits || reg >= 256u)
        return FALSE;
    return ((bits[reg >> 5u] & (1u << (reg & 31u))) != 0u) ? TRUE : FALSE;
}

static inline void umd_sm2_const_bit_set(UINT32 bits[8], UINT reg) {
    if (bits && reg < 256u)
        bits[reg >> 5u] |= (1u << (reg & 31u));
}

static inline UINT umd_sm2_popcount32(UINT32 x) {
    UINT n = 0u;
    while (x != 0u) {
        x &= (x - 1u);
        n++;
    }
    return n;
}

static inline BOOLEAN umd_sm2_is_finite(FLOAT x) {
    return ((umd_ps_f2u(x) & 0x7F800000u) != 0x7F800000u) ? TRUE : FALSE;
}

static inline INT umd_sm2_floor_to_int(FLOAT x) {
    INT i = (INT)x;
    return ((FLOAT)i > x) ? (i - 1) : i;
}

static inline INT umd_sm2_round_to_int(FLOAT x) {
    if (umd_ps_is_nan(x))
        return 0;
    if (x >= 2147483520.0f)
        return 2147483520;
    if (x <= -2147483648.0f)
        return (-2147483647 - 1);
    if (x >= 8388608.0f || x <= -8388608.0f)
        return (INT)x;
    INT fl = umd_sm2_floor_to_int(x);
    FLOAT frac = x - (FLOAT)fl;
    if (frac > 0.5f)
        return fl + 1;
    if (frac < 0.5f)
        return fl;
    return (fl & 1) ? (fl + 1) : fl;
}

static inline UINT umd_sm2_op_matrix_rows(UINT8 op) {
    switch (op) {
    case G7_SM2_OP_M4x4: return 4u;
    case G7_SM2_OP_M4x3: return 3u;
    case G7_SM2_OP_M3x4: return 4u;
    case G7_SM2_OP_M3x3: return 3u;
    case G7_SM2_OP_M3x2: return 2u;
    default:             return 0u;
    }
}

static inline UINT umd_sm2_op_matrix_dot_len(UINT8 op) {
    return (op == G7_SM2_OP_M4x4 || op == G7_SM2_OP_M4x3) ? 4u : 3u;
}

static inline BOOLEAN umd_sm2_decode_srcmod_ex(UINT raw_mod, BOOLEAN allow_dz_dw,
                                               UINT8 *out_mod) {
    switch (raw_mod) {
    case (UINT)D3DSPSM_NONE:    *out_mod = (UINT8)G7_SM2_SRCMOD_NONE;    return TRUE;
    case (UINT)D3DSPSM_NEG:     *out_mod = (UINT8)G7_SM2_SRCMOD_NEG;     return TRUE;
    case (UINT)D3DSPSM_BIAS:    *out_mod = (UINT8)G7_SM2_SRCMOD_BIAS;    return TRUE;
    case (UINT)D3DSPSM_BIASNEG: *out_mod = (UINT8)G7_SM2_SRCMOD_BIASNEG; return TRUE;
    case (UINT)D3DSPSM_SIGN:    *out_mod = (UINT8)G7_SM2_SRCMOD_SIGN;    return TRUE;
    case (UINT)D3DSPSM_SIGNNEG: *out_mod = (UINT8)G7_SM2_SRCMOD_SIGNNEG; return TRUE;
    case (UINT)D3DSPSM_COMP:    *out_mod = (UINT8)G7_SM2_SRCMOD_COMP;    return TRUE;
    case (UINT)D3DSPSM_X2:      *out_mod = (UINT8)G7_SM2_SRCMOD_X2;      return TRUE;
    case (UINT)D3DSPSM_X2NEG:   *out_mod = (UINT8)G7_SM2_SRCMOD_X2NEG;   return TRUE;
    case (UINT)D3DSPSM_DZ:
        if (!allow_dz_dw)
            return FALSE;
        *out_mod = (UINT8)G7_SM2_SRCMOD_DZ;
        return TRUE;
    case (UINT)D3DSPSM_DW:
        if (!allow_dz_dw)
            return FALSE;
        *out_mod = (UINT8)G7_SM2_SRCMOD_DW;
        return TRUE;
    case (UINT)D3DSPSM_ABS:     *out_mod = (UINT8)G7_SM2_SRCMOD_ABS;     return TRUE;
    case (UINT)D3DSPSM_ABSNEG:  *out_mod = (UINT8)G7_SM2_SRCMOD_ABSNEG;  return TRUE;
    default:                    return FALSE;
    }
}

static inline BOOLEAN umd_sm2_decode_srcmod(UINT raw_mod, UINT8 *out_mod) {
    return umd_sm2_decode_srcmod_ex(raw_mod, FALSE, out_mod);
}

static inline BOOLEAN umd_sm2_dst_shift_valid(UINT raw_shift) {
    switch (raw_shift) {
    case 0u:  /* none */
    case 1u:  /* _x2 */
    case 2u:  /* _x4 */
    case 3u:  /* _x8 */
    case 13u: /* _d8 */
    case 14u: /* _d4 */
    case 15u: /* _d2 */
        return TRUE;
    default:
        return FALSE;
    }
}

static inline FLOAT umd_sm2_dst_shift_scale(UINT8 shift) {
    switch (shift) {
    case 1u:  return 2.0f;
    case 2u:  return 4.0f;
    case 3u:  return 8.0f;
    case 15u: return 0.5f;
    case 14u: return 0.25f;
    case 13u: return 0.125f;
    default:  return 1.0f;
    }
}

static inline BOOLEAN umd_sm2_validate_dst_bits(UINT tok, UINT allowed_dstmod,
                                                BOOLEAN allow_shift) {
    if (allow_shift) {
        UINT raw_shift = (tok & (UINT)D3DSP_DSTSHIFT_MASK) >> D3DSP_DSTSHIFT_SHIFT;
        if (!umd_sm2_dst_shift_valid(raw_shift))
            return FALSE;
        return umd_ps_validate_dst_bits(tok & ~(UINT)D3DSP_DSTSHIFT_MASK, allowed_dstmod);
    }
    return umd_ps_validate_dst_bits(tok, allowed_dstmod);
}

static inline BOOLEAN umd_sm2_validate_src_bits(UINT tok, BOOLEAN allow_dz_dw) {
    if (allow_dz_dw) {
        UINT mod = tok & (UINT)D3DSP_SRCMOD_MASK;
        if (mod == (UINT)D3DSPSM_DZ || mod == (UINT)D3DSPSM_DW)
            return umd_ps_validate_src_bits(tok & ~(UINT)D3DSP_SRCMOD_MASK);
    }
    return umd_ps_validate_src_bits(tok);
}

static inline BOOLEAN umd_sm2_apply_srcmod_scalar(UINT8 mod, FLOAT raw, FLOAT *out_val, FLOAT *out_k) {
    FLOAT v = raw;
    FLOAT k = 1.0f;
    switch (mod) {
    case G7_SM2_SRCMOD_NONE:    break;
    case G7_SM2_SRCMOD_NEG:     v = -raw;                 k = -1.0f; break;
    case G7_SM2_SRCMOD_BIAS:    v = raw - 0.5f;           k =  1.0f; break;
    case G7_SM2_SRCMOD_BIASNEG: v = -(raw - 0.5f);        k = -1.0f; break;
    case G7_SM2_SRCMOD_SIGN:    v = 2.0f * (raw - 0.5f);  k =  2.0f; break;
    case G7_SM2_SRCMOD_SIGNNEG: v = -2.0f * (raw - 0.5f); k = -2.0f; break;
    case G7_SM2_SRCMOD_COMP:    v = 1.0f - raw;           k = -1.0f; break;
    case G7_SM2_SRCMOD_X2:      v = 2.0f * raw;           k =  2.0f; break;
    case G7_SM2_SRCMOD_X2NEG:   v = -2.0f * raw;          k = -2.0f; break;
    case G7_SM2_SRCMOD_ABS:     v = umd_ps_abs(raw);      k = (raw < 0.0f) ? -1.0f : 1.0f; break;
    case G7_SM2_SRCMOD_ABSNEG:  v = -umd_ps_abs(raw);     k = (raw < 0.0f) ?  1.0f : -1.0f; break;
    default:                    return FALSE;
    }
    *out_val = v;
    if (out_k)
        *out_k = k;
    return TRUE;
}

static inline UINT8 umd_sm2_decode_dstmod(UINT tok, BOOLEAN allow_shift) {
    UINT8 m = 0u;
    if ((tok & (UINT)D3DSPDM_SATURATE) != 0u)
        m |= (UINT8)G7_SM2_DSTMOD_SAT;
    if ((tok & (UINT)D3DSPDM_PARTIALPRECISION) != 0u)
        m |= (UINT8)G7_SM2_DSTMOD_PP;
    if ((tok & (UINT)D3DSPDM_MSAMPCENTROID) != 0u)
        m |= (UINT8)G7_SM2_DSTMOD_CENTROID;
    if (allow_shift) {
        UINT raw_shift = (tok & (UINT)D3DSP_DSTSHIFT_MASK) >> D3DSP_DSTSHIFT_SHIFT;
        m |= (UINT8)((raw_shift & 0x0Fu) << G7_SM2_DSTMOD_SHIFT_SHIFT);
    }
    return m;
}

/* ---- Unified Front-End Compiler & Validator ---- */

static inline void umd_sm2_set_err(G7_SM2_ERROR *err, G7_SM2_ERR code, UINT word_index) {
    if (err) {
        err->code = code;
        err->word_index = word_index;
    }
}

static BOOLEAN umd_sm2_decode_alu_dst(BOOLEAN is_ps, BOOLEAN is_ps1x, BOOLEAN is_ps14,
                                      UINT tok, UINT8 op,
                                      BOOLEAN allow_ps_out, BOOLEAN allow_odepth,
                                      G7_SM2_INFO *info, UINT *opos_wmask,
                                      G7_SM2_DST *out_dst) {
    UINT allowed_mod = (UINT)D3DSPDM_SATURATE | (UINT)D3DSPDM_PARTIALPRECISION;
    if (!umd_sm2_validate_dst_bits(tok, allowed_mod, is_ps1x))
        return FALSE;
    UINT rt = umd_ps_reg_type(tok);
    UINT rn = umd_ps_reg_num(tok);
    UINT wmask = (tok & (UINT)D3DSP_WRITEMASK_ALL) >> 16u;
    UINT8 dmod = umd_sm2_decode_dstmod(tok, is_ps1x);
    if ((dmod & G7_SM2_DSTMOD_SAT) != 0u)
        info->flags |= G7_SM2_FLAG_HAS_SATURATE;

    if (is_ps1x) {
        if (rt == (UINT)D3DSPR_TEMP) {
            UINT limit = is_ps14 ? UMD_SM2_MAX_TEMPS : UMD_SM2_PS1X_TEMP_MAX;
            if (rn >= limit)
                return FALSE;
            info->temp_write_mask |= (1u << rn);
            out_dst->reg_type = (UINT8)G7_SM2_REG_TEMP;
            out_dst->reg_num = (UINT8)rn;
            out_dst->write_mask = (UINT8)wmask;
            out_dst->dst_mod = dmod;
            return TRUE;
        }
        if (!is_ps14 && rt == (UINT)D3DSPR_TEXTURE) {
            if (rn >= UMD_SM2_MAX_PS_TEX)
                return FALSE;
            UINT mapped = UMD_SM2_PS1X_TEX_BASE + rn;
            info->temp_write_mask |= (1u << mapped);
            out_dst->reg_type = (UINT8)G7_SM2_REG_TEMP;
            out_dst->reg_num = (UINT8)mapped;
            out_dst->write_mask = (UINT8)wmask;
            out_dst->dst_mod = dmod;
            return TRUE;
        }
        return FALSE;
    }

    if (rt == (UINT)D3DSPR_TEMP) {
        if (rn >= UMD_SM2_MAX_TEMPS)
            return FALSE;
        info->temp_write_mask |= (1u << rn);
        out_dst->reg_type = (UINT8)G7_SM2_REG_TEMP;
        out_dst->reg_num = (UINT8)rn;
        out_dst->write_mask = (UINT8)wmask;
        out_dst->dst_mod = dmod;
        return TRUE;
    }

    if (is_ps) {
        if (allow_ps_out && rt == (UINT)D3DSPR_COLOROUT && rn == 0u) {
            info->output_mask |= G7_SM2_PS_OUT_COLOR0;
            info->oc0_wmask |= (UINT8)wmask;
            if (op != G7_SM2_OP_MOV)
                info->flags |= G7_SM2_FLAG_OC0_DIRECT_ALU;
            if ((dmod & G7_SM2_DSTMOD_SAT) != 0u)
                info->flags |= G7_SM2_FLAG_OC0_SAT;
            if (wmask != 0x0Fu)
                info->flags |= G7_SM2_FLAG_OC0_PARTIAL;
            out_dst->reg_type = (UINT8)G7_SM2_REG_COLOROUT;
            out_dst->reg_num = 0u;
            out_dst->write_mask = (UINT8)wmask;
            out_dst->dst_mod = dmod;
            return TRUE;
        }
        if (allow_ps_out && allow_odepth && rt == (UINT)D3DSPR_DEPTHOUT && rn == 0u) {
            info->output_mask |= G7_SM2_PS_OUT_DEPTH;
            info->flags |= G7_SM2_FLAG_HAS_ODEPTH;
            out_dst->reg_type = (UINT8)G7_SM2_REG_DEPTHOUT;
            out_dst->reg_num = 0u;
            out_dst->write_mask = (UINT8)wmask;
            out_dst->dst_mod = dmod;
            return TRUE;
        }
        return FALSE;
    }

    if (rt == (UINT)D3DSPR_RASTOUT) {
        if (rn == (UINT)D3DSRO_POSITION) {
            if (opos_wmask)
                *opos_wmask |= wmask;
            info->output_mask |= G7_VS_OUT_POS;
            out_dst->reg_type = (UINT8)G7_SM2_REG_RASTOUT;
            out_dst->reg_num = 0u;
            out_dst->write_mask = (UINT8)wmask;
            out_dst->dst_mod = dmod;
            return TRUE;
        }
        if (rn == (UINT)D3DSRO_FOG) {
            info->output_mask |= G7_VS_OUT_FOG;
            info->flags |= G7_SM2_FLAG_HAS_OFOG;
            out_dst->reg_type = (UINT8)G7_SM2_REG_RASTOUT;
            out_dst->reg_num = 1u;
            out_dst->write_mask = (UINT8)wmask;
            out_dst->dst_mod = dmod;
            return TRUE;
        }
        return FALSE;
    }
    if (rt == (UINT)D3DSPR_ATTROUT) {
        if (rn == 0u) {
            info->output_mask |= G7_VS_OUT_COLOR0;
            info->ocolor0_wmask |= (UINT8)wmask;
        } else if (rn == 1u) {
            info->output_mask |= G7_VS_OUT_COLOR1;
            info->ocolor1_wmask |= (UINT8)wmask;
        } else {
            return FALSE;
        }
        out_dst->reg_type = (UINT8)G7_SM2_REG_ATTROUT;
        out_dst->reg_num = (UINT8)rn;
        out_dst->write_mask = (UINT8)wmask;
        out_dst->dst_mod = dmod;
        return TRUE;
    }
    if (rt == (UINT)D3DSPR_TEXCRDOUT) {
        if (rn >= UMD_SM2_MAX_PS_TEX)
            return FALSE;
        info->output_mask |= G7_VS_OUT_TEX0 << rn;
        info->otex_wmask[rn] |= (UINT8)wmask;
        out_dst->reg_type = (UINT8)G7_SM2_REG_TEXCRDOUT;
        out_dst->reg_num = (UINT8)rn;
        out_dst->write_mask = (UINT8)wmask;
        out_dst->dst_mod = dmod;
        return TRUE;
    }
    if (rt == (UINT)D3DSPR_ADDR && rn == 0u && op == (UINT8)G7_SM2_OP_MOVA &&
        (dmod & G7_SM2_DSTMOD_SAT) == 0u) {
        info->flags |= G7_SM2_FLAG_HAS_RELADDR;
        out_dst->reg_type = (UINT8)G7_SM2_REG_ADDR;
        out_dst->reg_num = 0u;
        out_dst->write_mask = (UINT8)wmask;
        out_dst->dst_mod = dmod;
        return TRUE;
    }
    return FALSE;
}

static BOOLEAN umd_sm2_decode_rel_token(BOOLEAN is_ps, BOOLEAN is_vs11,
                                        UINT tok, const UINT *code, UINT *cur, UINT end,
                                        UINT8 *out_rel_addr) {
    *out_rel_addr = 0u;
    if ((tok & (UINT)D3DSHADER_ADDRESSMODE_MASK) == 0u)
        return TRUE;
    if (is_ps || (tok & (UINT)D3DSHADER_ADDRESSMODE_MASK) != (UINT)D3DSHADER_ADDRMODE_RELATIVE)
        return FALSE;
    if (is_vs11) {
        *out_rel_addr = 1u; /* vs_1_1 implicit a0.x (no extra relative token) */
        return TRUE;
    }
    if (!code || !cur || *cur >= end)
        return FALSE;
    UINT rtok = code[(*cur)++];
    if (!umd_ps_validate_src_bits(rtok) ||
        (rtok & (UINT)D3DSP_SRCMOD_MASK) != (UINT)D3DSPSM_NONE ||
        umd_ps_reg_type(rtok) != (UINT)D3DSPR_ADDR ||
        umd_ps_reg_num(rtok) != 0u)
        return FALSE;
    UINT8 rswz = (UINT8)((rtok & (UINT)D3DSP_SWIZZLE_MASK) >> D3DSP_SWIZZLE_SHIFT);
    if (!G7_SM2_SWZ_IS_REP(rswz))
        return FALSE;
    *out_rel_addr = (UINT8)((rswz & 3u) + 1u);
    return TRUE;
}

static BOOLEAN umd_sm2_decode_alu_src(BOOLEAN is_ps, BOOLEAN is_vs11,
                                      BOOLEAN is_ps1x, BOOLEAN is_ps14,
                                      UINT tok, const UINT *code, UINT *cur, UINT end,
                                      G7_SM2_INFO *info,
                                      G7_SM2_SRC *out_src) {
    UINT8 rel_addr = 0u;
    if (!umd_sm2_decode_rel_token(is_ps, is_vs11, tok, code, cur, end, &rel_addr))
        return FALSE;
    UINT base_tok = tok & ~(UINT)D3DSHADER_ADDRESSMODE_MASK;
    if (!umd_sm2_validate_src_bits(base_tok, FALSE))
        return FALSE;
    UINT8 smod = 0u;
    if (!umd_sm2_decode_srcmod(base_tok & (UINT)D3DSP_SRCMOD_MASK, &smod))
        return FALSE;
    UINT rt = umd_ps_reg_type(base_tok);
    UINT rn = umd_ps_reg_num(base_tok);
    UINT8 swz = (UINT8)((base_tok & (UINT)D3DSP_SWIZZLE_MASK) >> D3DSP_SWIZZLE_SHIFT);
    UINT out_rn = rn;
    if (rel_addr != 0u && rt != (UINT)D3DSPR_CONST)
        return FALSE;

    if (rt == (UINT)D3DSPR_TEMP) {
        UINT limit = (is_ps1x && !is_ps14) ? UMD_SM2_PS1X_TEMP_MAX : UMD_SM2_MAX_TEMPS;
        if (rn >= limit)
            return FALSE;
        info->temp_read_mask |= (1u << rn);
        out_src->reg_type = (UINT8)G7_SM2_REG_TEMP;
    } else if (rt == (UINT)D3DSPR_CONST) {
        UINT limit = is_ps ? UMD_SM2_MAX_PS_CONSTS : UMD_SM2_MAX_VS_CONSTS;
        if (rn >= limit)
            return FALSE;
        if (rel_addr != 0u) {
            info->flags |= G7_SM2_FLAG_HAS_RELADDR;
            for (UINT cr = 0u; cr < limit; cr++)
                umd_sm2_const_bit_set(info->const_read_bits, cr);
            info->max_const_reg = limit - 1u;
        } else {
            umd_sm2_const_bit_set(info->const_read_bits, rn);
            if (rn > info->max_const_reg)
                info->max_const_reg = rn;
        }
        out_src->reg_type = (UINT8)G7_SM2_REG_CONST;
    } else if (rt == (UINT)D3DSPR_INPUT) {
        if (is_ps) {
            UINT bit = (rn == 0u) ? G7_SM2_PS_IN_COLOR0 :
                       (rn == 1u) ? G7_SM2_PS_IN_COLOR1 : 0u;
            if (bit == 0u)
                return FALSE;
            if (is_ps1x)
                info->input_mask |= bit;
            else if ((info->input_mask & bit) == 0u)
                return FALSE;
        } else {
            if (rn >= UMD_SM2_MAX_VS_INPUTS)
                return FALSE;
            if (is_vs11)
                info->input_mask |= (1u << rn);
            else if ((info->input_mask & (1u << rn)) == 0u)
                return FALSE;
        }
        out_src->reg_type = (UINT8)G7_SM2_REG_INPUT;
    } else if (is_ps && rt == (UINT)D3DSPR_TEXTURE) {
        if (is_ps1x) {
            if (is_ps14 || rn >= UMD_SM2_MAX_PS_TEX)
                return FALSE;
            out_rn = UMD_SM2_PS1X_TEX_BASE + rn;
            info->temp_read_mask |= (1u << out_rn);
            out_src->reg_type = (UINT8)G7_SM2_REG_TEMP;
        } else {
            UINT bit = rn < UMD_SM2_MAX_PS_TEX ? G7_SM2_PS_IN_TEX0 << rn : 0u;
            if (rn >= UMD_SM2_MAX_PS_TEX || (info->input_mask & bit) == 0u)
                return FALSE;
            out_src->reg_type = (UINT8)G7_SM2_REG_TEXTURE;
        }
    } else {
        return FALSE;
    }

    out_src->reg_num = (UINT8)out_rn;
    out_src->swizzle = swz;
    out_src->src_mod = smod;
    out_src->rel_addr = rel_addr;
    return TRUE;
}

static BOOLEAN umd_sm2_decode_matrix_src(BOOLEAN is_ps, BOOLEAN is_vs11,
                                         UINT tok, const UINT *code, UINT *cur, UINT end,
                                         UINT rows, G7_SM2_INFO *info, G7_SM2_SRC *out_src) {
    UINT8 rel_addr = 0u;
    if (!umd_sm2_decode_rel_token(is_ps, is_vs11, tok, code, cur, end, &rel_addr))
        return FALSE;
    UINT base_tok = tok & ~(UINT)D3DSHADER_ADDRESSMODE_MASK;
    if (!umd_ps_validate_src_bits(base_tok))
        return FALSE;
    UINT8 smod = 0u;
    if (!umd_sm2_decode_srcmod(base_tok & (UINT)D3DSP_SRCMOD_MASK, &smod))
        return FALSE;
    UINT rt = umd_ps_reg_type(base_tok);
    UINT rn = umd_ps_reg_num(base_tok);
    UINT8 swz = (UINT8)((base_tok & (UINT)D3DSP_SWIZZLE_MASK) >> D3DSP_SWIZZLE_SHIFT);
    if (rel_addr != 0u && rt != (UINT)D3DSPR_CONST)
        return FALSE;

    if (rt == (UINT)D3DSPR_CONST) {
        UINT limit = is_ps ? UMD_SM2_MAX_PS_CONSTS : UMD_SM2_MAX_VS_CONSTS;
        if (rel_addr != 0u) {
            if (rn >= limit)
                return FALSE;
            info->flags |= G7_SM2_FLAG_HAS_RELADDR;
            for (UINT cr = 0u; cr < limit; cr++)
                umd_sm2_const_bit_set(info->const_read_bits, cr);
            info->max_const_reg = limit - 1u;
        } else {
            if (rn > limit || rows > limit - rn)
                return FALSE;
            for (UINT r = 0u; r < rows; r++) {
                umd_sm2_const_bit_set(info->const_read_bits, rn + r);
                if (rn + r > info->max_const_reg)
                    info->max_const_reg = rn + r;
            }
        }
        out_src->reg_type = (UINT8)G7_SM2_REG_CONST;
    } else if (rt == (UINT)D3DSPR_TEMP) {
        if (rn > UMD_SM2_MAX_TEMPS || rows > UMD_SM2_MAX_TEMPS - rn)
            return FALSE;
        for (UINT r = 0u; r < rows; r++)
            info->temp_read_mask |= (1u << (rn + r));
        out_src->reg_type = (UINT8)G7_SM2_REG_TEMP;
    } else {
        return FALSE;
    }

    out_src->reg_num = (UINT8)rn;
    out_src->swizzle = swz;
    out_src->src_mod = smod;
    out_src->rel_addr = rel_addr;
    return TRUE;
}

/* In vs_1_1 (0xFFFE0101), instruction tokens omit D3DSI_INSTLENGTH_MASK (0).
 * Resolve the exact operand token count from the opcode. */
static inline BOOLEAN umd_sm2_vs11_inst_len(UINT opcode, UINT *out_len) {
    switch (opcode) {
    case (UINT)D3DSIO_NOP:
        *out_len = 0u;
        return TRUE;
    case (UINT)D3DSIO_DCL:
    case (UINT)D3DSIO_MOV:
    case (UINT)D3DSIO_RCP:
    case (UINT)D3DSIO_RSQ:
    case (UINT)D3DSIO_FRC:
    case (UINT)D3DSIO_ABS:
    case (UINT)D3DSIO_EXP:
    case (UINT)D3DSIO_EXPP:
    case (UINT)D3DSIO_LOG:
    case (UINT)D3DSIO_LOGP:
    case (UINT)D3DSIO_LIT:
        *out_len = 2u;
        return TRUE;
    case (UINT)D3DSIO_ADD:
    case (UINT)D3DSIO_SUB:
    case (UINT)D3DSIO_MUL:
    case (UINT)D3DSIO_DP3:
    case (UINT)D3DSIO_DP4:
    case (UINT)D3DSIO_MIN:
    case (UINT)D3DSIO_MAX:
    case (UINT)D3DSIO_SLT:
    case (UINT)D3DSIO_SGE:
    case (UINT)D3DSIO_DST:
    case (UINT)D3DSIO_M4x4:
    case (UINT)D3DSIO_M4x3:
    case (UINT)D3DSIO_M3x4:
    case (UINT)D3DSIO_M3x3:
    case (UINT)D3DSIO_M3x2:
        *out_len = 3u;
        return TRUE;
    case (UINT)D3DSIO_MAD:
        *out_len = 4u;
        return TRUE;
    case (UINT)D3DSIO_DEF:
        *out_len = 5u;
        return TRUE;
    default:
        return FALSE;
    }
}

/* In ps_1_1..ps_1_4 (0xFFFF0101..0xFFFF0104), instruction tokens omit
 * D3DSI_INSTLENGTH_MASK (0). Resolve the exact operand token count from
 * opcode and shader minor version (ps_1_1..1_3 vs ps_1_4). */
static inline BOOLEAN umd_sm2_ps1x_inst_len(UINT opcode, BOOLEAN is_ps14, UINT *out_len) {
    switch (opcode) {
    case (UINT)D3DSIO_NOP:
        *out_len = 0u;
        return TRUE;
    case (UINT)D3DSIO_PHASE:
        if (!is_ps14)
            return FALSE;
        *out_len = 0u;
        return TRUE;
    case (UINT)D3DSIO_TEX:
    case (UINT)D3DSIO_TEXCOORD:
        *out_len = is_ps14 ? 2u : 1u;
        return TRUE;
    case (UINT)D3DSIO_TEXKILL:
        *out_len = 1u;
        return TRUE;
    case (UINT)D3DSIO_TEXDEPTH:
        if (!is_ps14)
            return FALSE;
        *out_len = 1u;
        return TRUE;
    case (UINT)D3DSIO_TEXREG2AR:
    case (UINT)D3DSIO_TEXREG2GB:
    case (UINT)D3DSIO_TEXREG2RGB:
    case (UINT)D3DSIO_TEXDP3:
    case (UINT)D3DSIO_TEXDP3TEX:
        if (is_ps14)
            return FALSE;
        *out_len = 2u;
        return TRUE;
    case (UINT)D3DSIO_MOV:
        *out_len = 2u;
        return TRUE;
    case (UINT)D3DSIO_ADD:
    case (UINT)D3DSIO_SUB:
    case (UINT)D3DSIO_MUL:
    case (UINT)D3DSIO_DP3:
    case (UINT)D3DSIO_DP4:
        *out_len = 3u;
        return TRUE;
    case (UINT)D3DSIO_MAD:
    case (UINT)D3DSIO_LRP:
    case (UINT)D3DSIO_CND:
    case (UINT)D3DSIO_CMP:
        *out_len = 4u;
        return TRUE;
    case (UINT)D3DSIO_DEF:
        *out_len = 5u;
        return TRUE;
    default:
        return FALSE;
    }
}

static inline BOOLEAN umd_sm2_dst_no_shift(G7_SM2_DST dst) {
    return ((dst.dst_mod & G7_SM2_DSTMOD_SHIFT_MASK) == 0u) ? TRUE : FALSE;
}

static inline BOOLEAN umd_sm2_dst_is_full_oc0(G7_SM2_DST dst) {
    return (dst.reg_type == (UINT8)G7_SM2_REG_COLOROUT &&
            dst.reg_num == 0u &&
            dst.write_mask == 0x0Fu &&
            umd_sm2_dst_no_shift(dst)) ? TRUE : FALSE;
}

static inline BOOLEAN umd_sm2_dst_is_full_temp(G7_SM2_DST dst) {
    return (dst.reg_type == (UINT8)G7_SM2_REG_TEMP &&
            dst.reg_num < UMD_SM2_MAX_TEMPS &&
            dst.write_mask == 0x0Fu &&
            umd_sm2_dst_no_shift(dst)) ? TRUE : FALSE;
}

static inline BOOLEAN umd_sm2_src_is_plain(G7_SM2_SRC src) {
    return (src.swizzle == G7_SM2_SWZ_IDENTITY &&
            src.src_mod == (UINT8)G7_SM2_SRCMOD_NONE) ? TRUE : FALSE;
}

static inline BOOLEAN umd_sm2_insn_is_texld_2d(const G7_SM2_INFO *info,
                                               const G7_SM2_INSN *in) {
    if (in->op != (UINT8)G7_SM2_OP_TEXLD || in->ctrl != G7_SM2_TEXLD_NORMAL)
        return FALSE;
    if (in->src[0].reg_type != (UINT8)G7_SM2_REG_TEXTURE ||
        in->src[0].reg_num >= UMD_SM2_MAX_PS_TEX ||
        !umd_sm2_src_is_plain(in->src[0]))
        return FALSE;
    if (in->src[1].reg_type != (UINT8)G7_SM2_REG_SAMPLER ||
        in->src[1].reg_num >= UMD_SM2_MAX_PS_SAMPLERS ||
        !umd_sm2_src_is_plain(in->src[1]))
        return FALSE;
    return (info->ps_sampler_type[in->src[1].reg_num] == (UINT8)G7_SM2_SAMPLER_2D)
               ? TRUE : FALSE;
}

static inline BOOLEAN umd_sm2_insn_is_mov_temp_to_oc0(const G7_SM2_INSN *in, UINT8 temp_reg) {
    return (in->op == (UINT8)G7_SM2_OP_MOV &&
            umd_sm2_dst_is_full_oc0(in->dst) &&
            in->src[0].reg_type == (UINT8)G7_SM2_REG_TEMP &&
            in->src[0].reg_num == temp_reg &&
            umd_sm2_src_is_plain(in->src[0])) ? TRUE : FALSE;
}

static inline void umd_sm2_classify_ps_mul_rhs(G7_SM2_INFO *info,
                                               const G7_SM2_INSN *tex_in,
                                               G7_SM2_SRC other,
                                               UINT8 sat_mask) {
    if (other.reg_type == (UINT8)G7_SM2_REG_INPUT && other.reg_num == 0u) {
        info->ps_fast_kind = G7_SM2_PS_FAST_TEX_MUL_V0;
        info->ps_fast_sampler = tex_in->src[1].reg_num;
        info->ps_fast_tc = tex_in->src[0].reg_num;
        info->ps_fast_sat = (sat_mask & G7_SM2_DSTMOD_SAT) ? 1u : 0u;
    } else if (other.reg_type == (UINT8)G7_SM2_REG_CONST &&
               other.reg_num < UMD_SM2_MAX_PS_CONSTS) {
        info->ps_fast_kind = G7_SM2_PS_FAST_TEX_MUL_C;
        info->ps_fast_sampler = tex_in->src[1].reg_num;
        info->ps_fast_tc = tex_in->src[0].reg_num;
        info->ps_fast_const_reg = other.reg_num;
        info->ps_fast_sat = (sat_mask & G7_SM2_DSTMOD_SAT) ? 1u : 0u;
    }
}

static void umd_sm2_classify_ps_fast(G7_SM2_INFO *info,
                                     const G7_SM2_INSN insns[3],
                                     UINT count) {
    if ((info->flags & (G7_SM2_FLAG_HAS_FLOW | G7_SM2_FLAG_HAS_TEXKILL |
                        G7_SM2_FLAG_HAS_ODEPTH | G7_SM2_FLAG_HAS_TEXLDP |
                        G7_SM2_FLAG_HAS_TEXLDB)) != 0u ||
        info->oc0_wmask != 0x0Fu || count == 0u || count > 3u)
        return;

    if (count == 1u) {
        const G7_SM2_INSN *in0 = &insns[0];
        if (umd_sm2_insn_is_texld_2d(info, in0) && umd_sm2_dst_is_full_oc0(in0->dst)) {
            info->ps_fast_kind = G7_SM2_PS_FAST_TEX;
            info->ps_fast_sampler = in0->src[1].reg_num;
            info->ps_fast_tc = in0->src[0].reg_num;
            info->ps_fast_sat = (in0->dst.dst_mod & G7_SM2_DSTMOD_SAT) ? 1u : 0u;
            return;
        }
        if (in0->op == (UINT8)G7_SM2_OP_MOV && umd_sm2_dst_is_full_oc0(in0->dst) &&
            umd_sm2_src_is_plain(in0->src[0])) {
            if (in0->src[0].reg_type == (UINT8)G7_SM2_REG_INPUT && in0->src[0].reg_num == 0u) {
                info->ps_fast_kind = G7_SM2_PS_FAST_SOLID_V0;
                info->ps_fast_sat = (in0->dst.dst_mod & G7_SM2_DSTMOD_SAT) ? 1u : 0u;
            } else if (in0->src[0].reg_type == (UINT8)G7_SM2_REG_CONST &&
                       in0->src[0].reg_num < UMD_SM2_MAX_PS_CONSTS) {
                info->ps_fast_kind = G7_SM2_PS_FAST_SOLID_C;
                info->ps_fast_const_reg = in0->src[0].reg_num;
                info->ps_fast_sat = (in0->dst.dst_mod & G7_SM2_DSTMOD_SAT) ? 1u : 0u;
            }
        }
        return;
    }

    if (count == 2u) {
        const G7_SM2_INSN *in0 = &insns[0];
        const G7_SM2_INSN *in1 = &insns[1];
        if (umd_sm2_insn_is_texld_2d(info, in0) && umd_sm2_dst_is_full_temp(in0->dst)) {
            UINT8 rK = in0->dst.reg_num;
            if (umd_sm2_insn_is_mov_temp_to_oc0(in1, rK)) {
                info->ps_fast_kind = G7_SM2_PS_FAST_TEX;
                info->ps_fast_sampler = in0->src[1].reg_num;
                info->ps_fast_tc = in0->src[0].reg_num;
                info->ps_fast_sat = ((in0->dst.dst_mod | in1->dst.dst_mod) & G7_SM2_DSTMOD_SAT)
                                        ? 1u : 0u;
                return;
            }
            if ((in0->dst.dst_mod & G7_SM2_DSTMOD_SAT) == 0u &&
                in1->op == (UINT8)G7_SM2_OP_MUL &&
                umd_sm2_dst_is_full_oc0(in1->dst) &&
                umd_sm2_src_is_plain(in1->src[0]) &&
                umd_sm2_src_is_plain(in1->src[1])) {
                if (in1->src[0].reg_type == (UINT8)G7_SM2_REG_TEMP &&
                    in1->src[0].reg_num == rK) {
                    umd_sm2_classify_ps_mul_rhs(info, in0, in1->src[1], in1->dst.dst_mod);
                } else if (in1->src[1].reg_type == (UINT8)G7_SM2_REG_TEMP &&
                           in1->src[1].reg_num == rK) {
                    umd_sm2_classify_ps_mul_rhs(info, in0, in1->src[0], in1->dst.dst_mod);
                }
            }
            return;
        }
        if (in0->op == (UINT8)G7_SM2_OP_MOV && umd_sm2_dst_is_full_temp(in0->dst) &&
            umd_sm2_src_is_plain(in0->src[0]) &&
            umd_sm2_insn_is_mov_temp_to_oc0(in1, in0->dst.reg_num)) {
            UINT8 sat = ((in0->dst.dst_mod | in1->dst.dst_mod) & G7_SM2_DSTMOD_SAT) ? 1u : 0u;
            if (in0->src[0].reg_type == (UINT8)G7_SM2_REG_INPUT && in0->src[0].reg_num == 0u) {
                info->ps_fast_kind = G7_SM2_PS_FAST_SOLID_V0;
                info->ps_fast_sat = sat;
            } else if (in0->src[0].reg_type == (UINT8)G7_SM2_REG_CONST &&
                       in0->src[0].reg_num < UMD_SM2_MAX_PS_CONSTS) {
                info->ps_fast_kind = G7_SM2_PS_FAST_SOLID_C;
                info->ps_fast_const_reg = in0->src[0].reg_num;
                info->ps_fast_sat = sat;
            }
        }
        return;
    }

    /* count == 3u: ps_2_0 canonical TEXLD rK, tT, sS; MUL rM, rK, (v0|cR); MOV oC0, rM */
    {
        const G7_SM2_INSN *in0 = &insns[0];
        const G7_SM2_INSN *in1 = &insns[1];
        const G7_SM2_INSN *in2 = &insns[2];
        if (umd_sm2_insn_is_texld_2d(info, in0) &&
            umd_sm2_dst_is_full_temp(in0->dst) &&
            (in0->dst.dst_mod & G7_SM2_DSTMOD_SAT) == 0u &&
            in1->op == (UINT8)G7_SM2_OP_MUL &&
            umd_sm2_dst_is_full_temp(in1->dst) &&
            umd_sm2_src_is_plain(in1->src[0]) &&
            umd_sm2_src_is_plain(in1->src[1]) &&
            umd_sm2_insn_is_mov_temp_to_oc0(in2, in1->dst.reg_num)) {
            UINT8 rK = in0->dst.reg_num;
            UINT8 sat_mask = (UINT8)(in1->dst.dst_mod | in2->dst.dst_mod);
            if (in1->src[0].reg_type == (UINT8)G7_SM2_REG_TEMP &&
                in1->src[0].reg_num == rK) {
                umd_sm2_classify_ps_mul_rhs(info, in0, in1->src[1], sat_mask);
            } else if (in1->src[1].reg_type == (UINT8)G7_SM2_REG_TEMP &&
                       in1->src[1].reg_num == rK) {
                umd_sm2_classify_ps_mul_rhs(info, in0, in1->src[0], sat_mask);
            }
        }
    }
}

static void umd_sm2_classify_ps_blur(G7_SM2_INFO *info,
                                     const G7_SM2_INSN *insns,
                                     UINT count) {
    if (!info || !insns || count < 3u || info->ps_fast_kind != G7_SM2_PS_FAST_NONE)
        return;
    if ((info->flags & (G7_SM2_FLAG_HAS_FLOW | G7_SM2_FLAG_HAS_TEXKILL |
                        G7_SM2_FLAG_HAS_ODEPTH | G7_SM2_FLAG_HAS_TEXLDP |
                        G7_SM2_FLAG_HAS_TEXLDB | G7_SM2_FLAG_HAS_NONLINEAR_OP |
                        G7_SM2_FLAG_HAS_MATRIX_OP)) != 0u)
        return;
    if (info->oc0_wmask != 0x0Fu)
        return;
    UINT8 smask = info->ps_sampled_mask;
    if (smask == 0u || (smask & (smask - 1u)) != 0u)
        return;
    UINT8 sreg = 0u;
    while (((smask >> sreg) & 1u) == 0u && sreg < UMD_SM2_MAX_PS_SAMPLERS)
        sreg++;
    if (sreg >= UMD_SM2_MAX_PS_SAMPLERS)
        return;
    if (info->ps_sampler_type[sreg] != (UINT8)G7_SM2_SAMPLER_NONE &&
        info->ps_sampler_type[sreg] != (UINT8)G7_SM2_SAMPLER_2D)
        return;

    UINT texld_cnt = 0u;
    for (UINT i = 0u; i < count; ++i) {
        const G7_SM2_INSN *in = &insns[i];
        UINT8 op = in->op;
        if (op == (UINT8)G7_SM2_OP_NOP)
            continue;
        if (!umd_sm2_dst_no_shift(in->dst))
            return;
        if (in->dst.reg_type != (UINT8)G7_SM2_REG_TEMP &&
            in->dst.reg_type != (UINT8)G7_SM2_REG_COLOROUT)
            return;
        if (op == (UINT8)G7_SM2_OP_TEXLD) {
            if (in->ctrl != G7_SM2_TEXLD_NORMAL ||
                (in->dst.dst_mod & G7_SM2_DSTMOD_SAT) != 0u ||
                in->src[1].reg_type != (UINT8)G7_SM2_REG_SAMPLER ||
                in->src[1].reg_num != sreg ||
                in->src[1].swizzle != G7_SM2_SWZ_IDENTITY ||
                in->src[1].src_mod != (UINT8)G7_SM2_SRCMOD_NONE ||
                in->src[0].src_mod != (UINT8)G7_SM2_SRCMOD_NONE)
                return;
            texld_cnt++;
            if (texld_cnt > 8u)
                return;
            continue;
        }
        if (op != (UINT8)G7_SM2_OP_MOV && op != (UINT8)G7_SM2_OP_ADD &&
            op != (UINT8)G7_SM2_OP_SUB && op != (UINT8)G7_SM2_OP_MUL &&
            op != (UINT8)G7_SM2_OP_MAD && op != (UINT8)G7_SM2_OP_LRP)
            return;
        for (UINT s = 0u; s < (UINT)in->src_count; ++s) {
            UINT8 sm = in->src[s].src_mod;
            if (sm != (UINT8)G7_SM2_SRCMOD_NONE &&
                sm != (UINT8)G7_SM2_SRCMOD_NEG &&
                sm != (UINT8)G7_SM2_SRCMOD_COMP)
                return;
        }
    }
    if (texld_cnt < 2u || texld_cnt > 8u)
        return;

    info->ps_blur_candidate = 1u;
    info->ps_blur_sampler = sreg;
}

static inline void umd_sm2_emit_insn(G7_SM2_PROGRAM *prog_out,
                                     G7_SM2_INSN head_insns[3],
                                     G7_SM2_INSN *first_insn,
                                     G7_SM2_INSN *last_insn,
                                     UINT *body_insns,
                                     const G7_SM2_INSN *insn) {
    UINT bi = *body_insns;
    if (prog_out && bi < UMD_SM2_MAX_INSNS)
        prog_out->insns[bi] = *insn;
    if (bi < 3u)
        head_insns[bi] = *insn;
    if (bi == 0u)
        *first_insn = *insn;
    *last_insn = *insn;
    *body_insns = bi + 1u;
}

/* Unified single-pass SM 2.0 (and vs_1_1 / ps_1_1..ps_1_4) validator & compiler.
 *   - prog_out may be NULL (validates and populates info_out/defs_out with zero heap).
 *   - defs_out may be NULL; when prog_out != NULL and defs_out == NULL, writes prog_out->defs.
 */
static BOOLEAN umd_sm2_compile_ex(const UINT *code, UINT words,
                                  G7_SM2_STAGE expected_stage,
                                  G7_SM2_PROGRAM *prog_out,
                                  G7_SM2_INFO *info_out,
                                  G7_VS_DEF *defs_out, UINT defs_cap,
                                  G7_SM2_ERROR *err_out) {
    umd_sm2_set_err(err_out, G7_SM2_OK, 0u);
    if (!code || (expected_stage != G7_SM2_STAGE_ANY &&
                  expected_stage != G7_SM2_STAGE_VS &&
                  expected_stage != G7_SM2_STAGE_PS)) {
        umd_sm2_set_err(err_out, G7_SM2_ERR_ARG, 0u);
        return FALSE;
    }
    if (words < 2u || words > UMD_SM2_MAX_WORDS) {
        umd_sm2_set_err(err_out, G7_SM2_ERR_BOUNDS, 0u);
        return FALSE;
    }

    BOOLEAN is_ps = FALSE;
    BOOLEAN is_vs11 = FALSE;
    BOOLEAN is_ps1x = FALSE;
    BOOLEAN is_ps14 = FALSE;
    if (code[0] == (UINT)D3DVS_VERSION(2u, 0u) ||
        code[0] == (UINT)D3DVS_VERSION(1u, 1u)) {
        if (expected_stage == G7_SM2_STAGE_PS) {
            umd_sm2_set_err(err_out, G7_SM2_ERR_VERSION, 0u);
            return FALSE;
        }
        is_ps = FALSE;
        is_vs11 = (code[0] == (UINT)D3DVS_VERSION(1u, 1u)) ? TRUE : FALSE;
    } else if (code[0] == (UINT)D3DPS_VERSION(2u, 0u) ||
               code[0] == (UINT)D3DPS_VERSION(1u, 1u) ||
               code[0] == (UINT)D3DPS_VERSION(1u, 2u) ||
               code[0] == (UINT)D3DPS_VERSION(1u, 3u) ||
               code[0] == (UINT)D3DPS_VERSION(1u, 4u)) {
        if (expected_stage == G7_SM2_STAGE_VS) {
            umd_sm2_set_err(err_out, G7_SM2_ERR_VERSION, 0u);
            return FALSE;
        }
        is_ps = TRUE;
        is_ps1x = (code[0] != (UINT)D3DPS_VERSION(2u, 0u)) ? TRUE : FALSE;
        is_ps14 = (code[0] == (UINT)D3DPS_VERSION(1u, 4u)) ? TRUE : FALSE;
    } else {
        umd_sm2_set_err(err_out, G7_SM2_ERR_VERSION, 0u);
        return FALSE;
    }
    BOOLEAN is_ps11_13 = (is_ps1x && !is_ps14) ? TRUE : FALSE;

    G7_SM2_INFO info;
    umd_zero(&info, sizeof(info));
    info.stage = (UINT8)(is_ps ? G7_SM2_STAGE_PS : G7_SM2_STAGE_VS);
    info.version_token = code[0];
    info.word_count = words;
    info.vs_pos0_reg = UMD_SM2_REG_INVALID;
    info.vs_color0_reg = UMD_SM2_REG_INVALID;
    info.vs_tex0_reg = UMD_SM2_REG_INVALID;
    info.vs_tex1_reg = UMD_SM2_REG_INVALID;

    if (prog_out) {
        umd_zero(prog_out, sizeof(*prog_out));
        if (!defs_out) {
            defs_out = prog_out->defs;
            defs_cap = UMD_SM2_MAX_DEFS;
        }
    } else if (defs_out && defs_cap > 0u) {
        umd_zero(defs_out, (SIZE_T)defs_cap * sizeof(G7_VS_DEF));
    }

    UINT opos_wmask = 0u;
    UINT before_if = 0u, then_mask = 0u;
    BOOLEAN in_if = FALSE, in_else = FALSE;
    BOOLEAN in_body = FALSE;
    UINT body_insns = 0u;
    G7_SM2_INSN head_insns[3];
    G7_SM2_INSN first_insn, last_insn;
    umd_zero(head_insns, sizeof(head_insns));
    umd_zero(&first_insn, sizeof(first_insn));
    umd_zero(&last_insn, sizeof(last_insn));
    UINT idx = 1u;

    while (idx < words) {
        UINT op_word = idx;
        UINT tok = code[idx++];

        if (tok == (is_ps ? (UINT)D3DPS_END() : (UINT)D3DVS_END())) {
            if (idx != words) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_TRAILING, op_word);
                return FALSE;
            }
            if (!is_ps && in_if) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_FLOW, op_word);
                return FALSE;
            }
            if (!is_ps) {
                if ((opos_wmask & 0x0Fu) != 0x0Fu) {
                    umd_sm2_set_err(err_out, G7_SM2_ERR_OUTPUT, op_word);
                    return FALSE;
                }
                info.opos_wmask = (UINT8)(opos_wmask & 0x0Fu);
            } else if (is_ps1x) {
                /* In ps_1_1..ps_1_4, final color output is r0. Lower to oC0 cleanly. */
                if ((info.temp_write_mask & 1u) != 0u) {
                    info.output_mask |= G7_SM2_PS_OUT_COLOR0;
                    info.oc0_wmask = 0x0Fu;
                    if (body_insns >= 1u &&
                        (last_insn.flags & G7_SM2_INSN_HAS_DST) != 0u &&
                        last_insn.dst.reg_type == (UINT8)G7_SM2_REG_TEMP &&
                        last_insn.dst.reg_num == 0u &&
                        last_insn.dst.write_mask == 0x0Fu) {
                        last_insn.dst.reg_type = (UINT8)G7_SM2_REG_COLOROUT;
                        last_insn.dst.reg_num = 0u;
                        if (prog_out)
                            prog_out->insns[body_insns - 1u] = last_insn;
                        if (body_insns <= 3u)
                            head_insns[body_insns - 1u] = last_insn;
                        if (last_insn.op != (UINT8)G7_SM2_OP_MOV)
                            info.flags |= G7_SM2_FLAG_OC0_DIRECT_ALU;
                        if ((last_insn.dst.dst_mod & G7_SM2_DSTMOD_SAT) != 0u)
                            info.flags |= G7_SM2_FLAG_OC0_SAT;
                        /* Collapse canonical `tex tN; mov r0, tN` into single `texld oC0, tN, sN`. */
                        if (body_insns == 2u &&
                            first_insn.op == (UINT8)G7_SM2_OP_TEXLD &&
                            first_insn.src[0].reg_type == (UINT8)G7_SM2_REG_TEXTURE &&
                            first_insn.dst.reg_type == (UINT8)G7_SM2_REG_TEMP &&
                            first_insn.dst.write_mask == 0x0Fu &&
                            first_insn.dst.dst_mod == 0u &&
                            last_insn.op == (UINT8)G7_SM2_OP_MOV &&
                            last_insn.dst.dst_mod == 0u &&
                            last_insn.src[0].reg_type == (UINT8)G7_SM2_REG_TEMP &&
                            last_insn.src[0].reg_num == first_insn.dst.reg_num &&
                            last_insn.src[0].swizzle == G7_SM2_SWZ_IDENTITY &&
                            last_insn.src[0].src_mod == (UINT8)G7_SM2_SRCMOD_NONE) {
                            first_insn.dst = last_insn.dst;
                            if (prog_out)
                                prog_out->insns[0] = first_insn;
                            head_insns[0] = first_insn;
                            last_insn = first_insn;
                            body_insns = 1u;
                            info.temp_read_mask = 0u;
                            info.temp_write_mask = 0u;
                            info.flags |= G7_SM2_FLAG_OC0_DIRECT_ALU;
                        }
                    } else {
                        if (body_insns >= UMD_SM2_MAX_INSNS) {
                            umd_sm2_set_err(err_out, G7_SM2_ERR_TOO_MANY_INSNS, op_word);
                            return FALSE;
                        }
                        G7_SM2_INSN ep;
                        umd_zero(&ep, sizeof(ep));
                        ep.op = (UINT8)G7_SM2_OP_MOV;
                        ep.src_count = 1u;
                        ep.flags = G7_SM2_INSN_HAS_DST;
                        ep.dst.reg_type = (UINT8)G7_SM2_REG_COLOROUT;
                        ep.dst.reg_num = 0u;
                        ep.dst.write_mask = 0x0Fu;
                        ep.dst.dst_mod = 0u;
                        ep.src[0].reg_type = (UINT8)G7_SM2_REG_TEMP;
                        ep.src[0].reg_num = 0u;
                        ep.src[0].swizzle = G7_SM2_SWZ_IDENTITY;
                        ep.src[0].src_mod = (UINT8)G7_SM2_SRCMOD_NONE;
                        umd_sm2_emit_insn(prog_out, head_insns, &first_insn, &last_insn,
                                          &body_insns, &ep);
                        info.temp_read_mask |= 1u;
                    }
                } else if ((info.output_mask & G7_SM2_PS_OUT_DEPTH) == 0u) {
                    umd_sm2_set_err(err_out, G7_SM2_ERR_OUTPUT, op_word);
                    return FALSE;
                }
            } else {
                if ((info.output_mask & (G7_SM2_PS_OUT_COLOR0 | G7_SM2_PS_OUT_DEPTH)) == 0u) {
                    umd_sm2_set_err(err_out, G7_SM2_ERR_OUTPUT, op_word);
                    return FALSE;
                }
            }

            UINT dyn_cnt = 0u;
            for (UINT i = 0u; i < 8u; i++) {
                info.dynamic_const_bits[i] = info.const_read_bits[i] & ~info.def_const_bits[i];
                dyn_cnt += umd_sm2_popcount32(info.dynamic_const_bits[i]);
            }
            info.dynamic_const_count = dyn_cnt;
            info.dynamic_bool_mask = info.bool_read_mask & ~info.def_bool_mask;
            info.insn_count = body_insns;
            if (is_ps) {
                umd_sm2_classify_ps_fast(&info, head_insns, body_insns);
                if (prog_out)
                    umd_sm2_classify_ps_blur(&info, prog_out->insns, body_insns);
            }

            if (prog_out) {
                prog_out->info = info;
                prog_out->insn_count = body_insns;
            }
            if (info_out)
                *info_out = info;
            return TRUE;
        }

        UINT opcode = tok & (UINT)D3DSI_OPCODE_MASK;
        if (opcode == (UINT)D3DSIO_COMMENT) {
            if ((tok & UMD_PS_PARAM_BIT) != 0u) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_INST_FLAGS, op_word);
                return FALSE;
            }
            UINT cwords = (tok & (UINT)D3DSI_COMMENTSIZE_MASK) >> D3DSI_COMMENTSIZE_SHIFT;
            if (cwords > words - idx) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_BOUNDS, op_word);
                return FALSE;
            }
            idx += cwords;
            continue;
        }

        UINT rsvd_mask = is_ps1x ? (UMD_PS_INST_RSVD_MASK & ~(UINT)D3DSI_COISSUE)
                                 : UMD_PS_INST_RSVD_MASK;
        if ((tok & rsvd_mask) != 0u) {
            umd_sm2_set_err(err_out, G7_SM2_ERR_INST_FLAGS, op_word);
            return FALSE;
        }
        BOOLEAN is_coissue = (is_ps1x && (tok & (UINT)D3DSI_COISSUE) != 0u) ? TRUE : FALSE;

        UINT inst_len = (tok & (UINT)D3DSI_INSTLENGTH_MASK) >> D3DSI_INSTLENGTH_SHIFT;
        UINT ctrl = tok & (UINT)D3DSP_OPCODESPECIFICCONTROL_MASK;
        if (is_vs11 && inst_len == 0u) {
            if (!umd_sm2_vs11_inst_len(opcode, &inst_len)) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word);
                return FALSE;
            }
        } else if (is_ps1x && inst_len == 0u) {
            if (!umd_sm2_ps1x_inst_len(opcode, is_ps14, &inst_len)) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word);
                return FALSE;
            }
        }
        if (inst_len > words - idx) {
            umd_sm2_set_err(err_out, G7_SM2_ERR_BOUNDS, op_word);
            return FALSE;
        }

        if (opcode == (UINT)D3DSIO_NOP) {
            if (is_coissue || inst_len != 0u || ctrl != 0u) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word);
                return FALSE;
            }
            continue;
        }

        if (opcode == (UINT)D3DSIO_PHASE) {
            if (!is_ps14 || is_coissue || inst_len != 0u || ctrl != 0u) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word);
                return FALSE;
            }
            in_body = TRUE;
            continue;
        }

        if (info.total_ops >= UMD_SM2_MAX_INSNS) {
            umd_sm2_set_err(err_out, G7_SM2_ERR_TOO_MANY_INSNS, op_word);
            return FALSE;
        }
        info.total_ops++;

        if (opcode == (UINT)D3DSIO_DCL) {
            if (is_ps1x || in_body || inst_len != 2u || ctrl != 0u) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DCL, op_word);
                return FALSE;
            }
            UINT dcl_tok = code[idx];
            UINT dst_tok = code[idx + 1u];
            idx += 2u;

            if ((dcl_tok & UMD_PS_PARAM_BIT) == 0u) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DCL, op_word);
                return FALSE;
            }
            UINT rt = umd_ps_reg_type(dst_tok);
            UINT rn = umd_ps_reg_num(dst_tok);

            if (is_ps) {
                if (rt == (UINT)D3DSPR_INPUT) {
                    if (rn > 1u) {
                        umd_sm2_set_err(err_out, G7_SM2_ERR_DCL, op_word);
                        return FALSE;
                    }
                    UINT bit = (rn == 0u) ? G7_SM2_PS_IN_COLOR0 : G7_SM2_PS_IN_COLOR1;
                    if ((info.input_mask & bit) != 0u ||
                        dcl_tok != UMD_PS_PARAM_BIT ||
                        !umd_ps_validate_dst_bits(dst_tok, (UINT)D3DSPDM_PARTIALPRECISION |
                                                           (UINT)D3DSPDM_MSAMPCENTROID)) {
                        umd_sm2_set_err(err_out, G7_SM2_ERR_DCL, op_word);
                        return FALSE;
                    }
                    info.input_mask |= bit;
                } else if (rt == (UINT)D3DSPR_TEXTURE) {
                    UINT bit = rn < UMD_SM2_MAX_PS_TEX ? G7_SM2_PS_IN_TEX0 << rn : 0u;
                    if (rn >= UMD_SM2_MAX_PS_TEX || (info.input_mask & bit) != 0u ||
                        dcl_tok != UMD_PS_PARAM_BIT ||
                        !umd_ps_validate_dst_bits(dst_tok, (UINT)D3DSPDM_PARTIALPRECISION |
                                                           (UINT)D3DSPDM_MSAMPCENTROID)) {
                        umd_sm2_set_err(err_out, G7_SM2_ERR_DCL, op_word);
                        return FALSE;
                    }
                    info.input_mask |= bit;
                    info.ps_t_wmask[rn] = (UINT8)((dst_tok & (UINT)D3DSP_WRITEMASK_ALL) >> 16u);
                } else if (rt == (UINT)D3DSPR_SAMPLER) {
                    UINT8 stype = (UINT8)G7_SM2_SAMPLER_NONE;
                    if (dcl_tok == (UMD_PS_PARAM_BIT | (UINT)D3DSTT_2D))
                        stype = (UINT8)G7_SM2_SAMPLER_2D;
                    else if (dcl_tok == (UMD_PS_PARAM_BIT | (UINT)D3DSTT_CUBE))
                        stype = (UINT8)G7_SM2_SAMPLER_CUBE;
                    else if (dcl_tok == (UMD_PS_PARAM_BIT | (UINT)D3DSTT_VOLUME))
                        stype = (UINT8)G7_SM2_SAMPLER_VOLUME;
                    if (rn >= UMD_SM2_MAX_PS_SAMPLERS ||
                        (info.ps_sampler_mask & (1u << rn)) != 0u ||
                        stype == (UINT8)G7_SM2_SAMPLER_NONE ||
                        !umd_ps_validate_dst_bits(dst_tok, (UINT)D3DSPDM_PARTIALPRECISION) ||
                        (dst_tok & (UINT)D3DSP_WRITEMASK_ALL) != (UINT)D3DSP_WRITEMASK_ALL) {
                        umd_sm2_set_err(err_out, G7_SM2_ERR_DCL, op_word);
                        return FALSE;
                    }
                    info.ps_sampler_mask |= (UINT8)(1u << rn);
                    info.ps_sampler_type[rn] = stype;
                } else {
                    umd_sm2_set_err(err_out, G7_SM2_ERR_DCL, op_word);
                    return FALSE;
                }
            } else {
                if ((dcl_tok & ~(UMD_PS_PARAM_BIT | (UINT)D3DSP_DCL_USAGE_MASK |
                                 (UINT)D3DSP_DCL_USAGEINDEX_MASK)) != 0u) {
                    umd_sm2_set_err(err_out, G7_SM2_ERR_DCL, op_word);
                    return FALSE;
                }
                UINT usage = (dcl_tok & (UINT)D3DSP_DCL_USAGE_MASK) >> D3DSP_DCL_USAGE_SHIFT;
                UINT usage_index =
                    (dcl_tok & (UINT)D3DSP_DCL_USAGEINDEX_MASK) >> D3DSP_DCL_USAGEINDEX_SHIFT;
                if (usage > (UINT)MAXD3DDECLUSAGE || usage == (UINT)D3DDECLUSAGE_POSITIONT ||
                    usage_index > (UINT)MAXD3DDECLUSAGEINDEX ||
                    !umd_ps_validate_dst_bits(dst_tok, (UINT)D3DSPDM_PARTIALPRECISION) ||
                    rt != (UINT)D3DSPR_INPUT || rn >= UMD_SM2_MAX_VS_INPUTS ||
                    (info.input_mask & (1u << rn)) != 0u) {
                    umd_sm2_set_err(err_out, G7_SM2_ERR_DCL, op_word);
                    return FALSE;
                }
                for (UINT prev = 0u; prev < UMD_SM2_MAX_VS_INPUTS; prev++) {
                    if (info.vs_dcls[prev].present &&
                        info.vs_dcls[prev].usage == (UCHAR)usage &&
                        info.vs_dcls[prev].usage_index == (UCHAR)usage_index) {
                        umd_sm2_set_err(err_out, G7_SM2_ERR_DCL, op_word);
                        return FALSE;
                    }
                }
                info.input_mask |= (1u << rn);
                info.vs_dcls[rn].usage = (UCHAR)usage;
                info.vs_dcls[rn].usage_index = (UCHAR)usage_index;
                info.vs_dcls[rn].write_mask = (UCHAR)((dst_tok & (UINT)D3DSP_WRITEMASK_ALL) >> 16u);
                info.vs_dcls[rn].present = TRUE;

                if (usage == (UINT)D3DDECLUSAGE_POSITION && usage_index == 0u) {
                    info.vs_pos0_reg = (UINT8)rn;
                    info.vs_semantic_mask |= G7_SM2_VS_SEM_POS0;
                } else if (usage == (UINT)D3DDECLUSAGE_COLOR && usage_index == 0u) {
                    info.vs_color0_reg = (UINT8)rn;
                    info.vs_semantic_mask |= G7_SM2_VS_SEM_COLOR0;
                } else if (usage == (UINT)D3DDECLUSAGE_TEXCOORD && usage_index == 0u) {
                    info.vs_tex0_reg = (UINT8)rn;
                    info.vs_semantic_mask |= G7_SM2_VS_SEM_TEX0;
                } else if (usage == (UINT)D3DDECLUSAGE_TEXCOORD && usage_index == 1u) {
                    info.vs_tex1_reg = (UINT8)rn;
                    info.vs_semantic_mask |= G7_SM2_VS_SEM_TEX1;
                }
            }
            continue;
        }

        if (opcode == (UINT)D3DSIO_DEF) {
            if (is_coissue || (!is_ps1x && in_body) || inst_len != 5u || ctrl != 0u) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DEF, op_word);
                return FALSE;
            }
            UINT dst_tok = code[idx];
            UINT limit = is_ps ? UMD_SM2_MAX_PS_CONSTS : UMD_SM2_MAX_VS_CONSTS;
            if (!umd_ps_validate_dst_bits(dst_tok, 0u) ||
                (dst_tok & (UINT)D3DSP_WRITEMASK_ALL) != (UINT)D3DSP_WRITEMASK_ALL ||
                umd_ps_reg_type(dst_tok) != (UINT)D3DSPR_CONST) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DEF, op_word);
                return FALSE;
            }
            UINT rn = umd_ps_reg_num(dst_tok);
            if (rn >= limit || umd_sm2_const_bit_get(info.def_const_bits, rn) ||
                info.def_count >= UMD_SM2_MAX_DEFS) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DEF, op_word);
                return FALSE;
            }
            FLOAT dv[4];
            for (UINT c = 0u; c < 4u; c++) {
                dv[c] = umd_ps_u2f(code[idx + 1u + c]);
                if (!umd_sm2_is_finite(dv[c]))
                    info.flags |= G7_SM2_FLAG_HAS_NONFINITE_DEF;
            }
            if (defs_out && (UINT)info.def_count < defs_cap) {
                defs_out[info.def_count].reg = rn;
                defs_out[info.def_count].val[0] = dv[0];
                defs_out[info.def_count].val[1] = dv[1];
                defs_out[info.def_count].val[2] = dv[2];
                defs_out[info.def_count].val[3] = dv[3];
            }
            umd_sm2_const_bit_set(info.def_const_bits, rn);
            info.def_count++;
            idx += 5u;
            continue;
        }

        if (opcode == (UINT)D3DSIO_DEFB) {
            if (is_vs11) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word);
                return FALSE;
            }
            if (is_ps || in_body || inst_len != 2u || ctrl != 0u) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DEF, op_word);
                return FALSE;
            }
            UINT dst_tok = code[idx];
            UINT wmask = (dst_tok & (UINT)D3DSP_WRITEMASK_ALL) >> 16u;
            if (!umd_ps_validate_dst_bits(dst_tok, 0u) ||
                (wmask != 0x0Fu && wmask != 0x01u) ||
                umd_ps_reg_type(dst_tok) != (UINT)D3DSPR_CONSTBOOL) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DEF, op_word);
                return FALSE;
            }
            UINT rn = umd_ps_reg_num(dst_tok);
            if (rn >= UMD_SM2_MAX_BOOLS || (info.def_bool_mask & (1u << rn)) != 0u) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DEF, op_word);
                return FALSE;
            }
            info.def_bool_mask |= (1u << rn);
            if (code[idx + 1u] != 0u)
                info.def_bool_values |= (1u << rn);
            info.flags |= G7_SM2_FLAG_HAS_DEFB;
            idx += 2u;
            continue;
        }

        in_body = TRUE;

        G7_SM2_INSN insn;
        umd_zero(&insn, sizeof(insn));

        if (!is_ps && !is_vs11 && (opcode == (UINT)D3DSIO_IF || opcode == (UINT)D3DSIO_ELSE ||
                       opcode == (UINT)D3DSIO_ENDIF)) {
            if (ctrl != 0u) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_INST_FLAGS, op_word);
                return FALSE;
            }
            if (opcode == (UINT)D3DSIO_IF) {
                if (in_if || inst_len != 1u || !umd_ps_validate_src_bits(code[idx]) ||
                    umd_ps_reg_type(code[idx]) != (UINT)D3DSPR_CONSTBOOL ||
                    umd_ps_reg_num(code[idx]) >= UMD_SM2_MAX_BOOLS ||
                    (code[idx] & (UINT)D3DSP_SRCMOD_MASK) != 0u) {
                    umd_sm2_set_err(err_out, G7_SM2_ERR_FLOW, op_word);
                    return FALSE;
                }
                UINT bn = umd_ps_reg_num(code[idx]);
                before_if = opos_wmask;
                in_if = TRUE;
                in_else = FALSE;
                info.bool_read_mask |= (1u << bn);
                info.flags |= G7_SM2_FLAG_HAS_FLOW;
                insn.op = (UINT8)G7_SM2_OP_IF;
                insn.src_count = 1u;
                insn.src[0].reg_type = (UINT8)G7_SM2_REG_CONSTBOOL;
                insn.src[0].reg_num = (UINT8)bn;
                insn.src[0].swizzle = (UINT8)((code[idx] & (UINT)D3DSP_SWIZZLE_MASK) >> D3DSP_SWIZZLE_SHIFT);
                insn.src[0].src_mod = (UINT8)G7_SM2_SRCMOD_NONE;
                idx += 1u;
            } else if (opcode == (UINT)D3DSIO_ELSE) {
                if (!in_if || in_else || inst_len != 0u) {
                    umd_sm2_set_err(err_out, G7_SM2_ERR_FLOW, op_word);
                    return FALSE;
                }
                then_mask = opos_wmask;
                opos_wmask = before_if;
                in_else = TRUE;
                insn.op = (UINT8)G7_SM2_OP_ELSE;
            } else {
                if (!in_if || inst_len != 0u) {
                    umd_sm2_set_err(err_out, G7_SM2_ERR_FLOW, op_word);
                    return FALSE;
                }
                opos_wmask &= in_else ? then_mask : before_if;
                in_if = FALSE;
                insn.op = (UINT8)G7_SM2_OP_ENDIF;
            }
            umd_sm2_emit_insn(prog_out, head_insns, &first_insn, &last_insn,
                              &body_insns, &insn);
            continue;
        }

        if (is_ps11_13 && opcode == (UINT)D3DSIO_TEX) {
            if (is_coissue || inst_len != 1u || ctrl != 0u) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word);
                return FALSE;
            }
            UINT dst_tok = code[idx++];
            if (!umd_sm2_validate_dst_bits(dst_tok, (UINT)D3DSPDM_PARTIALPRECISION, FALSE) ||
                umd_ps_reg_type(dst_tok) != (UINT)D3DSPR_TEXTURE) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
                return FALSE;
            }
            UINT rn = umd_ps_reg_num(dst_tok);
            if (rn >= UMD_SM2_MAX_PS_TEX || rn >= UMD_SM2_MAX_PS_SAMPLERS) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
                return FALSE;
            }
            UINT mapped = UMD_SM2_PS1X_TEX_BASE + rn;
            info.input_mask |= (G7_SM2_PS_IN_TEX0 << rn);
            info.ps_t_wmask[rn] = 0x0Fu;
            info.ps_sampler_mask |= (UINT8)(1u << rn);
            info.ps_sampled_mask |= (UINT8)(1u << rn);
            info.ps_sampler_type[rn] = (UINT8)G7_SM2_SAMPLER_2D;
            info.temp_write_mask |= (1u << mapped);
            info.flags |= G7_SM2_FLAG_HAS_TEXLD;

            insn.op = (UINT8)G7_SM2_OP_TEXLD;
            insn.ctrl = G7_SM2_TEXLD_NORMAL;
            insn.src_count = 2u;
            insn.flags = G7_SM2_INSN_HAS_DST;
            insn.dst.reg_type = (UINT8)G7_SM2_REG_TEMP;
            insn.dst.reg_num = (UINT8)mapped;
            insn.dst.write_mask = (UINT8)((dst_tok & (UINT)D3DSP_WRITEMASK_ALL) >> 16u);
            insn.dst.dst_mod = umd_sm2_decode_dstmod(dst_tok, FALSE);
            insn.src[0].reg_type = (UINT8)G7_SM2_REG_TEXTURE;
            insn.src[0].reg_num = (UINT8)rn;
            insn.src[0].swizzle = G7_SM2_SWZ_IDENTITY;
            insn.src[0].src_mod = (UINT8)G7_SM2_SRCMOD_NONE;
            insn.src[1].reg_type = (UINT8)G7_SM2_REG_SAMPLER;
            insn.src[1].reg_num = (UINT8)rn;
            insn.src[1].swizzle = G7_SM2_SWZ_IDENTITY;
            insn.src[1].src_mod = (UINT8)G7_SM2_SRCMOD_NONE;
            if (body_insns >= UMD_SM2_MAX_INSNS) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_TOO_MANY_INSNS, op_word);
                return FALSE;
            }
            umd_sm2_emit_insn(prog_out, head_insns, &first_insn, &last_insn,
                              &body_insns, &insn);
            continue;
        }

        if (is_ps11_13 && opcode == (UINT)D3DSIO_TEXCOORD) {
            if (is_coissue || inst_len != 1u || ctrl != 0u) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word);
                return FALSE;
            }
            UINT dst_tok = code[idx++];
            if (!umd_sm2_validate_dst_bits(dst_tok, (UINT)D3DSPDM_PARTIALPRECISION, FALSE) ||
                umd_ps_reg_type(dst_tok) != (UINT)D3DSPR_TEXTURE) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
                return FALSE;
            }
            UINT rn = umd_ps_reg_num(dst_tok);
            if (rn >= UMD_SM2_MAX_PS_TEX) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
                return FALSE;
            }
            UINT mapped = UMD_SM2_PS1X_TEX_BASE + rn;
            info.input_mask |= (G7_SM2_PS_IN_TEX0 << rn);
            info.ps_t_wmask[rn] = 0x0Fu;
            info.temp_write_mask |= (1u << mapped);
            info.flags |= G7_SM2_FLAG_HAS_SATURATE;

            insn.op = (UINT8)G7_SM2_OP_TEXCOORD;
            insn.src_count = 1u;
            insn.flags = G7_SM2_INSN_HAS_DST;
            insn.dst.reg_type = (UINT8)G7_SM2_REG_TEMP;
            insn.dst.reg_num = (UINT8)mapped;
            insn.dst.write_mask = (UINT8)((dst_tok & (UINT)D3DSP_WRITEMASK_ALL) >> 16u);
            insn.dst.dst_mod = umd_sm2_decode_dstmod(dst_tok, FALSE);
            insn.src[0].reg_type = (UINT8)G7_SM2_REG_TEXTURE;
            insn.src[0].reg_num = (UINT8)rn;
            insn.src[0].swizzle = G7_SM2_SWZ_IDENTITY;
            insn.src[0].src_mod = (UINT8)G7_SM2_SRCMOD_NONE;
            if (body_insns >= UMD_SM2_MAX_INSNS) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_TOO_MANY_INSNS, op_word);
                return FALSE;
            }
            umd_sm2_emit_insn(prog_out, head_insns, &first_insn, &last_insn,
                              &body_insns, &insn);
            continue;
        }

        if (is_ps11_13 && (opcode == (UINT)D3DSIO_TEXREG2AR ||
                           opcode == (UINT)D3DSIO_TEXREG2GB ||
                           opcode == (UINT)D3DSIO_TEXREG2RGB)) {
            if (is_coissue || inst_len != 2u || ctrl != 0u) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word);
                return FALSE;
            }
            UINT dst_tok = code[idx];
            UINT src_tok = code[idx + 1u];
            idx += 2u;
            if (!umd_sm2_validate_dst_bits(dst_tok, (UINT)D3DSPDM_PARTIALPRECISION, FALSE) ||
                umd_ps_reg_type(dst_tok) != (UINT)D3DSPR_TEXTURE) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
                return FALSE;
            }
            UINT d_rn = umd_ps_reg_num(dst_tok);
            if (d_rn >= UMD_SM2_MAX_PS_TEX || d_rn >= UMD_SM2_MAX_PS_SAMPLERS) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
                return FALSE;
            }
            UINT8 s_mod = 0u;
            if (!umd_sm2_validate_src_bits(src_tok, FALSE) ||
                !umd_sm2_decode_srcmod(src_tok & (UINT)D3DSP_SRCMOD_MASK, &s_mod) ||
                umd_ps_reg_type(src_tok) != (UINT)D3DSPR_TEXTURE) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_SRC, op_word);
                return FALSE;
            }
            UINT s_rn = umd_ps_reg_num(src_tok);
            if (s_rn >= UMD_SM2_MAX_PS_TEX) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_SRC, op_word);
                return FALSE;
            }
            UINT d_map = UMD_SM2_PS1X_TEX_BASE + d_rn;
            UINT s_map = UMD_SM2_PS1X_TEX_BASE + s_rn;
            UINT8 swz = (opcode == (UINT)D3DSIO_TEXREG2AR) ? 0x03u :
                        (opcode == (UINT)D3DSIO_TEXREG2GB) ? 0xA9u :
                                                             G7_SM2_SWZ_IDENTITY;
            info.ps_sampler_mask |= (UINT8)(1u << d_rn);
            info.ps_sampled_mask |= (UINT8)(1u << d_rn);
            info.ps_sampler_type[d_rn] = (UINT8)G7_SM2_SAMPLER_2D;
            info.temp_read_mask |= (1u << s_map);
            info.temp_write_mask |= (1u << d_map);
            info.flags |= G7_SM2_FLAG_HAS_TEXLD;

            insn.op = (UINT8)G7_SM2_OP_TEXLD;
            insn.ctrl = G7_SM2_TEXLD_NORMAL;
            insn.src_count = 2u;
            insn.flags = G7_SM2_INSN_HAS_DST;
            insn.dst.reg_type = (UINT8)G7_SM2_REG_TEMP;
            insn.dst.reg_num = (UINT8)d_map;
            insn.dst.write_mask = (UINT8)((dst_tok & (UINT)D3DSP_WRITEMASK_ALL) >> 16u);
            insn.dst.dst_mod = umd_sm2_decode_dstmod(dst_tok, FALSE);
            insn.src[0].reg_type = (UINT8)G7_SM2_REG_TEMP;
            insn.src[0].reg_num = (UINT8)s_map;
            insn.src[0].swizzle = swz;
            insn.src[0].src_mod = s_mod;
            insn.src[1].reg_type = (UINT8)G7_SM2_REG_SAMPLER;
            insn.src[1].reg_num = (UINT8)d_rn;
            insn.src[1].swizzle = G7_SM2_SWZ_IDENTITY;
            insn.src[1].src_mod = (UINT8)G7_SM2_SRCMOD_NONE;
            if (body_insns >= UMD_SM2_MAX_INSNS) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_TOO_MANY_INSNS, op_word);
                return FALSE;
            }
            umd_sm2_emit_insn(prog_out, head_insns, &first_insn, &last_insn,
                              &body_insns, &insn);
            continue;
        }

        if (is_ps11_13 && (opcode == (UINT)D3DSIO_TEXDP3 || opcode == (UINT)D3DSIO_TEXDP3TEX)) {
            if (is_coissue || inst_len != 2u || ctrl != 0u) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word);
                return FALSE;
            }
            UINT dst_tok = code[idx];
            UINT src_tok = code[idx + 1u];
            idx += 2u;
            if (!umd_sm2_validate_dst_bits(dst_tok, (UINT)D3DSPDM_PARTIALPRECISION, FALSE) ||
                umd_ps_reg_type(dst_tok) != (UINT)D3DSPR_TEXTURE) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
                return FALSE;
            }
            UINT d_rn = umd_ps_reg_num(dst_tok);
            if (d_rn >= UMD_SM2_MAX_PS_TEX || d_rn >= UMD_SM2_MAX_PS_SAMPLERS) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
                return FALSE;
            }
            UINT8 s_mod = 0u;
            if (!umd_sm2_validate_src_bits(src_tok, FALSE) ||
                !umd_sm2_decode_srcmod(src_tok & (UINT)D3DSP_SRCMOD_MASK, &s_mod) ||
                umd_ps_reg_type(src_tok) != (UINT)D3DSPR_TEXTURE) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_SRC, op_word);
                return FALSE;
            }
            UINT s_rn = umd_ps_reg_num(src_tok);
            if (s_rn >= UMD_SM2_MAX_PS_TEX) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_SRC, op_word);
                return FALSE;
            }
            UINT d_map = UMD_SM2_PS1X_TEX_BASE + d_rn;
            UINT s_map = UMD_SM2_PS1X_TEX_BASE + s_rn;
            info.input_mask |= (G7_SM2_PS_IN_TEX0 << d_rn);
            info.ps_t_wmask[d_rn] = 0x0Fu;
            info.temp_read_mask |= (1u << s_map);
            info.temp_write_mask |= (1u << d_map);

            if (opcode == (UINT)D3DSIO_TEXDP3) {
                info.flags |= G7_SM2_FLAG_HAS_SATURATE;
                insn.op = (UINT8)G7_SM2_OP_DP3;
                insn.src_count = 2u;
                insn.flags = G7_SM2_INSN_HAS_DST;
                insn.dst.reg_type = (UINT8)G7_SM2_REG_TEMP;
                insn.dst.reg_num = (UINT8)d_map;
                insn.dst.write_mask = (UINT8)((dst_tok & (UINT)D3DSP_WRITEMASK_ALL) >> 16u);
                insn.dst.dst_mod = (UINT8)(umd_sm2_decode_dstmod(dst_tok, FALSE) | G7_SM2_DSTMOD_SAT);
                insn.src[0].reg_type = (UINT8)G7_SM2_REG_TEXTURE;
                insn.src[0].reg_num = (UINT8)d_rn;
                insn.src[0].swizzle = G7_SM2_SWZ_IDENTITY;
                insn.src[0].src_mod = (UINT8)G7_SM2_SRCMOD_NONE;
                insn.src[1].reg_type = (UINT8)G7_SM2_REG_TEMP;
                insn.src[1].reg_num = (UINT8)s_map;
                insn.src[1].swizzle = (UINT8)((src_tok & (UINT)D3DSP_SWIZZLE_MASK) >> D3DSP_SWIZZLE_SHIFT);
                insn.src[1].src_mod = s_mod;
                if (body_insns >= UMD_SM2_MAX_INSNS) {
                    umd_sm2_set_err(err_out, G7_SM2_ERR_TOO_MANY_INSNS, op_word);
                    return FALSE;
                }
                umd_sm2_emit_insn(prog_out, head_insns, &first_insn, &last_insn,
                                  &body_insns, &insn);
            } else {
                if (body_insns + 2u > UMD_SM2_MAX_INSNS) {
                    umd_sm2_set_err(err_out, G7_SM2_ERR_TOO_MANY_INSNS, op_word);
                    return FALSE;
                }
                info.temp_read_mask |= (1u << d_map);
                info.ps_sampler_mask |= (UINT8)(1u << d_rn);
                info.ps_sampled_mask |= (UINT8)(1u << d_rn);
                info.ps_sampler_type[d_rn] = (UINT8)G7_SM2_SAMPLER_2D;
                info.flags |= G7_SM2_FLAG_HAS_TEXLD;

                insn.op = (UINT8)G7_SM2_OP_DP3;
                insn.src_count = 2u;
                insn.flags = G7_SM2_INSN_HAS_DST;
                insn.dst.reg_type = (UINT8)G7_SM2_REG_TEMP;
                insn.dst.reg_num = (UINT8)d_map;
                insn.dst.write_mask = 0x01u;
                insn.dst.dst_mod = 0u;
                insn.src[0].reg_type = (UINT8)G7_SM2_REG_TEXTURE;
                insn.src[0].reg_num = (UINT8)d_rn;
                insn.src[0].swizzle = G7_SM2_SWZ_IDENTITY;
                insn.src[0].src_mod = (UINT8)G7_SM2_SRCMOD_NONE;
                insn.src[1].reg_type = (UINT8)G7_SM2_REG_TEMP;
                insn.src[1].reg_num = (UINT8)s_map;
                insn.src[1].swizzle = (UINT8)((src_tok & (UINT)D3DSP_SWIZZLE_MASK) >> D3DSP_SWIZZLE_SHIFT);
                insn.src[1].src_mod = s_mod;
                umd_sm2_emit_insn(prog_out, head_insns, &first_insn, &last_insn,
                                  &body_insns, &insn);

                G7_SM2_INSN tex_in;
                umd_zero(&tex_in, sizeof(tex_in));
                tex_in.op = (UINT8)G7_SM2_OP_TEXLD;
                tex_in.ctrl = G7_SM2_TEXLD_NORMAL;
                tex_in.src_count = 2u;
                tex_in.flags = G7_SM2_INSN_HAS_DST;
                tex_in.dst.reg_type = (UINT8)G7_SM2_REG_TEMP;
                tex_in.dst.reg_num = (UINT8)d_map;
                tex_in.dst.write_mask = (UINT8)((dst_tok & (UINT)D3DSP_WRITEMASK_ALL) >> 16u);
                tex_in.dst.dst_mod = umd_sm2_decode_dstmod(dst_tok, FALSE);
                tex_in.src[0].reg_type = (UINT8)G7_SM2_REG_TEMP;
                tex_in.src[0].reg_num = (UINT8)d_map;
                tex_in.src[0].swizzle = G7_SM2_SWZ_IDENTITY;
                tex_in.src[0].src_mod = (UINT8)G7_SM2_SRCMOD_NONE;
                tex_in.src[1].reg_type = (UINT8)G7_SM2_REG_SAMPLER;
                tex_in.src[1].reg_num = (UINT8)d_rn;
                tex_in.src[1].swizzle = G7_SM2_SWZ_IDENTITY;
                tex_in.src[1].src_mod = (UINT8)G7_SM2_SRCMOD_NONE;
                umd_sm2_emit_insn(prog_out, head_insns, &first_insn, &last_insn,
                                  &body_insns, &tex_in);
            }
            continue;
        }

        if (is_ps14 && opcode == (UINT)D3DSIO_TEX) {
            if (is_coissue || inst_len != 2u || ctrl != 0u) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word);
                return FALSE;
            }
            UINT dst_tok = code[idx];
            UINT src0_tok = code[idx + 1u];
            idx += 2u;

            if (!umd_sm2_validate_dst_bits(dst_tok, (UINT)D3DSPDM_PARTIALPRECISION, FALSE) ||
                umd_ps_reg_type(dst_tok) != (UINT)D3DSPR_TEMP) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
                return FALSE;
            }
            UINT d_rn = umd_ps_reg_num(dst_tok);
            if (d_rn >= UMD_SM2_MAX_TEMPS || d_rn >= UMD_SM2_MAX_PS_SAMPLERS) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
                return FALSE;
            }

            UINT8 s0_mod = 0u;
            if (!umd_sm2_validate_src_bits(src0_tok, TRUE) ||
                !umd_sm2_decode_srcmod_ex(src0_tok & (UINT)D3DSP_SRCMOD_MASK, TRUE, &s0_mod)) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_SRC, op_word);
                return FALSE;
            }
            UINT s0_rt = umd_ps_reg_type(src0_tok);
            UINT s0_rn = umd_ps_reg_num(src0_tok);
            if (s0_rt == (UINT)D3DSPR_TEXTURE) {
                if (s0_rn >= UMD_SM2_MAX_PS_TEX) {
                    umd_sm2_set_err(err_out, G7_SM2_ERR_SRC, op_word);
                    return FALSE;
                }
                info.input_mask |= (G7_SM2_PS_IN_TEX0 << s0_rn);
                info.ps_t_wmask[s0_rn] = 0x0Fu;
                insn.src[0].reg_type = (UINT8)G7_SM2_REG_TEXTURE;
            } else if (s0_rt == (UINT)D3DSPR_TEMP) {
                if (s0_rn >= UMD_SM2_MAX_TEMPS) {
                    umd_sm2_set_err(err_out, G7_SM2_ERR_SRC, op_word);
                    return FALSE;
                }
                info.temp_read_mask |= (1u << s0_rn);
                insn.src[0].reg_type = (UINT8)G7_SM2_REG_TEMP;
            } else {
                umd_sm2_set_err(err_out, G7_SM2_ERR_SRC, op_word);
                return FALSE;
            }
            insn.src[0].reg_num = (UINT8)s0_rn;
            insn.src[0].swizzle = (UINT8)((src0_tok & (UINT)D3DSP_SWIZZLE_MASK) >> D3DSP_SWIZZLE_SHIFT);
            insn.src[0].src_mod = s0_mod;

            info.ps_sampler_mask |= (UINT8)(1u << d_rn);
            info.ps_sampled_mask |= (UINT8)(1u << d_rn);
            info.ps_sampler_type[d_rn] = (UINT8)G7_SM2_SAMPLER_2D;
            info.temp_write_mask |= (1u << d_rn);
            info.flags |= G7_SM2_FLAG_HAS_TEXLD;
            if (s0_mod == (UINT8)G7_SM2_SRCMOD_DZ || s0_mod == (UINT8)G7_SM2_SRCMOD_DW)
                info.flags |= G7_SM2_FLAG_HAS_TEXLDP;

            insn.op = (UINT8)G7_SM2_OP_TEXLD;
            insn.ctrl = G7_SM2_TEXLD_NORMAL;
            insn.src_count = 2u;
            insn.flags = G7_SM2_INSN_HAS_DST;
            insn.dst.reg_type = (UINT8)G7_SM2_REG_TEMP;
            insn.dst.reg_num = (UINT8)d_rn;
            insn.dst.write_mask = (UINT8)((dst_tok & (UINT)D3DSP_WRITEMASK_ALL) >> 16u);
            insn.dst.dst_mod = umd_sm2_decode_dstmod(dst_tok, FALSE);
            insn.src[1].reg_type = (UINT8)G7_SM2_REG_SAMPLER;
            insn.src[1].reg_num = (UINT8)d_rn;
            insn.src[1].swizzle = G7_SM2_SWZ_IDENTITY;
            insn.src[1].src_mod = (UINT8)G7_SM2_SRCMOD_NONE;
            if (body_insns >= UMD_SM2_MAX_INSNS) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_TOO_MANY_INSNS, op_word);
                return FALSE;
            }
            umd_sm2_emit_insn(prog_out, head_insns, &first_insn, &last_insn,
                              &body_insns, &insn);
            continue;
        }

        if (is_ps14 && opcode == (UINT)D3DSIO_TEXCOORD) {
            if (is_coissue || inst_len != 2u || ctrl != 0u) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word);
                return FALSE;
            }
            UINT dst_tok = code[idx];
            UINT src0_tok = code[idx + 1u];
            idx += 2u;

            if (!umd_sm2_validate_dst_bits(dst_tok, (UINT)D3DSPDM_SATURATE |
                                                    (UINT)D3DSPDM_PARTIALPRECISION, FALSE) ||
                umd_ps_reg_type(dst_tok) != (UINT)D3DSPR_TEMP) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
                return FALSE;
            }
            UINT d_rn = umd_ps_reg_num(dst_tok);
            if (d_rn >= UMD_SM2_MAX_TEMPS) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
                return FALSE;
            }
            UINT8 s0_mod = 0u;
            if (!umd_sm2_validate_src_bits(src0_tok, TRUE) ||
                !umd_sm2_decode_srcmod_ex(src0_tok & (UINT)D3DSP_SRCMOD_MASK, TRUE, &s0_mod) ||
                umd_ps_reg_type(src0_tok) != (UINT)D3DSPR_TEXTURE) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_SRC, op_word);
                return FALSE;
            }
            UINT s0_rn = umd_ps_reg_num(src0_tok);
            if (s0_rn >= UMD_SM2_MAX_PS_TEX) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_SRC, op_word);
                return FALSE;
            }
            info.input_mask |= (G7_SM2_PS_IN_TEX0 << s0_rn);
            info.ps_t_wmask[s0_rn] = 0x0Fu;
            info.temp_write_mask |= (1u << d_rn);
            UINT8 dmod = umd_sm2_decode_dstmod(dst_tok, FALSE);
            if ((dmod & G7_SM2_DSTMOD_SAT) != 0u)
                info.flags |= G7_SM2_FLAG_HAS_SATURATE;

            insn.op = (UINT8)G7_SM2_OP_MOV;
            insn.src_count = 1u;
            insn.flags = G7_SM2_INSN_HAS_DST;
            insn.dst.reg_type = (UINT8)G7_SM2_REG_TEMP;
            insn.dst.reg_num = (UINT8)d_rn;
            insn.dst.write_mask = (UINT8)((dst_tok & (UINT)D3DSP_WRITEMASK_ALL) >> 16u);
            insn.dst.dst_mod = dmod;
            insn.src[0].reg_type = (UINT8)G7_SM2_REG_TEXTURE;
            insn.src[0].reg_num = (UINT8)s0_rn;
            insn.src[0].swizzle = (UINT8)((src0_tok & (UINT)D3DSP_SWIZZLE_MASK) >> D3DSP_SWIZZLE_SHIFT);
            insn.src[0].src_mod = s0_mod;
            if (body_insns >= UMD_SM2_MAX_INSNS) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_TOO_MANY_INSNS, op_word);
                return FALSE;
            }
            umd_sm2_emit_insn(prog_out, head_insns, &first_insn, &last_insn,
                              &body_insns, &insn);
            continue;
        }

        if (is_ps14 && opcode == (UINT)D3DSIO_TEXDEPTH) {
            if (is_coissue || inst_len != 1u || ctrl != 0u) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word);
                return FALSE;
            }
            UINT dst_tok = code[idx++];
            if (!umd_sm2_validate_dst_bits(dst_tok, (UINT)D3DSPDM_PARTIALPRECISION, FALSE) ||
                umd_ps_reg_type(dst_tok) != (UINT)D3DSPR_TEMP) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
                return FALSE;
            }
            UINT rn = umd_ps_reg_num(dst_tok);
            if (rn >= UMD_SM2_MAX_TEMPS) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
                return FALSE;
            }
            info.temp_read_mask |= (1u << rn);
            info.output_mask |= G7_SM2_PS_OUT_DEPTH;
            info.flags |= G7_SM2_FLAG_HAS_ODEPTH;

            insn.op = (UINT8)G7_SM2_OP_TEXDEPTH;
            insn.src_count = 1u;
            insn.flags = G7_SM2_INSN_HAS_DST;
            insn.dst.reg_type = (UINT8)G7_SM2_REG_DEPTHOUT;
            insn.dst.reg_num = 0u;
            insn.dst.write_mask = 0x01u;
            insn.dst.dst_mod = (UINT8)G7_SM2_DSTMOD_SAT;
            insn.src[0].reg_type = (UINT8)G7_SM2_REG_TEMP;
            insn.src[0].reg_num = (UINT8)rn;
            insn.src[0].swizzle = G7_SM2_SWZ_IDENTITY;
            insn.src[0].src_mod = (UINT8)G7_SM2_SRCMOD_NONE;
            if (body_insns >= UMD_SM2_MAX_INSNS) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_TOO_MANY_INSNS, op_word);
                return FALSE;
            }
            umd_sm2_emit_insn(prog_out, head_insns, &first_insn, &last_insn,
                              &body_insns, &insn);
            continue;
        }

        if (is_ps && !is_ps1x && opcode == (UINT)D3DSIO_TEX) {
            if (inst_len != 3u) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word);
                return FALSE;
            }
            UINT8 tctrl = G7_SM2_TEXLD_NORMAL;
            if (ctrl == (UINT)D3DSI_TEXLD_PROJECT) {
                tctrl = G7_SM2_TEXLD_PROJECT;
                info.flags |= G7_SM2_FLAG_HAS_TEXLDP;
            } else if (ctrl == (UINT)D3DSI_TEXLD_BIAS) {
                tctrl = G7_SM2_TEXLD_BIAS;
                info.flags |= G7_SM2_FLAG_HAS_TEXLDB;
            } else if (ctrl != 0u) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_INST_FLAGS, op_word);
                return FALSE;
            }

            UINT dst_tok = code[idx];
            UINT src0_tok = code[idx + 1u];
            UINT src1_tok = code[idx + 2u];
            idx += 3u;

            if (!umd_sm2_decode_alu_dst(TRUE, FALSE, FALSE, dst_tok, (UINT8)G7_SM2_OP_TEXLD,
                                        FALSE, FALSE, &info, NULL, &insn.dst)) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
                return FALSE;
            }
            if (!umd_ps_validate_src_bits(src0_tok)) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_SRC, op_word);
                return FALSE;
            }
            UINT8 s0_mod = 0u;
            if (!umd_sm2_decode_srcmod(src0_tok & (UINT)D3DSP_SRCMOD_MASK, &s0_mod)) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_SRC, op_word);
                return FALSE;
            }
            UINT s0_rt = umd_ps_reg_type(src0_tok);
            UINT s0_rn = umd_ps_reg_num(src0_tok);
            if (s0_rt == (UINT)D3DSPR_TEXTURE) {
                UINT bit = s0_rn < UMD_SM2_MAX_PS_TEX ? G7_SM2_PS_IN_TEX0 << s0_rn : 0u;
                if (s0_rn >= UMD_SM2_MAX_PS_TEX || (info.input_mask & bit) == 0u) {
                    umd_sm2_set_err(err_out, G7_SM2_ERR_SRC, op_word);
                    return FALSE;
                }
                insn.src[0].reg_type = (UINT8)G7_SM2_REG_TEXTURE;
            } else if (s0_rt == (UINT)D3DSPR_TEMP) {
                if (s0_rn >= UMD_SM2_MAX_TEMPS) {
                    umd_sm2_set_err(err_out, G7_SM2_ERR_SRC, op_word);
                    return FALSE;
                }
                info.temp_read_mask |= (1u << s0_rn);
                insn.src[0].reg_type = (UINT8)G7_SM2_REG_TEMP;
            } else {
                umd_sm2_set_err(err_out, G7_SM2_ERR_SRC, op_word);
                return FALSE;
            }
            insn.src[0].reg_num = (UINT8)s0_rn;
            insn.src[0].swizzle = (UINT8)((src0_tok & (UINT)D3DSP_SWIZZLE_MASK) >> D3DSP_SWIZZLE_SHIFT);
            insn.src[0].src_mod = s0_mod;

            if ((src1_tok & UMD_PS_PARAM_BIT) == 0u ||
                (src1_tok & (UINT)D3DSHADER_ADDRESSMODE_MASK) != 0u ||
                (src1_tok & UMD_PS_PARAM_RSVD_MASK) != 0u ||
                (src1_tok & (UINT)D3DSP_SRCMOD_MASK) != (UINT)D3DSPSM_NONE ||
                umd_ps_reg_type(src1_tok) != (UINT)D3DSPR_SAMPLER) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_SRC, op_word);
                return FALSE;
            }
            UINT s1_rn = umd_ps_reg_num(src1_tok);
            if (s1_rn >= UMD_SM2_MAX_PS_SAMPLERS ||
                (info.ps_sampler_mask & (1u << s1_rn)) == 0u) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_SRC, op_word);
                return FALSE;
            }
            insn.src[1].reg_type = (UINT8)G7_SM2_REG_SAMPLER;
            insn.src[1].reg_num = (UINT8)s1_rn;
            insn.src[1].swizzle = (UINT8)((src1_tok & (UINT)D3DSP_SWIZZLE_MASK) >> D3DSP_SWIZZLE_SHIFT);
            insn.src[1].src_mod = (UINT8)G7_SM2_SRCMOD_NONE;

            info.flags |= G7_SM2_FLAG_HAS_TEXLD;
            info.ps_sampled_mask |= (UINT8)(1u << s1_rn);
            insn.op = (UINT8)G7_SM2_OP_TEXLD;
            insn.ctrl = tctrl;
            insn.src_count = 2u;
            insn.flags = G7_SM2_INSN_HAS_DST;
            umd_sm2_emit_insn(prog_out, head_insns, &first_insn, &last_insn,
                              &body_insns, &insn);
            continue;
        }

        if (ctrl != 0u) {
            umd_sm2_set_err(err_out, G7_SM2_ERR_INST_FLAGS, op_word);
            return FALSE;
        }

        if (is_ps && opcode == (UINT)D3DSIO_TEXKILL) {
            if (is_coissue || inst_len != 1u) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word);
                return FALSE;
            }
            UINT dst_tok = code[idx++];
            if (!umd_sm2_validate_dst_bits(dst_tok, (UINT)D3DSPDM_PARTIALPRECISION, FALSE)) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
                return FALSE;
            }
            UINT rt = umd_ps_reg_type(dst_tok);
            UINT rn = umd_ps_reg_num(dst_tok);
            if (rt == (UINT)D3DSPR_TEXTURE) {
                UINT bit = rn < UMD_SM2_MAX_PS_TEX ? G7_SM2_PS_IN_TEX0 << rn : 0u;
                if (rn >= UMD_SM2_MAX_PS_TEX) {
                    umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
                    return FALSE;
                }
                if (is_ps1x) {
                    info.input_mask |= bit;
                    info.ps_t_wmask[rn] = 0x0Fu;
                } else if ((info.input_mask & bit) == 0u) {
                    umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
                    return FALSE;
                }
                insn.src[0].reg_type = (UINT8)G7_SM2_REG_TEXTURE;
            } else if (!is_ps11_13 && rt == (UINT)D3DSPR_TEMP) {
                if (rn >= UMD_SM2_MAX_TEMPS) {
                    umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
                    return FALSE;
                }
                info.temp_read_mask |= (1u << rn);
                insn.src[0].reg_type = (UINT8)G7_SM2_REG_TEMP;
            } else {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
                return FALSE;
            }
            insn.op = (UINT8)G7_SM2_OP_TEXKILL;
            insn.src_count = 1u;
            insn.src[0].reg_num = (UINT8)rn;
            insn.src[0].swizzle = G7_SM2_SWZ_IDENTITY;
            insn.src[0].src_mod = (UINT8)G7_SM2_SRCMOD_NONE;
            info.flags |= G7_SM2_FLAG_HAS_TEXKILL;
            if (body_insns >= UMD_SM2_MAX_INSNS) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_TOO_MANY_INSNS, op_word);
                return FALSE;
            }
            umd_sm2_emit_insn(prog_out, head_insns, &first_insn, &last_insn,
                              &body_insns, &insn);
            continue;
        }

        /* Map D3D9 ALU opcode to canonical IR op and arity. */
        UINT8 ir_op = (UINT8)G7_SM2_OP_NOP;
        UINT src_cnt = 0u;
        BOOLEAN is_matrix = FALSE;
        BOOLEAN allow_odepth = TRUE;
        BOOLEAN restrict_xy = FALSE;
        BOOLEAN nonlinear = FALSE;

        switch (opcode) {
        /* Unary */
        case (UINT)D3DSIO_MOV:  ir_op = (UINT8)G7_SM2_OP_MOV;  src_cnt = 1u; break;
        case (UINT)D3DSIO_MOVA:
            if (is_ps || is_vs11) { umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word); return FALSE; }
            ir_op = (UINT8)G7_SM2_OP_MOVA; src_cnt = 1u; allow_odepth = FALSE;
            break;
        case (UINT)D3DSIO_RCP:  ir_op = (UINT8)G7_SM2_OP_RCP;  src_cnt = 1u; nonlinear = TRUE; break;
        case (UINT)D3DSIO_RSQ:  ir_op = (UINT8)G7_SM2_OP_RSQ;  src_cnt = 1u; nonlinear = TRUE; break;
        case (UINT)D3DSIO_EXP:  ir_op = (UINT8)G7_SM2_OP_EXP;  src_cnt = 1u; nonlinear = TRUE; break;
        case (UINT)D3DSIO_LOG:  ir_op = (UINT8)G7_SM2_OP_LOG;  src_cnt = 1u; nonlinear = TRUE; break;
        case (UINT)D3DSIO_FRC:  ir_op = (UINT8)G7_SM2_OP_FRC;  src_cnt = 1u; nonlinear = TRUE; break;
        case (UINT)D3DSIO_ABS:  ir_op = (UINT8)G7_SM2_OP_ABS;  src_cnt = 1u; nonlinear = TRUE; break;
        case (UINT)D3DSIO_NRM:  ir_op = (UINT8)G7_SM2_OP_NRM;  src_cnt = 1u; nonlinear = TRUE; break;
        case (UINT)D3DSIO_EXPP:
            if (is_ps) { umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word); return FALSE; }
            ir_op = (UINT8)G7_SM2_OP_EXPP; src_cnt = 1u; nonlinear = TRUE;
            break;
        case (UINT)D3DSIO_LOGP:
            if (is_ps) { umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word); return FALSE; }
            ir_op = (UINT8)G7_SM2_OP_LOGP; src_cnt = 1u; nonlinear = TRUE;
            break;
        case (UINT)D3DSIO_LIT:
            if (is_ps) { umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word); return FALSE; }
            ir_op = (UINT8)G7_SM2_OP_LIT; src_cnt = 1u; nonlinear = TRUE;
            break;

        /* Binary */
        case (UINT)D3DSIO_ADD: ir_op = (UINT8)G7_SM2_OP_ADD; src_cnt = 2u; break;
        case (UINT)D3DSIO_SUB: ir_op = (UINT8)G7_SM2_OP_SUB; src_cnt = 2u; break;
        case (UINT)D3DSIO_MUL: ir_op = (UINT8)G7_SM2_OP_MUL; src_cnt = 2u; break;
        case (UINT)D3DSIO_DP3: ir_op = (UINT8)G7_SM2_OP_DP3; src_cnt = 2u; break;
        case (UINT)D3DSIO_DP4: ir_op = (UINT8)G7_SM2_OP_DP4; src_cnt = 2u; break;
        case (UINT)D3DSIO_CRS: ir_op = (UINT8)G7_SM2_OP_CRS; src_cnt = 2u; break;
        case (UINT)D3DSIO_MIN: ir_op = (UINT8)G7_SM2_OP_MIN; src_cnt = 2u; nonlinear = TRUE; break;
        case (UINT)D3DSIO_MAX: ir_op = (UINT8)G7_SM2_OP_MAX; src_cnt = 2u; nonlinear = TRUE; break;
        case (UINT)D3DSIO_POW: ir_op = (UINT8)G7_SM2_OP_POW; src_cnt = 2u; nonlinear = TRUE; break;
        case (UINT)D3DSIO_SLT:
            if (is_ps) { umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word); return FALSE; }
            ir_op = (UINT8)G7_SM2_OP_SLT; src_cnt = 2u; nonlinear = TRUE;
            break;
        case (UINT)D3DSIO_SGE:
            if (is_ps) { umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word); return FALSE; }
            ir_op = (UINT8)G7_SM2_OP_SGE; src_cnt = 2u; nonlinear = TRUE;
            break;
        case (UINT)D3DSIO_DST:
            if (is_ps) { umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word); return FALSE; }
            ir_op = (UINT8)G7_SM2_OP_DST; src_cnt = 2u;
            break;

        /* Matrix macros */
        case (UINT)D3DSIO_M4x4: ir_op = (UINT8)G7_SM2_OP_M4x4; src_cnt = 2u; is_matrix = TRUE; allow_odepth = FALSE; break;
        case (UINT)D3DSIO_M4x3: ir_op = (UINT8)G7_SM2_OP_M4x3; src_cnt = 2u; is_matrix = TRUE; allow_odepth = FALSE; break;
        case (UINT)D3DSIO_M3x4: ir_op = (UINT8)G7_SM2_OP_M3x4; src_cnt = 2u; is_matrix = TRUE; allow_odepth = FALSE; break;
        case (UINT)D3DSIO_M3x3: ir_op = (UINT8)G7_SM2_OP_M3x3; src_cnt = 2u; is_matrix = TRUE; allow_odepth = FALSE; break;
        case (UINT)D3DSIO_M3x2: ir_op = (UINT8)G7_SM2_OP_M3x2; src_cnt = 2u; is_matrix = TRUE; allow_odepth = FALSE; break;

        /* Ternary */
        case (UINT)D3DSIO_MAD: ir_op = (UINT8)G7_SM2_OP_MAD; src_cnt = 3u; break;
        case (UINT)D3DSIO_LRP: ir_op = (UINT8)G7_SM2_OP_LRP; src_cnt = 3u; break;
        case (UINT)D3DSIO_CMP:
            if (!is_ps) { umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word); return FALSE; }
            ir_op = (UINT8)G7_SM2_OP_CMP; src_cnt = 3u; nonlinear = TRUE;
            break;
        case (UINT)D3DSIO_CND:
            if (!is_ps1x) { umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word); return FALSE; }
            ir_op = (UINT8)G7_SM2_OP_CND; src_cnt = 3u; nonlinear = TRUE;
            break;
        case (UINT)D3DSIO_DP2ADD:
            if (!is_ps || is_ps1x) { umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word); return FALSE; }
            ir_op = (UINT8)G7_SM2_OP_DP2ADD; src_cnt = 3u;
            break;
        case (UINT)D3DSIO_SGN:
            if (is_ps) { umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word); return FALSE; }
            ir_op = (UINT8)G7_SM2_OP_SGN; src_cnt = 3u; nonlinear = TRUE;
            break;
        case (UINT)D3DSIO_SINCOS:
            if (is_ps1x) { umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word); return FALSE; }
            ir_op = (UINT8)G7_SM2_OP_SINCOS; src_cnt = 3u; allow_odepth = FALSE; restrict_xy = TRUE; nonlinear = TRUE;
            break;

        default:
            umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word);
            return FALSE;
        }

        if (is_ps1x) {
            if (ir_op != (UINT8)G7_SM2_OP_MOV && ir_op != (UINT8)G7_SM2_OP_ADD &&
                ir_op != (UINT8)G7_SM2_OP_SUB && ir_op != (UINT8)G7_SM2_OP_MUL &&
                ir_op != (UINT8)G7_SM2_OP_MAD && ir_op != (UINT8)G7_SM2_OP_DP3 &&
                ir_op != (UINT8)G7_SM2_OP_DP4 && ir_op != (UINT8)G7_SM2_OP_LRP &&
                ir_op != (UINT8)G7_SM2_OP_CMP && ir_op != (UINT8)G7_SM2_OP_CND) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word);
                return FALSE;
            }
        }

        if (is_vs11 && ir_op == (UINT8)G7_SM2_OP_MOV && inst_len >= 1u &&
            umd_ps_reg_type(code[idx]) == (UINT)D3DSPR_ADDR)
            ir_op = (UINT8)G7_SM2_OP_MOVA;

        if (inst_len < src_cnt + 1u || ((is_ps || is_vs11) && inst_len != src_cnt + 1u)) {
            umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word);
            return FALSE;
        }
        if (restrict_xy && (code[idx] & ((UINT)D3DSP_WRITEMASK_2 | (UINT)D3DSP_WRITEMASK_3)) != 0u) {
            umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
            return FALSE;
        }
        if (!umd_sm2_decode_alu_dst(is_ps, is_ps1x, is_ps14, code[idx], ir_op, TRUE, allow_odepth,
                                    &info, &opos_wmask, &insn.dst)) {
            umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
            return FALSE;
        }
        if (ir_op == (UINT8)G7_SM2_OP_MOVA && insn.dst.reg_type != (UINT8)G7_SM2_REG_ADDR) {
            umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
            return FALSE;
        }
        UINT cur = idx + 1u;
        UINT end = idx + inst_len;
        for (UINT s = 0u; s < src_cnt; s++) {
            if (cur >= end) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word);
                return FALSE;
            }
            UINT src_tok = code[cur++];
            BOOLEAN ok;
            if (is_matrix && s == 1u)
                ok = umd_sm2_decode_matrix_src(is_ps, is_vs11, src_tok, code, &cur, end,
                                               umd_sm2_op_matrix_rows(ir_op),
                                               &info, &insn.src[s]);
            else
                ok = umd_sm2_decode_alu_src(is_ps, is_vs11, is_ps1x, is_ps14,
                                            src_tok, code, &cur, end, &info, &insn.src[s]);
            if (!ok) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_SRC, op_word);
                return FALSE;
            }
        }
        if (cur != end) {
            umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word);
            return FALSE;
        }

        if (nonlinear)
            info.flags |= G7_SM2_FLAG_HAS_NONLINEAR_OP;
        if (is_matrix)
            info.flags |= G7_SM2_FLAG_HAS_MATRIX_OP;

        insn.op = ir_op;
        insn.src_count = (UINT8)src_cnt;
        insn.flags = G7_SM2_INSN_HAS_DST;
        if (body_insns >= UMD_SM2_MAX_INSNS) {
            umd_sm2_set_err(err_out, G7_SM2_ERR_TOO_MANY_INSNS, op_word);
            return FALSE;
        }
        umd_sm2_emit_insn(prog_out, head_insns, &first_insn, &last_insn,
                          &body_insns, &insn);
        idx += inst_len;
    }

    umd_sm2_set_err(err_out, G7_SM2_ERR_TRAILING, words);
    return FALSE;
}

static inline BOOLEAN umd_sm2_compile(const UINT *code, UINT words,
                                      G7_SM2_STAGE expected_stage,
                                      G7_SM2_PROGRAM *prog_out,
                                      G7_SM2_INFO *info_out,
                                      G7_SM2_ERROR *err_out) {
    return umd_sm2_compile_ex(code, words, expected_stage, prog_out, info_out,
                              NULL, 0u, err_out);
}

/* ---- Translated-IR Execution (VS & PS) ---- */

static inline BOOLEAN umd_sm2_lookup_def(const G7_VS_DEF *defs, UINT def_count,
                                         UINT reg, const FLOAT **out_ptr) {
    for (UINT d = 0u; d < def_count; d++) {
        if (defs[d].reg == reg) {
            *out_ptr = defs[d].val;
            return TRUE;
        }
    }
    return FALSE;
}

static inline BOOLEAN umd_sm2_ir_read_vs_src_ex(const G7_SM2_PROGRAM *prog,
                                                const FLOAT r[UMD_SM2_MAX_TEMPS][4],
                                                const INT a0[4],
                                                const FLOAT v_in[UMD_SM2_MAX_VS_INPUTS][4],
                                                const FLOAT constants[UMD_SM2_MAX_VS_CONSTS][4],
                                                G7_SM2_SRC src,
                                                INT reg_offset,
                                                FLOAT out[4]) {
    static const FLOAT zero4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    const FLOAT *base = zero4;

    switch (src.reg_type) {
    case G7_SM2_REG_TEMP: {
        INT rn = (INT)src.reg_num + reg_offset;
        if (rn < 0 || rn >= (INT)UMD_SM2_MAX_TEMPS)
            return FALSE;
        base = r[rn];
        break;
    }
    case G7_SM2_REG_INPUT:
        if (src.reg_num >= UMD_SM2_MAX_VS_INPUTS)
            return FALSE;
        base = v_in ? v_in[src.reg_num] : zero4;
        break;
    case G7_SM2_REG_CONST: {
        INT eff = (INT)src.reg_num + reg_offset;
        if (src.rel_addr != 0u) {
            if (src.rel_addr > 4u)
                return FALSE;
            eff += a0[src.rel_addr - 1u];
            if (eff < 0 || eff >= (INT)UMD_SM2_MAX_VS_CONSTS) {
                base = zero4;
                break;
            }
        } else if (eff < 0 || eff >= (INT)UMD_SM2_MAX_VS_CONSTS) {
            return FALSE;
        }
        UINT rn = (UINT)eff;
        if (umd_sm2_const_bit_get(prog->info.def_const_bits, rn)) {
            if (!umd_sm2_lookup_def(prog->defs, prog->info.def_count, rn, &base))
                return FALSE;
        } else {
            base = constants ? constants[rn] : zero4;
        }
        break;
    }
    default:
        return FALSE;
    }

    for (UINT c = 0u; c < 4u; c++) {
        FLOAT raw = base[G7_SM2_SWZ_LANE(src.swizzle, c)];
        if (!umd_sm2_apply_srcmod_scalar(src.src_mod, raw, &out[c], NULL))
            return FALSE;
    }
    return TRUE;
}

static inline BOOLEAN umd_sm2_ir_read_vs_src(const G7_SM2_PROGRAM *prog,
                                             const FLOAT r[UMD_SM2_MAX_TEMPS][4],
                                             const INT a0[4],
                                             const FLOAT v_in[UMD_SM2_MAX_VS_INPUTS][4],
                                             const FLOAT constants[UMD_SM2_MAX_VS_CONSTS][4],
                                             G7_SM2_SRC src,
                                             FLOAT out[4]) {
    return umd_sm2_ir_read_vs_src_ex(prog, r, a0, v_in, constants, src, 0, out);
}

static inline BOOLEAN umd_sm2_ir_write_vs_dst(FLOAT r[UMD_SM2_MAX_TEMPS][4],
                                              G7_VS_OUT *out,
                                              G7_SM2_DST dst,
                                              const FLOAT val[4]) {
    BOOLEAN sat = ((dst.dst_mod & G7_SM2_DSTMOD_SAT) != 0u) ? TRUE : FALSE;
    FLOAT *ptr = NULL;

    switch (dst.reg_type) {
    case G7_SM2_REG_TEMP:
        if (dst.reg_num >= UMD_SM2_MAX_TEMPS)
            return FALSE;
        ptr = r[dst.reg_num];
        break;
    case G7_SM2_REG_RASTOUT:
        if (dst.reg_num == 0u) {
            ptr = out->pos;
        } else if (dst.reg_num == 1u) {
            out->fog = sat ? umd_ps_sat(val[0]) : val[0];
            return TRUE;
        } else {
            return FALSE;
        }
        break;
    case G7_SM2_REG_ATTROUT:
        if (dst.reg_num == 0u)
            ptr = out->color;
        else if (dst.reg_num == 1u)
            ptr = out->color1;
        else
            return FALSE;
        break;
    case G7_SM2_REG_TEXCRDOUT:
        if (dst.reg_num >= UMD_SM2_MAX_PS_TEX)
            return FALSE;
        ptr = out->tex[dst.reg_num];
        break;
    default:
        return FALSE;
    }

    for (UINT c = 0u; c < 4u; c++) {
        if ((dst.write_mask & (1u << c)) != 0u)
            ptr[c] = sat ? umd_ps_sat(val[c]) : val[c];
    }
    return TRUE;
}

static BOOLEAN umd_sm2_exec_vs_impl(
    const G7_SM2_PROGRAM *prog,
    const FLOAT constants[UMD_SM2_MAX_VS_CONSTS][4],
    const BOOL booleans[UMD_SM2_MAX_BOOLS],
    const FLOAT v_in[UMD_SM2_MAX_VS_INPUTS][4],
    G7_VS_OUT *out) {
    if (!prog || !out || prog->info.stage != (UINT8)G7_SM2_STAGE_VS ||
        prog->insn_count > UMD_SM2_MAX_INSNS)
        return FALSE;

    FLOAT r[UMD_SM2_MAX_TEMPS][4];
    INT a0[4] = { 0, 0, 0, 0 };
    umd_zero(r, sizeof(r));

    out->pos[0] = 0.0f; out->pos[1] = 0.0f; out->pos[2] = 0.0f; out->pos[3] = 1.0f;
    out->color[0] = 1.0f; out->color[1] = 1.0f; out->color[2] = 1.0f; out->color[3] = 1.0f;
    out->color1[0] = 0.0f; out->color1[1] = 0.0f; out->color1[2] = 0.0f; out->color1[3] = 1.0f;
    umd_zero(out->tex, sizeof(out->tex));
    for (UINT i = 0; i < UMD_SM2_MAX_PS_TEX; ++i)
        out->tex[i][3] = 1.0f;
    out->fog = 1.0f;

    BOOLEAN active = TRUE;

    for (UINT i = 0u; i < prog->insn_count; i++) {
        const G7_SM2_INSN *in = &prog->insns[i];
        if (in->op == G7_SM2_OP_IF) {
            UINT bn = in->src[0].reg_num;
            if (bn >= UMD_SM2_MAX_BOOLS)
                return FALSE;
            if ((prog->info.def_bool_mask & (1u << bn)) != 0u)
                active = ((prog->info.def_bool_values & (1u << bn)) != 0u) ? TRUE : FALSE;
            else
                active = (booleans && booleans[bn] != FALSE) ? TRUE : FALSE;
            continue;
        }
        if (in->op == G7_SM2_OP_ELSE) { active = !active; continue; }
        if (in->op == G7_SM2_OP_ENDIF) { active = TRUE; continue; }
        if (!active || in->op == G7_SM2_OP_NOP)
            continue;

        FLOAT s0[4], s1[4], s2[4], res[4];

        switch (in->op) {
        case G7_SM2_OP_MOVA:
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0))
                return FALSE;
            if (in->dst.reg_type != (UINT8)G7_SM2_REG_ADDR || in->dst.reg_num != 0u)
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) {
                if ((in->dst.write_mask & (1u << c)) != 0u)
                    a0[c] = umd_sm2_round_to_int(s0[c]);
            }
            continue;

        case G7_SM2_OP_MOV:
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = s0[c];
            break;

        case G7_SM2_OP_ADD:
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[1], s1))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = s0[c] + s1[c];
            break;

        case G7_SM2_OP_SUB:
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[1], s1))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = s0[c] - s1[c];
            break;

        case G7_SM2_OP_MUL:
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[1], s1))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = s0[c] * s1[c];
            break;

        case G7_SM2_OP_MAD:
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[1], s1) ||
                !umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[2], s2))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = s0[c] * s1[c] + s2[c];
            break;

        case G7_SM2_OP_DP3: {
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[1], s1))
                return FALSE;
            FLOAT d = s0[0] * s1[0] + s0[1] * s1[1] + s0[2] * s1[2];
            res[0] = res[1] = res[2] = res[3] = d;
            break;
        }

        case G7_SM2_OP_DP4: {
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[1], s1))
                return FALSE;
            FLOAT d = s0[0] * s1[0] + s0[1] * s1[1] + s0[2] * s1[2] + s0[3] * s1[3];
            res[0] = res[1] = res[2] = res[3] = d;
            break;
        }

        case G7_SM2_OP_MIN:
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[1], s1))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = (s0[c] < s1[c]) ? s0[c] : s1[c];
            break;

        case G7_SM2_OP_MAX:
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[1], s1))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = (s0[c] >= s1[c]) ? s0[c] : s1[c];
            break;

        case G7_SM2_OP_SLT:
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[1], s1))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = (s0[c] < s1[c]) ? 1.0f : 0.0f;
            break;

        case G7_SM2_OP_SGE:
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[1], s1))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = (s0[c] >= s1[c]) ? 1.0f : 0.0f;
            break;

        case G7_SM2_OP_LRP:
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[1], s1) ||
                !umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[2], s2))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = s0[c] * (s1[c] - s2[c]) + s2[c];
            break;

        case G7_SM2_OP_SGN:
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++)
                res[c] = (s0[c] < 0.0f) ? -1.0f : ((s0[c] > 0.0f) ? 1.0f : 0.0f);
            break;

        case G7_SM2_OP_FRC:
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = umd_ps_frc(s0[c]);
            break;

        case G7_SM2_OP_ABS:
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = umd_ps_abs(s0[c]);
            break;

        case G7_SM2_OP_RCP:
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0))
                return FALSE;
            if (G7_SM2_SWZ_IS_REP(in->src[0].swizzle)) {
                FLOAT v = umd_ps_rcp(s0[0]);
                res[0] = res[1] = res[2] = res[3] = v;
            } else {
                for (UINT c = 0u; c < 4u; c++) res[c] = umd_ps_rcp(s0[c]);
            }
            break;

        case G7_SM2_OP_RSQ:
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0))
                return FALSE;
            if (G7_SM2_SWZ_IS_REP(in->src[0].swizzle)) {
                FLOAT v = umd_ps_rsq(s0[0]);
                res[0] = res[1] = res[2] = res[3] = v;
            } else {
                for (UINT c = 0u; c < 4u; c++) res[c] = umd_ps_rsq(s0[c]);
            }
            break;

        case G7_SM2_OP_EXP:
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0))
                return FALSE;
            if (G7_SM2_SWZ_IS_REP(in->src[0].swizzle)) {
                FLOAT v = umd_ps_exp2(s0[0]);
                res[0] = res[1] = res[2] = res[3] = v;
            } else {
                for (UINT c = 0u; c < 4u; c++) res[c] = umd_ps_exp2(s0[c]);
            }
            break;

        case G7_SM2_OP_EXPP: {
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0))
                return FALSE;
            FLOAT x = s0[0];
            FLOAT fl = (umd_ps_is_nan(x) || x >= 8388608.0f || x <= -8388608.0f)
                           ? x : (FLOAT)umd_sm2_floor_to_int(x);
            res[0] = umd_ps_exp2(fl);
            res[1] = umd_ps_frc(x);
            res[2] = umd_ps_exp2(x);
            res[3] = 1.0f;
            break;
        }

        case G7_SM2_OP_LOG:
        case G7_SM2_OP_LOGP:
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0))
                return FALSE;
            if (G7_SM2_SWZ_IS_REP(in->src[0].swizzle)) {
                FLOAT v = umd_ps_log2(s0[0]);
                res[0] = res[1] = res[2] = res[3] = v;
            } else {
                for (UINT c = 0u; c < 4u; c++) res[c] = umd_ps_log2(s0[c]);
            }
            break;

        case G7_SM2_OP_POW:
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[1], s1))
                return FALSE;
            if (G7_SM2_SWZ_IS_REP(in->src[0].swizzle) && G7_SM2_SWZ_IS_REP(in->src[1].swizzle)) {
                FLOAT v = umd_ps_pow(s0[0], s1[0]);
                res[0] = res[1] = res[2] = res[3] = v;
            } else {
                for (UINT c = 0u; c < 4u; c++) res[c] = umd_ps_pow(s0[c], s1[c]);
            }
            break;

        case G7_SM2_OP_NRM: {
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0))
                return FALSE;
            FLOAT len_sq = s0[0] * s0[0] + s0[1] * s0[1] + s0[2] * s0[2];
            FLOAT inv_len = umd_ps_rsq(len_sq);
            res[0] = s0[0] * inv_len;
            res[1] = s0[1] * inv_len;
            res[2] = s0[2] * inv_len;
            res[3] = s0[3] * inv_len;
            break;
        }

        case G7_SM2_OP_CRS:
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[1], s1))
                return FALSE;
            res[0] = s0[1] * s1[2] - s0[2] * s1[1];
            res[1] = s0[2] * s1[0] - s0[0] * s1[2];
            res[2] = s0[0] * s1[1] - s0[1] * s1[0];
            res[3] = 0.0f;
            break;

        case G7_SM2_OP_DST:
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[1], s1))
                return FALSE;
            res[0] = 1.0f;
            res[1] = s0[1] * s1[1];
            res[2] = s0[2];
            res[3] = s1[3];
            break;

        case G7_SM2_OP_LIT: {
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0))
                return FALSE;
            FLOAT power = s0[3];
            if (power < -127.9961f) power = -127.9961f;
            if (power >  127.9961f) power =  127.9961f;
            res[0] = 1.0f;
            res[1] = (s0[0] > 0.0f) ? s0[0] : 0.0f;
            res[2] = (s0[0] > 0.0f && s0[1] > 0.0f) ? umd_ps_pow(s0[1], power) : 0.0f;
            res[3] = 1.0f;
            break;
        }

        case G7_SM2_OP_SINCOS: {
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0))
                return FALSE;
            FLOAT cv = 0.0f, sv = 0.0f;
            umd_ps_sincos(s0[0], &cv, &sv);
            res[0] = cv;
            res[1] = sv;
            res[2] = 0.0f;
            res[3] = 0.0f;
            break;
        }

        case G7_SM2_OP_M4x4:
        case G7_SM2_OP_M4x3:
        case G7_SM2_OP_M3x4:
        case G7_SM2_OP_M3x3:
        case G7_SM2_OP_M3x2: {
            if (!umd_sm2_ir_read_vs_src(prog, r, a0, v_in, constants, in->src[0], s0))
                return FALSE;
            UINT rows = umd_sm2_op_matrix_rows(in->op);
            UINT dot_len = umd_sm2_op_matrix_dot_len(in->op);
            G7_SM2_SRC msrc = in->src[1];
            UINT limit = (msrc.reg_type == G7_SM2_REG_CONST) ? UMD_SM2_MAX_VS_CONSTS :
                         (msrc.reg_type == G7_SM2_REG_TEMP)  ? UMD_SM2_MAX_TEMPS : 0u;
            if (msrc.rel_addr == 0u &&
                ((UINT)msrc.reg_num > limit || rows > limit - (UINT)msrc.reg_num))
                return FALSE;
            res[0] = res[1] = res[2] = res[3] = 0.0f;
            for (UINT row = 0u; row < rows; row++) {
                if (!umd_sm2_ir_read_vs_src_ex(prog, r, a0, v_in, constants, msrc, (INT)row, s1))
                    return FALSE;
                FLOAT d = s0[0] * s1[0] + s0[1] * s1[1] + s0[2] * s1[2];
                if (dot_len == 4u)
                    d += s0[3] * s1[3];
                res[row] = d;
            }
            break;
        }

        default:
            return FALSE;
        }

        if (!umd_sm2_ir_write_vs_dst(r, out, in->dst, res))
            return FALSE;
    }

    return TRUE;
}

static inline BOOLEAN umd_sm2_exec_vs(const G7_SM2_PROGRAM *prog,
                                      const FLOAT constants[UMD_SM2_MAX_VS_CONSTS][4],
                                      const BOOL booleans[UMD_SM2_MAX_BOOLS],
                                      const FLOAT v_in[UMD_SM2_MAX_VS_INPUTS][4],
                                      G7_VS_OUT *out) {
    return umd_sm2_exec_vs_impl(prog, constants, booleans, v_in, out);
}

static inline BOOLEAN umd_sm2_ir_read_ps_src(const G7_SM2_PROGRAM *prog,
                                             const FLOAT r[UMD_SM2_MAX_TEMPS][4],
                                             const FLOAT r_dx[UMD_SM2_MAX_TEMPS][4],
                                             const FLOAT r_dy[UMD_SM2_MAX_TEMPS][4],
                                             const FLOAT constants[UMD_SM2_MAX_PS_CONSTS][4],
                                             const FLOAT v0_in[4],
                                             const FLOAT v1_in[4],
                                             const FLOAT t0_in[UMD_SM2_TEX_COMPONENTS],
                                             const FLOAT t0_dx[UMD_SM2_TEX_COMPONENTS],
                                             const FLOAT t0_dy[UMD_SM2_TEX_COMPONENTS],
                                             BOOLEAN need_deriv,
                                             G7_SM2_SRC src,
                                             FLOAT dst_v[4],
                                             FLOAT dst_dx[4],
                                             FLOAT dst_dy[4]) {
    static const FLOAT zero4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    const FLOAT *base = zero4;
    const FLOAT *base_dx = zero4;
    const FLOAT *base_dy = zero4;

    switch (src.reg_type) {
    case G7_SM2_REG_TEMP:
        if (src.reg_num >= UMD_SM2_MAX_TEMPS)
            return FALSE;
        base = r[src.reg_num];
        if (need_deriv) {
            base_dx = r_dx[src.reg_num];
            base_dy = r_dy[src.reg_num];
        }
        break;
    case G7_SM2_REG_CONST: {
        UINT rn = src.reg_num;
        if (rn >= UMD_SM2_MAX_PS_CONSTS)
            return FALSE;
        if (umd_sm2_const_bit_get(prog->info.def_const_bits, rn)) {
            if (!umd_sm2_lookup_def(prog->defs, prog->info.def_count, rn, &base))
                return FALSE;
        } else {
            base = constants ? constants[rn] : zero4;
        }
        break;
    }
    case G7_SM2_REG_INPUT:
        if (src.reg_num == 0u)
            base = v0_in;
        else if (src.reg_num == 1u)
            base = v1_in;
        else
            return FALSE;
        break;
    case G7_SM2_REG_TEXTURE:
        if (src.reg_num >= UMD_SM2_MAX_PS_TEX)
            return FALSE;
        base = t0_in + 4u * (UINT)src.reg_num;
        if (need_deriv) {
            base_dx = t0_dx + 4u * (UINT)src.reg_num;
            base_dy = t0_dy + 4u * (UINT)src.reg_num;
        }
        break;
    default:
        return FALSE;
    }

    if (src.src_mod == (UINT8)G7_SM2_SRCMOD_DZ || src.src_mod == (UINT8)G7_SM2_SRCMOD_DW) {
        FLOAT raw[4], rdx[4], rdy[4];
        for (UINT c = 0u; c < 4u; c++) {
            UINT lane = G7_SM2_SWZ_LANE(src.swizzle, c);
            raw[c] = base[lane];
            if (need_deriv) {
                rdx[c] = base_dx[lane];
                rdy[c] = base_dy[lane];
            }
        }
        if (src.src_mod == (UINT8)G7_SM2_SRCMOD_DZ) {
            FLOAT d = raw[2];
            if (umd_ps_is_zero(d) || !umd_sm2_is_finite(d)) {
                dst_v[0] = 0.0f; dst_v[1] = 0.0f; dst_v[2] = 1.0f; dst_v[3] = raw[3];
                if (need_deriv) {
                    dst_dx[0] = 0.0f; dst_dx[1] = 0.0f; dst_dx[2] = 0.0f; dst_dx[3] = rdx[3];
                    dst_dy[0] = 0.0f; dst_dy[1] = 0.0f; dst_dy[2] = 0.0f; dst_dy[3] = rdy[3];
                }
            } else {
                double inv_d = 1.0 / (double)d;
                double x0 = (double)raw[0] * inv_d;
                double y0 = (double)raw[1] * inv_d;
                dst_v[0] = (FLOAT)x0; dst_v[1] = (FLOAT)y0; dst_v[2] = 1.0f; dst_v[3] = raw[3];
                if (need_deriv) {
                    dst_dx[0] = umd_ps_clean_d((FLOAT)(((double)rdx[0] - x0 * (double)rdx[2]) * inv_d));
                    dst_dx[1] = umd_ps_clean_d((FLOAT)(((double)rdx[1] - y0 * (double)rdx[2]) * inv_d));
                    dst_dx[2] = 0.0f;
                    dst_dx[3] = rdx[3];
                    dst_dy[0] = umd_ps_clean_d((FLOAT)(((double)rdy[0] - x0 * (double)rdy[2]) * inv_d));
                    dst_dy[1] = umd_ps_clean_d((FLOAT)(((double)rdy[1] - y0 * (double)rdy[2]) * inv_d));
                    dst_dy[2] = 0.0f;
                    dst_dy[3] = rdy[3];
                }
            }
        } else {
            FLOAT d = raw[3];
            if (umd_ps_is_zero(d) || !umd_sm2_is_finite(d)) {
                dst_v[0] = 0.0f; dst_v[1] = 0.0f; dst_v[2] = 0.0f; dst_v[3] = 1.0f;
                if (need_deriv) {
                    dst_dx[0] = dst_dx[1] = dst_dx[2] = dst_dx[3] = 0.0f;
                    dst_dy[0] = dst_dy[1] = dst_dy[2] = dst_dy[3] = 0.0f;
                }
            } else {
                double inv_d = 1.0 / (double)d;
                double x0 = (double)raw[0] * inv_d;
                double y0 = (double)raw[1] * inv_d;
                double z0 = (double)raw[2] * inv_d;
                dst_v[0] = (FLOAT)x0; dst_v[1] = (FLOAT)y0; dst_v[2] = (FLOAT)z0; dst_v[3] = 1.0f;
                if (need_deriv) {
                    dst_dx[0] = umd_ps_clean_d((FLOAT)(((double)rdx[0] - x0 * (double)rdx[3]) * inv_d));
                    dst_dx[1] = umd_ps_clean_d((FLOAT)(((double)rdx[1] - y0 * (double)rdx[3]) * inv_d));
                    dst_dx[2] = umd_ps_clean_d((FLOAT)(((double)rdx[2] - z0 * (double)rdx[3]) * inv_d));
                    dst_dx[3] = 0.0f;
                    dst_dy[0] = umd_ps_clean_d((FLOAT)(((double)rdy[0] - x0 * (double)rdy[3]) * inv_d));
                    dst_dy[1] = umd_ps_clean_d((FLOAT)(((double)rdy[1] - y0 * (double)rdy[3]) * inv_d));
                    dst_dy[2] = umd_ps_clean_d((FLOAT)(((double)rdy[2] - z0 * (double)rdy[3]) * inv_d));
                    dst_dy[3] = 0.0f;
                }
            }
        }
        return TRUE;
    }

    for (UINT c = 0u; c < 4u; c++) {
        UINT lane = G7_SM2_SWZ_LANE(src.swizzle, c);
        FLOAT raw = base[lane];
        FLOAT k = 1.0f;
        if (!umd_sm2_apply_srcmod_scalar(src.src_mod, raw, &dst_v[c], need_deriv ? &k : NULL))
            return FALSE;
        if (need_deriv) {
            dst_dx[c] = base_dx[lane] * k;
            dst_dy[c] = base_dy[lane] * k;
        }
    }
    return TRUE;
}

static inline BOOLEAN umd_sm2_ir_write_ps_dst(FLOAT r[UMD_SM2_MAX_TEMPS][4],
                                              FLOAT r_dx[UMD_SM2_MAX_TEMPS][4],
                                              FLOAT r_dy[UMD_SM2_MAX_TEMPS][4],
                                              G7_PS_OUT *ps_out,
                                              BOOLEAN need_deriv,
                                              G7_SM2_DST dst,
                                              const FLOAT val[4],
                                              const FLOAT dval_x[4],
                                              const FLOAT dval_y[4]) {
    FLOAT *ptr = NULL;
    FLOAT *ptr_dx = NULL;
    FLOAT *ptr_dy = NULL;
    BOOLEAN sat = ((dst.dst_mod & G7_SM2_DSTMOD_SAT) != 0u) ? TRUE : FALSE;
    UINT8 shift = (UINT8)((dst.dst_mod & G7_SM2_DSTMOD_SHIFT_MASK) >> G7_SM2_DSTMOD_SHIFT_SHIFT);
    FLOAT scale = (shift != 0u) ? umd_sm2_dst_shift_scale(shift) : 1.0f;

    if (dst.reg_type == G7_SM2_REG_TEMP) {
        if (dst.reg_num >= UMD_SM2_MAX_TEMPS)
            return FALSE;
        ptr = r[dst.reg_num];
        if (need_deriv) {
            ptr_dx = r_dx[dst.reg_num];
            ptr_dy = r_dy[dst.reg_num];
        }
    } else if (dst.reg_type == G7_SM2_REG_COLOROUT) {
        if (dst.reg_num != 0u)
            return FALSE;
        ptr = ps_out->oc0;
        ps_out->oc0_written = TRUE;
    } else if (dst.reg_type == G7_SM2_REG_DEPTHOUT) {
        if (dst.reg_num != 0u)
            return FALSE;
        FLOAT v = (shift != 0u) ? (val[0] * scale) : val[0];
        ps_out->odepth = sat ? umd_ps_sat(v) : v;
        ps_out->odepth_written = TRUE;
        return TRUE;
    } else {
        return FALSE;
    }

    for (UINT c = 0u; c < 4u; c++) {
        if ((dst.write_mask & (1u << c)) == 0u)
            continue;
        FLOAT v = (shift != 0u) ? (val[c] * scale) : val[c];
        ptr[c] = sat ? umd_ps_sat(v) : v;
        if (ptr_dx) {
            if (!dval_x || !dval_y || (sat && (!(v > 0.0f) || v >= 1.0f))) {
                ptr_dx[c] = 0.0f;
                ptr_dy[c] = 0.0f;
            } else {
                ptr_dx[c] = umd_ps_clean_d((shift != 0u) ? (dval_x[c] * scale) : dval_x[c]);
                ptr_dy[c] = umd_ps_clean_d((shift != 0u) ? (dval_y[c] * scale) : dval_y[c]);
            }
        }
    }
    return TRUE;
}

static BOOLEAN umd_sm2_exec_ps_impl(
    const G7_SM2_PROGRAM *prog,
    const FLOAT constants[UMD_SM2_MAX_PS_CONSTS][4],
    const FLOAT color[4],
    const FLOAT color1[4],
    const FLOAT texcoord[UMD_SM2_TEX_COMPONENTS],
    const FLOAT texcoord_dx[UMD_SM2_TEX_COMPONENTS],
    const FLOAT texcoord_dy[UMD_SM2_TEX_COMPONENTS],
    void *ctx,
    G7_SM2_SAMPLE_FN sample,
    FLOAT out[4],
    FLOAT *out_depth,
    BOOLEAN *out_depth_written,
    BOOLEAN *discard) {
    if (discard)
        *discard = FALSE;
    if (out_depth_written)
        *out_depth_written = FALSE;
    if (!prog || !out || prog->info.stage != (UINT8)G7_SM2_STAGE_PS ||
        prog->insn_count > UMD_SM2_MAX_INSNS)
        return FALSE;

    BOOLEAN need_deriv = (texcoord_dx && texcoord_dy) ? TRUE : FALSE;

    FLOAT r[UMD_SM2_MAX_TEMPS][4];
    FLOAT r_dx[UMD_SM2_MAX_TEMPS][4];
    FLOAT r_dy[UMD_SM2_MAX_TEMPS][4];
    G7_PS_OUT ps_out;
    umd_zero(&ps_out, sizeof(ps_out));
    umd_zero(r, sizeof(r));

    FLOAT v0_in[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    FLOAT v1_in[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    FLOAT t0_in[UMD_SM2_TEX_COMPONENTS];
    FLOAT t0_dx_in[UMD_SM2_TEX_COMPONENTS];
    FLOAT t0_dy_in[UMD_SM2_TEX_COMPONENTS];

    if (need_deriv) {
        umd_zero(r_dx, sizeof(r_dx));
        umd_zero(r_dy, sizeof(r_dy));
        for (UINT i = 0u; i < UMD_SM2_TEX_COMPONENTS; i++) {
            t0_dx_in[i] = umd_ps_clean_d(texcoord_dx[i]);
            t0_dy_in[i] = umd_ps_clean_d(texcoord_dy[i]);
        }
    }
    if (color) {
        for (UINT i = 0u; i < 4u; i++) v0_in[i] = color[i];
    }
    if (color1) {
        for (UINT i = 0u; i < 4u; i++) v1_in[i] = color1[i];
    }
    if (texcoord) {
        for (UINT i = 0u; i < UMD_SM2_TEX_COMPONENTS; i++) t0_in[i] = texcoord[i];
    } else {
        umd_zero(t0_in, sizeof(t0_in));
        for (UINT i = 0u; i < UMD_SM2_MAX_PS_TEX; ++i)
            t0_in[4u * i + 3u] = 1.0f;
    }

    for (UINT i = 0u; i < prog->insn_count; i++) {
        const G7_SM2_INSN *in = &prog->insns[i];
        if (in->op == G7_SM2_OP_NOP)
            continue;

        if (in->op == G7_SM2_OP_TEXLD) {
            FLOAT coord[4], dcoord_x[4], dcoord_y[4];
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], coord, dcoord_x, dcoord_y))
                return FALSE;
            if (in->src[1].reg_type != G7_SM2_REG_SAMPLER ||
                in->src[1].reg_num >= UMD_SM2_MAX_PS_SAMPLERS)
                return FALSE;

            FLOAT u = coord[0], v = coord[1], w = coord[2];
            FLOAT du_dx = need_deriv ? dcoord_x[0] : 0.0f;
            FLOAT dv_dx = need_deriv ? dcoord_x[1] : 0.0f;
            FLOAT dw_dx = need_deriv ? dcoord_x[2] : 0.0f;
            FLOAT du_dy = need_deriv ? dcoord_y[0] : 0.0f;
            FLOAT dv_dy = need_deriv ? dcoord_y[1] : 0.0f;
            FLOAT dw_dy = need_deriv ? dcoord_y[2] : 0.0f;
            FLOAT lod_bias = (in->ctrl == G7_SM2_TEXLD_BIAS) ? coord[3] : 0.0f;

            if (in->ctrl == G7_SM2_TEXLD_PROJECT) {
                if (umd_ps_is_zero(coord[3]) || !umd_sm2_is_finite(coord[3])) {
                    u = 0.0f; v = 0.0f; w = 0.0f;
                    du_dx = dv_dx = dw_dx = 0.0f;
                    du_dy = dv_dy = dw_dy = 0.0f;
                } else {
                    double inv_q = 1.0 / (double)coord[3];
                    double ud = (double)u * inv_q;
                    double vd = (double)v * inv_q;
                    double wd = (double)w * inv_q;
                    u = (FLOAT)ud;
                    v = (FLOAT)vd;
                    w = (FLOAT)wd;
                    if (need_deriv) {
                        du_dx = umd_ps_clean_d((FLOAT)(((double)dcoord_x[0] - ud * (double)dcoord_x[3]) * inv_q));
                        dv_dx = umd_ps_clean_d((FLOAT)(((double)dcoord_x[1] - vd * (double)dcoord_x[3]) * inv_q));
                        dw_dx = umd_ps_clean_d((FLOAT)(((double)dcoord_x[2] - wd * (double)dcoord_x[3]) * inv_q));
                        du_dy = umd_ps_clean_d((FLOAT)(((double)dcoord_y[0] - ud * (double)dcoord_y[3]) * inv_q));
                        dv_dy = umd_ps_clean_d((FLOAT)(((double)dcoord_y[1] - vd * (double)dcoord_y[3]) * inv_q));
                        dw_dy = umd_ps_clean_d((FLOAT)(((double)dcoord_y[2] - wd * (double)dcoord_y[3]) * inv_q));
                    }
                }
            }

            UINT8 stype = prog->info.ps_sampler_type[in->src[1].reg_num];
            if (stype == (UINT8)G7_SM2_SAMPLER_NONE)
                stype = (UINT8)G7_SM2_SAMPLER_2D;

            G7_SM2_TEX_REQ req;
            req.sampler = in->src[1].reg_num;
            req.sampler_type = stype;
            req.u = u;
            req.v = v;
            req.w = w;
            req.du_dx = du_dx;
            req.dv_dx = dv_dx;
            req.dw_dx = dw_dx;
            req.du_dy = du_dy;
            req.dv_dy = dv_dy;
            req.dw_dy = dw_dy;
            req.lod_bias = lod_bias;

            FLOAT tex[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
            if (sample)
                sample(ctx, &req, tex);

            FLOAT res[4];
            for (UINT c = 0u; c < 4u; c++)
                res[c] = tex[G7_SM2_SWZ_LANE(in->src[1].swizzle, c)];

            if (!umd_sm2_ir_write_ps_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                         in->dst, res, NULL, NULL))
                return FALSE;
            continue;
        }

        if (in->op == G7_SM2_OP_TEXKILL) {
            const FLOAT *kv = NULL;
            if (in->src[0].reg_type == G7_SM2_REG_TEMP && in->src[0].reg_num < UMD_SM2_MAX_TEMPS)
                kv = r[in->src[0].reg_num];
            else if (in->src[0].reg_type == G7_SM2_REG_TEXTURE && in->src[0].reg_num < UMD_SM2_MAX_PS_TEX)
                kv = t0_in + 4u * (UINT)in->src[0].reg_num;
            else
                return FALSE;
            if (kv[0] < 0.0f || kv[1] < 0.0f || kv[2] < 0.0f) {
                if (discard)
                    *discard = TRUE;
                out[0] = out[1] = out[2] = out[3] = 0.0f;
                return TRUE;
            }
            continue;
        }

        FLOAT s0[4], s1[4], s2[4], res[4];
        FLOAT ds0_x[4], ds0_y[4], ds1_x[4], ds1_y[4], ds2_x[4], ds2_y[4];
        FLOAT dres_x[4], dres_y[4];

        switch (in->op) {
        case G7_SM2_OP_MOV:
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) {
                res[c] = s0[c];
                if (need_deriv) { dres_x[c] = ds0_x[c]; dres_y[c] = ds0_y[c]; }
            }
            break;

        case G7_SM2_OP_ADD:
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[1], s1, ds1_x, ds1_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) {
                res[c] = s0[c] + s1[c];
                if (need_deriv) { dres_x[c] = ds0_x[c] + ds1_x[c]; dres_y[c] = ds0_y[c] + ds1_y[c]; }
            }
            break;

        case G7_SM2_OP_SUB:
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[1], s1, ds1_x, ds1_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) {
                res[c] = s0[c] - s1[c];
                if (need_deriv) { dres_x[c] = ds0_x[c] - ds1_x[c]; dres_y[c] = ds0_y[c] - ds1_y[c]; }
            }
            break;

        case G7_SM2_OP_MUL:
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[1], s1, ds1_x, ds1_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) {
                res[c] = s0[c] * s1[c];
                if (need_deriv) {
                    dres_x[c] = ds0_x[c] * s1[c] + s0[c] * ds1_x[c];
                    dres_y[c] = ds0_y[c] * s1[c] + s0[c] * ds1_y[c];
                }
            }
            break;

        case G7_SM2_OP_MAD:
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[1], s1, ds1_x, ds1_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[2], s2, ds2_x, ds2_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) {
                res[c] = s0[c] * s1[c] + s2[c];
                if (need_deriv) {
                    dres_x[c] = ds0_x[c] * s1[c] + s0[c] * ds1_x[c] + ds2_x[c];
                    dres_y[c] = ds0_y[c] * s1[c] + s0[c] * ds1_y[c] + ds2_y[c];
                }
            }
            break;

        case G7_SM2_OP_DP3: {
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[1], s1, ds1_x, ds1_y))
                return FALSE;
            FLOAT d = s0[0] * s1[0] + s0[1] * s1[1] + s0[2] * s1[2];
            res[0] = res[1] = res[2] = res[3] = d;
            if (need_deriv) {
                FLOAT dx = ds0_x[0] * s1[0] + s0[0] * ds1_x[0] +
                           ds0_x[1] * s1[1] + s0[1] * ds1_x[1] +
                           ds0_x[2] * s1[2] + s0[2] * ds1_x[2];
                FLOAT dy = ds0_y[0] * s1[0] + s0[0] * ds1_y[0] +
                           ds0_y[1] * s1[1] + s0[1] * ds1_y[1] +
                           ds0_y[2] * s1[2] + s0[2] * ds1_y[2];
                dres_x[0] = dres_x[1] = dres_x[2] = dres_x[3] = dx;
                dres_y[0] = dres_y[1] = dres_y[2] = dres_y[3] = dy;
            }
            break;
        }

        case G7_SM2_OP_DP4: {
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[1], s1, ds1_x, ds1_y))
                return FALSE;
            FLOAT d = s0[0] * s1[0] + s0[1] * s1[1] + s0[2] * s1[2] + s0[3] * s1[3];
            res[0] = res[1] = res[2] = res[3] = d;
            if (need_deriv) {
                FLOAT dx = ds0_x[0] * s1[0] + s0[0] * ds1_x[0] +
                           ds0_x[1] * s1[1] + s0[1] * ds1_x[1] +
                           ds0_x[2] * s1[2] + s0[2] * ds1_x[2] +
                           ds0_x[3] * s1[3] + s0[3] * ds1_x[3];
                FLOAT dy = ds0_y[0] * s1[0] + s0[0] * ds1_y[0] +
                           ds0_y[1] * s1[1] + s0[1] * ds1_y[1] +
                           ds0_y[2] * s1[2] + s0[2] * ds1_y[2] +
                           ds0_y[3] * s1[3] + s0[3] * ds1_y[3];
                dres_x[0] = dres_x[1] = dres_x[2] = dres_x[3] = dx;
                dres_y[0] = dres_y[1] = dres_y[2] = dres_y[3] = dy;
            }
            break;
        }

        case G7_SM2_OP_DP2ADD: {
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[1], s1, ds1_x, ds1_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[2], s2, ds2_x, ds2_y))
                return FALSE;
            FLOAT d = s0[0] * s1[0] + s0[1] * s1[1] + s2[0];
            res[0] = res[1] = res[2] = res[3] = d;
            if (need_deriv) {
                FLOAT dx = ds0_x[0] * s1[0] + s0[0] * ds1_x[0] +
                           ds0_x[1] * s1[1] + s0[1] * ds1_x[1] + ds2_x[0];
                FLOAT dy = ds0_y[0] * s1[0] + s0[0] * ds1_y[0] +
                           ds0_y[1] * s1[1] + s0[1] * ds1_y[1] + ds2_y[0];
                dres_x[0] = dres_x[1] = dres_x[2] = dres_x[3] = dx;
                dres_y[0] = dres_y[1] = dres_y[2] = dres_y[3] = dy;
            }
            break;
        }

        case G7_SM2_OP_MIN:
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[1], s1, ds1_x, ds1_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) {
                BOOLEAN pick0 = (s0[c] < s1[c]) ? TRUE : FALSE;
                res[c] = pick0 ? s0[c] : s1[c];
                if (need_deriv) {
                    dres_x[c] = pick0 ? ds0_x[c] : ds1_x[c];
                    dres_y[c] = pick0 ? ds0_y[c] : ds1_y[c];
                }
            }
            break;

        case G7_SM2_OP_MAX:
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[1], s1, ds1_x, ds1_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) {
                BOOLEAN pick0 = (s0[c] >= s1[c]) ? TRUE : FALSE;
                res[c] = pick0 ? s0[c] : s1[c];
                if (need_deriv) {
                    dres_x[c] = pick0 ? ds0_x[c] : ds1_x[c];
                    dres_y[c] = pick0 ? ds0_y[c] : ds1_y[c];
                }
            }
            break;

        case G7_SM2_OP_LRP:
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[1], s1, ds1_x, ds1_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[2], s2, ds2_x, ds2_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) {
                res[c] = s0[c] * (s1[c] - s2[c]) + s2[c];
                if (need_deriv) {
                    dres_x[c] = ds0_x[c] * (s1[c] - s2[c]) + s0[c] * (ds1_x[c] - ds2_x[c]) + ds2_x[c];
                    dres_y[c] = ds0_y[c] * (s1[c] - s2[c]) + s0[c] * (ds1_y[c] - ds2_y[c]) + ds2_y[c];
                }
            }
            break;

        case G7_SM2_OP_CMP:
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[1], s1, ds1_x, ds1_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[2], s2, ds2_x, ds2_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) {
                BOOLEAN pick1 = (s0[c] >= 0.0f) ? TRUE : FALSE;
                res[c] = pick1 ? s1[c] : s2[c];
                if (need_deriv) {
                    dres_x[c] = pick1 ? ds1_x[c] : ds2_x[c];
                    dres_y[c] = pick1 ? ds1_y[c] : ds2_y[c];
                }
            }
            break;

        case G7_SM2_OP_CND:
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[1], s1, ds1_x, ds1_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[2], s2, ds2_x, ds2_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) {
                BOOLEAN pick1 = (s0[c] > 0.5f) ? TRUE : FALSE;
                res[c] = pick1 ? s1[c] : s2[c];
                if (need_deriv) {
                    dres_x[c] = pick1 ? ds1_x[c] : ds2_x[c];
                    dres_y[c] = pick1 ? ds1_y[c] : ds2_y[c];
                }
            }
            break;

        case G7_SM2_OP_TEXCOORD:
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y))
                return FALSE;
            for (UINT c = 0u; c < 3u; c++) {
                res[c] = umd_ps_sat(s0[c]);
                if (need_deriv) {
                    BOOLEAN in_range = (s0[c] > 0.0f && s0[c] < 1.0f) ? TRUE : FALSE;
                    dres_x[c] = in_range ? ds0_x[c] : 0.0f;
                    dres_y[c] = in_range ? ds0_y[c] : 0.0f;
                }
            }
            res[3] = 1.0f;
            if (need_deriv) {
                dres_x[3] = 0.0f;
                dres_y[3] = 0.0f;
            }
            break;

        case G7_SM2_OP_TEXDEPTH: {
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y))
                return FALSE;
            FLOAT dv = umd_ps_is_zero(s0[1]) ? 1.0f : (s0[0] / s0[1]);
            res[0] = res[1] = res[2] = res[3] = dv;
            if (need_deriv) {
                dres_x[0] = dres_x[1] = dres_x[2] = dres_x[3] = 0.0f;
                dres_y[0] = dres_y[1] = dres_y[2] = dres_y[3] = 0.0f;
            }
            break;
        }

        case G7_SM2_OP_FRC:
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) {
                res[c] = umd_ps_frc(s0[c]);
                if (need_deriv) {
                    BOOLEAN in_range = (s0[c] > -8388608.0f && s0[c] < 8388608.0f) ? TRUE : FALSE;
                    dres_x[c] = in_range ? ds0_x[c] : 0.0f;
                    dres_y[c] = in_range ? ds0_y[c] : 0.0f;
                }
            }
            break;

        case G7_SM2_OP_ABS:
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) {
                res[c] = umd_ps_abs(s0[c]);
                if (need_deriv) {
                    FLOAT k = (s0[c] < 0.0f) ? -1.0f : 1.0f;
                    dres_x[c] = ds0_x[c] * k;
                    dres_y[c] = ds0_y[c] * k;
                }
            }
            break;

        case G7_SM2_OP_RCP:
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y))
                return FALSE;
            if (G7_SM2_SWZ_IS_REP(in->src[0].swizzle)) {
                FLOAT v = umd_ps_rcp(s0[0]);
                res[0] = res[1] = res[2] = res[3] = v;
                if (need_deriv) {
                    FLOAT dx = umd_ps_rcp_deriv(s0[0], v, ds0_x[0]);
                    FLOAT dy = umd_ps_rcp_deriv(s0[0], v, ds0_y[0]);
                    dres_x[0] = dres_x[1] = dres_x[2] = dres_x[3] = dx;
                    dres_y[0] = dres_y[1] = dres_y[2] = dres_y[3] = dy;
                }
            } else {
                for (UINT c = 0u; c < 4u; c++) {
                    res[c] = umd_ps_rcp(s0[c]);
                    if (need_deriv) {
                        dres_x[c] = umd_ps_rcp_deriv(s0[c], res[c], ds0_x[c]);
                        dres_y[c] = umd_ps_rcp_deriv(s0[c], res[c], ds0_y[c]);
                    }
                }
            }
            break;

        case G7_SM2_OP_RSQ:
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y))
                return FALSE;
            if (G7_SM2_SWZ_IS_REP(in->src[0].swizzle)) {
                FLOAT v = umd_ps_rsq(s0[0]);
                res[0] = res[1] = res[2] = res[3] = v;
                if (need_deriv) {
                    FLOAT dx = umd_ps_rsq_deriv(s0[0], v, ds0_x[0]);
                    FLOAT dy = umd_ps_rsq_deriv(s0[0], v, ds0_y[0]);
                    dres_x[0] = dres_x[1] = dres_x[2] = dres_x[3] = dx;
                    dres_y[0] = dres_y[1] = dres_y[2] = dres_y[3] = dy;
                }
            } else {
                for (UINT c = 0u; c < 4u; c++) {
                    res[c] = umd_ps_rsq(s0[c]);
                    if (need_deriv) {
                        dres_x[c] = umd_ps_rsq_deriv(s0[c], res[c], ds0_x[c]);
                        dres_y[c] = umd_ps_rsq_deriv(s0[c], res[c], ds0_y[c]);
                    }
                }
            }
            break;

        case G7_SM2_OP_EXP:
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y))
                return FALSE;
            if (G7_SM2_SWZ_IS_REP(in->src[0].swizzle)) {
                FLOAT v = umd_ps_exp2(s0[0]);
                res[0] = res[1] = res[2] = res[3] = v;
                if (need_deriv) {
                    FLOAT dx = umd_ps_exp2_deriv(s0[0], v, ds0_x[0]);
                    FLOAT dy = umd_ps_exp2_deriv(s0[0], v, ds0_y[0]);
                    dres_x[0] = dres_x[1] = dres_x[2] = dres_x[3] = dx;
                    dres_y[0] = dres_y[1] = dres_y[2] = dres_y[3] = dy;
                }
            } else {
                for (UINT c = 0u; c < 4u; c++) {
                    res[c] = umd_ps_exp2(s0[c]);
                    if (need_deriv) {
                        dres_x[c] = umd_ps_exp2_deriv(s0[c], res[c], ds0_x[c]);
                        dres_y[c] = umd_ps_exp2_deriv(s0[c], res[c], ds0_y[c]);
                    }
                }
            }
            break;

        case G7_SM2_OP_LOG:
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y))
                return FALSE;
            if (G7_SM2_SWZ_IS_REP(in->src[0].swizzle)) {
                FLOAT v = umd_ps_log2(s0[0]);
                res[0] = res[1] = res[2] = res[3] = v;
                if (need_deriv) {
                    FLOAT dx = umd_ps_log2_deriv(s0[0], ds0_x[0]);
                    FLOAT dy = umd_ps_log2_deriv(s0[0], ds0_y[0]);
                    dres_x[0] = dres_x[1] = dres_x[2] = dres_x[3] = dx;
                    dres_y[0] = dres_y[1] = dres_y[2] = dres_y[3] = dy;
                }
            } else {
                for (UINT c = 0u; c < 4u; c++) {
                    res[c] = umd_ps_log2(s0[c]);
                    if (need_deriv) {
                        dres_x[c] = umd_ps_log2_deriv(s0[c], ds0_x[c]);
                        dres_y[c] = umd_ps_log2_deriv(s0[c], ds0_y[c]);
                    }
                }
            }
            break;

        case G7_SM2_OP_POW:
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[1], s1, ds1_x, ds1_y))
                return FALSE;
            if (G7_SM2_SWZ_IS_REP(in->src[0].swizzle) && G7_SM2_SWZ_IS_REP(in->src[1].swizzle)) {
                FLOAT v = umd_ps_pow(s0[0], s1[0]);
                res[0] = res[1] = res[2] = res[3] = v;
                if (need_deriv) {
                    FLOAT dx = umd_ps_pow_deriv(s0[0], s1[0], v, ds0_x[0], ds1_x[0]);
                    FLOAT dy = umd_ps_pow_deriv(s0[0], s1[0], v, ds0_y[0], ds1_y[0]);
                    dres_x[0] = dres_x[1] = dres_x[2] = dres_x[3] = dx;
                    dres_y[0] = dres_y[1] = dres_y[2] = dres_y[3] = dy;
                }
            } else {
                for (UINT c = 0u; c < 4u; c++) {
                    res[c] = umd_ps_pow(s0[c], s1[c]);
                    if (need_deriv) {
                        dres_x[c] = umd_ps_pow_deriv(s0[c], s1[c], res[c], ds0_x[c], ds1_x[c]);
                        dres_y[c] = umd_ps_pow_deriv(s0[c], s1[c], res[c], ds0_y[c], ds1_y[c]);
                    }
                }
            }
            break;

        case G7_SM2_OP_NRM: {
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y))
                return FALSE;
            FLOAT len_sq = s0[0] * s0[0] + s0[1] * s0[1] + s0[2] * s0[2];
            FLOAT inv_len = umd_ps_rsq(len_sq);
            res[0] = s0[0] * inv_len;
            res[1] = s0[1] * inv_len;
            res[2] = s0[2] * inv_len;
            res[3] = s0[3] * inv_len;
            if (need_deriv) {
                FLOAT dlsq_x = 2.0f * (s0[0] * ds0_x[0] + s0[1] * ds0_x[1] + s0[2] * ds0_x[2]);
                FLOAT dlsq_y = 2.0f * (s0[0] * ds0_y[0] + s0[1] * ds0_y[1] + s0[2] * ds0_y[2]);
                FLOAT dinv_x = umd_ps_rsq_deriv(len_sq, inv_len, dlsq_x);
                FLOAT dinv_y = umd_ps_rsq_deriv(len_sq, inv_len, dlsq_y);
                for (UINT c = 0u; c < 4u; c++) {
                    dres_x[c] = ds0_x[c] * inv_len + s0[c] * dinv_x;
                    dres_y[c] = ds0_y[c] * inv_len + s0[c] * dinv_y;
                }
            }
            break;
        }

        case G7_SM2_OP_CRS:
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[1], s1, ds1_x, ds1_y))
                return FALSE;
            res[0] = s0[1] * s1[2] - s0[2] * s1[1];
            res[1] = s0[2] * s1[0] - s0[0] * s1[2];
            res[2] = s0[0] * s1[1] - s0[1] * s1[0];
            res[3] = 0.0f;
            if (need_deriv) {
                dres_x[0] = ds0_x[1] * s1[2] + s0[1] * ds1_x[2] - ds0_x[2] * s1[1] - s0[2] * ds1_x[1];
                dres_x[1] = ds0_x[2] * s1[0] + s0[2] * ds1_x[0] - ds0_x[0] * s1[2] - s0[0] * ds1_x[2];
                dres_x[2] = ds0_x[0] * s1[1] + s0[0] * ds1_x[1] - ds0_x[1] * s1[0] - s0[1] * ds1_x[0];
                dres_x[3] = 0.0f;
                dres_y[0] = ds0_y[1] * s1[2] + s0[1] * ds1_y[2] - ds0_y[2] * s1[1] - s0[2] * ds1_y[1];
                dres_y[1] = ds0_y[2] * s1[0] + s0[2] * ds1_y[0] - ds0_y[0] * s1[2] - s0[0] * ds1_y[2];
                dres_y[2] = ds0_y[0] * s1[1] + s0[0] * ds1_y[1] - ds0_y[1] * s1[0] - s0[1] * ds1_y[0];
                dres_y[3] = 0.0f;
            }
            break;

        case G7_SM2_OP_SINCOS: {
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y))
                return FALSE;
            FLOAT cv = 0.0f, sv = 0.0f;
            umd_ps_sincos(s0[0], &cv, &sv);
            res[0] = cv;
            res[1] = sv;
            res[2] = 0.0f;
            res[3] = 0.0f;
            if (need_deriv) {
                dres_x[0] = -sv * ds0_x[0];
                dres_x[1] =  cv * ds0_x[0];
                dres_x[2] = dres_x[3] = 0.0f;
                dres_y[0] = -sv * ds0_y[0];
                dres_y[1] =  cv * ds0_y[0];
                dres_y[2] = dres_y[3] = 0.0f;
            }
            break;
        }

        case G7_SM2_OP_M4x4:
        case G7_SM2_OP_M4x3:
        case G7_SM2_OP_M3x4:
        case G7_SM2_OP_M3x3:
        case G7_SM2_OP_M3x2: {
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y))
                return FALSE;
            UINT rows = umd_sm2_op_matrix_rows(in->op);
            UINT dot_len = umd_sm2_op_matrix_dot_len(in->op);
            G7_SM2_SRC msrc = in->src[1];
            UINT limit = (msrc.reg_type == G7_SM2_REG_CONST) ? UMD_SM2_MAX_PS_CONSTS :
                         (msrc.reg_type == G7_SM2_REG_TEMP)  ? UMD_SM2_MAX_TEMPS : 0u;
            if ((UINT)msrc.reg_num > limit || rows > limit - (UINT)msrc.reg_num)
                return FALSE;
            res[0] = res[1] = res[2] = res[3] = 0.0f;
            if (need_deriv) {
                dres_x[0] = dres_x[1] = dres_x[2] = dres_x[3] = 0.0f;
                dres_y[0] = dres_y[1] = dres_y[2] = dres_y[3] = 0.0f;
            }
            for (UINT row = 0u; row < rows; row++) {
                G7_SM2_SRC rsrc = msrc;
                rsrc.reg_num = (UINT8)(msrc.reg_num + row);
                if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in, v1_in,
                                            t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                            rsrc, s1, ds1_x, ds1_y))
                    return FALSE;
                FLOAT d = s0[0] * s1[0] + s0[1] * s1[1] + s0[2] * s1[2];
                if (dot_len == 4u)
                    d += s0[3] * s1[3];
                res[row] = d;
                if (need_deriv) {
                    FLOAT dx = ds0_x[0] * s1[0] + s0[0] * ds1_x[0] +
                               ds0_x[1] * s1[1] + s0[1] * ds1_x[1] +
                               ds0_x[2] * s1[2] + s0[2] * ds1_x[2];
                    FLOAT dy = ds0_y[0] * s1[0] + s0[0] * ds1_y[0] +
                               ds0_y[1] * s1[1] + s0[1] * ds1_y[1] +
                               ds0_y[2] * s1[2] + s0[2] * ds1_y[2];
                    if (dot_len == 4u) {
                        dx += ds0_x[3] * s1[3] + s0[3] * ds1_x[3];
                        dy += ds0_y[3] * s1[3] + s0[3] * ds1_y[3];
                    }
                    dres_x[row] = dx;
                    dres_y[row] = dy;
                }
            }
            break;
        }

        default:
            return FALSE;
        }

        if (!umd_sm2_ir_write_ps_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                     in->dst, res, dres_x, dres_y))
            return FALSE;
    }

    if (!ps_out.oc0_written && !ps_out.odepth_written)
        return FALSE;
    out[0] = ps_out.oc0[0];
    out[1] = ps_out.oc0[1];
    out[2] = ps_out.oc0[2];
    out[3] = ps_out.oc0[3];
    if (out_depth && ps_out.odepth_written)
        *out_depth = ps_out.odepth;
    if (out_depth_written)
        *out_depth_written = ps_out.odepth_written;
    return TRUE;
}

static inline BOOLEAN umd_sm2_exec_ps(
    const G7_SM2_PROGRAM *prog,
    const FLOAT constants[UMD_SM2_MAX_PS_CONSTS][4],
    const FLOAT color[4],
    const FLOAT color1[4],
    const FLOAT texcoord[UMD_SM2_TEX_COMPONENTS],
    const FLOAT texcoord_dx[UMD_SM2_TEX_COMPONENTS],
    const FLOAT texcoord_dy[UMD_SM2_TEX_COMPONENTS],
    void *ctx,
    G7_SM2_SAMPLE_FN sample,
    FLOAT out[4],
    FLOAT *out_depth,
    BOOLEAN *out_depth_written,
    BOOLEAN *discard) {
    return umd_sm2_exec_ps_impl(prog, constants, color, color1, texcoord, texcoord_dx, texcoord_dy,
                                ctx, sample, out, out_depth, out_depth_written, discard);
}

/* ---- Ultra-Fast No-Derivative PS Execution Path ---- */

static inline void umd_sm2_resolve_ps_consts(
    const G7_SM2_PROGRAM *prog,
    const FLOAT ps_constants[UMD_SM2_MAX_PS_CONSTS][4],
    FLOAT eff_consts[UMD_SM2_MAX_PS_CONSTS][4]) {
    if (!eff_consts)
        return;
    if (ps_constants) {
        for (UINT i = 0u; i < UMD_SM2_MAX_PS_CONSTS; i++) {
            eff_consts[i][0] = ps_constants[i][0];
            eff_consts[i][1] = ps_constants[i][1];
            eff_consts[i][2] = ps_constants[i][2];
            eff_consts[i][3] = ps_constants[i][3];
        }
    } else {
        for (UINT i = 0u; i < UMD_SM2_MAX_PS_CONSTS; i++) {
            eff_consts[i][0] = 0.0f;
            eff_consts[i][1] = 0.0f;
            eff_consts[i][2] = 0.0f;
            eff_consts[i][3] = 0.0f;
        }
    }
    if (prog) {
        UINT def_count = prog->info.def_count;
        if (def_count > UMD_SM2_MAX_DEFS)
            def_count = UMD_SM2_MAX_DEFS;
        for (UINT d = 0u; d < def_count; d++) {
            UINT rn = prog->defs[d].reg;
            if (rn < UMD_SM2_MAX_PS_CONSTS) {
                eff_consts[rn][0] = prog->defs[d].val[0];
                eff_consts[rn][1] = prog->defs[d].val[1];
                eff_consts[rn][2] = prog->defs[d].val[2];
                eff_consts[rn][3] = prog->defs[d].val[3];
            }
        }
    }
}

#if defined(__clang__) || defined(__GNUC__)
#define UMD_SM2_NOINLINE    __attribute__((noinline))
#define UMD_SM2_FORCEINLINE __attribute__((always_inline))
#elif defined(_MSC_VER)
#define UMD_SM2_NOINLINE    __declspec(noinline)
#define UMD_SM2_FORCEINLINE __forceinline
#else
#define UMD_SM2_NOINLINE
#define UMD_SM2_FORCEINLINE
#endif

static inline UMD_SM2_NOINLINE const FLOAT *umd_sm2_fast_read_ps_src_rare(
    const FLOAT *p,
    UINT swz,
    UINT8 src_mod,
    FLOAT tmp[4]) {
    if (src_mod == (UINT8)G7_SM2_SRCMOD_DZ) {
        FLOAT x = p[swz & 3u];
        FLOAT y = p[(swz >> 2u) & 3u];
        FLOAT z = p[(swz >> 4u) & 3u];
        FLOAT w = p[(swz >> 6u) & 3u];
        if (umd_ps_is_zero(z) || !umd_sm2_is_finite(z)) {
            tmp[0] = 0.0f;
            tmp[1] = 0.0f;
            tmp[2] = 1.0f;
            tmp[3] = w;
        } else {
            double inv_d = 1.0 / (double)z;
            tmp[0] = (FLOAT)((double)x * inv_d);
            tmp[1] = (FLOAT)((double)y * inv_d);
            tmp[2] = 1.0f;
            tmp[3] = w;
        }
        return tmp;
    }
    if (src_mod == (UINT8)G7_SM2_SRCMOD_DW) {
        FLOAT x = p[swz & 3u];
        FLOAT y = p[(swz >> 2u) & 3u];
        FLOAT z = p[(swz >> 4u) & 3u];
        FLOAT w = p[(swz >> 6u) & 3u];
        if (umd_ps_is_zero(w) || !umd_sm2_is_finite(w)) {
            tmp[0] = 0.0f;
            tmp[1] = 0.0f;
            tmp[2] = 0.0f;
            tmp[3] = 1.0f;
        } else {
            double inv_d = 1.0 / (double)w;
            tmp[0] = (FLOAT)((double)x * inv_d);
            tmp[1] = (FLOAT)((double)y * inv_d);
            tmp[2] = (FLOAT)((double)z * inv_d);
            tmp[3] = 1.0f;
        }
        return tmp;
    }
    for (UINT c = 0u; c < 4u; c++) {
        if (!umd_sm2_apply_srcmod_scalar(src_mod, p[(swz >> (c * 2u)) & 3u], &tmp[c], NULL))
            return NULL;
    }
    return tmp;
}

static inline UMD_SM2_FORCEINLINE const FLOAT *umd_sm2_fast_read_ps_src(
    const FLOAT r[UMD_SM2_MAX_TEMPS][4],
    const FLOAT eff_consts[UMD_SM2_MAX_PS_CONSTS][4],
    const FLOAT v0[4],
    const FLOAT v1[4],
    const FLOAT tc[UMD_SM2_TEX_COMPONENTS],
    G7_SM2_SRC src,
    FLOAT tmp[4]) {
    const FLOAT *p;
    UINT8 rt = src.reg_type;
    UINT8 rn = src.reg_num;

    if (rt == (UINT8)G7_SM2_REG_TEMP) {
        if (rn >= UMD_SM2_MAX_TEMPS)
            return NULL;
        p = r[rn];
    } else if (rt == (UINT8)G7_SM2_REG_CONST) {
        if (rn >= UMD_SM2_MAX_PS_CONSTS)
            return NULL;
        p = eff_consts[rn];
    } else if (rt == (UINT8)G7_SM2_REG_TEXTURE) {
        if (rn >= UMD_SM2_MAX_PS_TEX)
            return NULL;
        p = tc + 4u * (UINT)rn;
    } else if (rt == (UINT8)G7_SM2_REG_INPUT) {
        if (rn == 0u)
            p = v0;
        else if (rn == 1u)
            p = v1;
        else
            return NULL;
    } else {
        return NULL;
    }

    UINT swz = (UINT)src.swizzle;
    if (src.src_mod == (UINT8)G7_SM2_SRCMOD_NONE) {
        if (swz == G7_SM2_SWZ_IDENTITY)
            return p;
        tmp[0] = p[swz & 3u];
        tmp[1] = p[(swz >> 2u) & 3u];
        tmp[2] = p[(swz >> 4u) & 3u];
        tmp[3] = p[(swz >> 6u) & 3u];
        return tmp;
    }
    if (src.src_mod == (UINT8)G7_SM2_SRCMOD_NEG) {
        if (swz == G7_SM2_SWZ_IDENTITY) {
            tmp[0] = -p[0];
            tmp[1] = -p[1];
            tmp[2] = -p[2];
            tmp[3] = -p[3];
        } else {
            tmp[0] = -p[swz & 3u];
            tmp[1] = -p[(swz >> 2u) & 3u];
            tmp[2] = -p[(swz >> 4u) & 3u];
            tmp[3] = -p[(swz >> 6u) & 3u];
        }
        return tmp;
    }
    return umd_sm2_fast_read_ps_src_rare(p, swz, src.src_mod, tmp);
}

static inline BOOLEAN umd_sm2_fast_write_ps_dst(
    FLOAT r[UMD_SM2_MAX_TEMPS][4],
    FLOAT oc0[4],
    FLOAT *odepth,
    BOOLEAN *oc0_written,
    BOOLEAN *odepth_written,
    G7_SM2_DST dst,
    const FLOAT val[4]) {
    UINT8 wm = dst.write_mask;
    UINT8 dmod = dst.dst_mod;
    UINT8 sat = (UINT8)(dmod & G7_SM2_DSTMOD_SAT);
    UINT8 shift = (UINT8)((dmod & G7_SM2_DSTMOD_SHIFT_MASK) >> G7_SM2_DSTMOD_SHIFT_SHIFT);

    if (dst.reg_type == (UINT8)G7_SM2_REG_TEMP) {
        if (dst.reg_num >= UMD_SM2_MAX_TEMPS)
            return FALSE;
        FLOAT *ptr = r[dst.reg_num];
        if (wm == 0x0Fu && !sat && !shift) {
            ptr[0] = val[0];
            ptr[1] = val[1];
            ptr[2] = val[2];
            ptr[3] = val[3];
            return TRUE;
        }
        if (!shift) {
            if (!sat) {
                if (wm & 1u) ptr[0] = val[0];
                if (wm & 2u) ptr[1] = val[1];
                if (wm & 4u) ptr[2] = val[2];
                if (wm & 8u) ptr[3] = val[3];
            } else {
                if (wm & 1u) ptr[0] = umd_ps_sat(val[0]);
                if (wm & 2u) ptr[1] = umd_ps_sat(val[1]);
                if (wm & 4u) ptr[2] = umd_ps_sat(val[2]);
                if (wm & 8u) ptr[3] = umd_ps_sat(val[3]);
            }
        } else {
            FLOAT scale = umd_sm2_dst_shift_scale(shift);
            if (!sat) {
                if (wm & 1u) ptr[0] = val[0] * scale;
                if (wm & 2u) ptr[1] = val[1] * scale;
                if (wm & 4u) ptr[2] = val[2] * scale;
                if (wm & 8u) ptr[3] = val[3] * scale;
            } else {
                if (wm & 1u) ptr[0] = umd_ps_sat(val[0] * scale);
                if (wm & 2u) ptr[1] = umd_ps_sat(val[1] * scale);
                if (wm & 4u) ptr[2] = umd_ps_sat(val[2] * scale);
                if (wm & 8u) ptr[3] = umd_ps_sat(val[3] * scale);
            }
        }
        return TRUE;
    }
    if (dst.reg_type == (UINT8)G7_SM2_REG_COLOROUT) {
        if (dst.reg_num != 0u)
            return FALSE;
        *oc0_written = TRUE;
        if (wm == 0x0Fu && !sat && !shift) {
            oc0[0] = val[0];
            oc0[1] = val[1];
            oc0[2] = val[2];
            oc0[3] = val[3];
            return TRUE;
        }
        if (!shift) {
            if (!sat) {
                if (wm & 1u) oc0[0] = val[0];
                if (wm & 2u) oc0[1] = val[1];
                if (wm & 4u) oc0[2] = val[2];
                if (wm & 8u) oc0[3] = val[3];
            } else {
                if (wm & 1u) oc0[0] = umd_ps_sat(val[0]);
                if (wm & 2u) oc0[1] = umd_ps_sat(val[1]);
                if (wm & 4u) oc0[2] = umd_ps_sat(val[2]);
                if (wm & 8u) oc0[3] = umd_ps_sat(val[3]);
            }
        } else {
            FLOAT scale = umd_sm2_dst_shift_scale(shift);
            if (!sat) {
                if (wm & 1u) oc0[0] = val[0] * scale;
                if (wm & 2u) oc0[1] = val[1] * scale;
                if (wm & 4u) oc0[2] = val[2] * scale;
                if (wm & 8u) oc0[3] = val[3] * scale;
            } else {
                if (wm & 1u) oc0[0] = umd_ps_sat(val[0] * scale);
                if (wm & 2u) oc0[1] = umd_ps_sat(val[1] * scale);
                if (wm & 4u) oc0[2] = umd_ps_sat(val[2] * scale);
                if (wm & 8u) oc0[3] = umd_ps_sat(val[3] * scale);
            }
        }
        return TRUE;
    }
    if (dst.reg_type == (UINT8)G7_SM2_REG_DEPTHOUT) {
        if (dst.reg_num != 0u)
            return FALSE;
        FLOAT v = shift ? (val[0] * umd_sm2_dst_shift_scale(shift)) : val[0];
        *odepth = sat ? umd_ps_sat(v) : v;
        *odepth_written = TRUE;
        return TRUE;
    }
    return FALSE;
}

static inline BOOLEAN umd_sm2_exec_ps_fast(
    const G7_SM2_PROGRAM *prog,
    const FLOAT eff_consts[UMD_SM2_MAX_PS_CONSTS][4],
    const FLOAT color[4],
    const FLOAT color1[4],
    const FLOAT texcoord[UMD_SM2_TEX_COMPONENTS],
    void *ctx,
    G7_SM2_SAMPLE_FN sample,
    G7_SM2_SAMPLE2D_FAST_FN sample2d_fast,
    FLOAT out[4],
    FLOAT *out_depth,
    BOOLEAN *out_depth_written,
    BOOLEAN *discard) {
    static const FLOAT def_color[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    static const FLOAT def_tc[UMD_SM2_TEX_COMPONENTS] = {
        0.0f, 0.0f, 0.0f, 1.0f,  0.0f, 0.0f, 0.0f, 1.0f,
        0.0f, 0.0f, 0.0f, 1.0f,  0.0f, 0.0f, 0.0f, 1.0f,
        0.0f, 0.0f, 0.0f, 1.0f,  0.0f, 0.0f, 0.0f, 1.0f,
        0.0f, 0.0f, 0.0f, 1.0f,  0.0f, 0.0f, 0.0f, 1.0f
    };
    static const FLOAT zero_consts[UMD_SM2_MAX_PS_CONSTS][4] = { { 0.0f, 0.0f, 0.0f, 0.0f } };

    if (discard)
        *discard = FALSE;
    if (out_depth_written)
        *out_depth_written = FALSE;
    if (!prog || !out || prog->info.stage != (UINT8)G7_SM2_STAGE_PS ||
        prog->insn_count > UMD_SM2_MAX_INSNS)
        return FALSE;

    FLOAT r[UMD_SM2_MAX_TEMPS][4];
    UINT trm = prog->info.temp_read_mask & ((1u << UMD_SM2_MAX_TEMPS) - 1u);
    for (UINT k = 0u; trm != 0u; k++, trm >>= 1u) {
        if ((trm & 1u) != 0u) {
            r[k][0] = 0.0f;
            r[k][1] = 0.0f;
            r[k][2] = 0.0f;
            r[k][3] = 0.0f;
        }
    }

    const FLOAT *v0 = color ? color : def_color;
    const FLOAT *v1 = color1 ? color1 : def_color;
    const FLOAT *tc = texcoord ? texcoord : def_tc;
    if (!eff_consts)
        eff_consts = zero_consts;

    FLOAT oc0[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    FLOAT odepth = 0.0f;
    BOOLEAN oc0_written = FALSE;
    BOOLEAN odepth_written = FALSE;

    const G7_SM2_INSN *insns = prog->insns;
    UINT insn_count = prog->insn_count;

    for (UINT i = 0u; i < insn_count; i++) {
        const G7_SM2_INSN *in = &insns[i];
        UINT8 op = in->op;

        if (op == (UINT8)G7_SM2_OP_NOP)
            continue;

        if (op == (UINT8)G7_SM2_OP_TEXKILL) {
            const FLOAT *kv;
            if (in->src[0].reg_type == (UINT8)G7_SM2_REG_TEMP &&
                in->src[0].reg_num < UMD_SM2_MAX_TEMPS)
                kv = r[in->src[0].reg_num];
            else if (in->src[0].reg_type == (UINT8)G7_SM2_REG_TEXTURE &&
                     in->src[0].reg_num < UMD_SM2_MAX_PS_TEX)
                kv = tc + 4u * (UINT)in->src[0].reg_num;
            else
                return FALSE;
            if (kv[0] < 0.0f || kv[1] < 0.0f || kv[2] < 0.0f) {
                if (discard)
                    *discard = TRUE;
                out[0] = 0.0f;
                out[1] = 0.0f;
                out[2] = 0.0f;
                out[3] = 0.0f;
                return TRUE;
            }
            continue;
        }

        FLOAT t0[4], t1[4], t2[4], res[4];
        const FLOAT *s0 = umd_sm2_fast_read_ps_src(r, eff_consts, v0, v1, tc, in->src[0], t0);
        if (!s0)
            return FALSE;
        const FLOAT *s1 = NULL;
        const FLOAT *s2 = NULL;

        if (op == (UINT8)G7_SM2_OP_TEXLD) {
            if (in->src[1].reg_type != (UINT8)G7_SM2_REG_SAMPLER ||
                in->src[1].reg_num >= UMD_SM2_MAX_PS_SAMPLERS)
                return FALSE;

            UINT8 sreg = in->src[1].reg_num;
            UINT8 stype = prog->info.ps_sampler_type[sreg];
            if (stype == (UINT8)G7_SM2_SAMPLER_NONE)
                stype = (UINT8)G7_SM2_SAMPLER_2D;

            UINT sswz = (UINT)in->src[1].swizzle;
            if (sample2d_fast && in->ctrl == G7_SM2_TEXLD_NORMAL &&
                stype == (UINT8)G7_SM2_SAMPLER_2D) {
                if (sswz == G7_SM2_SWZ_IDENTITY) {
                    if (in->dst.reg_type == (UINT8)G7_SM2_REG_TEMP &&
                        in->dst.reg_num < UMD_SM2_MAX_TEMPS &&
                        in->dst.write_mask == 0x0Fu &&
                        (in->dst.dst_mod & (G7_SM2_DSTMOD_SAT | G7_SM2_DSTMOD_SHIFT_MASK)) == 0u) {
                        sample2d_fast(ctx, sreg, s0[0], s0[1], r[in->dst.reg_num]);
                        continue;
                    }
                    sample2d_fast(ctx, sreg, s0[0], s0[1], res);
                } else {
                    FLOAT tex[4];
                    sample2d_fast(ctx, sreg, s0[0], s0[1], tex);
                    res[0] = tex[sswz & 3u];
                    res[1] = tex[(sswz >> 2u) & 3u];
                    res[2] = tex[(sswz >> 4u) & 3u];
                    res[3] = tex[(sswz >> 6u) & 3u];
                }
            } else {
                FLOAT u = s0[0];
                FLOAT v = s0[1];
                FLOAT w = s0[2];
                FLOAT lod_bias = 0.0f;
                if (in->ctrl != G7_SM2_TEXLD_NORMAL) {
                    if (in->ctrl == G7_SM2_TEXLD_BIAS) {
                        lod_bias = s0[3];
                    } else if (in->ctrl == G7_SM2_TEXLD_PROJECT) {
                        if (umd_ps_is_zero(s0[3]) || !umd_sm2_is_finite(s0[3])) {
                            u = 0.0f;
                            v = 0.0f;
                            w = 0.0f;
                        } else {
                            double inv_q = 1.0 / (double)s0[3];
                            u = (FLOAT)((double)u * inv_q);
                            v = (FLOAT)((double)v * inv_q);
                            w = (FLOAT)((double)w * inv_q);
                        }
                    }
                }

                G7_SM2_TEX_REQ req;
                req.sampler = sreg;
                req.sampler_type = stype;
                req.u = u;
                req.v = v;
                req.w = w;
                req.du_dx = 0.0f;
                req.dv_dx = 0.0f;
                req.dw_dx = 0.0f;
                req.du_dy = 0.0f;
                req.dv_dy = 0.0f;
                req.dw_dy = 0.0f;
                req.lod_bias = lod_bias;

                FLOAT tex[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
                if (sample)
                    sample(ctx, &req, tex);

                if (sswz == G7_SM2_SWZ_IDENTITY) {
                    res[0] = tex[0];
                    res[1] = tex[1];
                    res[2] = tex[2];
                    res[3] = tex[3];
                } else {
                    res[0] = tex[sswz & 3u];
                    res[1] = tex[(sswz >> 2u) & 3u];
                    res[2] = tex[(sswz >> 4u) & 3u];
                    res[3] = tex[(sswz >> 6u) & 3u];
                }
            }
        } else {
            UINT8 sc = in->src_count;
            if (sc >= 2u && op != (UINT8)G7_SM2_OP_SINCOS &&
                (op < (UINT8)G7_SM2_OP_M4x4 || op > (UINT8)G7_SM2_OP_M3x2)) {
                s1 = umd_sm2_fast_read_ps_src(r, eff_consts, v0, v1, tc, in->src[1], t1);
                if (!s1)
                    return FALSE;
                if (sc >= 3u) {
                    s2 = umd_sm2_fast_read_ps_src(r, eff_consts, v0, v1, tc, in->src[2], t2);
                    if (!s2)
                        return FALSE;
                }
            }

            switch (op) {
            case G7_SM2_OP_MOV:
                res[0] = s0[0];
                res[1] = s0[1];
                res[2] = s0[2];
                res[3] = s0[3];
                break;

            case G7_SM2_OP_ADD:
                res[0] = s0[0] + s1[0];
                res[1] = s0[1] + s1[1];
                res[2] = s0[2] + s1[2];
                res[3] = s0[3] + s1[3];
                break;

            case G7_SM2_OP_SUB:
                res[0] = s0[0] - s1[0];
                res[1] = s0[1] - s1[1];
                res[2] = s0[2] - s1[2];
                res[3] = s0[3] - s1[3];
                break;

            case G7_SM2_OP_MUL:
                res[0] = s0[0] * s1[0];
                res[1] = s0[1] * s1[1];
                res[2] = s0[2] * s1[2];
                res[3] = s0[3] * s1[3];
                break;

            case G7_SM2_OP_MAD:
                res[0] = s0[0] * s1[0] + s2[0];
                res[1] = s0[1] * s1[1] + s2[1];
                res[2] = s0[2] * s1[2] + s2[2];
                res[3] = s0[3] * s1[3] + s2[3];
                break;

            case G7_SM2_OP_DP3: {
                FLOAT d = s0[0] * s1[0] + s0[1] * s1[1] + s0[2] * s1[2];
                res[0] = d;
                res[1] = d;
                res[2] = d;
                res[3] = d;
                break;
            }

            case G7_SM2_OP_DP4: {
                FLOAT d = s0[0] * s1[0] + s0[1] * s1[1] + s0[2] * s1[2] + s0[3] * s1[3];
                res[0] = d;
                res[1] = d;
                res[2] = d;
                res[3] = d;
                break;
            }

            case G7_SM2_OP_CMP:
                res[0] = (s0[0] >= 0.0f) ? s1[0] : s2[0];
                res[1] = (s0[1] >= 0.0f) ? s1[1] : s2[1];
                res[2] = (s0[2] >= 0.0f) ? s1[2] : s2[2];
                res[3] = (s0[3] >= 0.0f) ? s1[3] : s2[3];
                break;

            case G7_SM2_OP_CND:
                res[0] = (s0[0] > 0.5f) ? s1[0] : s2[0];
                res[1] = (s0[1] > 0.5f) ? s1[1] : s2[1];
                res[2] = (s0[2] > 0.5f) ? s1[2] : s2[2];
                res[3] = (s0[3] > 0.5f) ? s1[3] : s2[3];
                break;

            case G7_SM2_OP_TEXCOORD:
                res[0] = umd_ps_sat(s0[0]);
                res[1] = umd_ps_sat(s0[1]);
                res[2] = umd_ps_sat(s0[2]);
                res[3] = 1.0f;
                break;

            case G7_SM2_OP_TEXDEPTH: {
                FLOAT dv = umd_ps_is_zero(s0[1]) ? 1.0f : (s0[0] / s0[1]);
                res[0] = dv;
                res[1] = dv;
                res[2] = dv;
                res[3] = dv;
                break;
            }

            case G7_SM2_OP_LRP:
                res[0] = s0[0] * (s1[0] - s2[0]) + s2[0];
                res[1] = s0[1] * (s1[1] - s2[1]) + s2[1];
                res[2] = s0[2] * (s1[2] - s2[2]) + s2[2];
                res[3] = s0[3] * (s1[3] - s2[3]) + s2[3];
                break;

            case G7_SM2_OP_MIN:
                res[0] = (s0[0] < s1[0]) ? s0[0] : s1[0];
                res[1] = (s0[1] < s1[1]) ? s0[1] : s1[1];
                res[2] = (s0[2] < s1[2]) ? s0[2] : s1[2];
                res[3] = (s0[3] < s1[3]) ? s0[3] : s1[3];
                break;

            case G7_SM2_OP_MAX:
                res[0] = (s0[0] >= s1[0]) ? s0[0] : s1[0];
                res[1] = (s0[1] >= s1[1]) ? s0[1] : s1[1];
                res[2] = (s0[2] >= s1[2]) ? s0[2] : s1[2];
                res[3] = (s0[3] >= s1[3]) ? s0[3] : s1[3];
                break;

            case G7_SM2_OP_DP2ADD: {
                FLOAT d = s0[0] * s1[0] + s0[1] * s1[1] + s2[0];
                res[0] = d;
                res[1] = d;
                res[2] = d;
                res[3] = d;
                break;
            }

            case G7_SM2_OP_FRC:
                res[0] = umd_ps_frc(s0[0]);
                res[1] = umd_ps_frc(s0[1]);
                res[2] = umd_ps_frc(s0[2]);
                res[3] = umd_ps_frc(s0[3]);
                break;

            case G7_SM2_OP_ABS:
                res[0] = umd_ps_abs(s0[0]);
                res[1] = umd_ps_abs(s0[1]);
                res[2] = umd_ps_abs(s0[2]);
                res[3] = umd_ps_abs(s0[3]);
                break;

            case G7_SM2_OP_RCP:
                if (G7_SM2_SWZ_IS_REP(in->src[0].swizzle)) {
                    FLOAT rv = umd_ps_rcp(s0[0]);
                    res[0] = rv;
                    res[1] = rv;
                    res[2] = rv;
                    res[3] = rv;
                } else {
                    UINT wm = (in->dst.reg_type == (UINT8)G7_SM2_REG_DEPTHOUT) ? 1u : (UINT)in->dst.write_mask;
                    res[0] = (wm & 1u) ? umd_ps_rcp(s0[0]) : 0.0f;
                    res[1] = (wm & 2u) ? umd_ps_rcp(s0[1]) : 0.0f;
                    res[2] = (wm & 4u) ? umd_ps_rcp(s0[2]) : 0.0f;
                    res[3] = (wm & 8u) ? umd_ps_rcp(s0[3]) : 0.0f;
                }
                break;

            case G7_SM2_OP_RSQ:
                if (G7_SM2_SWZ_IS_REP(in->src[0].swizzle)) {
                    FLOAT rv = umd_ps_rsq(s0[0]);
                    res[0] = rv;
                    res[1] = rv;
                    res[2] = rv;
                    res[3] = rv;
                } else {
                    UINT wm = (in->dst.reg_type == (UINT8)G7_SM2_REG_DEPTHOUT) ? 1u : (UINT)in->dst.write_mask;
                    res[0] = (wm & 1u) ? umd_ps_rsq(s0[0]) : 0.0f;
                    res[1] = (wm & 2u) ? umd_ps_rsq(s0[1]) : 0.0f;
                    res[2] = (wm & 4u) ? umd_ps_rsq(s0[2]) : 0.0f;
                    res[3] = (wm & 8u) ? umd_ps_rsq(s0[3]) : 0.0f;
                }
                break;

            case G7_SM2_OP_EXP:
                if (G7_SM2_SWZ_IS_REP(in->src[0].swizzle)) {
                    FLOAT rv = umd_ps_exp2(s0[0]);
                    res[0] = rv;
                    res[1] = rv;
                    res[2] = rv;
                    res[3] = rv;
                } else {
                    UINT wm = (in->dst.reg_type == (UINT8)G7_SM2_REG_DEPTHOUT) ? 1u : (UINT)in->dst.write_mask;
                    res[0] = (wm & 1u) ? umd_ps_exp2(s0[0]) : 0.0f;
                    res[1] = (wm & 2u) ? umd_ps_exp2(s0[1]) : 0.0f;
                    res[2] = (wm & 4u) ? umd_ps_exp2(s0[2]) : 0.0f;
                    res[3] = (wm & 8u) ? umd_ps_exp2(s0[3]) : 0.0f;
                }
                break;

            case G7_SM2_OP_LOG:
                if (G7_SM2_SWZ_IS_REP(in->src[0].swizzle)) {
                    FLOAT rv = umd_ps_log2(s0[0]);
                    res[0] = rv;
                    res[1] = rv;
                    res[2] = rv;
                    res[3] = rv;
                } else {
                    UINT wm = (in->dst.reg_type == (UINT8)G7_SM2_REG_DEPTHOUT) ? 1u : (UINT)in->dst.write_mask;
                    res[0] = (wm & 1u) ? umd_ps_log2(s0[0]) : 0.0f;
                    res[1] = (wm & 2u) ? umd_ps_log2(s0[1]) : 0.0f;
                    res[2] = (wm & 4u) ? umd_ps_log2(s0[2]) : 0.0f;
                    res[3] = (wm & 8u) ? umd_ps_log2(s0[3]) : 0.0f;
                }
                break;

            case G7_SM2_OP_POW:
                if (G7_SM2_SWZ_IS_REP(in->src[0].swizzle) &&
                    G7_SM2_SWZ_IS_REP(in->src[1].swizzle)) {
                    FLOAT rv = umd_ps_pow(s0[0], s1[0]);
                    res[0] = rv;
                    res[1] = rv;
                    res[2] = rv;
                    res[3] = rv;
                } else {
                    UINT wm = (in->dst.reg_type == (UINT8)G7_SM2_REG_DEPTHOUT) ? 1u : (UINT)in->dst.write_mask;
                    res[0] = (wm & 1u) ? umd_ps_pow(s0[0], s1[0]) : 0.0f;
                    res[1] = (wm & 2u) ? umd_ps_pow(s0[1], s1[1]) : 0.0f;
                    res[2] = (wm & 4u) ? umd_ps_pow(s0[2], s1[2]) : 0.0f;
                    res[3] = (wm & 8u) ? umd_ps_pow(s0[3], s1[3]) : 0.0f;
                }
                break;

            case G7_SM2_OP_NRM: {
                FLOAT len_sq = s0[0] * s0[0] + s0[1] * s0[1] + s0[2] * s0[2];
                FLOAT inv_len = umd_ps_rsq(len_sq);
                res[0] = s0[0] * inv_len;
                res[1] = s0[1] * inv_len;
                res[2] = s0[2] * inv_len;
                res[3] = s0[3] * inv_len;
                break;
            }

            case G7_SM2_OP_CRS:
                res[0] = s0[1] * s1[2] - s0[2] * s1[1];
                res[1] = s0[2] * s1[0] - s0[0] * s1[2];
                res[2] = s0[0] * s1[1] - s0[1] * s1[0];
                res[3] = 0.0f;
                break;

            case G7_SM2_OP_SINCOS: {
                FLOAT cv = 0.0f, sv = 0.0f;
                umd_ps_sincos(s0[0], &cv, &sv);
                res[0] = cv;
                res[1] = sv;
                res[2] = 0.0f;
                res[3] = 0.0f;
                break;
            }

            case G7_SM2_OP_M4x4:
            case G7_SM2_OP_M4x3:
            case G7_SM2_OP_M3x4:
            case G7_SM2_OP_M3x3:
            case G7_SM2_OP_M3x2: {
                UINT rows = umd_sm2_op_matrix_rows(op);
                UINT dot_len = umd_sm2_op_matrix_dot_len(op);
                G7_SM2_SRC msrc = in->src[1];
                UINT limit = (msrc.reg_type == (UINT8)G7_SM2_REG_CONST) ? UMD_SM2_MAX_PS_CONSTS :
                             (msrc.reg_type == (UINT8)G7_SM2_REG_TEMP)  ? UMD_SM2_MAX_TEMPS : 0u;
                if ((UINT)msrc.reg_num > limit || rows > limit - (UINT)msrc.reg_num)
                    return FALSE;
                res[0] = 0.0f;
                res[1] = 0.0f;
                res[2] = 0.0f;
                res[3] = 0.0f;
                for (UINT row = 0u; row < rows; row++) {
                    G7_SM2_SRC rsrc = msrc;
                    rsrc.reg_num = (UINT8)(msrc.reg_num + row);
                    const FLOAT *ms = umd_sm2_fast_read_ps_src(r, eff_consts, v0, v1, tc, rsrc, t1);
                    if (!ms)
                        return FALSE;
                    FLOAT d = s0[0] * ms[0] + s0[1] * ms[1] + s0[2] * ms[2];
                    if (dot_len == 4u)
                        d += s0[3] * ms[3];
                    res[row] = d;
                }
                break;
            }

            default:
                return FALSE;
            }
        }

        if (!umd_sm2_fast_write_ps_dst(r, oc0, &odepth, &oc0_written, &odepth_written,
                                       in->dst, res))
            return FALSE;
    }

    if (!oc0_written && !odepth_written)
        return FALSE;
    out[0] = oc0[0];
    out[1] = oc0[1];
    out[2] = oc0[2];
    out[3] = oc0[3];
    if (out_depth && odepth_written)
        *out_depth = odepth;
    if (out_depth_written)
        *out_depth_written = odepth_written;
    return TRUE;
}
