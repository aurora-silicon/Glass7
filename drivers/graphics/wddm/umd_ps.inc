/* Bounded D3D9 ps_2_0 floating-point software pixel shader validator and interpreter.
 *
 * Included directly after umd_kmd.h in umd.c. Freestanding (zero CRT/libm calls,
 * zero heap allocations, bounded <3 KiB stack frame per execution) and honest:
 * every token, register bank, index, modifier, and opcode is validated upfront in
 * umd_ps_validate(), and anything unsupported is rejected at shader creation time.
 *
 * ---- Failure Modes & Enforced Invariants ----
 *
 * 1. Malformed, truncated, or oversized token streams
 *    (NULL code, words < 2, words > UMD_PS_MAX_WORDS, D3DSIO_COMMENT length
 *    overflow, inst_len past end of buffer, missing D3DSIO_END, trailing words
 *    after D3DSIO_END, or excessive instruction count).
 *    Consequence: out-of-bounds read / access violation or unbounded per-pixel
 *    execution stall.
 *    Invariant: enforce UMD_PS_MAX_WORDS and UMD_PS_MAX_INSNS with overflow-safe
 *    remaining-word checks (need <= words - idx) in both umd_ps_validate() and
 *    umd_ps_execute(), and require exact D3DPS_END() as the final word.
 *
 * 2. Unsupported shader versions, opcodes, or instruction flags
 *    (ps_1_x, ps_2_x, ps_3_0, vs_*, co-issue bit 30, predication bit 28,
 *    reserved instruction bits, relative addressing bit 13, ps_1_x dstshift
 *    bits 24..27, dynamic flow control, derivatives dsx/dsy, ps_1_x texture ops,
 *    VS-only ops, or unknown opcode-specific control bits).
 *    Consequence: silent semantic misinterpretation (e.g. ps_1_x r0 output or
 *    skipped branches/predicates).
 *    Invariant: require version == D3DPS_VERSION(2, 0), strictly whitelist the
 *    ps_2_0 opcode set and exact inst_len per opcode, require zero reserved/flag
 *    bits, and reject everything else at creation.
 *
 * 3. Out-of-range, undeclared, write-only, or unprovided register operands
 *    (r12+, c32+, v1 specular, t2..t7, s2..s15, oC1..oC3 MRT, oDepth, non-2D
 *    samplers D3DSTT_CUBE/VOLUME/1D/UNKNOWN, M4x4..M3x2 matrix blocks extending
 *    past c31/r11, reading write-only oC0, writing read-only registers, reading
 *    undeclared v0, t0..t1 or s0..s1, duplicate dcl/def, dcl/def after executable ops, or
 *    shaders that never write oC0).
 *    Consequence: stack OOB access, reading nonexistent inputs, or silently
 *    dropping MRT/depth outputs.
 *    Invariant: decode split register types (REGTYPE_MASK | REGTYPE_MASK2),
 *    verify bit 31 and reserved bits on every parameter token, enforce strict
 *    bank/span bounds, track dcl/def/oC0 state, and reject invalid uses.
 *
 * 4. Token modifier, swizzle, operand-order, or aliasing errors
 *    (ignoring sampler swizzle on texld, wrong LRP formula, wrong CMP >= 0
 *    boundary, swapped SINCOS .x=cos / .y=sin outputs, texkill testing .w,
 *    non-zero dstmod on texkill/def, or corrupting dst==src registers mid-op).
 *    Consequence: wrong pixel math, swapped channels, broken alpha/glass blends,
 *    or corrupted dot/matrix/dependent-texld results.
 *    Invariant: read all source operands into local scratch vectors before
 *    mutating destination registers, apply arbitrary 4-channel swizzles
 *    (including sampler swizzles on texld), honor partial write masks and
 *    D3DSPDM_SATURATE, accept D3DSPDM_PARTIALPRECISION as full float32, and
 *    follow exact D3D9 ps_2_0 operand ordering.
 *
 * 5. Floating-point singularities and freestanding CRT/link hazards
 *    (rcp(0), rsq(<=0), log(<=0), pow(0,0), texldp with w==0, frc float-to-int
 *    overflow for |x| >= 2^23, sincos large-angle reduction overflow, NaN
 *    escaping saturate, or compiler-emitted libm/__chkstk imports).
 *    Consequence: NaN/Inf pixel corruption, undefined behavior, or DLL link/load
 *    failure under Win7 /nodefaultlib.
 *    Invariant: implement pure C IEEE-754 union-based math helpers with zero
 *    CRT/libm dependencies, D3D9 |x| inputs on rsq/log/pow, finite FLT_MAX
 *    singularity clamps, and sat(NaN) == 0.0f.
 *
 * 6. Stack budget violation or NULL caller pointers
 *    (copying external constant tables unnecessarily, exceeding <3 KiB stack /
 *    4 KiB __chkstk threshold, or dereferencing NULL inputs/callbacks).
 *    Consequence: unresolved __chkstk symbol, stack overflow, or NULL AV.
 *    Invariant: keep stack state compact (r[12][4] + optional r_dx/r_dy[12][4]
 *    + def_c[32][4] + def_mask override without copying constants[32][4],
 *    total frame <1.6 KiB), reject NULL code/out, and handle NULL
 *    constants/color/texcoord/texcoord_dx/texcoord_dy/sample/discard safely.
 *
 * 7. Texture sample precision, min/mag derivatives, and texldp/texldb edge cases
 *    (premature 8-bit quantization of bilinear samples, wrong min/mag selection
 *    when a shader scales/projects/biases UV, stale derivatives after texld,
 *    or NaN/Inf derivatives from singular ops).
 *    Consequence: banding, wrong min/mag filter selection in shaders, or NaN
 *    leaking into LOD comparison.
 *    Invariant: receive full float4 RGBA directly from sample(ctx, umd_ps_reg_num(src1_tok), u, v,
 *    du_dx, dv_dx, du_dy, dv_dy, lod_bias, out_rgba), propagate sanitized
 *    screen-space derivatives through r_dx/r_dy when texcoord_dx/dy are
 *    supplied (zero overhead when NULL), apply quotient rule on texldp, pass
 *    coord.w on texldb, and clear destination derivatives on texld writes.
 */

#define UMD_PS_MAX_WORDS   16384u
#define UMD_PS_MAX_INSNS   256u
#define UMD_PS_MAX_TEMPS   12u
#define UMD_PS_MAX_CONSTS  32u

#define UMD_PS_PARAM_BIT        0x80000000u
#define UMD_PS_PARAM_RSVD_MASK  0x0000C000u
#define UMD_PS_INST_RSVD_MASK   0xF0000000u /* bit 31, coissue (30), rsvd (29), predicated (28) */

/* ---- Freestanding IEEE-754 bit & math helpers (zero CRT/libm) ---- */

static UINT32 umd_ps_f2u(FLOAT f) {
    union { FLOAT f; UINT32 u; } v;
    v.f = f;
    return v.u;
}

static FLOAT umd_ps_u2f(UINT32 u) {
    union { FLOAT f; UINT32 u; } v;
    v.u = u;
    return v.f;
}

static UINT64 umd_ps_d2u(double d) {
    union { double d; UINT64 u; } v;
    v.d = d;
    return v.u;
}

static double umd_ps_u2d(UINT64 u) {
    union { double d; UINT64 u; } v;
    v.u = u;
    return v.d;
}

static FLOAT umd_ps_flt_max(void) {
    return umd_ps_u2f(0x7F7FFFFFu);
}

static FLOAT umd_ps_qnan(void) {
    return umd_ps_u2f(0x7FC00000u);
}

static BOOLEAN umd_ps_is_nan(FLOAT x) {
    return ((umd_ps_f2u(x) & 0x7FFFFFFFu) > 0x7F800000u) ? TRUE : FALSE;
}

static BOOLEAN umd_ps_is_inf(FLOAT x) {
    return ((umd_ps_f2u(x) & 0x7FFFFFFFu) == 0x7F800000u) ? TRUE : FALSE;
}

static BOOLEAN umd_ps_is_zero(FLOAT x) {
    return ((umd_ps_f2u(x) & 0x7FFFFFFFu) == 0u) ? TRUE : FALSE;
}

static FLOAT umd_ps_abs(FLOAT x) {
    return umd_ps_u2f(umd_ps_f2u(x) & 0x7FFFFFFFu);
}

static FLOAT umd_ps_sat(FLOAT x) {
    if (!(x > 0.0f))
        return 0.0f;
    if (x >= 1.0f)
        return 1.0f;
    return x;
}

static FLOAT umd_ps_frc(FLOAT x) {
    if (umd_ps_is_nan(x))
        return x;
    /* All float32 values with |x| >= 2^23 (including +/-Inf) have zero fractional part. */
    if (x >= 8388608.0f || x <= -8388608.0f)
        return 0.0f;
    INT i = (INT)x;
    if ((FLOAT)i > x)
        i -= 1;
    FLOAT f = x - (FLOAT)i;
    if (f < 0.0f)
        return 0.0f;
    if (f >= 1.0f)
        return umd_ps_u2f(0x3F7FFFFFu);
    return f;
}

static FLOAT umd_ps_rcp(FLOAT x) {
    if (umd_ps_is_nan(x))
        return x;
    if (umd_ps_is_zero(x))
        return umd_ps_flt_max();
    if (umd_ps_is_inf(x))
        return 0.0f;
    if (x == 1.0f)
        return 1.0f;
    if (x == -1.0f)
        return -1.0f;
    double inv = 1.0 / (double)x;
    double fmax = (double)umd_ps_flt_max();
    if (inv > fmax)
        return umd_ps_flt_max();
    if (inv < -fmax)
        return -umd_ps_flt_max();
    return (FLOAT)inv;
}

static FLOAT umd_ps_rsq(FLOAT x) {
    FLOAT ax = umd_ps_abs(x);
    if (umd_ps_is_nan(ax))
        return x;
    if (umd_ps_is_zero(ax))
        return umd_ps_flt_max();
    if (umd_ps_is_inf(ax))
        return 0.0f;
    if (ax == 1.0f)
        return 1.0f;

    /* Promote to double to normalize float32 subnormals; split xd = xd_norm * 2^(2k)
     * with xd_norm in [1, 4), then refine 1/sqrt(xd_norm) via Newton-Raphson. */
    double xd = (double)ax;
    UINT64 bits = umd_ps_d2u(xd);
    INT exp = (INT)((bits >> 52u) & 0x7FFu) - 1023;
    INT odd = (INT)((UINT)exp & 1u);
    INT k = (exp - odd) / 2;
    UINT64 norm_exp = (UINT64)(1023 + odd);
    double xd_norm = umd_ps_u2d((bits & 0x000FFFFFFFFFFFFFULL) | (norm_exp << 52u));

    double y = (xd_norm < 2.0) ? (1.29 - 0.29 * xd_norm) : (0.91 - 0.103 * xd_norm);
    double half_x = 0.5 * xd_norm;
    y = y * (1.5 - half_x * y * y);
    y = y * (1.5 - half_x * y * y);
    y = y * (1.5 - half_x * y * y);
    y = y * (1.5 - half_x * y * y);

    double scale = umd_ps_u2d((UINT64)(1023 - k) << 52u);
    return (FLOAT)(y * scale);
}

static double umd_ps_exp2_d(double xd) {
    if (xd >= 128.0)
        return (double)umd_ps_flt_max();
    if (xd <= -150.0)
        return 0.0;

    INT n = (xd >= 0.0) ? (INT)(xd + 0.5) : (INT)(xd - 0.5);
    double f = xd - (double)n;
    double t = f * 0.69314718055994530942;

    double p = 1.0 + t * (1.0 + t * (0.5 + t * ((1.0 / 6.0) +
               t * ((1.0 / 24.0) + t * ((1.0 / 120.0) +
               t * ((1.0 / 720.0) + t * ((1.0 / 5040.0) +
               t * ((1.0 / 40320.0) + t * (1.0 / 362880.0)))))))));

    double scale = umd_ps_u2d((UINT64)(1023 + n) << 52u);
    double r = p * scale;
    double fmax = (double)umd_ps_flt_max();
    if (r > fmax)
        return fmax;
    return r;
}

static FLOAT umd_ps_exp2(FLOAT x) {
    if (umd_ps_is_nan(x))
        return x;
    return (FLOAT)umd_ps_exp2_d((double)x);
}

static double umd_ps_log2_pos_d(FLOAT ax) {
    double xd = (double)ax;
    UINT64 bits = umd_ps_d2u(xd);
    INT e = (INT)((bits >> 52u) & 0x7FFu) - 1023;
    double m = umd_ps_u2d((bits & 0x000FFFFFFFFFFFFFULL) | ((UINT64)1023u << 52u));
    if (m > 1.4142135623730950488) {
        m *= 0.5;
        e += 1;
    }
    double u = (m - 1.0) / (m + 1.0);
    double u2 = u * u;
    double ln_m = 2.0 * u * (1.0 + u2 * ((1.0 / 3.0) + u2 * ((1.0 / 5.0) +
                  u2 * ((1.0 / 7.0) + u2 * ((1.0 / 9.0) + u2 * (1.0 / 11.0))))));
    return (double)e + ln_m * 1.44269504088896340736;
}

static FLOAT umd_ps_log2(FLOAT x) {
    FLOAT ax = umd_ps_abs(x);
    if (umd_ps_is_nan(ax))
        return x;
    if (umd_ps_is_zero(ax))
        return -umd_ps_flt_max();
    if (umd_ps_is_inf(ax))
        return umd_ps_flt_max();
    if (ax == 1.0f)
        return 0.0f;
    return (FLOAT)umd_ps_log2_pos_d(ax);
}

static FLOAT umd_ps_pow(FLOAT base, FLOAT exp) {
    FLOAT a = umd_ps_abs(base);
    if (umd_ps_is_nan(a) || umd_ps_is_nan(exp))
        return umd_ps_qnan();
    if (umd_ps_is_zero(exp))
        return 1.0f;
    if (a == 1.0f)
        return 1.0f;
    if (umd_ps_is_zero(a))
        return (exp > 0.0f) ? 0.0f : umd_ps_flt_max();
    if (umd_ps_is_inf(a))
        return (exp > 0.0f) ? umd_ps_flt_max() : 0.0f;
    if (umd_ps_is_inf(exp)) {
        if (exp > 0.0f)
            return (a > 1.0f) ? umd_ps_flt_max() : 0.0f;
        return (a > 1.0f) ? 0.0f : umd_ps_flt_max();
    }
    return (FLOAT)umd_ps_exp2_d((double)exp * umd_ps_log2_pos_d(a));
}

static void umd_ps_sincos(FLOAT angle, FLOAT *out_cos, FLOAT *out_sin) {
    if (umd_ps_is_nan(angle) || umd_ps_is_inf(angle)) {
        *out_cos = umd_ps_qnan();
        *out_sin = umd_ps_qnan();
        return;
    }
    double a = (double)angle;
    if (a > 1.0e9 || a < -1.0e9) {
        /* Outside float32 trigonometric precision range; return unit vector deterministically. */
        *out_cos = 1.0f;
        *out_sin = 0.0f;
        return;
    }
    double qd = a * 0.63661977236758134308; /* 2 / pi */
    INT64 q = (qd >= 0.0) ? (INT64)(qd + 0.5) : (INT64)(qd - 0.5);
    /* Two-part Cody-Waite pi/2 reduction into [-pi/4, pi/4]. */
    double r = (a - (double)q * 1.57079632673412561417) -
               (double)q * 6.07710050650619224932e-11;
    double r2 = r * r;
    double c = 1.0 + r2 * (-0.5 + r2 * ((1.0 / 24.0) +
               r2 * ((-1.0 / 720.0) + r2 * ((1.0 / 40320.0) +
               r2 * (-1.0 / 3628800.0)))));
    double s = r * (1.0 + r2 * ((-1.0 / 6.0) + r2 * ((1.0 / 120.0) +
               r2 * ((-1.0 / 5040.0) + r2 * ((1.0 / 362880.0) +
               r2 * (-1.0 / 39916800.0))))));

    switch ((UINT)((UINT64)q & 3u)) {
    case 0u: *out_cos = (FLOAT)c;  *out_sin = (FLOAT)s;  break;
    case 1u: *out_cos = (FLOAT)-s; *out_sin = (FLOAT)c;  break;
    case 2u: *out_cos = (FLOAT)-c; *out_sin = (FLOAT)-s; break;
    default: *out_cos = (FLOAT)s;  *out_sin = (FLOAT)-c; break;
    }
}

/* ---- D3D9 Token Decoding & Validation Helpers ---- */

static UINT umd_ps_reg_type(UINT tok) {
    return ((tok & (UINT)D3DSP_REGTYPE_MASK) >> D3DSP_REGTYPE_SHIFT) |
           ((tok & (UINT)D3DSP_REGTYPE_MASK2) >> D3DSP_REGTYPE_SHIFT2);
}

static UINT umd_ps_reg_num(UINT tok) {
    return tok & (UINT)D3DSP_REGNUM_MASK;
}

static BOOLEAN umd_ps_is_replicate_swizzle(UINT tok) {
    UINT s = (tok & (UINT)D3DSP_SWIZZLE_MASK) >> D3DSP_SWIZZLE_SHIFT;
    return (s == 0x00u || s == 0x55u || s == 0xAAu || s == 0xFFu) ? TRUE : FALSE;
}

static BOOLEAN umd_ps_srcmod_supported(UINT mod) {
    switch (mod) {
    case (UINT)D3DSPSM_NONE:
    case (UINT)D3DSPSM_NEG:
    case (UINT)D3DSPSM_BIAS:
    case (UINT)D3DSPSM_BIASNEG:
    case (UINT)D3DSPSM_SIGN:
    case (UINT)D3DSPSM_SIGNNEG:
    case (UINT)D3DSPSM_COMP:
    case (UINT)D3DSPSM_X2:
    case (UINT)D3DSPSM_X2NEG:
    case (UINT)D3DSPSM_ABS:
    case (UINT)D3DSPSM_ABSNEG:
        return TRUE;
    default:
        return FALSE;
    }
}

static BOOLEAN umd_ps_validate_dst_bits(UINT tok, UINT allowed_dstmod) {
    if ((tok & UMD_PS_PARAM_BIT) == 0u)
        return FALSE;
    if ((tok & (UINT)D3DSHADER_ADDRESSMODE_MASK) != 0u)
        return FALSE;
    if ((tok & UMD_PS_PARAM_RSVD_MASK) != 0u)
        return FALSE;
    if ((tok & (UINT)D3DSP_DSTSHIFT_MASK) != 0u)
        return FALSE;
    if ((tok & (UINT)D3DSP_DSTMOD_MASK & ~allowed_dstmod) != 0u)
        return FALSE;
    if ((tok & (UINT)D3DSP_WRITEMASK_ALL) == 0u)
        return FALSE;
    return TRUE;
}

static BOOLEAN umd_ps_validate_alu_dst(UINT tok, BOOLEAN allow_out,
                                       BOOLEAN allow_odepth,
                                       BOOLEAN *oc0_written,
                                       BOOLEAN *odepth_written) {
    UINT allowed_mod = (UINT)D3DSPDM_SATURATE | (UINT)D3DSPDM_PARTIALPRECISION;
    if (!umd_ps_validate_dst_bits(tok, allowed_mod))
        return FALSE;
    UINT rt = umd_ps_reg_type(tok);
    UINT rn = umd_ps_reg_num(tok);
    if (rt == (UINT)D3DSPR_TEMP)
        return (rn < UMD_PS_MAX_TEMPS) ? TRUE : FALSE;
    if (allow_out && rt == (UINT)D3DSPR_COLOROUT && rn == 0u) {
        if (oc0_written)
            *oc0_written = TRUE;
        return TRUE;
    }
    if (allow_out && allow_odepth && rt == (UINT)D3DSPR_DEPTHOUT && rn == 0u) {
        if (odepth_written)
            *odepth_written = TRUE;
        return TRUE;
    }
    return FALSE;
}

static BOOLEAN umd_ps_validate_src_bits(UINT tok) {
    if ((tok & UMD_PS_PARAM_BIT) == 0u)
        return FALSE;
    if ((tok & (UINT)D3DSHADER_ADDRESSMODE_MASK) != 0u)
        return FALSE;
    if ((tok & UMD_PS_PARAM_RSVD_MASK) != 0u)
        return FALSE;
    return umd_ps_srcmod_supported(tok & (UINT)D3DSP_SRCMOD_MASK);
}

static BOOLEAN umd_ps_validate_alu_src(UINT tok, BOOLEAN dcl_v0, UINT tc_mask) {
    if (!umd_ps_validate_src_bits(tok))
        return FALSE;
    UINT rt = umd_ps_reg_type(tok);
    UINT rn = umd_ps_reg_num(tok);
    switch (rt) {
    case (UINT)D3DSPR_TEMP:
        return (rn < UMD_PS_MAX_TEMPS) ? TRUE : FALSE;
    case (UINT)D3DSPR_CONST:
        return (rn < UMD_PS_MAX_CONSTS) ? TRUE : FALSE;
    case (UINT)D3DSPR_INPUT:
        return (rn == 0u && dcl_v0) ? TRUE : FALSE;
    case (UINT)D3DSPR_TEXTURE:
        return (rn < 2u && (tc_mask & (1u << rn))) ? TRUE : FALSE;
    default:
        return FALSE;
    }
}

static BOOLEAN umd_ps_validate_matrix_src(UINT tok, UINT rows) {
    if (!umd_ps_validate_src_bits(tok))
        return FALSE;
    UINT rt = umd_ps_reg_type(tok);
    UINT rn = umd_ps_reg_num(tok);
    if (rt == (UINT)D3DSPR_CONST)
        return (rn <= UMD_PS_MAX_CONSTS && rows <= UMD_PS_MAX_CONSTS - rn) ? TRUE : FALSE;
    if (rt == (UINT)D3DSPR_TEMP)
        return (rn <= UMD_PS_MAX_TEMPS && rows <= UMD_PS_MAX_TEMPS - rn) ? TRUE : FALSE;
    return FALSE;
}

static UINT umd_ps_matrix_rows(UINT opcode) {
    switch (opcode) {
    case (UINT)D3DSIO_M4x4: return 4u;
    case (UINT)D3DSIO_M4x3: return 3u;
    case (UINT)D3DSIO_M3x4: return 4u;
    case (UINT)D3DSIO_M3x3: return 3u;
    case (UINT)D3DSIO_M3x2: return 2u;
    default:                return 0u;
    }
}

static UINT umd_ps_matrix_dot_len(UINT opcode) {
    return (opcode == (UINT)D3DSIO_M4x4 || opcode == (UINT)D3DSIO_M4x3) ? 4u : 3u;
}

/* ---- Public Validator ---- */

static BOOLEAN umd_ps_validate(const UINT *code, UINT words) {
    if (!code || words < 2u || words > UMD_PS_MAX_WORDS)
        return FALSE;
    if (code[0] != (UINT)D3DPS_VERSION(2u, 0u))
        return FALSE;

    BOOLEAN dcl_v0 = FALSE;
    UINT tc_mask = 0u;
    UINT sampler_mask = 0u;
    BOOLEAN in_body = FALSE;
    BOOLEAN oc0_written = FALSE;
    BOOLEAN odepth_written = FALSE;
    UINT32 def_mask = 0u;
    UINT insns = 0u;
    UINT idx = 1u;

    while (idx < words) {
        UINT tok = code[idx++];
        if (tok == (UINT)D3DPS_END())
            return (idx == words && (oc0_written || odepth_written)) ? TRUE : FALSE;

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
        if (inst_len > words - idx)
            return FALSE;

        if (opcode == (UINT)D3DSIO_NOP) {
            if (inst_len != 0u || ctrl != 0u)
                return FALSE;
            continue;
        }

        if (insns >= UMD_PS_MAX_INSNS)
            return FALSE;
        insns++;

        if (opcode == (UINT)D3DSIO_DCL) {
            if (in_body || inst_len != 2u || ctrl != 0u)
                return FALSE;
            UINT dcl_tok = code[idx];
            UINT dst_tok = code[idx + 1u];
            idx += 2u;

            if ((dcl_tok & UMD_PS_PARAM_BIT) == 0u)
                return FALSE;
            UINT rt = umd_ps_reg_type(dst_tok);
            UINT rn = umd_ps_reg_num(dst_tok);

            if (rt == (UINT)D3DSPR_INPUT) {
                if (rn != 0u || dcl_v0 || dcl_tok != UMD_PS_PARAM_BIT)
                    return FALSE;
                if (!umd_ps_validate_dst_bits(dst_tok, (UINT)D3DSPDM_PARTIALPRECISION |
                                                       (UINT)D3DSPDM_MSAMPCENTROID))
                    return FALSE;
                dcl_v0 = TRUE;
            } else if (rt == (UINT)D3DSPR_TEXTURE) {
                if (rn >= 2u || (tc_mask & (1u << rn)) || dcl_tok != UMD_PS_PARAM_BIT)
                    return FALSE;
                if (!umd_ps_validate_dst_bits(dst_tok, (UINT)D3DSPDM_PARTIALPRECISION |
                                                       (UINT)D3DSPDM_MSAMPCENTROID))
                    return FALSE;
                tc_mask |= 1u << rn;
            } else if (rt == (UINT)D3DSPR_SAMPLER) {
                if (rn >= 2u || (sampler_mask & (1u << rn)) ||
                    dcl_tok != (UMD_PS_PARAM_BIT | (UINT)D3DSTT_2D))
                    return FALSE;
                if (!umd_ps_validate_dst_bits(dst_tok, (UINT)D3DSPDM_PARTIALPRECISION))
                    return FALSE;
                if ((dst_tok & (UINT)D3DSP_WRITEMASK_ALL) != (UINT)D3DSP_WRITEMASK_ALL)
                    return FALSE;
                sampler_mask |= 1u << rn;
            } else {
                return FALSE;
            }
            continue;
        }

        if (opcode == (UINT)D3DSIO_DEF) {
            if (in_body || inst_len != 5u || ctrl != 0u)
                return FALSE;
            UINT dst_tok = code[idx];
            idx += 5u;

            if (!umd_ps_validate_dst_bits(dst_tok, 0u))
                return FALSE;
            if ((dst_tok & (UINT)D3DSP_WRITEMASK_ALL) != (UINT)D3DSP_WRITEMASK_ALL)
                return FALSE;
            if (umd_ps_reg_type(dst_tok) != (UINT)D3DSPR_CONST)
                return FALSE;
            UINT rn = umd_ps_reg_num(dst_tok);
            if (rn >= UMD_PS_MAX_CONSTS || (def_mask & (1u << rn)) != 0u)
                return FALSE;
            def_mask |= (1u << rn);
            continue;
        }

        in_body = TRUE;

        if (opcode == (UINT)D3DSIO_TEX) {
            if (inst_len != 3u)
                return FALSE;
            if (ctrl != 0u &&
                ctrl != (UINT)D3DSI_TEXLD_PROJECT &&
                ctrl != (UINT)D3DSI_TEXLD_BIAS)
                return FALSE;
            UINT dst_tok = code[idx];
            UINT src0_tok = code[idx + 1u];
            UINT src1_tok = code[idx + 2u];
            idx += 3u;

            if (!umd_ps_validate_alu_dst(dst_tok, FALSE, FALSE, NULL, NULL))
                return FALSE;
            if (!umd_ps_validate_src_bits(src0_tok))
                return FALSE;
            UINT s0_rt = umd_ps_reg_type(src0_tok);
            UINT s0_rn = umd_ps_reg_num(src0_tok);
            if (s0_rt == (UINT)D3DSPR_TEXTURE) {
                if (s0_rn >= 2u || !(tc_mask & (1u << s0_rn)))
                    return FALSE;
            } else if (s0_rt == (UINT)D3DSPR_TEMP) {
                if (s0_rn >= UMD_PS_MAX_TEMPS)
                    return FALSE;
            } else {
                return FALSE;
            }

            if ((src1_tok & UMD_PS_PARAM_BIT) == 0u ||
                (src1_tok & (UINT)D3DSHADER_ADDRESSMODE_MASK) != 0u ||
                (src1_tok & UMD_PS_PARAM_RSVD_MASK) != 0u ||
                (src1_tok & (UINT)D3DSP_SRCMOD_MASK) != (UINT)D3DSPSM_NONE)
                return FALSE;
            if (umd_ps_reg_type(src1_tok) != (UINT)D3DSPR_SAMPLER ||
                umd_ps_reg_num(src1_tok) >= 2u ||
                !(sampler_mask & (1u << umd_ps_reg_num(src1_tok))))
                return FALSE;
            continue;
        }

        if (ctrl != 0u)
            return FALSE;

        if (opcode == (UINT)D3DSIO_TEXKILL) {
            if (inst_len != 1u)
                return FALSE;
            UINT dst_tok = code[idx++];
            if (!umd_ps_validate_dst_bits(dst_tok, (UINT)D3DSPDM_PARTIALPRECISION))
                return FALSE;
            UINT rt = umd_ps_reg_type(dst_tok);
            UINT rn = umd_ps_reg_num(dst_tok);
            if (rt == (UINT)D3DSPR_TEXTURE) {
                if (rn >= 2u || !(tc_mask & (1u << rn)))
                    return FALSE;
            } else if (rt == (UINT)D3DSPR_TEMP) {
                if (rn >= UMD_PS_MAX_TEMPS)
                    return FALSE;
            } else {
                return FALSE;
            }
            continue;
        }

        switch (opcode) {
        /* Unary ALU (dst, src0) */
        case (UINT)D3DSIO_MOV:
        case (UINT)D3DSIO_RCP:
        case (UINT)D3DSIO_RSQ:
        case (UINT)D3DSIO_EXP:
        case (UINT)D3DSIO_LOG:
        case (UINT)D3DSIO_FRC:
        case (UINT)D3DSIO_ABS:
        case (UINT)D3DSIO_NRM:
            if (inst_len != 2u)
                return FALSE;
            if (!umd_ps_validate_alu_dst(code[idx], TRUE, TRUE, &oc0_written, &odepth_written) ||
                !umd_ps_validate_alu_src(code[idx + 1u], dcl_v0, tc_mask))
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
        case (UINT)D3DSIO_POW:
        case (UINT)D3DSIO_CRS:
            if (inst_len != 3u)
                return FALSE;
            if (!umd_ps_validate_alu_dst(code[idx], TRUE, TRUE, &oc0_written, &odepth_written) ||
                !umd_ps_validate_alu_src(code[idx + 1u], dcl_v0, tc_mask) ||
                !umd_ps_validate_alu_src(code[idx + 2u], dcl_v0, tc_mask))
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
            if (!umd_ps_validate_alu_dst(code[idx], TRUE, FALSE, &oc0_written, NULL) ||
                !umd_ps_validate_alu_src(code[idx + 1u], dcl_v0, tc_mask) ||
                !umd_ps_validate_matrix_src(code[idx + 2u], umd_ps_matrix_rows(opcode)))
                return FALSE;
            idx += 3u;
            break;

        /* Ternary ALU (dst, src0, src1, src2) */
        case (UINT)D3DSIO_MAD:
        case (UINT)D3DSIO_LRP:
        case (UINT)D3DSIO_CMP:
        case (UINT)D3DSIO_DP2ADD:
            if (inst_len != 4u)
                return FALSE;
            if (!umd_ps_validate_alu_dst(code[idx], TRUE, TRUE, &oc0_written, &odepth_written) ||
                !umd_ps_validate_alu_src(code[idx + 1u], dcl_v0, tc_mask) ||
                !umd_ps_validate_alu_src(code[idx + 2u], dcl_v0, tc_mask) ||
                !umd_ps_validate_alu_src(code[idx + 3u], dcl_v0, tc_mask))
                return FALSE;
            idx += 4u;
            break;

        /* ps_2_0 sincos (dst.{x|y|xy}, src0, src1, src2) */
        case (UINT)D3DSIO_SINCOS:
            if (inst_len != 4u)
                return FALSE;
            if (!umd_ps_validate_alu_dst(code[idx], TRUE, FALSE, &oc0_written, NULL) ||
                (code[idx] & ((UINT)D3DSP_WRITEMASK_2 | (UINT)D3DSP_WRITEMASK_3)) != 0u ||
                !umd_ps_validate_alu_src(code[idx + 1u], dcl_v0, tc_mask) ||
                !umd_ps_validate_alu_src(code[idx + 2u], dcl_v0, tc_mask) ||
                !umd_ps_validate_alu_src(code[idx + 3u], dcl_v0, tc_mask))
                return FALSE;
            idx += 4u;
            break;

        default:
            return FALSE;
        }
    }

    return FALSE;
}

/* ---- Runtime Register Access Helpers ---- */

static FLOAT umd_ps_clean_d(FLOAT x) {
    return (umd_ps_is_nan(x) || umd_ps_is_inf(x)) ? 0.0f : x;
}

static BOOLEAN umd_ps_read_src(const FLOAT r[UMD_PS_MAX_TEMPS][4],
                               const FLOAT r_dx[UMD_PS_MAX_TEMPS][4],
                               const FLOAT r_dy[UMD_PS_MAX_TEMPS][4],
                               const FLOAT def_c[UMD_PS_MAX_CONSTS][4],
                               UINT32 def_mask,
                               const FLOAT constants[32][4],
                               const FLOAT v0_in[4],
                               const FLOAT t0_in[8],
                               const FLOAT t0_dx[8],
                               const FLOAT t0_dy[8],
                               BOOLEAN need_deriv,
                               UINT tok,
                               FLOAT dst_v[4],
                               FLOAT dst_dx[4],
                               FLOAT dst_dy[4]) {
    static const FLOAT zero4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    const FLOAT *base;
    const FLOAT *base_dx = zero4;
    const FLOAT *base_dy = zero4;
    UINT rt = umd_ps_reg_type(tok);
    UINT rn = umd_ps_reg_num(tok);

    switch (rt) {
    case (UINT)D3DSPR_TEMP:
        if (rn >= UMD_PS_MAX_TEMPS)
            return FALSE;
        base = r[rn];
        if (need_deriv) {
            base_dx = r_dx[rn];
            base_dy = r_dy[rn];
        }
        break;
    case (UINT)D3DSPR_CONST:
        if (rn >= UMD_PS_MAX_CONSTS)
            return FALSE;
        if ((def_mask & (1u << rn)) != 0u)
            base = def_c[rn];
        else if (constants)
            base = constants[rn];
        else
            base = zero4;
        break;
    case (UINT)D3DSPR_INPUT:
        if (rn != 0u)
            return FALSE;
        base = v0_in;
        break;
    case (UINT)D3DSPR_TEXTURE:
        if (rn >= 2u)
            return FALSE;
        base = t0_in + 4u * rn;
        if (need_deriv) {
            base_dx = t0_dx + 4u * rn;
            base_dy = t0_dy + 4u * rn;
        }
        break;
    default:
        return FALSE;
    }

    UINT swz = (tok & (UINT)D3DSP_SWIZZLE_MASK) >> D3DSP_SWIZZLE_SHIFT;
    UINT s0 = (swz >> 0u) & 3u;
    UINT s1 = (swz >> 2u) & 3u;
    UINT s2 = (swz >> 4u) & 3u;
    UINT s3 = (swz >> 6u) & 3u;
    dst_v[0] = base[s0];
    dst_v[1] = base[s1];
    dst_v[2] = base[s2];
    dst_v[3] = base[s3];
    if (need_deriv) {
        dst_dx[0] = base_dx[s0];
        dst_dx[1] = base_dx[s1];
        dst_dx[2] = base_dx[s2];
        dst_dx[3] = base_dx[s3];
        dst_dy[0] = base_dy[s0];
        dst_dy[1] = base_dy[s1];
        dst_dy[2] = base_dy[s2];
        dst_dy[3] = base_dy[s3];
    }

    UINT mod = tok & (UINT)D3DSP_SRCMOD_MASK;
    if (mod != (UINT)D3DSPSM_NONE) {
        for (UINT c = 0u; c < 4u; c++) {
            FLOAT raw = dst_v[c];
            FLOAT v;
            FLOAT k = 1.0f;
            switch (mod) {
            case (UINT)D3DSPSM_NEG:     v = -raw;                  k = -1.0f; break;
            case (UINT)D3DSPSM_BIAS:    v = raw - 0.5f;            k =  1.0f; break;
            case (UINT)D3DSPSM_BIASNEG: v = -(raw - 0.5f);         k = -1.0f; break;
            case (UINT)D3DSPSM_SIGN:    v = 2.0f * (raw - 0.5f);   k =  2.0f; break;
            case (UINT)D3DSPSM_SIGNNEG: v = -2.0f * (raw - 0.5f);  k = -2.0f; break;
            case (UINT)D3DSPSM_COMP:    v = 1.0f - raw;            k = -1.0f; break;
            case (UINT)D3DSPSM_X2:      v = 2.0f * raw;            k =  2.0f; break;
            case (UINT)D3DSPSM_X2NEG:   v = -2.0f * raw;           k = -2.0f; break;
            case (UINT)D3DSPSM_ABS:     v = umd_ps_abs(raw);       k = (raw < 0.0f) ? -1.0f : 1.0f; break;
            case (UINT)D3DSPSM_ABSNEG:  v = -umd_ps_abs(raw);      k = (raw < 0.0f) ? 1.0f : -1.0f; break;
            default:                    return FALSE;
            }
            dst_v[c] = v;
            if (need_deriv) {
                dst_dx[c] *= k;
                dst_dy[c] *= k;
            }
        }
    }
    return TRUE;
}

typedef struct {
    FLOAT   oc0[4];
    FLOAT   odepth;
    BOOLEAN oc0_written;
    BOOLEAN odepth_written;
} G7_PS_OUT;

static BOOLEAN umd_ps_write_dst(FLOAT r[UMD_PS_MAX_TEMPS][4],
                                FLOAT r_dx[UMD_PS_MAX_TEMPS][4],
                                FLOAT r_dy[UMD_PS_MAX_TEMPS][4],
                                G7_PS_OUT *ps_out,
                                BOOLEAN need_deriv,
                                UINT tok,
                                const FLOAT val[4],
                                const FLOAT dval_x[4],
                                const FLOAT dval_y[4]) {
    FLOAT *dst;
    FLOAT *dst_dx = NULL;
    FLOAT *dst_dy = NULL;
    UINT rt = umd_ps_reg_type(tok);
    UINT rn = umd_ps_reg_num(tok);
    BOOLEAN sat = ((tok & (UINT)D3DSPDM_SATURATE) != 0u) ? TRUE : FALSE;

    if (rt == (UINT)D3DSPR_TEMP) {
        if (rn >= UMD_PS_MAX_TEMPS)
            return FALSE;
        dst = r[rn];
        if (need_deriv) {
            dst_dx = r_dx[rn];
            dst_dy = r_dy[rn];
        }
    } else if (rt == (UINT)D3DSPR_COLOROUT) {
        if (rn != 0u)
            return FALSE;
        dst = ps_out->oc0;
        ps_out->oc0_written = TRUE;
    } else if (rt == (UINT)D3DSPR_DEPTHOUT) {
        if (rn != 0u)
            return FALSE;
        ps_out->odepth = sat ? umd_ps_sat(val[0]) : val[0];
        ps_out->odepth_written = TRUE;
        return TRUE;
    } else {
        return FALSE;
    }

    static const UINT masks[4] = {
        (UINT)D3DSP_WRITEMASK_0,
        (UINT)D3DSP_WRITEMASK_1,
        (UINT)D3DSP_WRITEMASK_2,
        (UINT)D3DSP_WRITEMASK_3
    };
    for (UINT c = 0u; c < 4u; c++) {
        if ((tok & masks[c]) == 0u)
            continue;
        FLOAT v = val[c];
        dst[c] = sat ? umd_ps_sat(v) : v;
        if (dst_dx) {
            if (!dval_x || !dval_y || (sat && (!(v > 0.0f) || v >= 1.0f))) {
                dst_dx[c] = 0.0f;
                dst_dy[c] = 0.0f;
            } else {
                dst_dx[c] = umd_ps_clean_d(dval_x[c]);
                dst_dy[c] = umd_ps_clean_d(dval_y[c]);
            }
        }
    }
    return TRUE;
}

static FLOAT umd_ps_rcp_deriv(FLOAT a, FLOAT y, FLOAT da) {
    if (umd_ps_is_zero(a) || umd_ps_is_nan(a) || umd_ps_is_inf(a))
        return 0.0f;
    return (FLOAT)(-((double)y * (double)y) * (double)da);
}

static FLOAT umd_ps_rsq_deriv(FLOAT a, FLOAT y, FLOAT da) {
    if (umd_ps_is_zero(a) || umd_ps_is_nan(a) || umd_ps_is_inf(a))
        return 0.0f;
    double sgn = (a < 0.0f) ? -1.0 : 1.0;
    return (FLOAT)(-0.5 * sgn * (double)y * (double)y * (double)y * (double)da);
}

static FLOAT umd_ps_exp2_deriv(FLOAT a, FLOAT y, FLOAT da) {
    if (umd_ps_is_nan(a) || umd_ps_is_inf(a))
        return 0.0f;
    return (FLOAT)(0.69314718055994530942 * (double)y * (double)da);
}

static FLOAT umd_ps_log2_deriv(FLOAT a, FLOAT da) {
    if (umd_ps_is_zero(a) || umd_ps_is_nan(a) || umd_ps_is_inf(a))
        return 0.0f;
    return (FLOAT)((1.44269504088896340736 / (double)a) * (double)da);
}

static FLOAT umd_ps_pow_deriv(FLOAT a, FLOAT b, FLOAT y, FLOAT da, FLOAT db) {
    if (umd_ps_is_zero(a) || umd_ps_is_nan(a) || umd_ps_is_inf(a) ||
        umd_ps_is_nan(b) || umd_ps_is_inf(b) || umd_ps_is_zero(y))
        return 0.0f;
    double ln_a = umd_ps_log2_pos_d(umd_ps_abs(a)) * 0.69314718055994530942;
    return (FLOAT)((double)y * (((double)b / (double)a) * (double)da + ln_a * (double)db));
}

/* ---- Public Interpreter ---- */

static BOOLEAN umd_ps_execute(const UINT *code, UINT words,
                              const FLOAT constants[32][4],
                              const FLOAT color[4],
                              const FLOAT texcoord[8],
                              const FLOAT texcoord_dx[8],
                              const FLOAT texcoord_dy[8],
                              void *ctx,
                              void (*sample)(void *, UINT, FLOAT, FLOAT,
                                             FLOAT, FLOAT, FLOAT, FLOAT,
                                             FLOAT, FLOAT[4]),
                              FLOAT out[4],
                              FLOAT *out_depth,
                              BOOLEAN *out_depth_written,
                              BOOLEAN *discard) {
    if (discard)
        *discard = FALSE;
    if (out_depth_written)
        *out_depth_written = FALSE;
    if (!code || words < 2u || words > UMD_PS_MAX_WORDS || !out)
        return FALSE;
    if (code[0] != (UINT)D3DPS_VERSION(2u, 0u))
        return FALSE;

    BOOLEAN need_deriv = (texcoord_dx && texcoord_dy) ? TRUE : FALSE;

    FLOAT r[UMD_PS_MAX_TEMPS][4];
    FLOAT r_dx[UMD_PS_MAX_TEMPS][4];
    FLOAT r_dy[UMD_PS_MAX_TEMPS][4];
    FLOAT def_c[UMD_PS_MAX_CONSTS][4];
    G7_PS_OUT ps_out;
    ps_out.oc0[0] = 0.0f;
    ps_out.oc0[1] = 0.0f;
    ps_out.oc0[2] = 0.0f;
    ps_out.oc0[3] = 0.0f;
    ps_out.odepth = 0.0f;
    ps_out.oc0_written = FALSE;
    ps_out.odepth_written = FALSE;
    FLOAT v0_in[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    FLOAT t0_in[8] = { 0, 0, 0, 1, 0, 0, 0, 1 };
    FLOAT t0_dx_in[8] = { 0.0f, 0.0f, 0.0f, 0.0f };
    FLOAT t0_dy_in[8] = { 0.0f, 0.0f, 0.0f, 0.0f };
    UINT32 def_mask = 0u;

    for (UINT i = 0u; i < UMD_PS_MAX_TEMPS; i++) {
        r[i][0] = 0.0f;
        r[i][1] = 0.0f;
        r[i][2] = 0.0f;
        r[i][3] = 0.0f;
    }
    if (need_deriv) {
        for (UINT i = 0u; i < UMD_PS_MAX_TEMPS; i++) {
            r_dx[i][0] = r_dx[i][1] = r_dx[i][2] = r_dx[i][3] = 0.0f;
            r_dy[i][0] = r_dy[i][1] = r_dy[i][2] = r_dy[i][3] = 0.0f;
        }
        for (UINT i = 0; i < 8; ++i) {
            t0_dx_in[i] = umd_ps_clean_d(texcoord_dx[i]);
            t0_dy_in[i] = umd_ps_clean_d(texcoord_dy[i]);
        }
    }
    if (color) {
        v0_in[0] = color[0];
        v0_in[1] = color[1];
        v0_in[2] = color[2];
        v0_in[3] = color[3];
    }
    if (texcoord) {
        for (UINT i = 0; i < 8; ++i) t0_in[i] = texcoord[i];
    }

    UINT insns = 0u;
    UINT idx = 1u;

    while (idx < words) {
        UINT tok = code[idx++];
        if (tok == (UINT)D3DPS_END()) {
            if (idx != words || (!ps_out.oc0_written && !ps_out.odepth_written))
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
        if (inst_len > words - idx)
            return FALSE;

        if (opcode == (UINT)D3DSIO_NOP) {
            if (inst_len != 0u || ctrl != 0u)
                return FALSE;
            continue;
        }

        if (insns >= UMD_PS_MAX_INSNS)
            return FALSE;
        insns++;

        if (opcode == (UINT)D3DSIO_DCL) {
            if (inst_len != 2u || ctrl != 0u)
                return FALSE;
            idx += 2u;
            continue;
        }

        if (opcode == (UINT)D3DSIO_DEF) {
            if (inst_len != 5u || ctrl != 0u)
                return FALSE;
            UINT dst_tok = code[idx];
            if ((dst_tok & UMD_PS_PARAM_BIT) == 0u ||
                umd_ps_reg_type(dst_tok) != (UINT)D3DSPR_CONST)
                return FALSE;
            UINT rn = umd_ps_reg_num(dst_tok);
            if (rn >= UMD_PS_MAX_CONSTS)
                return FALSE;
            def_c[rn][0] = umd_ps_u2f(code[idx + 1u]);
            def_c[rn][1] = umd_ps_u2f(code[idx + 2u]);
            def_c[rn][2] = umd_ps_u2f(code[idx + 3u]);
            def_c[rn][3] = umd_ps_u2f(code[idx + 4u]);
            def_mask |= (1u << rn);
            idx += 5u;
            continue;
        }

        if (opcode == (UINT)D3DSIO_TEX) {
            if (inst_len != 3u)
                return FALSE;
            if (ctrl != 0u &&
                ctrl != (UINT)D3DSI_TEXLD_PROJECT &&
                ctrl != (UINT)D3DSI_TEXLD_BIAS)
                return FALSE;
            UINT dst_tok = code[idx];
            UINT src0_tok = code[idx + 1u];
            UINT src1_tok = code[idx + 2u];
            idx += 3u;

            if (umd_ps_reg_type(dst_tok) != (UINT)D3DSPR_TEMP)
                return FALSE;
            UINT s0_rt = umd_ps_reg_type(src0_tok);
            if (s0_rt != (UINT)D3DSPR_TEMP && s0_rt != (UINT)D3DSPR_TEXTURE)
                return FALSE;
            if ((src1_tok & (UINT)D3DSP_SRCMOD_MASK) != (UINT)D3DSPSM_NONE ||
                umd_ps_reg_type(src1_tok) != (UINT)D3DSPR_SAMPLER ||
                umd_ps_reg_num(src1_tok) >= 2u)
                return FALSE;

            FLOAT coord[4], dcoord_x[4], dcoord_y[4];
            if (!umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in,
                                 need_deriv, src0_tok, coord, dcoord_x, dcoord_y))
                return FALSE;

            FLOAT u = coord[0];
            FLOAT v = coord[1];
            FLOAT du_dx = need_deriv ? dcoord_x[0] : 0.0f;
            FLOAT dv_dx = need_deriv ? dcoord_x[1] : 0.0f;
            FLOAT du_dy = need_deriv ? dcoord_y[0] : 0.0f;
            FLOAT dv_dy = need_deriv ? dcoord_y[1] : 0.0f;
            FLOAT lod_bias = (ctrl == (UINT)D3DSI_TEXLD_BIAS) ? coord[3] : 0.0f;

            if (ctrl == (UINT)D3DSI_TEXLD_PROJECT) {
                if (umd_ps_is_zero(coord[3]) || umd_ps_is_nan(coord[3]) || umd_ps_is_inf(coord[3])) {
                    u = 0.0f;
                    v = 0.0f;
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
                sample(ctx, umd_ps_reg_num(src1_tok), u, v, du_dx, dv_dx, du_dy, dv_dy, lod_bias, tex);

            UINT swz = (src1_tok & (UINT)D3DSP_SWIZZLE_MASK) >> D3DSP_SWIZZLE_SHIFT;
            FLOAT res[4];
            res[0] = tex[(swz >> 0u) & 3u];
            res[1] = tex[(swz >> 2u) & 3u];
            res[2] = tex[(swz >> 4u) & 3u];
            res[3] = tex[(swz >> 6u) & 3u];

            /* Clear destination derivatives so dependent reads never inherit stale temp gradients. */
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  dst_tok, res, NULL, NULL))
                return FALSE;
            continue;
        }

        if (ctrl != 0u)
            return FALSE;

        if (opcode == (UINT)D3DSIO_TEXKILL) {
            if (inst_len != 1u)
                return FALSE;
            UINT dst_tok = code[idx++];
            UINT rt = umd_ps_reg_type(dst_tok);
            UINT rn = umd_ps_reg_num(dst_tok);
            const FLOAT *kv;
            if (rt == (UINT)D3DSPR_TEMP) {
                if (rn >= UMD_PS_MAX_TEMPS)
                    return FALSE;
                kv = r[rn];
            } else if (rt == (UINT)D3DSPR_TEXTURE && rn < 2u) {
                kv = t0_in + 4u * rn;
            } else {
                return FALSE;
            }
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

        FLOAT s0[4], s1[4], s2[4], res[4];
        FLOAT ds0_x[4], ds0_y[4], ds1_x[4], ds1_y[4], ds2_x[4], ds2_y[4];
        FLOAT dres_x[4], dres_y[4];

        switch (opcode) {
        case (UINT)D3DSIO_MOV:
            if (inst_len != 2u ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 1u], s0, ds0_x, ds0_y))
                return FALSE;
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  code[idx], s0, ds0_x, ds0_y))
                return FALSE;
            idx += 2u;
            break;

        case (UINT)D3DSIO_ADD:
            if (inst_len != 3u ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 1u], s0, ds0_x, ds0_y) ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 2u], s1, ds1_x, ds1_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = s0[c] + s1[c];
            if (need_deriv) {
                for (UINT c = 0u; c < 4u; c++) {
                    dres_x[c] = ds0_x[c] + ds1_x[c];
                    dres_y[c] = ds0_y[c] + ds1_y[c];
                }
            }
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  code[idx], res, dres_x, dres_y))
                return FALSE;
            idx += 3u;
            break;

        case (UINT)D3DSIO_SUB:
            if (inst_len != 3u ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 1u], s0, ds0_x, ds0_y) ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 2u], s1, ds1_x, ds1_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = s0[c] - s1[c];
            if (need_deriv) {
                for (UINT c = 0u; c < 4u; c++) {
                    dres_x[c] = ds0_x[c] - ds1_x[c];
                    dres_y[c] = ds0_y[c] - ds1_y[c];
                }
            }
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  code[idx], res, dres_x, dres_y))
                return FALSE;
            idx += 3u;
            break;

        case (UINT)D3DSIO_MUL:
            if (inst_len != 3u ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 1u], s0, ds0_x, ds0_y) ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 2u], s1, ds1_x, ds1_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = s0[c] * s1[c];
            if (need_deriv) {
                for (UINT c = 0u; c < 4u; c++) {
                    dres_x[c] = ds0_x[c] * s1[c] + s0[c] * ds1_x[c];
                    dres_y[c] = ds0_y[c] * s1[c] + s0[c] * ds1_y[c];
                }
            }
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  code[idx], res, dres_x, dres_y))
                return FALSE;
            idx += 3u;
            break;

        case (UINT)D3DSIO_MAD:
            if (inst_len != 4u ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 1u], s0, ds0_x, ds0_y) ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 2u], s1, ds1_x, ds1_y) ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 3u], s2, ds2_x, ds2_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = s0[c] * s1[c] + s2[c];
            if (need_deriv) {
                for (UINT c = 0u; c < 4u; c++) {
                    dres_x[c] = ds0_x[c] * s1[c] + s0[c] * ds1_x[c] + ds2_x[c];
                    dres_y[c] = ds0_y[c] * s1[c] + s0[c] * ds1_y[c] + ds2_y[c];
                }
            }
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  code[idx], res, dres_x, dres_y))
                return FALSE;
            idx += 4u;
            break;

        case (UINT)D3DSIO_DP3: {
            if (inst_len != 3u ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 1u], s0, ds0_x, ds0_y) ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 2u], s1, ds1_x, ds1_y))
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
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  code[idx], res, dres_x, dres_y))
                return FALSE;
            idx += 3u;
            break;
        }

        case (UINT)D3DSIO_DP4: {
            if (inst_len != 3u ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 1u], s0, ds0_x, ds0_y) ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 2u], s1, ds1_x, ds1_y))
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
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  code[idx], res, dres_x, dres_y))
                return FALSE;
            idx += 3u;
            break;
        }

        case (UINT)D3DSIO_DP2ADD: {
            if (inst_len != 4u ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 1u], s0, ds0_x, ds0_y) ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 2u], s1, ds1_x, ds1_y) ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 3u], s2, ds2_x, ds2_y))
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
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  code[idx], res, dres_x, dres_y))
                return FALSE;
            idx += 4u;
            break;
        }

        case (UINT)D3DSIO_MIN:
            if (inst_len != 3u ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 1u], s0, ds0_x, ds0_y) ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 2u], s1, ds1_x, ds1_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) {
                BOOLEAN pick0 = (s0[c] < s1[c]) ? TRUE : FALSE;
                res[c] = pick0 ? s0[c] : s1[c];
                if (need_deriv) {
                    dres_x[c] = pick0 ? ds0_x[c] : ds1_x[c];
                    dres_y[c] = pick0 ? ds0_y[c] : ds1_y[c];
                }
            }
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  code[idx], res, dres_x, dres_y))
                return FALSE;
            idx += 3u;
            break;

        case (UINT)D3DSIO_MAX:
            if (inst_len != 3u ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 1u], s0, ds0_x, ds0_y) ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 2u], s1, ds1_x, ds1_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) {
                BOOLEAN pick0 = (s0[c] >= s1[c]) ? TRUE : FALSE;
                res[c] = pick0 ? s0[c] : s1[c];
                if (need_deriv) {
                    dres_x[c] = pick0 ? ds0_x[c] : ds1_x[c];
                    dres_y[c] = pick0 ? ds0_y[c] : ds1_y[c];
                }
            }
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  code[idx], res, dres_x, dres_y))
                return FALSE;
            idx += 3u;
            break;

        case (UINT)D3DSIO_LRP:
            if (inst_len != 4u ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 1u], s0, ds0_x, ds0_y) ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 2u], s1, ds1_x, ds1_y) ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 3u], s2, ds2_x, ds2_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) res[c] = s0[c] * (s1[c] - s2[c]) + s2[c];
            if (need_deriv) {
                for (UINT c = 0u; c < 4u; c++) {
                    dres_x[c] = ds0_x[c] * (s1[c] - s2[c]) + s0[c] * (ds1_x[c] - ds2_x[c]) + ds2_x[c];
                    dres_y[c] = ds0_y[c] * (s1[c] - s2[c]) + s0[c] * (ds1_y[c] - ds2_y[c]) + ds2_y[c];
                }
            }
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  code[idx], res, dres_x, dres_y))
                return FALSE;
            idx += 4u;
            break;

        case (UINT)D3DSIO_CMP:
            if (inst_len != 4u ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 1u], s0, ds0_x, ds0_y) ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 2u], s1, ds1_x, ds1_y) ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 3u], s2, ds2_x, ds2_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) {
                BOOLEAN pick1 = (s0[c] >= 0.0f) ? TRUE : FALSE;
                res[c] = pick1 ? s1[c] : s2[c];
                if (need_deriv) {
                    dres_x[c] = pick1 ? ds1_x[c] : ds2_x[c];
                    dres_y[c] = pick1 ? ds1_y[c] : ds2_y[c];
                }
            }
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  code[idx], res, dres_x, dres_y))
                return FALSE;
            idx += 4u;
            break;

        case (UINT)D3DSIO_FRC:
            if (inst_len != 2u ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 1u], s0, ds0_x, ds0_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) {
                res[c] = umd_ps_frc(s0[c]);
                if (need_deriv) {
                    BOOLEAN in_range = (s0[c] > -8388608.0f && s0[c] < 8388608.0f) ? TRUE : FALSE;
                    dres_x[c] = in_range ? ds0_x[c] : 0.0f;
                    dres_y[c] = in_range ? ds0_y[c] : 0.0f;
                }
            }
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  code[idx], res, dres_x, dres_y))
                return FALSE;
            idx += 2u;
            break;

        case (UINT)D3DSIO_ABS:
            if (inst_len != 2u ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 1u], s0, ds0_x, ds0_y))
                return FALSE;
            for (UINT c = 0u; c < 4u; c++) {
                res[c] = umd_ps_abs(s0[c]);
                if (need_deriv) {
                    FLOAT k = (s0[c] < 0.0f) ? -1.0f : 1.0f;
                    dres_x[c] = ds0_x[c] * k;
                    dres_y[c] = ds0_y[c] * k;
                }
            }
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  code[idx], res, dres_x, dres_y))
                return FALSE;
            idx += 2u;
            break;

        case (UINT)D3DSIO_RCP:
            if (inst_len != 2u ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 1u], s0, ds0_x, ds0_y))
                return FALSE;
            if (umd_ps_is_replicate_swizzle(code[idx + 1u])) {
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
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  code[idx], res, dres_x, dres_y))
                return FALSE;
            idx += 2u;
            break;

        case (UINT)D3DSIO_RSQ:
            if (inst_len != 2u ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 1u], s0, ds0_x, ds0_y))
                return FALSE;
            if (umd_ps_is_replicate_swizzle(code[idx + 1u])) {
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
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  code[idx], res, dres_x, dres_y))
                return FALSE;
            idx += 2u;
            break;

        case (UINT)D3DSIO_EXP:
            if (inst_len != 2u ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 1u], s0, ds0_x, ds0_y))
                return FALSE;
            if (umd_ps_is_replicate_swizzle(code[idx + 1u])) {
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
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  code[idx], res, dres_x, dres_y))
                return FALSE;
            idx += 2u;
            break;

        case (UINT)D3DSIO_LOG:
            if (inst_len != 2u ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 1u], s0, ds0_x, ds0_y))
                return FALSE;
            if (umd_ps_is_replicate_swizzle(code[idx + 1u])) {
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
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  code[idx], res, dres_x, dres_y))
                return FALSE;
            idx += 2u;
            break;

        case (UINT)D3DSIO_POW:
            if (inst_len != 3u ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 1u], s0, ds0_x, ds0_y) ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 2u], s1, ds1_x, ds1_y))
                return FALSE;
            if (umd_ps_is_replicate_swizzle(code[idx + 1u]) &&
                umd_ps_is_replicate_swizzle(code[idx + 2u])) {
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
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  code[idx], res, dres_x, dres_y))
                return FALSE;
            idx += 3u;
            break;

        case (UINT)D3DSIO_NRM: {
            if (inst_len != 2u ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 1u], s0, ds0_x, ds0_y))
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
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  code[idx], res, dres_x, dres_y))
                return FALSE;
            idx += 2u;
            break;
        }

        case (UINT)D3DSIO_CRS:
            if (inst_len != 3u ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 1u], s0, ds0_x, ds0_y) ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 2u], s1, ds1_x, ds1_y))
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
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  code[idx], res, dres_x, dres_y))
                return FALSE;
            idx += 3u;
            break;

        case (UINT)D3DSIO_SINCOS: {
            if (inst_len != 4u ||
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 1u], s0, ds0_x, ds0_y))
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
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  code[idx], res, dres_x, dres_y))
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
                !umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                 v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                 code[idx + 1u], s0, ds0_x, ds0_y))
                return FALSE;
            UINT rows = umd_ps_matrix_rows(opcode);
            UINT dot_len = umd_ps_matrix_dot_len(opcode);
            UINT m_tok = code[idx + 2u];
            UINT m_rt = umd_ps_reg_type(m_tok);
            UINT m_rn = umd_ps_reg_num(m_tok);
            if (m_rt == (UINT)D3DSPR_CONST) {
                if (m_rn > UMD_PS_MAX_CONSTS || rows > UMD_PS_MAX_CONSTS - m_rn)
                    return FALSE;
            } else if (m_rt == (UINT)D3DSPR_TEMP) {
                if (m_rn > UMD_PS_MAX_TEMPS || rows > UMD_PS_MAX_TEMPS - m_rn)
                    return FALSE;
            } else {
                return FALSE;
            }
            res[0] = res[1] = res[2] = res[3] = 0.0f;
            dres_x[0] = dres_x[1] = dres_x[2] = dres_x[3] = 0.0f;
            dres_y[0] = dres_y[1] = dres_y[2] = dres_y[3] = 0.0f;
            for (UINT row = 0u; row < rows; row++) {
                UINT row_tok = (m_tok & ~(UINT)D3DSP_REGNUM_MASK) | (m_rn + row);
                if (!umd_ps_read_src(r, r_dx, r_dy, def_c, def_mask, constants,
                                     v0_in, t0_in, t0_dx_in, t0_dy_in, need_deriv,
                                     row_tok, s1, ds1_x, ds1_y))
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
            if (!umd_ps_write_dst(r, r_dx, r_dy, &ps_out, need_deriv,
                                  code[idx], res, dres_x, dres_y))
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
