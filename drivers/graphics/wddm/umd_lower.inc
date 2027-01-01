/* SPDX-License-Identifier: MIT
 * Lower validated SM2 code to the firmware's parameterized MUL / ADD
 * pipeline at draw time. A lane is a literal, an original input, or a
 * single arithmetic operation on an input. Keep the original order of
 * FP operations: do not reassociate an expression to make it fit.
 * Unrepresentable programs stay on the normal VS/PS interpreter.
 */
typedef struct {
    UINT source;   /* 0 = unwritten, 1 = uniform, 2..9 = input component */
    FLOAT scale, bias;
} G7_LANE;

typedef struct {
    G7_LANE temp[12][4], pos[4], color[4];
    const UINT *def[32];
} G7_LOWER;

static BOOLEAN umd_literal(G7_LANE a) {
    return a.source == 1;
}

static BOOLEAN umd_lower_src(const G7_LOWER *ir, const FLOAT constants[][4],
                             UINT limit, UINT tok, UINT lane, G7_LANE *out) {
    UINT n = umd_ps_reg_num(tok);
    UINT c = (tok >> (16u + lane * 2u)) & 3u;
    switch (umd_ps_reg_type(tok)) {
    case D3DSPR_TEMP:
        if (n >= 12 || !ir->temp[n][c].source) return FALSE;
        *out = ir->temp[n][c];
        break;
    case D3DSPR_INPUT:
        if (n > 1) return FALSE;
        *out = (G7_LANE){2u + n * 4u + c, 1, 0};
        break;
    case D3DSPR_CONST:
        if (n >= limit) return FALSE;
        *out = (G7_LANE){1, 0, n < 32 && ir->def[n] ?
                        umd_ps_u2f(ir->def[n][c]) : constants[n][c]};
        break;
    default: return FALSE;
    }
    UINT mod = tok & D3DSP_SRCMOD_MASK;
    if (mod == D3DSPSM_NEG) {
        out->scale = -out->scale;
        out->bias = -out->bias;
    } else if (mod != D3DSPSM_NONE) return FALSE;
    return !umd_ps_is_nan(out->bias) && !umd_ps_is_inf(out->bias);
}

static BOOLEAN umd_lower_mul(G7_LANE a, G7_LANE b, G7_LANE *v) {
    if (umd_literal(a)) { G7_LANE tmp = a; a = b; b = tmp; }
    if (!umd_literal(b)) return FALSE;
    if (!umd_literal(a) && (a.bias != 0 || (a.scale != 1 && a.scale != -1)))
        return FALSE;
    *v = (G7_LANE){a.source, a.scale * b.bias, a.bias * b.bias};
    return TRUE;
}

static BOOLEAN umd_lower_add(G7_LANE a, G7_LANE b, G7_LANE *v) {
    if (umd_literal(a)) { G7_LANE tmp = a; a = b; b = tmp; }
    if (!umd_literal(b) || (!umd_literal(a) && a.bias != 0)) return FALSE;
    *v = (G7_LANE){a.source, a.scale, a.bias + b.bias};
    return TRUE;
}

/* All operands of an instruction see the old vector, including a swizzle
 * of the destination register. Commit the write mask only after all reads. */
static BOOLEAN umd_lower_stage(G7_LOWER *ir, const UINT *code, UINT words,
                               const FLOAT constants[][4], BOOLEAN vs) {
    umd_zero(ir, sizeof(*ir));
    for (UINT i = 1; i < words;) {
        UINT token = code[i++], op = token & D3DSI_OPCODE_MASK;
        if (token == D3DSIO_END) return i == words;
        UINT len = op == D3DSIO_COMMENT ? (token >> 16) & 0x7fffu : (token >> 24) & 15u;
        if (len > words - i) return FALSE;
        const UINT *args = code + i;
        i += len;
        if (op == D3DSIO_COMMENT || op == D3DSIO_NOP || op == D3DSIO_DCL) continue;
        if (!len) return FALSE;
        UINT dst = args[0], n = umd_ps_reg_num(dst), type = umd_ps_reg_type(dst);
        if (op == D3DSIO_DEF) {
            if (len != 5 || type != D3DSPR_CONST || n >= 32) return FALSE;
            ir->def[n] = args + 1;
            continue;
        }
        if (dst & (D3DSP_DSTMOD_MASK | D3DSP_DSTSHIFT_MASK)) return FALSE;
        G7_LANE *out;
        if (type == D3DSPR_TEMP && n < 12) out = ir->temp[n];
        else if (vs && type == D3DSPR_RASTOUT && !n) out = ir->pos;
        else if (type == (vs ? D3DSPR_ATTROUT : D3DSPR_COLOROUT) && !n) out = ir->color;
        else return FALSE;
        UINT arity;
        switch (op) {
        case D3DSIO_MOV: arity = 1; break;
        case D3DSIO_ADD: case D3DSIO_SUB: case D3DSIO_MUL:
        case D3DSIO_MIN: case D3DSIO_MAX: arity = 2; break;
        case D3DSIO_MAD: arity = 3; break;
        default: return FALSE;
        }
        if (len != arity + 1u) return FALSE;
        UINT mask = (dst >> 16) & 15u;
        G7_LANE result[4];
        for (UINT c = 0; c < 4; c++) {
            if (!(mask & (1u << c))) continue;
            G7_LANE s[3];
            for (UINT j = 0; j < arity; ++j)
                if (!umd_lower_src(ir, constants, vs ? G7_MAX_VS_CONSTS : 32u,
                                   args[j+1], c, &s[j])) return FALSE;
            G7_LANE v = s[0];
            if (op == D3DSIO_MUL || op == D3DSIO_MAD) {
                if (!umd_lower_mul(v, s[1], &v)) return FALSE;
                if (op == D3DSIO_MAD && !umd_lower_add(v, s[2], &v)) return FALSE;
            } else if (op == D3DSIO_ADD || op == D3DSIO_SUB) {
                if (op == D3DSIO_SUB) {
                    s[1].scale = -s[1].scale;
                    s[1].bias = -s[1].bias;
                }
                if (!umd_lower_add(v, s[1], &v)) return FALSE;
            } else if (op == D3DSIO_MIN || op == D3DSIO_MAX) {
                if (!umd_literal(v) || !umd_literal(s[1])) return FALSE;
                if ((v.bias < s[1].bias) == (op == D3DSIO_MAX)) v = s[1];
            }
            if (umd_ps_is_nan(v.bias) || umd_ps_is_inf(v.bias) ||
                umd_ps_is_nan(v.scale) || umd_ps_is_inf(v.scale)) return FALSE;
            result[c] = v;
        }
        for (UINT c = 0; c < 4; ++c)
            if (mask & (1u << c)) out[c] = result[c];
    }
    return FALSE;
}

static BOOLEAN umd_sm2_pair(const G7_PIPELINE_STATE *st, G7_RASTER_CTX *rc) {
    if (!st->ps || (st->has_viewport && (st->viewport.X || st->viewport.Y ||
         st->viewport.Width != G7_TRI_EDGE || st->viewport.Height != G7_TRI_EDGE)) ||
        rc->rt_width != G7_TRI_EDGE || rc->rt_height != G7_TRI_EDGE ||
        (st->vs->dcl_mask & 3u) != 3u)
        return FALSE;
    G7_LOWER ir;
    if (!umd_lower_stage(&ir, st->vs->code, st->vs->words, st->vs_constants, TRUE))
        return FALSE;
    UINT scale[4];
    for (UINT i = 0; i < 4; ++i) {
        G7_LANE p = ir.pos[i], c = ir.color[i];
        FLOAT u = p.scale * 256.0f;
        if (p.source != 2u + i || p.bias != 0 || !(u >= 1 && u <= 256) ||
            (UINT)u != u || (i >= 2 && u != 256) ||
            c.source != 6u + i || c.bias != 0 || c.scale != 1) return FALSE;
        scale[i] = (UINT)u;
    }
    if (!umd_lower_stage(&ir, st->ps->code, st->ps->words, st->ps_constants, FALSE))
        return FALSE;
    for (UINT i = 0; i < 4; ++i) {
        G7_LANE c = ir.color[i];
        if (c.source != 2u + i || c.scale != 1) return FALSE;
        rc->sm2_bias[i] = c.bias;
    }
    rc->sm2_program = scale[0] == 128u && scale[1] == 128u ?
        G7_TRI_SM2 : G7_TRI_SCALE_ID(scale[0], scale[1]);
    return TRUE;
}
