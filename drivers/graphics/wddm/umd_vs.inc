/* Bounded D3D9 vs_2_0 floating-point software vertex shader validator and interpreter.
 *
 * Included directly after umd_ps.inc under G7_LAB_PS20 in umd.c. Freestanding
 * (zero CRT/libm calls, zero heap allocations per vertex, <1 KiB stack frame),
 * reusing the IEEE-754 helpers from umd_ps.inc. See umd_vs_failure_modes.md.
 */

#define UMD_VS_MAX_WORDS   16384u
#define UMD_VS_MAX_INSNS   256u
#define UMD_VS_MAX_TEMPS   12u
#define UMD_VS_MAX_INPUTS  G7_MAX_VS_INPUTS
#define UMD_VS_MAX_CONSTS  G7_MAX_VS_CONSTS
#define UMD_VS_MAX_DEFS    G7_MAX_VS_DEFS

typedef struct {
    FLOAT pos[4];
    FLOAT color[4];
    FLOAT tex0[4];
    FLOAT tex1[4];
    FLOAT fog;
} G7_VS_OUT;

static INT umd_vs_floor_to_int(FLOAT x) {
    INT i = (INT)x;
    return ((FLOAT)i > x) ? (i - 1) : i;
}

static BOOLEAN umd_vs_validate_alu_dst(UINT tok, UINT *opos_wmask, UINT *out_mask) {
    UINT allowed_mod = (UINT)D3DSPDM_SATURATE | (UINT)D3DSPDM_PARTIALPRECISION;
    if (!umd_ps_validate_dst_bits(tok, allowed_mod))
        return FALSE;
    UINT rt = umd_ps_reg_type(tok);
    UINT rn = umd_ps_reg_num(tok);
    UINT wmask = (tok & (UINT)D3DSP_WRITEMASK_ALL) >> 16u;

    if (rt == (UINT)D3DSPR_TEMP)
        return (rn < UMD_VS_MAX_TEMPS) ? TRUE : FALSE;
    if (rt == (UINT)D3DSPR_RASTOUT) {
        if (rn == (UINT)D3DSRO_POSITION) {
            if (opos_wmask)
                *opos_wmask |= wmask;
            if (out_mask)
                *out_mask |= G7_VS_OUT_POS;
            return TRUE;
        }
        if (rn == (UINT)D3DSRO_FOG) {
            if (out_mask)
                *out_mask |= G7_VS_OUT_FOG;
            return TRUE;
        }
        return FALSE; /* D3DSRO_POINT_SIZE unsupported */
    }
    if (rt == (UINT)D3DSPR_ATTROUT) {
        if (rn == 0u) {
            if (out_mask)
                *out_mask |= G7_VS_OUT_COLOR0;
            return TRUE;
        }
        return FALSE; /* oD1 specular unsupported */
    }
    if (rt == (UINT)D3DSPR_TEXCRDOUT) {
        if (rn == 0u) {
            if (out_mask)
                *out_mask |= G7_VS_OUT_TEX0;
            return TRUE;
        }
        if (rn == 1u) {
            if (out_mask)
                *out_mask |= G7_VS_OUT_TEX1;
            return TRUE;
        }
        return FALSE; /* oT2..oT7 unsupported */
    }
    return FALSE;
}

static BOOLEAN umd_vs_validate_alu_src(UINT tok, UINT dcl_mask) {
    if (!umd_ps_validate_src_bits(tok))
        return FALSE;
    UINT rt = umd_ps_reg_type(tok);
    UINT rn = umd_ps_reg_num(tok);
    switch (rt) {
    case (UINT)D3DSPR_TEMP:
        return (rn < UMD_VS_MAX_TEMPS) ? TRUE : FALSE;
    case (UINT)D3DSPR_CONST:
        return (rn < UMD_VS_MAX_CONSTS) ? TRUE : FALSE;
    case (UINT)D3DSPR_INPUT:
        return (rn < UMD_VS_MAX_INPUTS && (dcl_mask & (1u << rn)) != 0u) ? TRUE : FALSE;
    default:
        return FALSE;
    }
}

static BOOLEAN umd_vs_validate_matrix_src(UINT tok, UINT rows) {
    if (!umd_ps_validate_src_bits(tok))
        return FALSE;
    UINT rt = umd_ps_reg_type(tok);
    UINT rn = umd_ps_reg_num(tok);
    if (rt == (UINT)D3DSPR_CONST)
        return (rn <= UMD_VS_MAX_CONSTS && rows <= UMD_VS_MAX_CONSTS - rn) ? TRUE : FALSE;
    if (rt == (UINT)D3DSPR_TEMP)
        return (rn <= UMD_VS_MAX_TEMPS && rows <= UMD_VS_MAX_TEMPS - rn) ? TRUE : FALSE;
    return FALSE;
}

/* Validate vs_2_0 token stream upfront and populate parsed dcl/def metadata in vs. */
static BOOLEAN umd_vs_validate_and_parse(G7_VERTEX_SHADER *vs) {
    if (!vs || vs->words < 2u || vs->words > UMD_VS_MAX_WORDS)
        return FALSE;
    const UINT *code = vs->code;
    UINT words = vs->words;
    if (code[0] != (UINT)D3DVS_VERSION(2u, 0u))
        return FALSE;

    UINT dcl_mask = 0u;
    UINT def_count = 0u;
    UINT output_mask = 0u;
    UINT opos_wmask = 0u;
    UINT before_if = 0, then_mask = 0;
    BOOLEAN in_if = FALSE, in_else = FALSE;
    BOOLEAN in_body = FALSE;
    UINT insns = 0u;
    UINT idx = 1u;

    umd_zero(vs->dcls, sizeof(vs->dcls));
    umd_zero(vs->defs, sizeof(vs->defs));

    while (idx < words) {
        UINT tok = code[idx++];
        if (tok == (UINT)D3DVS_END()) {
            if (in_if || idx != words || (opos_wmask & 0x0Fu) != 0x0Fu)
                return FALSE;
            vs->dcl_mask = dcl_mask;
            vs->def_count = def_count;
            vs->output_mask = output_mask;
            return TRUE;
        }

        UINT opcode = tok & (UINT)D3DSI_OPCODE_MASK;
        if (opcode == (UINT)D3DSIO_COMMENT) {
            if ((tok & UMD_PS_PARAM_BIT) != 0u)
                return FALSE;
            UINT cwords = (tok & (UINT)D3DSI_COMMENTSIZE_MASK) >> D3DSI_COMMENTSIZE_SHIFT;
            if (cwords > words - idx)
                return FALSE;
            idx += cwords;
            continue;
        }

        if ((tok & UMD_PS_INST_RSVD_MASK) != 0u)
            return FALSE;

        UINT inst_len = (tok & (UINT)D3DSI_INSTLENGTH_MASK) >> D3DSI_INSTLENGTH_SHIFT;
        UINT ctrl = tok & (UINT)D3DSP_OPCODESPECIFICCONTROL_MASK;
        if (inst_len > words - idx || ctrl != 0u)
            return FALSE;

        if (opcode == (UINT)D3DSIO_NOP) {
            if (inst_len != 0u)
                return FALSE;
            continue;
        }

        if (insns >= UMD_VS_MAX_INSNS)
            return FALSE;
        insns++;

        if (opcode == (UINT)D3DSIO_DCL) {
            if (in_body || inst_len != 2u)
                return FALSE;
            UINT dcl_tok = code[idx];
            UINT dst_tok = code[idx + 1u];
            idx += 2u;

            if ((dcl_tok & UMD_PS_PARAM_BIT) == 0u)
                return FALSE;
            if ((dcl_tok & ~(UMD_PS_PARAM_BIT | (UINT)D3DSP_DCL_USAGE_MASK |
                             (UINT)D3DSP_DCL_USAGEINDEX_MASK)) != 0u)
                return FALSE;
            UINT usage = (dcl_tok & (UINT)D3DSP_DCL_USAGE_MASK) >> D3DSP_DCL_USAGE_SHIFT;
            UINT usage_index =
                (dcl_tok & (UINT)D3DSP_DCL_USAGEINDEX_MASK) >> D3DSP_DCL_USAGEINDEX_SHIFT;
            if (usage > (UINT)MAXD3DDECLUSAGE || usage == (UINT)D3DDECLUSAGE_POSITIONT ||
                usage_index > (UINT)MAXD3DDECLUSAGEINDEX)
                return FALSE;

            if (!umd_ps_validate_dst_bits(dst_tok, (UINT)D3DSPDM_PARTIALPRECISION))
                return FALSE;
            if (umd_ps_reg_type(dst_tok) != (UINT)D3DSPR_INPUT)
                return FALSE;
            UINT rn = umd_ps_reg_num(dst_tok);
            if (rn >= UMD_VS_MAX_INPUTS || (dcl_mask & (1u << rn)) != 0u)
                return FALSE;
            for (UINT prev = 0u; prev < UMD_VS_MAX_INPUTS; prev++) {
                if (vs->dcls[prev].present &&
                    vs->dcls[prev].usage == (UCHAR)usage &&
                    vs->dcls[prev].usage_index == (UCHAR)usage_index)
                    return FALSE;
            }
            dcl_mask |= (1u << rn);
            vs->dcls[rn].usage = (UCHAR)usage;
            vs->dcls[rn].usage_index = (UCHAR)usage_index;
            vs->dcls[rn].write_mask = (UCHAR)((dst_tok & (UINT)D3DSP_WRITEMASK_ALL) >> 16u);
            vs->dcls[rn].present = TRUE;
            continue;
        }

        if (opcode == (UINT)D3DSIO_DEF) {
            if (in_body || inst_len != 5u)
                return FALSE;
            UINT dst_tok = code[idx];
            if (!umd_ps_validate_dst_bits(dst_tok, 0u) ||
                (dst_tok & (UINT)D3DSP_WRITEMASK_ALL) != (UINT)D3DSP_WRITEMASK_ALL ||
                umd_ps_reg_type(dst_tok) != (UINT)D3DSPR_CONST)
                return FALSE;
            UINT rn = umd_ps_reg_num(dst_tok);
            if (rn >= UMD_VS_MAX_CONSTS || def_count >= UMD_VS_MAX_DEFS)
                return FALSE;
            for (UINT d = 0u; d < def_count; d++) {
                if (vs->defs[d].reg == rn)
                    return FALSE;
            }
            vs->defs[def_count].reg = rn;
            vs->defs[def_count].val[0] = umd_ps_u2f(code[idx + 1u]);
            vs->defs[def_count].val[1] = umd_ps_u2f(code[idx + 2u]);
            vs->defs[def_count].val[2] = umd_ps_u2f(code[idx + 3u]);
            vs->defs[def_count].val[3] = umd_ps_u2f(code[idx + 4u]);
            def_count++;
            idx += 5u;
            continue;
        }

        in_body = TRUE;

        switch (opcode) {
        /* vs_2_0 static flow depth one. Require a complete oPos on
         * every path, including the implicit false path without ELSE. */
        case D3DSIO_IF:
            if (in_if || inst_len != 1u || !umd_ps_validate_src_bits(code[idx]) ||
                umd_ps_reg_type(code[idx]) != D3DSPR_CONSTBOOL ||
                umd_ps_reg_num(code[idx]) >= 16u || (code[idx] & D3DSP_SRCMOD_MASK))
                return FALSE;
            before_if = opos_wmask;
            in_if = TRUE;
            in_else = FALSE;
            ++idx;
            break;
        case D3DSIO_ELSE:
            if (!in_if || in_else || inst_len) return FALSE;
            then_mask = opos_wmask;
            opos_wmask = before_if;
            in_else = TRUE;
            break;
        case D3DSIO_ENDIF:
            if (!in_if || inst_len) return FALSE;
            opos_wmask &= in_else ? then_mask : before_if;
            in_if = FALSE;
            break;
        /* Unary ALU (dst, src0) */
        case (UINT)D3DSIO_MOV:
        case (UINT)D3DSIO_RCP:
        case (UINT)D3DSIO_RSQ:
        case (UINT)D3DSIO_EXP:
        case (UINT)D3DSIO_EXPP:
        case (UINT)D3DSIO_LOG:
        case (UINT)D3DSIO_LOGP:
        case (UINT)D3DSIO_FRC:
        case (UINT)D3DSIO_ABS:
        case (UINT)D3DSIO_NRM:
        case (UINT)D3DSIO_LIT:
            if (inst_len != 2u)
                return FALSE;
            if (!umd_vs_validate_alu_dst(code[idx], &opos_wmask, &output_mask) ||
                !umd_vs_validate_alu_src(code[idx + 1u], dcl_mask))
                return FALSE;
            idx += 2u;
            break;

        /* Binary ALU (dst, src0, src1) */
        case (UINT)D3DSIO_ADD:
        case (UINT)D3DSIO_SUB:
        case (UINT)D3DSIO_MUL:
        case (UINT)D3DSIO_DP3:
        case (UINT)D3DSIO_DP4:
        case (UINT)D3DSIO_MIN:
        case (UINT)D3DSIO_MAX:
        case (UINT)D3DSIO_SLT:
        case (UINT)D3DSIO_SGE:
        case (UINT)D3DSIO_POW:
        case (UINT)D3DSIO_CRS:
        case (UINT)D3DSIO_DST:
            if (inst_len != 3u)
                return FALSE;
            if (!umd_vs_validate_alu_dst(code[idx], &opos_wmask, &output_mask) ||
                !umd_vs_validate_alu_src(code[idx + 1u], dcl_mask) ||
                !umd_vs_validate_alu_src(code[idx + 2u], dcl_mask))
                return FALSE;
            idx += 3u;
            break;

        /* Matrix-vector multiply macros (dst, src0, src1_base) */
        case (UINT)D3DSIO_M4x4:
        case (UINT)D3DSIO_M4x3:
        case (UINT)D3DSIO_M3x4:
        case (UINT)D3DSIO_M3x3:
        case (UINT)D3DSIO_M3x2:
            if (inst_len != 3u)
                return FALSE;
            if (!umd_vs_validate_alu_dst(code[idx], &opos_wmask, &output_mask) ||
                !umd_vs_validate_alu_src(code[idx + 1u], dcl_mask) ||
                !umd_vs_validate_matrix_src(code[idx + 2u], umd_ps_matrix_rows(opcode)))
                return FALSE;
            idx += 3u;
            break;

        /* Ternary ALU (dst, src0, src1, src2) */
        case (UINT)D3DSIO_MAD:
        case (UINT)D3DSIO_LRP:
        case (UINT)D3DSIO_SGN:
            if (inst_len != 4u)
                return FALSE;
            if (!umd_vs_validate_alu_dst(code[idx], &opos_wmask, &output_mask) ||
                !umd_vs_validate_alu_src(code[idx + 1u], dcl_mask) ||
                !umd_vs_validate_alu_src(code[idx + 2u], dcl_mask) ||
                !umd_vs_validate_alu_src(code[idx + 3u], dcl_mask))
                return FALSE;
            idx += 4u;
            break;

        /* vs_2_0 sincos (dst.{x|y|xy}, src0, src1, src2) */
        case (UINT)D3DSIO_SINCOS:
            if (inst_len != 4u)
                return FALSE;
            if (!umd_vs_validate_alu_dst(code[idx], &opos_wmask, &output_mask) ||
                (code[idx] & ((UINT)D3DSP_WRITEMASK_2 | (UINT)D3DSP_WRITEMASK_3)) != 0u ||
                !umd_vs_validate_alu_src(code[idx + 1u], dcl_mask) ||
                !umd_vs_validate_alu_src(code[idx + 2u], dcl_mask) ||
                !umd_vs_validate_alu_src(code[idx + 3u], dcl_mask))
                return FALSE;
            idx += 4u;
            break;

        default:
            return FALSE;
        }
    }

    return FALSE;
}

static BOOLEAN umd_vs_read_src(const G7_VERTEX_SHADER *vs,
                               const FLOAT r[UMD_VS_MAX_TEMPS][4],
                               const FLOAT v_in[UMD_VS_MAX_INPUTS][4],
                               const FLOAT constants[UMD_VS_MAX_CONSTS][4],
                               UINT tok,
                               FLOAT out[4]) {
    static const FLOAT zero4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    const FLOAT *base = zero4;
    UINT rt = umd_ps_reg_type(tok);
    UINT rn = umd_ps_reg_num(tok);

    switch (rt) {
    case (UINT)D3DSPR_TEMP:
        if (rn >= UMD_VS_MAX_TEMPS)
            return FALSE;
        base = r[rn];
        break;
    case (UINT)D3DSPR_INPUT:
        if (rn >= UMD_VS_MAX_INPUTS)
            return FALSE;
        base = v_in[rn];
        break;
    case (UINT)D3DSPR_CONST:
        if (rn >= UMD_VS_MAX_CONSTS)
            return FALSE;
        base = constants ? constants[rn] : zero4;
        if (vs->def_count != 0u) {
            for (UINT d = 0u; d < vs->def_count; d++) {
                if (vs->defs[d].reg == rn) {
                    base = vs->defs[d].val;
                    break;
                }
            }
        }
        break;
    default:
        return FALSE;
    }

    UINT swz = (tok & (UINT)D3DSP_SWIZZLE_MASK) >> D3DSP_SWIZZLE_SHIFT;
    UINT mod = tok & (UINT)D3DSP_SRCMOD_MASK;
    for (UINT c = 0u; c < 4u; c++) {
        FLOAT val = base[(swz >> (c * 2u)) & 3u];
        switch (mod) {
        case (UINT)D3DSPSM_NONE:    break;
        case (UINT)D3DSPSM_NEG:     val = -val; break;
        case (UINT)D3DSPSM_BIAS:    val = val - 0.5f; break;
        case (UINT)D3DSPSM_BIASNEG: val = -(val - 0.5f); break;
        case (UINT)D3DSPSM_SIGN:    val = 2.0f * (val - 0.5f); break;
        case (UINT)D3DSPSM_SIGNNEG: val = -2.0f * (val - 0.5f); break;
        case (UINT)D3DSPSM_COMP:    val = 1.0f - val; break;
        case (UINT)D3DSPSM_X2:      val = 2.0f * val; break;
        case (UINT)D3DSPSM_X2NEG:   val = -2.0f * val; break;
        case (UINT)D3DSPSM_ABS:     val = umd_ps_abs(val); break;
        case (UINT)D3DSPSM_ABSNEG:  val = -umd_ps_abs(val); break;
        default:                    return FALSE;
        }
        out[c] = val;
    }
    return TRUE;
}

static BOOLEAN umd_vs_write_dst(FLOAT r[UMD_VS_MAX_TEMPS][4],
                                G7_VS_OUT *out,
                                UINT tok,
                                const FLOAT val[4]) {
    UINT rt = umd_ps_reg_type(tok);
    UINT rn = umd_ps_reg_num(tok);
    UINT wmask = (tok & (UINT)D3DSP_WRITEMASK_ALL) >> 16u;
    BOOLEAN sat = ((tok & (UINT)D3DSPDM_SATURATE) != 0u) ? TRUE : FALSE;
    FLOAT *dst = NULL;

    if (rt == (UINT)D3DSPR_TEMP) {
        if (rn >= UMD_VS_MAX_TEMPS)
            return FALSE;
        dst = r[rn];
    } else if (rt == (UINT)D3DSPR_RASTOUT) {
        if (rn == (UINT)D3DSRO_POSITION) {
            dst = out->pos;
        } else if (rn == (UINT)D3DSRO_FOG) {
            FLOAT f = sat ? umd_ps_sat(val[0]) : val[0];
            out->fog = f;
            return TRUE;
        } else {
            return FALSE;
        }
    } else if (rt == (UINT)D3DSPR_ATTROUT) {
        if (rn != 0u)
            return FALSE;
        dst = out->color;
    } else if (rt == (UINT)D3DSPR_TEXCRDOUT) {
        if (rn == 0u)
            dst = out->tex0;
        else if (rn == 1u)
            dst = out->tex1;
        else
            return FALSE;
    } else {
        return FALSE;
    }

    for (UINT c = 0u; c < 4u; c++) {
        if (wmask & (1u << c))
            dst[c] = sat ? umd_ps_sat(val[c]) : val[c];
    }
    return TRUE;
}

static BOOLEAN umd_vs_execute(const G7_VERTEX_SHADER *vs,
                              const FLOAT constants[UMD_VS_MAX_CONSTS][4],
                              const BOOL booleans[16],
                              const FLOAT v_in[UMD_VS_MAX_INPUTS][4],
                              G7_VS_OUT *out) {
    if (!vs || !out || vs->words < 2u || vs->words > UMD_VS_MAX_WORDS)
        return FALSE;

    FLOAT r[UMD_VS_MAX_TEMPS][4];
    umd_zero(r, sizeof(r));

    out->pos[0] = 0.0f; out->pos[1] = 0.0f; out->pos[2] = 0.0f; out->pos[3] = 1.0f;
    out->color[0] = 1.0f; out->color[1] = 1.0f; out->color[2] = 1.0f; out->color[3] = 1.0f;
    out->tex0[0] = 0.0f; out->tex0[1] = 0.0f; out->tex0[2] = 0.0f; out->tex0[3] = 1.0f;
    out->tex1[0] = 0.0f; out->tex1[1] = 0.0f; out->tex1[2] = 0.0f; out->tex1[3] = 1.0f;
    out->fog = 1.0f;

    const UINT *code = vs->code;
    UINT words = vs->words;
    UINT idx = 1u;
    UINT insns = 0u;
    BOOLEAN active = TRUE;

    while (idx < words) {
        UINT tok = code[idx++];
        if (tok == (UINT)D3DVS_END())
            return TRUE;

        UINT opcode = tok & (UINT)D3DSI_OPCODE_MASK;
        if (opcode == (UINT)D3DSIO_COMMENT) {
            UINT cwords = (tok & (UINT)D3DSI_COMMENTSIZE_MASK) >> D3DSI_COMMENTSIZE_SHIFT;
            if (cwords > words - idx)
                return FALSE;
            idx += cwords;
            continue;
        }

        UINT inst_len = (tok & (UINT)D3DSI_INSTLENGTH_MASK) >> D3DSI_INSTLENGTH_SHIFT;
        if (inst_len > words - idx)
            return FALSE;

        if (opcode == (UINT)D3DSIO_NOP)
            continue;

        if (insns >= UMD_VS_MAX_INSNS)
            return FALSE;
        insns++;

        /* Validation has already ruled out nested or unmatched branches. */
        if (opcode == D3DSIO_IF) {
            if (inst_len != 1 || umd_ps_reg_num(code[idx]) >= 16) return FALSE;
            active = booleans[umd_ps_reg_num(code[idx++])] != FALSE;
            continue;
        }
        if (opcode == D3DSIO_ELSE) { active = !active; continue; }
        if (opcode == D3DSIO_ENDIF) { active = TRUE; continue; }
        if (!active || opcode == (UINT)D3DSIO_DCL || opcode == (UINT)D3DSIO_DEF) {
            idx += inst_len;
            continue;
        }

        FLOAT s0[4], s1[4], s2[4], res[4];

        switch (opcode) {
        case (UINT)D3DSIO_MOV:
            if (inst_len != 2u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0) ||
                !umd_vs_write_dst(r, out, code[idx], s0))
                return FALSE;
            idx += 2u;
            break;

        case (UINT)D3DSIO_ADD:
            if (inst_len != 3u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0) ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 2u], s1))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = s0[c] + s1[c];
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 3u;
            break;

        case (UINT)D3DSIO_SUB:
            if (inst_len != 3u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0) ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 2u], s1))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = s0[c] - s1[c];
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 3u;
            break;

        case (UINT)D3DSIO_MUL:
            if (inst_len != 3u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0) ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 2u], s1))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = s0[c] * s1[c];
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 3u;
            break;

        case (UINT)D3DSIO_MAD:
            if (inst_len != 4u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0) ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 2u], s1) ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 3u], s2))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = s0[c] * s1[c] + s2[c];
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 4u;
            break;

        case (UINT)D3DSIO_DP3: {
            if (inst_len != 3u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0) ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 2u], s1))
                return FALSE;
            FLOAT d = s0[0] * s1[0] + s0[1] * s1[1] + s0[2] * s1[2];
            res[0] = res[1] = res[2] = res[3] = d;
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 3u;
            break;
        }

        case (UINT)D3DSIO_DP4: {
            if (inst_len != 3u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0) ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 2u], s1))
                return FALSE;
            FLOAT d = s0[0] * s1[0] + s0[1] * s1[1] + s0[2] * s1[2] + s0[3] * s1[3];
            res[0] = res[1] = res[2] = res[3] = d;
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 3u;
            break;
        }

        case (UINT)D3DSIO_MIN:
            if (inst_len != 3u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0) ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 2u], s1))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = (s0[c] < s1[c]) ? s0[c] : s1[c];
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 3u;
            break;

        case (UINT)D3DSIO_MAX:
            if (inst_len != 3u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0) ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 2u], s1))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = (s0[c] >= s1[c]) ? s0[c] : s1[c];
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 3u;
            break;

        case (UINT)D3DSIO_SLT:
            if (inst_len != 3u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0) ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 2u], s1))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = (s0[c] < s1[c]) ? 1.0f : 0.0f;
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 3u;
            break;

        case (UINT)D3DSIO_SGE:
            if (inst_len != 3u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0) ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 2u], s1))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = (s0[c] >= s1[c]) ? 1.0f : 0.0f;
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 3u;
            break;

        case (UINT)D3DSIO_LRP:
            if (inst_len != 4u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0) ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 2u], s1) ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 3u], s2))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = s0[c] * (s1[c] - s2[c]) + s2[c];
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 4u;
            break;

        case (UINT)D3DSIO_SGN:
            if (inst_len != 4u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++)
                res[c] = (s0[c] < 0.0f) ? -1.0f : ((s0[c] > 0.0f) ? 1.0f : 0.0f);
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 4u;
            break;

        case (UINT)D3DSIO_FRC:
            if (inst_len != 2u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = umd_ps_frc(s0[c]);
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 2u;
            break;

        case (UINT)D3DSIO_ABS:
            if (inst_len != 2u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = umd_ps_abs(s0[c]);
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 2u;
            break;

        case (UINT)D3DSIO_RCP:
            if (inst_len != 2u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0))
                return FALSE;
            if (umd_ps_is_replicate_swizzle(code[idx + 1u])) {
                FLOAT v = umd_ps_rcp(s0[0]);
                res[0] = res[1] = res[2] = res[3] = v;
            } else {
                for (UINT c = 0u; c < 4u; c++) res[c] = umd_ps_rcp(s0[c]);
            }
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 2u;
            break;

        case (UINT)D3DSIO_RSQ:
            if (inst_len != 2u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0))
                return FALSE;
            if (umd_ps_is_replicate_swizzle(code[idx + 1u])) {
                FLOAT v = umd_ps_rsq(s0[0]);
                res[0] = res[1] = res[2] = res[3] = v;
            } else {
                for (UINT c = 0u; c < 4u; c++) res[c] = umd_ps_rsq(s0[c]);
            }
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 2u;
            break;

        case (UINT)D3DSIO_EXP:
            if (inst_len != 2u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0))
                return FALSE;
            if (umd_ps_is_replicate_swizzle(code[idx + 1u])) {
                FLOAT v = umd_ps_exp2(s0[0]);
                res[0] = res[1] = res[2] = res[3] = v;
            } else {
                for (UINT c = 0u; c < 4u; c++) res[c] = umd_ps_exp2(s0[c]);
            }
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 2u;
            break;

        case (UINT)D3DSIO_EXPP: {
            if (inst_len != 2u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0))
                return FALSE;
            FLOAT x = s0[0];
            FLOAT fl = (umd_ps_is_nan(x) || x >= 8388608.0f || x <= -8388608.0f)
                           ? x : (FLOAT)umd_vs_floor_to_int(x);
            res[0] = umd_ps_exp2(fl);
            res[1] = umd_ps_frc(x);
            res[2] = umd_ps_exp2(x);
            res[3] = 1.0f;
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 2u;
            break;
        }

        case (UINT)D3DSIO_LOG:
        case (UINT)D3DSIO_LOGP:
            if (inst_len != 2u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0))
                return FALSE;
            if (umd_ps_is_replicate_swizzle(code[idx + 1u])) {
                FLOAT v = umd_ps_log2(s0[0]);
                res[0] = res[1] = res[2] = res[3] = v;
            } else {
                for (UINT c = 0u; c < 4u; c++) res[c] = umd_ps_log2(s0[c]);
            }
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 2u;
            break;

        case (UINT)D3DSIO_POW:
            if (inst_len != 3u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0) ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 2u], s1))
                return FALSE;
            if (umd_ps_is_replicate_swizzle(code[idx + 1u]) &&
                umd_ps_is_replicate_swizzle(code[idx + 2u])) {
                FLOAT v = umd_ps_pow(s0[0], s1[0]);
                res[0] = res[1] = res[2] = res[3] = v;
            } else {
                for (UINT c = 0u; c < 4u; c++) res[c] = umd_ps_pow(s0[c], s1[c]);
            }
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 3u;
            break;

        case (UINT)D3DSIO_NRM: {
            if (inst_len != 2u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0))
                return FALSE;
            FLOAT len_sq = s0[0] * s0[0] + s0[1] * s0[1] + s0[2] * s0[2];
            FLOAT inv_len = umd_ps_rsq(len_sq);
            res[0] = s0[0] * inv_len;
            res[1] = s0[1] * inv_len;
            res[2] = s0[2] * inv_len;
            res[3] = s0[3] * inv_len;
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 2u;
            break;
        }

        case (UINT)D3DSIO_CRS:
            if (inst_len != 3u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0) ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 2u], s1))
                return FALSE;
            res[0] = s0[1] * s1[2] - s0[2] * s1[1];
            res[1] = s0[2] * s1[0] - s0[0] * s1[2];
            res[2] = s0[0] * s1[1] - s0[1] * s1[0];
            res[3] = 0.0f;
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 3u;
            break;

        case (UINT)D3DSIO_DST:
            if (inst_len != 3u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0) ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 2u], s1))
                return FALSE;
            res[0] = 1.0f;
            res[1] = s0[1] * s1[1];
            res[2] = s0[2];
            res[3] = s1[3];
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 3u;
            break;

        case (UINT)D3DSIO_LIT: {
            if (inst_len != 2u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0))
                return FALSE;
            FLOAT power = s0[3];
            if (power < -127.9961f) power = -127.9961f;
            if (power >  127.9961f) power =  127.9961f;
            res[0] = 1.0f;
            res[1] = (s0[0] > 0.0f) ? s0[0] : 0.0f;
            res[2] = (s0[0] > 0.0f && s0[1] > 0.0f) ? umd_ps_pow(s0[1], power) : 0.0f;
            res[3] = 1.0f;
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 2u;
            break;
        }

        case (UINT)D3DSIO_SINCOS: {
            if (inst_len != 4u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0))
                return FALSE;
            FLOAT cv = 0.0f, sv = 0.0f;
            umd_ps_sincos(s0[0], &cv, &sv);
            res[0] = cv;
            res[1] = sv;
            res[2] = 0.0f;
            res[3] = 0.0f;
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 4u;
            break;
        }

        case (UINT)D3DSIO_M4x4:
        case (UINT)D3DSIO_M4x3:
        case (UINT)D3DSIO_M3x4:
        case (UINT)D3DSIO_M3x3:
        case (UINT)D3DSIO_M3x2: {
            if (inst_len != 3u ||
                !umd_vs_read_src(vs, r, v_in, constants, code[idx + 1u], s0))
                return FALSE;
            UINT rows = umd_ps_matrix_rows(opcode);
            UINT dot_len = umd_ps_matrix_dot_len(opcode);
            UINT m_tok = code[idx + 2u];
            UINT m_rt = umd_ps_reg_type(m_tok);
            UINT m_rn = umd_ps_reg_num(m_tok);
            if (m_rt == (UINT)D3DSPR_CONST) {
                if (m_rn > UMD_VS_MAX_CONSTS || rows > UMD_VS_MAX_CONSTS - m_rn)
                    return FALSE;
            } else if (m_rt == (UINT)D3DSPR_TEMP) {
                if (m_rn > UMD_VS_MAX_TEMPS || rows > UMD_VS_MAX_TEMPS - m_rn)
                    return FALSE;
            } else {
                return FALSE;
            }
            res[0] = res[1] = res[2] = res[3] = 0.0f;
            for (UINT row = 0u; row < rows; row++) {
                UINT row_tok = (m_tok & ~(UINT)D3DSP_REGNUM_MASK) | (m_rn + row);
                if (!umd_vs_read_src(vs, r, v_in, constants, row_tok, s1))
                    return FALSE;
                FLOAT d = s0[0] * s1[0] + s0[1] * s1[1] + s0[2] * s1[2];
                if (dot_len == 4u)
                    d += s0[3] * s1[3];
                res[row] = d;
            }
            if (!umd_vs_write_dst(r, out, code[idx], res))
                return FALSE;
            idx += 3u;
            break;
        }

        default:
            return FALSE;
        }
    }

    return FALSE;
}
