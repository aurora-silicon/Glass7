/* SPDX-License-Identifier: MIT
 * Translate vs_2_0 / ps_2_0 once. The rasterizer and native program
 * specializer consume the same typed operations and operand metadata. */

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

static inline BOOLEAN umd_sm2_decode_srcmod(UINT raw_mod, UINT8 *out_mod) {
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
    case (UINT)D3DSPSM_ABS:     *out_mod = (UINT8)G7_SM2_SRCMOD_ABS;     return TRUE;
    case (UINT)D3DSPSM_ABSNEG:  *out_mod = (UINT8)G7_SM2_SRCMOD_ABSNEG;  return TRUE;
    default:                    return FALSE;
    }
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

static inline UINT8 umd_sm2_decode_dstmod(UINT tok) {
    UINT8 m = 0u;
    if ((tok & (UINT)D3DSPDM_SATURATE) != 0u)
        m |= (UINT8)G7_SM2_DSTMOD_SAT;
    if ((tok & (UINT)D3DSPDM_PARTIALPRECISION) != 0u)
        m |= (UINT8)G7_SM2_DSTMOD_PP;
    if ((tok & (UINT)D3DSPDM_MSAMPCENTROID) != 0u)
        m |= (UINT8)G7_SM2_DSTMOD_CENTROID;
    return m;
}

/* ---- Unified Front-End Compiler & Validator ---- */

static inline void umd_sm2_set_err(G7_SM2_ERROR *err, G7_SM2_ERR code, UINT word_index) {
    if (err) {
        err->code = code;
        err->word_index = word_index;
    }
}

static BOOLEAN umd_sm2_decode_alu_dst(BOOLEAN is_ps, UINT tok, UINT8 op,
                                      BOOLEAN allow_ps_out, BOOLEAN allow_odepth,
                                      G7_SM2_INFO *info, UINT *opos_wmask,
                                      G7_SM2_DST *out_dst) {
    UINT allowed_mod = (UINT)D3DSPDM_SATURATE | (UINT)D3DSPDM_PARTIALPRECISION;
    if (!umd_ps_validate_dst_bits(tok, allowed_mod))
        return FALSE;
    UINT rt = umd_ps_reg_type(tok);
    UINT rn = umd_ps_reg_num(tok);
    UINT wmask = (tok & (UINT)D3DSP_WRITEMASK_ALL) >> 16u;
    UINT8 dmod = umd_sm2_decode_dstmod(tok);
    if ((dmod & G7_SM2_DSTMOD_SAT) != 0u)
        info->flags |= G7_SM2_FLAG_HAS_SATURATE;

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
        if (rn != 0u)
            return FALSE;
        info->output_mask |= G7_VS_OUT_COLOR0;
        info->ocolor0_wmask |= (UINT8)wmask;
        out_dst->reg_type = (UINT8)G7_SM2_REG_ATTROUT;
        out_dst->reg_num = 0u;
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
    return FALSE;
}

static BOOLEAN umd_sm2_decode_alu_src(BOOLEAN is_ps, UINT tok, G7_SM2_INFO *info,
                                      G7_SM2_SRC *out_src) {
    if (!umd_ps_validate_src_bits(tok))
        return FALSE;
    UINT8 smod = 0u;
    if (!umd_sm2_decode_srcmod(tok & (UINT)D3DSP_SRCMOD_MASK, &smod))
        return FALSE;
    UINT rt = umd_ps_reg_type(tok);
    UINT rn = umd_ps_reg_num(tok);
    UINT8 swz = (UINT8)((tok & (UINT)D3DSP_SWIZZLE_MASK) >> D3DSP_SWIZZLE_SHIFT);

    if (rt == (UINT)D3DSPR_TEMP) {
        if (rn >= UMD_SM2_MAX_TEMPS)
            return FALSE;
        info->temp_read_mask |= (1u << rn);
        out_src->reg_type = (UINT8)G7_SM2_REG_TEMP;
    } else if (rt == (UINT)D3DSPR_CONST) {
        UINT limit = is_ps ? UMD_SM2_MAX_PS_CONSTS : UMD_SM2_MAX_VS_CONSTS;
        if (rn >= limit)
            return FALSE;
        umd_sm2_const_bit_set(info->const_read_bits, rn);
        if (rn > info->max_const_reg)
            info->max_const_reg = rn;
        out_src->reg_type = (UINT8)G7_SM2_REG_CONST;
    } else if (rt == (UINT)D3DSPR_INPUT) {
        if (is_ps) {
            if (rn != 0u || (info->input_mask & G7_SM2_PS_IN_COLOR0) == 0u)
                return FALSE;
        } else {
            if (rn >= UMD_SM2_MAX_VS_INPUTS || (info->input_mask & (1u << rn)) == 0u)
                return FALSE;
        }
        out_src->reg_type = (UINT8)G7_SM2_REG_INPUT;
    } else if (is_ps && rt == (UINT)D3DSPR_TEXTURE) {
        UINT bit = rn < UMD_SM2_MAX_PS_TEX ? G7_SM2_PS_IN_TEX0 << rn : 0u;
        if (rn >= UMD_SM2_MAX_PS_TEX || (info->input_mask & bit) == 0u)
            return FALSE;
        out_src->reg_type = (UINT8)G7_SM2_REG_TEXTURE;
    } else {
        return FALSE;
    }

    out_src->reg_num = (UINT8)rn;
    out_src->swizzle = swz;
    out_src->src_mod = smod;
    return TRUE;
}

static BOOLEAN umd_sm2_decode_matrix_src(BOOLEAN is_ps, UINT tok, UINT rows,
                                         G7_SM2_INFO *info, G7_SM2_SRC *out_src) {
    if (!umd_ps_validate_src_bits(tok))
        return FALSE;
    UINT8 smod = 0u;
    if (!umd_sm2_decode_srcmod(tok & (UINT)D3DSP_SRCMOD_MASK, &smod))
        return FALSE;
    UINT rt = umd_ps_reg_type(tok);
    UINT rn = umd_ps_reg_num(tok);
    UINT8 swz = (UINT8)((tok & (UINT)D3DSP_SWIZZLE_MASK) >> D3DSP_SWIZZLE_SHIFT);

    if (rt == (UINT)D3DSPR_CONST) {
        UINT limit = is_ps ? UMD_SM2_MAX_PS_CONSTS : UMD_SM2_MAX_VS_CONSTS;
        if (rn > limit || rows > limit - rn)
            return FALSE;
        for (UINT r = 0u; r < rows; r++) {
            umd_sm2_const_bit_set(info->const_read_bits, rn + r);
            if (rn + r > info->max_const_reg)
                info->max_const_reg = rn + r;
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
    return TRUE;
}

/* Unified single-pass SM 2.0 validator & compiler.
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
    if (code[0] == (UINT)D3DVS_VERSION(2u, 0u)) {
        if (expected_stage == G7_SM2_STAGE_PS) {
            umd_sm2_set_err(err_out, G7_SM2_ERR_VERSION, 0u);
            return FALSE;
        }
        is_ps = FALSE;
    } else if (code[0] == (UINT)D3DPS_VERSION(2u, 0u)) {
        if (expected_stage == G7_SM2_STAGE_VS) {
            umd_sm2_set_err(err_out, G7_SM2_ERR_VERSION, 0u);
            return FALSE;
        }
        is_ps = TRUE;
    } else {
        umd_sm2_set_err(err_out, G7_SM2_ERR_VERSION, 0u);
        return FALSE;
    }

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

        if ((tok & UMD_PS_INST_RSVD_MASK) != 0u) {
            umd_sm2_set_err(err_out, G7_SM2_ERR_INST_FLAGS, op_word);
            return FALSE;
        }

        UINT inst_len = (tok & (UINT)D3DSI_INSTLENGTH_MASK) >> D3DSI_INSTLENGTH_SHIFT;
        UINT ctrl = tok & (UINT)D3DSP_OPCODESPECIFICCONTROL_MASK;
        if (inst_len > words - idx) {
            umd_sm2_set_err(err_out, G7_SM2_ERR_BOUNDS, op_word);
            return FALSE;
        }

        if (opcode == (UINT)D3DSIO_NOP) {
            if (inst_len != 0u || ctrl != 0u) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word);
                return FALSE;
            }
            continue;
        }

        if (info.total_ops >= UMD_SM2_MAX_INSNS) {
            umd_sm2_set_err(err_out, G7_SM2_ERR_TOO_MANY_INSNS, op_word);
            return FALSE;
        }
        info.total_ops++;

        if (opcode == (UINT)D3DSIO_DCL) {
            if (in_body || inst_len != 2u || ctrl != 0u) {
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
                    if (rn != 0u || (info.input_mask & G7_SM2_PS_IN_COLOR0) != 0u ||
                        dcl_tok != UMD_PS_PARAM_BIT ||
                        !umd_ps_validate_dst_bits(dst_tok, (UINT)D3DSPDM_PARTIALPRECISION |
                                                           (UINT)D3DSPDM_MSAMPCENTROID)) {
                        umd_sm2_set_err(err_out, G7_SM2_ERR_DCL, op_word);
                        return FALSE;
                    }
                    info.input_mask |= G7_SM2_PS_IN_COLOR0;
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
                    if (rn >= UMD_SM2_MAX_PS_SAMPLERS ||
                        (info.ps_sampler_mask & (1u << rn)) != 0u ||
                        dcl_tok != (UMD_PS_PARAM_BIT | (UINT)D3DSTT_2D) ||
                        !umd_ps_validate_dst_bits(dst_tok, (UINT)D3DSPDM_PARTIALPRECISION) ||
                        (dst_tok & (UINT)D3DSP_WRITEMASK_ALL) != (UINT)D3DSP_WRITEMASK_ALL) {
                        umd_sm2_set_err(err_out, G7_SM2_ERR_DCL, op_word);
                        return FALSE;
                    }
                    info.ps_sampler_mask |= (UINT8)(1u << rn);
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
            if (in_body || inst_len != 5u || ctrl != 0u) {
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

        if (!is_ps && (opcode == (UINT)D3DSIO_IF || opcode == (UINT)D3DSIO_ELSE ||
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
            if (prog_out && body_insns < UMD_SM2_MAX_INSNS)
                prog_out->insns[body_insns] = insn;
            body_insns++;
            continue;
        }

        if (is_ps && opcode == (UINT)D3DSIO_TEX) {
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

            if (!umd_sm2_decode_alu_dst(TRUE, dst_tok, (UINT8)G7_SM2_OP_TEXLD,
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
            if (prog_out && body_insns < UMD_SM2_MAX_INSNS)
                prog_out->insns[body_insns] = insn;
            body_insns++;
            continue;
        }

        if (ctrl != 0u) {
            umd_sm2_set_err(err_out, G7_SM2_ERR_INST_FLAGS, op_word);
            return FALSE;
        }

        if (is_ps && opcode == (UINT)D3DSIO_TEXKILL) {
            if (inst_len != 1u) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word);
                return FALSE;
            }
            UINT dst_tok = code[idx++];
            if (!umd_ps_validate_dst_bits(dst_tok, (UINT)D3DSPDM_PARTIALPRECISION)) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
                return FALSE;
            }
            UINT rt = umd_ps_reg_type(dst_tok);
            UINT rn = umd_ps_reg_num(dst_tok);
            if (rt == (UINT)D3DSPR_TEXTURE) {
                UINT bit = rn < UMD_SM2_MAX_PS_TEX ? G7_SM2_PS_IN_TEX0 << rn : 0u;
                if (rn >= UMD_SM2_MAX_PS_TEX || (info.input_mask & bit) == 0u) {
                    umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
                    return FALSE;
                }
                insn.src[0].reg_type = (UINT8)G7_SM2_REG_TEXTURE;
            } else if (rt == (UINT)D3DSPR_TEMP) {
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
            if (prog_out && body_insns < UMD_SM2_MAX_INSNS)
                prog_out->insns[body_insns] = insn;
            body_insns++;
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
        case (UINT)D3DSIO_DP2ADD:
            if (!is_ps) { umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word); return FALSE; }
            ir_op = (UINT8)G7_SM2_OP_DP2ADD; src_cnt = 3u;
            break;
        case (UINT)D3DSIO_SGN:
            if (is_ps) { umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word); return FALSE; }
            ir_op = (UINT8)G7_SM2_OP_SGN; src_cnt = 3u; nonlinear = TRUE;
            break;
        case (UINT)D3DSIO_SINCOS:
            ir_op = (UINT8)G7_SM2_OP_SINCOS; src_cnt = 3u; allow_odepth = FALSE; restrict_xy = TRUE; nonlinear = TRUE;
            break;

        default:
            umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word);
            return FALSE;
        }

        if (inst_len != src_cnt + 1u) {
            umd_sm2_set_err(err_out, G7_SM2_ERR_OPCODE, op_word);
            return FALSE;
        }
        if (restrict_xy && (code[idx] & ((UINT)D3DSP_WRITEMASK_2 | (UINT)D3DSP_WRITEMASK_3)) != 0u) {
            umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
            return FALSE;
        }
        if (!umd_sm2_decode_alu_dst(is_ps, code[idx], ir_op, TRUE, allow_odepth,
                                    &info, &opos_wmask, &insn.dst)) {
            umd_sm2_set_err(err_out, G7_SM2_ERR_DST, op_word);
            return FALSE;
        }
        for (UINT s = 0u; s < src_cnt; s++) {
            BOOLEAN ok;
            if (is_matrix && s == 1u)
                ok = umd_sm2_decode_matrix_src(is_ps, code[idx + 1u + s],
                                               umd_sm2_op_matrix_rows(ir_op),
                                               &info, &insn.src[s]);
            else
                ok = umd_sm2_decode_alu_src(is_ps, code[idx + 1u + s], &info, &insn.src[s]);
            if (!ok) {
                umd_sm2_set_err(err_out, G7_SM2_ERR_SRC, op_word);
                return FALSE;
            }
        }

        if (nonlinear)
            info.flags |= G7_SM2_FLAG_HAS_NONLINEAR_OP;
        if (is_matrix)
            info.flags |= G7_SM2_FLAG_HAS_MATRIX_OP;

        insn.op = ir_op;
        insn.src_count = (UINT8)src_cnt;
        insn.flags = G7_SM2_INSN_HAS_DST;
        if (prog_out && body_insns < UMD_SM2_MAX_INSNS)
            prog_out->insns[body_insns] = insn;
        body_insns++;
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

static inline BOOLEAN umd_sm2_ir_read_vs_src(const G7_SM2_PROGRAM *prog,
                                             const FLOAT r[UMD_SM2_MAX_TEMPS][4],
                                             const FLOAT v_in[UMD_SM2_MAX_VS_INPUTS][4],
                                             const FLOAT constants[UMD_SM2_MAX_VS_CONSTS][4],
                                             G7_SM2_SRC src,
                                             FLOAT out[4]) {
    static const FLOAT zero4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    const FLOAT *base = zero4;

    switch (src.reg_type) {
    case G7_SM2_REG_TEMP:
        if (src.reg_num >= UMD_SM2_MAX_TEMPS)
            return FALSE;
        base = r[src.reg_num];
        break;
    case G7_SM2_REG_INPUT:
        if (src.reg_num >= UMD_SM2_MAX_VS_INPUTS)
            return FALSE;
        base = v_in ? v_in[src.reg_num] : zero4;
        break;
    case G7_SM2_REG_CONST: {
        UINT rn = src.reg_num;
        if (rn >= UMD_SM2_MAX_VS_CONSTS)
            return FALSE;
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
        if (dst.reg_num != 0u)
            return FALSE;
        ptr = out->color;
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
    umd_zero(r, sizeof(r));

    out->pos[0] = 0.0f; out->pos[1] = 0.0f; out->pos[2] = 0.0f; out->pos[3] = 1.0f;
    out->color[0] = 1.0f; out->color[1] = 1.0f; out->color[2] = 1.0f; out->color[3] = 1.0f;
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
        case G7_SM2_OP_MOV:
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = s0[c];
            break;

        case G7_SM2_OP_ADD:
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[1], s1))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = s0[c] + s1[c];
            break;

        case G7_SM2_OP_SUB:
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[1], s1))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = s0[c] - s1[c];
            break;

        case G7_SM2_OP_MUL:
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[1], s1))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = s0[c] * s1[c];
            break;

        case G7_SM2_OP_MAD:
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[1], s1) ||
                !umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[2], s2))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = s0[c] * s1[c] + s2[c];
            break;

        case G7_SM2_OP_DP3: {
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[1], s1))
                return FALSE;
            FLOAT d = s0[0] * s1[0] + s0[1] * s1[1] + s0[2] * s1[2];
            res[0] = res[1] = res[2] = res[3] = d;
            break;
        }

        case G7_SM2_OP_DP4: {
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[1], s1))
                return FALSE;
            FLOAT d = s0[0] * s1[0] + s0[1] * s1[1] + s0[2] * s1[2] + s0[3] * s1[3];
            res[0] = res[1] = res[2] = res[3] = d;
            break;
        }

        case G7_SM2_OP_MIN:
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[1], s1))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = (s0[c] < s1[c]) ? s0[c] : s1[c];
            break;

        case G7_SM2_OP_MAX:
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[1], s1))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = (s0[c] >= s1[c]) ? s0[c] : s1[c];
            break;

        case G7_SM2_OP_SLT:
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[1], s1))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = (s0[c] < s1[c]) ? 1.0f : 0.0f;
            break;

        case G7_SM2_OP_SGE:
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[1], s1))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = (s0[c] >= s1[c]) ? 1.0f : 0.0f;
            break;

        case G7_SM2_OP_LRP:
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[1], s1) ||
                !umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[2], s2))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = s0[c] * (s1[c] - s2[c]) + s2[c];
            break;

        case G7_SM2_OP_SGN:
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++)
                res[c] = (s0[c] < 0.0f) ? -1.0f : ((s0[c] > 0.0f) ? 1.0f : 0.0f);
            break;

        case G7_SM2_OP_FRC:
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = umd_ps_frc(s0[c]);
            break;

        case G7_SM2_OP_ABS:
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = umd_ps_abs(s0[c]);
            break;

        case G7_SM2_OP_RCP:
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0))
                return FALSE;
            if (G7_SM2_SWZ_IS_REP(in->src[0].swizzle)) {
                FLOAT v = umd_ps_rcp(s0[0]);
                res[0] = res[1] = res[2] = res[3] = v;
            } else {
                for (UINT c = 0u; c < 4u; c++) res[c] = umd_ps_rcp(s0[c]);
            }
            break;

        case G7_SM2_OP_RSQ:
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0))
                return FALSE;
            if (G7_SM2_SWZ_IS_REP(in->src[0].swizzle)) {
                FLOAT v = umd_ps_rsq(s0[0]);
                res[0] = res[1] = res[2] = res[3] = v;
            } else {
                for (UINT c = 0u; c < 4u; c++) res[c] = umd_ps_rsq(s0[c]);
            }
            break;

        case G7_SM2_OP_EXP:
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0))
                return FALSE;
            if (G7_SM2_SWZ_IS_REP(in->src[0].swizzle)) {
                FLOAT v = umd_ps_exp2(s0[0]);
                res[0] = res[1] = res[2] = res[3] = v;
            } else {
                for (UINT c = 0u; c < 4u; c++) res[c] = umd_ps_exp2(s0[c]);
            }
            break;

        case G7_SM2_OP_EXPP: {
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0))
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
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0))
                return FALSE;
            if (G7_SM2_SWZ_IS_REP(in->src[0].swizzle)) {
                FLOAT v = umd_ps_log2(s0[0]);
                res[0] = res[1] = res[2] = res[3] = v;
            } else {
                for (UINT c = 0u; c < 4u; c++) res[c] = umd_ps_log2(s0[c]);
            }
            break;

        case G7_SM2_OP_POW:
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[1], s1))
                return FALSE;
            if (G7_SM2_SWZ_IS_REP(in->src[0].swizzle) && G7_SM2_SWZ_IS_REP(in->src[1].swizzle)) {
                FLOAT v = umd_ps_pow(s0[0], s1[0]);
                res[0] = res[1] = res[2] = res[3] = v;
            } else {
                for (UINT c = 0u; c < 4u; c++) res[c] = umd_ps_pow(s0[c], s1[c]);
            }
            break;

        case G7_SM2_OP_NRM: {
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0))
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
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[1], s1))
                return FALSE;
            res[0] = s0[1] * s1[2] - s0[2] * s1[1];
            res[1] = s0[2] * s1[0] - s0[0] * s1[2];
            res[2] = s0[0] * s1[1] - s0[1] * s1[0];
            res[3] = 0.0f;
            break;

        case G7_SM2_OP_DST:
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0) ||
                !umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[1], s1))
                return FALSE;
            res[0] = 1.0f;
            res[1] = s0[1] * s1[1];
            res[2] = s0[2];
            res[3] = s1[3];
            break;

        case G7_SM2_OP_LIT: {
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0))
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
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0))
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
            if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, in->src[0], s0))
                return FALSE;
            UINT rows = umd_sm2_op_matrix_rows(in->op);
            UINT dot_len = umd_sm2_op_matrix_dot_len(in->op);
            G7_SM2_SRC msrc = in->src[1];
            UINT limit = (msrc.reg_type == G7_SM2_REG_CONST) ? UMD_SM2_MAX_VS_CONSTS :
                         (msrc.reg_type == G7_SM2_REG_TEMP)  ? UMD_SM2_MAX_TEMPS : 0u;
            if ((UINT)msrc.reg_num > limit || rows > limit - (UINT)msrc.reg_num)
                return FALSE;
            res[0] = res[1] = res[2] = res[3] = 0.0f;
            for (UINT row = 0u; row < rows; row++) {
                G7_SM2_SRC rsrc = msrc;
                rsrc.reg_num = (UINT8)(msrc.reg_num + row);
                if (!umd_sm2_ir_read_vs_src(prog, r, v_in, constants, rsrc, s1))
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
        if (src.reg_num != 0u)
            return FALSE;
        base = v0_in;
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

    for (UINT c = 0u; c < 4u; c++) {
        UINT lane = G7_SM2_SWZ_LANE(src.swizzle, c);
        FLOAT raw = base[lane];
        FLOAT k = 1.0f;
        if (!umd_sm2_apply_srcmod_scalar(src.src_mod, raw, &dst_v[c], &k))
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
        ps_out->odepth = sat ? umd_ps_sat(val[0]) : val[0];
        ps_out->odepth_written = TRUE;
        return TRUE;
    } else {
        return FALSE;
    }

    for (UINT c = 0u; c < 4u; c++) {
        if ((dst.write_mask & (1u << c)) == 0u)
            continue;
        FLOAT v = val[c];
        ptr[c] = sat ? umd_ps_sat(v) : v;
        if (ptr_dx) {
            if (!dval_x || !dval_y || (sat && (!(v > 0.0f) || v >= 1.0f))) {
                ptr_dx[c] = 0.0f;
                ptr_dy[c] = 0.0f;
            } else {
                ptr_dx[c] = umd_ps_clean_d(dval_x[c]);
                ptr_dy[c] = umd_ps_clean_d(dval_y[c]);
            }
        }
    }
    return TRUE;
}

static BOOLEAN umd_sm2_exec_ps_impl(
    const G7_SM2_PROGRAM *prog,
    const FLOAT constants[UMD_SM2_MAX_PS_CONSTS][4],
    const FLOAT color[4],
    const FLOAT texcoord[UMD_SM2_TEX_COMPONENTS],
    const FLOAT texcoord_dx[UMD_SM2_TEX_COMPONENTS],
    const FLOAT texcoord_dy[UMD_SM2_TEX_COMPONENTS],
    void *ctx,
    void (*sample)(void *, UINT, FLOAT, FLOAT, FLOAT, FLOAT, FLOAT, FLOAT, FLOAT, FLOAT[4]),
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
    FLOAT t0_in[UMD_SM2_TEX_COMPONENTS] = {0};
    FLOAT t0_dx_in[UMD_SM2_TEX_COMPONENTS] = {0};
    FLOAT t0_dy_in[UMD_SM2_TEX_COMPONENTS] = {0};
    for (UINT i = 0; i < UMD_SM2_MAX_PS_TEX; ++i)
        t0_in[4 * i + 3] = 1.0f;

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
    if (texcoord) {
        for (UINT i = 0u; i < UMD_SM2_TEX_COMPONENTS; i++) t0_in[i] = texcoord[i];
    }

    for (UINT i = 0u; i < prog->insn_count; i++) {
        const G7_SM2_INSN *in = &prog->insns[i];
        if (in->op == G7_SM2_OP_NOP)
            continue;

        if (in->op == G7_SM2_OP_TEXLD) {
            FLOAT coord[4], dcoord_x[4], dcoord_y[4];
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], coord, dcoord_x, dcoord_y))
                return FALSE;
            if (in->src[1].reg_type != G7_SM2_REG_SAMPLER ||
                in->src[1].reg_num >= UMD_SM2_MAX_PS_SAMPLERS)
                return FALSE;

            FLOAT u = coord[0], v = coord[1];
            FLOAT du_dx = need_deriv ? dcoord_x[0] : 0.0f;
            FLOAT dv_dx = need_deriv ? dcoord_x[1] : 0.0f;
            FLOAT du_dy = need_deriv ? dcoord_y[0] : 0.0f;
            FLOAT dv_dy = need_deriv ? dcoord_y[1] : 0.0f;
            FLOAT lod_bias = (in->ctrl == G7_SM2_TEXLD_BIAS) ? coord[3] : 0.0f;

            if (in->ctrl == G7_SM2_TEXLD_PROJECT) {
                if (umd_ps_is_zero(coord[3]) || !umd_sm2_is_finite(coord[3])) {
                    u = 0.0f; v = 0.0f;
                    du_dx = dv_dx = du_dy = dv_dy = 0.0f;
                } else {
                    double inv_w = 1.0 / (double)coord[3];
                    double ud = (double)u * inv_w;
                    double vd = (double)v * inv_w;
                    u = (FLOAT)ud;
                    v = (FLOAT)vd;
                    if (need_deriv) {
                        du_dx = umd_ps_clean_d((FLOAT)(((double)dcoord_x[0] - ud * (double)dcoord_x[3]) * inv_w));
                        dv_dx = umd_ps_clean_d((FLOAT)(((double)dcoord_x[1] - vd * (double)dcoord_x[3]) * inv_w));
                        du_dy = umd_ps_clean_d((FLOAT)(((double)dcoord_y[0] - ud * (double)dcoord_y[3]) * inv_w));
                        dv_dy = umd_ps_clean_d((FLOAT)(((double)dcoord_y[1] - vd * (double)dcoord_y[3]) * inv_w));
                    }
                }
            }

            FLOAT tex[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
            if (sample)
                sample(ctx, in->src[1].reg_num, u, v, du_dx, dv_dx, du_dy, dv_dy, lod_bias, tex);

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
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) {
                res[c] = s0[c];
                if (need_deriv) { dres_x[c] = ds0_x[c]; dres_y[c] = ds0_y[c]; }
            }
            break;

        case G7_SM2_OP_ADD:
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[1], s1, ds1_x, ds1_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) {
                res[c] = s0[c] + s1[c];
                if (need_deriv) { dres_x[c] = ds0_x[c] + ds1_x[c]; dres_y[c] = ds0_y[c] + ds1_y[c]; }
            }
            break;

        case G7_SM2_OP_SUB:
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[1], s1, ds1_x, ds1_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) {
                res[c] = s0[c] - s1[c];
                if (need_deriv) { dres_x[c] = ds0_x[c] - ds1_x[c]; dres_y[c] = ds0_y[c] - ds1_y[c]; }
            }
            break;

        case G7_SM2_OP_MUL:
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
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
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[1], s1, ds1_x, ds1_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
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
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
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
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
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
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[1], s1, ds1_x, ds1_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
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
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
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
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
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
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[1], s1, ds1_x, ds1_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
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
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[1], s1, ds1_x, ds1_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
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

        case G7_SM2_OP_FRC:
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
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
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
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
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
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
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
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
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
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
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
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
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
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
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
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
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
                                        t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                        in->src[0], s0, ds0_x, ds0_y) ||
                !umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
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
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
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
            if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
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
            dres_x[0] = dres_x[1] = dres_x[2] = dres_x[3] = 0.0f;
            dres_y[0] = dres_y[1] = dres_y[2] = dres_y[3] = 0.0f;
            for (UINT row = 0u; row < rows; row++) {
                G7_SM2_SRC rsrc = msrc;
                rsrc.reg_num = (UINT8)(msrc.reg_num + row);
                if (!umd_sm2_ir_read_ps_src(prog, r, r_dx, r_dy, constants, v0_in,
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
    const FLOAT texcoord[UMD_SM2_TEX_COMPONENTS],
    const FLOAT texcoord_dx[UMD_SM2_TEX_COMPONENTS],
    const FLOAT texcoord_dy[UMD_SM2_TEX_COMPONENTS],
    void *ctx,
    void (*sample)(void *, UINT, FLOAT, FLOAT, FLOAT, FLOAT, FLOAT, FLOAT, FLOAT, FLOAT[4]),
    FLOAT out[4],
    FLOAT *out_depth,
    BOOLEAN *out_depth_written,
    BOOLEAN *discard) {
    return umd_sm2_exec_ps_impl(prog, constants, color, texcoord, texcoord_dx, texcoord_dy,
                                ctx, sample, out, out_depth, out_depth_written, discard);
}
