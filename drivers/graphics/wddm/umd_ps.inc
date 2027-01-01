/* Freestanding math, texture derivatives and D3D9 token helpers for both
 * stages of the SM2 compiler. See UMD_SM2_FAILURE_MODES.md. */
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

static BOOLEAN umd_ps_validate_src_bits(UINT tok) {
    if ((tok & UMD_PS_PARAM_BIT) == 0u)
        return FALSE;
    if ((tok & (UINT)D3DSHADER_ADDRESSMODE_MASK) != 0u)
        return FALSE;
    if ((tok & UMD_PS_PARAM_RSVD_MASK) != 0u)
        return FALSE;
    return umd_ps_srcmod_supported(tok & (UINT)D3DSP_SRCMOD_MASK);
}

static FLOAT umd_ps_clean_d(FLOAT x) {
    return (umd_ps_is_nan(x) || umd_ps_is_inf(x)) ? 0.0f : x;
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
