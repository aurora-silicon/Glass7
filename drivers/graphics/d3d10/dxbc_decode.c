/* SPDX-License-Identifier: MIT
 * Glass7 Direct3D 10 / 10.1 / 11 DXBC Container & SM 4.0 / 4.1 Bytecode Decoder & Executor.
 *
 * Strictly freestanding, zero-CRT C11 (no libc, no libm).
 */
#include "dxbc_decode.h"

/* ---- Freestanding helpers (zero CRT) ---- */

static void dxbc_memzero(void *dst, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    while (n--)
        *p++ = 0u;
}

static void dxbc_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--)
        *d++ = *s++;
}

static uint32_t dxbc_rd_u32(const uint8_t *p) {
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static uint16_t dxbc_rd_u16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t dxbc_f2u(float f) {
    union { float f; uint32_t u; } v;
    v.f = f;
    return v.u;
}

static float dxbc_u2f(uint32_t u) {
    union { float f; uint32_t u; } v;
    v.u = u;
    return v.f;
}

static float dxbc_fabsf(float x) {
    return dxbc_u2f(dxbc_f2u(x) & 0x7FFFFFFFu);
}

static int dxbc_isnanf(float x) {
    uint32_t u = dxbc_f2u(x);
    return ((u & 0x7F800000u) == 0x7F800000u) && ((u & 0x007FFFFFu) != 0u);
}

static float dxbc_clamp01(float x) {
    if (dxbc_isnanf(x) || x <= 0.0f)
        return 0.0f;
    if (x >= 1.0f)
        return 1.0f;
    return x;
}

float dxbc_floorf(float x) {
    uint32_t u = dxbc_f2u(x);
    uint32_t exp = (u >> 23) & 0xFFu;
    if (exp == 0xFFu)
        return x; /* NaN / Inf */
    if (exp < 127u) {
        if ((u & 0x7FFFFFFFu) == 0u)
            return x;
        return (u & 0x80000000u) ? -1.0f : 0.0f;
    }
    if (exp >= 150u)
        return x; /* Already integer */
    uint32_t frac_bits = 150u - exp;
    uint32_t mask = (1u << frac_bits) - 1u;
    uint32_t trunc_u = u & ~mask;
    float t = dxbc_u2f(trunc_u);
    if ((u & 0x80000000u) && (u & mask) != 0u)
        return t - 1.0f;
    return t;
}

float dxbc_ceilf(float x) {
    return -dxbc_floorf(-x);
}

static float dxbc_truncf(float x) {
    return (x >= 0.0f) ? dxbc_floorf(x) : -dxbc_floorf(-x);
}

static float dxbc_round_ne(float x) {
    float fl = dxbc_floorf(x);
    float diff = x - fl;
    if (diff < 0.5f)
        return fl;
    if (diff > 0.5f)
        return fl + 1.0f;
    /* Tie to even */
    float half = fl * 0.5f;
    if (dxbc_floorf(half) == half)
        return fl;
    return fl + 1.0f;
}

float dxbc_sqrtf(float x) {
    if (dxbc_isnanf(x) || x <= 0.0f)
        return (x == 0.0f) ? x : 0.0f;
    uint32_t u = dxbc_f2u(x);
    if ((u & 0x7F800000u) == 0x7F800000u)
        return x; /* +Inf */
    /* Initial guess via IEEE-754 exponent halving + 4 Newton iterations */
    uint32_t guess_u = (u >> 1) + 0x1FC00000u;
    float y = dxbc_u2f(guess_u);
    for (int i = 0; i < 5; ++i)
        y = 0.5f * (y + x / y);
    return y;
}

static float dxbc_rsqf(float x) {
    float s = dxbc_sqrtf(x);
    if (s <= 0.0f)
        return 0.0f;
    return 1.0f / s;
}

static float dxbc_exp2f(float x) {
    if (dxbc_isnanf(x))
        return 0.0f;
    if (x < -126.0f)
        return 0.0f;
    if (x > 127.0f)
        return dxbc_u2f(0x7F800000u);
    float fi = dxbc_floorf(x);
    int32_t iv = (int32_t)fi;
    float f = x - fi; /* [0, 1) */
    /* 5th-order minimax polynomial for 2^f on [0, 1] */
    float p = 1.0f + f * (0.69314718f + f * (0.24022651f + f * (0.05550411f +
              f * (0.00961813f + f * 0.00133336f))));
    uint32_t scale_u = (uint32_t)(iv + 127) << 23;
    return p * dxbc_u2f(scale_u);
}

static float dxbc_log2f(float x) {
    if (dxbc_isnanf(x) || x <= 0.0f)
        return -126.0f;
    uint32_t u = dxbc_f2u(x);
    int32_t exp = (int32_t)((u >> 23) & 0xFFu) - 127;
    float m = dxbc_u2f((u & 0x007FFFFFu) | 0x3F800000u); /* [1, 2) */
    /* Transform m to t = (m - 1) / (m + 1) in [0, 1/3), ln(m) = 2*(t + t^3/3 + t^5/5 + t^7/7) */
    float t = (m - 1.0f) / (m + 1.0f);
    float t2 = t * t;
    float lnm = 2.0f * t * (1.0f + t2 * (0.33333334f + t2 * (0.2f + t2 * 0.14285715f)));
    return (float)exp + lnm * 1.44269504f;
}

static void dxbc_sincosf(float x, float *out_s, float *out_c) {
    const float inv_two_pi = 0.15915494309f;
    const float two_pi = 6.28318530718f;
    const float pi = 3.14159265359f;
    const float half_pi = 1.57079632679f;
    if (dxbc_isnanf(x)) {
        *out_s = 0.0f;
        *out_c = 1.0f;
        return;
    }
    float k = dxbc_floorf(x * inv_two_pi + 0.5f);
    float r = x - k * two_pi; /* [-pi, pi] */
    float sign_c = 1.0f;
    if (r > half_pi) {
        r = pi - r;
        sign_c = -1.0f;
    } else if (r < -half_pi) {
        r = -pi - r;
        sign_c = -1.0f;
    }
    float r2 = r * r;
    *out_s = r * (1.0f + r2 * (-0.16666667f + r2 * (0.008333331f - r2 * 0.000198409f)));
    *out_c = sign_c * (1.0f + r2 * (-0.5f + r2 * (0.04166664f - r2 * 0.00138884f)));
}

/* ---- Microsoft DXBC modified-MD5 checksum ---- */

static const uint8_t g_md5_s[64] = {
    7,12,17,22, 7,12,17,22, 7,12,17,22, 7,12,17,22,
    5, 9,14,20, 5, 9,14,20, 5, 9,14,20, 5, 9,14,20,
    4,11,16,23, 4,11,16,23, 4,11,16,23, 4,11,16,23,
    6,10,15,21, 6,10,15,21, 6,10,15,21, 6,10,15,21
};

static const uint32_t g_md5_k[64] = {
    0xD76AA478u,0xE8C7B756u,0x242070DBu,0xC1BDCEEEu,
    0xF57C0FAFu,0x4787C62Au,0xA8304613u,0xFD469501u,
    0x698098D8u,0x8B44F7AFu,0xFFFF5BB1u,0x895CD7BEu,
    0x6B901122u,0xFD987193u,0xA679438Eu,0x49B40821u,
    0xF61E2562u,0xC040B340u,0x265E5A51u,0xE9B6C7AAu,
    0xD62F105Du,0x02441453u,0xD8A1E681u,0xE7D3FBC8u,
    0x21E1CDE6u,0xC33707D6u,0xF4D50D87u,0x455A14EDu,
    0xA9E3E905u,0xFCEFA3F8u,0x676F02D9u,0x8D2A4C8Au,
    0xFFFA3942u,0x8771F681u,0x6D9D6122u,0xFDE5380Cu,
    0xA4BEEA44u,0x4BDECFA9u,0xF6BB4B60u,0xBEBFBC70u,
    0x289B7EC6u,0xEAA127FAu,0xD4EF3085u,0x04881D05u,
    0xD9D4D039u,0xE6DB99E5u,0x1FA27CF8u,0xC4AC5665u,
    0xF4292244u,0x432AFF97u,0xAB9423A7u,0xFC93A039u,
    0x655B59C3u,0x8F0CCC92u,0xFFEFF47Du,0x85845DD1u,
    0x6FA87E4Fu,0xFE2CE6E0u,0xA3014314u,0x4E0811A1u,
    0xF7537E82u,0xBD3AF235u,0x2AD7D2BBu,0xEB86D391u
};

static uint32_t dxbc_rotl32(uint32_t x, uint32_t n) {
    return (x << n) | (x >> (32u - n));
}

static void dxbc_md5_transform(uint32_t state[4], const uint8_t block[64]) {
    uint32_t m[16];
    for (uint32_t i = 0u; i < 16u; ++i)
        m[i] = dxbc_rd_u32(block + i * 4u);
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    for (uint32_t i = 0u; i < 64u; ++i) {
        uint32_t f, g;
        if (i < 16u) {
            f = (b & c) | ((~b) & d);
            g = i;
        } else if (i < 32u) {
            f = (d & b) | ((~d) & c);
            g = (5u * i + 1u) & 15u;
        } else if (i < 48u) {
            f = b ^ c ^ d;
            g = (3u * i + 5u) & 15u;
        } else {
            f = c ^ (b | (~d));
            g = (7u * i) & 15u;
        }
        uint32_t tmp = d;
        d = c;
        c = b;
        b = b + dxbc_rotl32(a + f + g_md5_k[i] + m[g], g_md5_s[i]);
        a = tmp;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
}

int dxbc_compute_checksum(const uint8_t *blob, size_t size, uint8_t out_hash[16]) {
    if (!blob || !out_hash || size < 32u)
        return DXBC_ERR_INVALID_ARG;
    if (blob[0] != 'D' || blob[1] != 'X' || blob[2] != 'B' || blob[3] != 'C')
        return DXBC_ERR_BAD_MAGIC;

    const uint8_t *msg = blob + 20u;
    size_t len = size - 20u;
    uint32_t num_bits = (uint32_t)(len * 8u);
    uint32_t num_bits_part2 = (num_bits >> 2) | 1u;

    uint32_t state[4] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u };
    size_t full_len = len & ~(size_t)63u;
    for (size_t off = 0u; off < full_len; off += 64u)
        dxbc_md5_transform(state, msg + off);

    size_t rem = len - full_len;
    const uint8_t *leftover = msg + full_len;
    uint8_t blk[64];
    if (rem >= 56u) {
        dxbc_memzero(blk, 64u);
        dxbc_memcpy(blk, leftover, rem);
        blk[rem] = 0x80u;
        dxbc_md5_transform(state, blk);

        dxbc_memzero(blk, 64u);
        blk[0] = (uint8_t)(num_bits & 0xFFu);
        blk[1] = (uint8_t)((num_bits >> 8) & 0xFFu);
        blk[2] = (uint8_t)((num_bits >> 16) & 0xFFu);
        blk[3] = (uint8_t)((num_bits >> 24) & 0xFFu);
        blk[60] = (uint8_t)(num_bits_part2 & 0xFFu);
        blk[61] = (uint8_t)((num_bits_part2 >> 8) & 0xFFu);
        blk[62] = (uint8_t)((num_bits_part2 >> 16) & 0xFFu);
        blk[63] = (uint8_t)((num_bits_part2 >> 24) & 0xFFu);
        dxbc_md5_transform(state, blk);
    } else {
        dxbc_memzero(blk, 64u);
        blk[0] = (uint8_t)(num_bits & 0xFFu);
        blk[1] = (uint8_t)((num_bits >> 8) & 0xFFu);
        blk[2] = (uint8_t)((num_bits >> 16) & 0xFFu);
        blk[3] = (uint8_t)((num_bits >> 24) & 0xFFu);
        dxbc_memcpy(blk + 4u, leftover, rem);
        blk[4u + rem] = 0x80u;
        blk[60] = (uint8_t)(num_bits_part2 & 0xFFu);
        blk[61] = (uint8_t)((num_bits_part2 >> 8) & 0xFFu);
        blk[62] = (uint8_t)((num_bits_part2 >> 16) & 0xFFu);
        blk[63] = (uint8_t)((num_bits_part2 >> 24) & 0xFFu);
        dxbc_md5_transform(state, blk);
    }

    for (uint32_t i = 0u; i < 4u; ++i) {
        out_hash[i * 4u + 0u] = (uint8_t)(state[i] & 0xFFu);
        out_hash[i * 4u + 1u] = (uint8_t)((state[i] >> 8) & 0xFFu);
        out_hash[i * 4u + 2u] = (uint8_t)((state[i] >> 16) & 0xFFu);
        out_hash[i * 4u + 3u] = (uint8_t)((state[i] >> 24) & 0xFFu);
    }
    return DXBC_OK;
}

/* ---- SM 4.0 / 4.1 Tokenized Program Constants ---- */

#define SB_OP_ADD                    0x00u
#define SB_OP_AND                    0x01u
#define SB_OP_BREAK                  0x02u
#define SB_OP_BREAKC                 0x03u
#define SB_OP_CALL                   0x04u
#define SB_OP_CALLC                  0x05u
#define SB_OP_CASE                   0x06u
#define SB_OP_CONTINUE               0x07u
#define SB_OP_CONTINUEC              0x08u
#define SB_OP_CUT                    0x09u
#define SB_OP_DEFAULT                0x0Au
#define SB_OP_DERIV_RTX              0x0Bu
#define SB_OP_DERIV_RTY              0x0Cu
#define SB_OP_DISCARD                0x0Du
#define SB_OP_DIV                    0x0Eu
#define SB_OP_DP2                    0x0Fu
#define SB_OP_DP3                    0x10u
#define SB_OP_DP4                    0x11u
#define SB_OP_ELSE                   0x12u
#define SB_OP_EMIT                   0x13u
#define SB_OP_EMITTHENCUT            0x14u
#define SB_OP_ENDIF                  0x15u
#define SB_OP_ENDLOOP                0x16u
#define SB_OP_ENDSWITCH              0x17u
#define SB_OP_EQ                     0x18u
#define SB_OP_EXP                    0x19u
#define SB_OP_FRC                    0x1Au
#define SB_OP_FTOI                   0x1Bu
#define SB_OP_FTOU                   0x1Cu
#define SB_OP_GE                     0x1Du
#define SB_OP_IADD                   0x1Eu
#define SB_OP_IF                     0x1Fu
#define SB_OP_IEQ                    0x20u
#define SB_OP_IGE                    0x21u
#define SB_OP_ILT                    0x22u
#define SB_OP_IMAD                   0x23u
#define SB_OP_IMAX                   0x24u
#define SB_OP_IMIN                   0x25u
#define SB_OP_IMUL                   0x26u
#define SB_OP_INE                    0x27u
#define SB_OP_INEG                   0x28u
#define SB_OP_ISHL                   0x29u
#define SB_OP_ISHR                   0x2Au
#define SB_OP_ITOF                   0x2Bu
#define SB_OP_LABEL                  0x2Cu
#define SB_OP_LD                     0x2Du
#define SB_OP_LD_MS                  0x2Eu
#define SB_OP_LOG                    0x2Fu
#define SB_OP_LOOP                   0x30u
#define SB_OP_LT                     0x31u
#define SB_OP_MAD                    0x32u
#define SB_OP_MIN                    0x33u
#define SB_OP_MAX                    0x34u
#define SB_OP_CUSTOMDATA             0x35u
#define SB_OP_MOV                    0x36u
#define SB_OP_MOVC                   0x37u
#define SB_OP_MUL                    0x38u
#define SB_OP_NE                     0x39u
#define SB_OP_NOP                    0x3Au
#define SB_OP_NOT                    0x3Bu
#define SB_OP_OR                     0x3Cu
#define SB_OP_RESINFO                0x3Du
#define SB_OP_RET                    0x3Eu
#define SB_OP_RETC                   0x3Fu
#define SB_OP_ROUND_NE               0x40u
#define SB_OP_ROUND_NI               0x41u
#define SB_OP_ROUND_PI               0x42u
#define SB_OP_ROUND_Z                0x43u
#define SB_OP_RSQ                    0x44u
#define SB_OP_SAMPLE                 0x45u
#define SB_OP_SAMPLE_C               0x46u
#define SB_OP_SAMPLE_C_LZ            0x47u
#define SB_OP_SAMPLE_L               0x48u
#define SB_OP_SAMPLE_D               0x49u
#define SB_OP_SAMPLE_B               0x4Au
#define SB_OP_SQRT                   0x4Bu
#define SB_OP_SWITCH                 0x4Cu
#define SB_OP_SINCOS                 0x4Du
#define SB_OP_UDIV                   0x4Eu
#define SB_OP_ULT                    0x4Fu
#define SB_OP_UGE                    0x50u
#define SB_OP_UMUL                   0x51u
#define SB_OP_UMAD                   0x52u
#define SB_OP_UMAX                   0x53u
#define SB_OP_UMIN                   0x54u
#define SB_OP_USHR                   0x55u
#define SB_OP_UTOF                   0x56u
#define SB_OP_XOR                    0x57u
#define SB_OP_DCL_RESOURCE           0x58u
#define SB_OP_DCL_CONSTANT_BUFFER    0x59u
#define SB_OP_DCL_SAMPLER            0x5Au
#define SB_OP_DCL_INDEX_RANGE        0x5Bu
#define SB_OP_DCL_GS_OUT_TOPO        0x5Cu
#define SB_OP_DCL_GS_IN_PRIM         0x5Du
#define SB_OP_DCL_MAX_OUT_VERTS      0x5Eu
#define SB_OP_DCL_INPUT              0x5Fu
#define SB_OP_DCL_INPUT_SGV          0x60u
#define SB_OP_DCL_INPUT_SIV          0x61u
#define SB_OP_DCL_INPUT_PS           0x62u
#define SB_OP_DCL_INPUT_PS_SGV       0x63u
#define SB_OP_DCL_INPUT_PS_SIV       0x64u
#define SB_OP_DCL_OUTPUT             0x65u
#define SB_OP_DCL_OUTPUT_SGV         0x66u
#define SB_OP_DCL_OUTPUT_SIV         0x67u
#define SB_OP_DCL_TEMPS              0x68u
#define SB_OP_DCL_INDEXABLE_TEMP     0x69u
#define SB_OP_DCL_GLOBAL_FLAGS       0x6Au

#define SB_OP_TYPE_MASK              0x000007FFu
#define SB_OP_SAT_MASK               0x00002000u
#define SB_OP_TEST_NZ_MASK           0x00040000u
#define SB_OP_EXT_MASK               0x80000000u

#define SB_CUST_DCL_ICB              3u

#define SB_COMP_0                    0u
#define SB_COMP_1                    1u
#define SB_COMP_4                    2u

#define SB_SEL_MASK                  0u
#define SB_SEL_SWIZZLE               1u
#define SB_SEL_SELECT1               2u

#define SB_TYPE_TEMP                 0u
#define SB_TYPE_INPUT                1u
#define SB_TYPE_OUTPUT               2u
#define SB_TYPE_INDEXABLE_TEMP       3u
#define SB_TYPE_IMMEDIATE32          4u
#define SB_TYPE_IMMEDIATE64          5u
#define SB_TYPE_SAMPLER              6u
#define SB_TYPE_RESOURCE             7u
#define SB_TYPE_CONSTANT_BUFFER      8u
#define SB_TYPE_IMMEDIATE_CB         9u
#define SB_TYPE_LABEL                10u
#define SB_TYPE_INPUT_PRIMID         11u
#define SB_TYPE_OUTPUT_DEPTH         12u
#define SB_TYPE_NULL                 13u
#define SB_TYPE_RASTERIZER           14u
#define SB_TYPE_OUTPUT_COV_MASK      15u

#define SB_IDX_IMM32                 0u
#define SB_IDX_IMM64                 1u
#define SB_IDX_REL                   2u
#define SB_IDX_IMM32_REL             3u
#define SB_IDX_IMM64_REL             4u

#define SB_EXT_OP_SAMPLE_CONTROLS    1u
#define SB_EXT_OPERAND_MODIFIER      1u
#define SB_MOD_NONE                  0u
#define SB_MOD_NEG                   1u
#define SB_MOD_ABS                   2u
#define SB_MOD_ABSNEG                3u

/* ---- Bounded operand decoder ---- */

typedef struct SB_OPERAND {
    uint8_t  type;
    uint8_t  num_comp;
    uint8_t  sel_mode;
    uint8_t  mask;          /* 4-bit write mask for MASK_MODE */
    uint8_t  swz[4];        /* 4-lane swizzle for SWIZZLE/SELECT1 */
    uint8_t  modifier;      /* SB_MOD_* */
    uint8_t  index_dim;     /* 0..3 */
    uint8_t  has_rel[3];    /* relative index present on dim d */
    uint32_t idx[3];        /* immediate index on dim d */
    uint8_t  rel_type[3];   /* relative index operand type */
    uint32_t rel_idx[3];    /* relative index register # */
    uint8_t  rel_comp[3];   /* relative index component (0..3) */
    uint32_t imm[4];        /* IMMEDIATE32 payload */
} SB_OPERAND;

static int sb_decode_operand(const uint32_t *tokens, uint32_t *pos, uint32_t end,
                             int depth, SB_OPERAND *out) {
    if (!tokens || !pos || !out || depth > 2 || *pos >= end)
        return DXBC_ERR_BAD_OPERAND;

    dxbc_memzero(out, sizeof(*out));
    uint32_t tok0 = tokens[(*pos)++];
    out->num_comp = (uint8_t)(tok0 & 0x3u);
    out->type = (uint8_t)((tok0 >> 12) & 0xFFu);
    out->index_dim = (uint8_t)((tok0 >> 20) & 0x3u);

    if (out->num_comp == SB_COMP_4) {
        out->sel_mode = (uint8_t)((tok0 >> 2) & 0x3u);
        if (out->sel_mode == SB_SEL_MASK) {
            out->mask = (uint8_t)((tok0 >> 4) & 0xFu);
            out->swz[0] = 0u; out->swz[1] = 1u; out->swz[2] = 2u; out->swz[3] = 3u;
        } else if (out->sel_mode == SB_SEL_SWIZZLE) {
            out->mask = 0xFu;
            out->swz[0] = (uint8_t)((tok0 >> 4) & 0x3u);
            out->swz[1] = (uint8_t)((tok0 >> 6) & 0x3u);
            out->swz[2] = (uint8_t)((tok0 >> 8) & 0x3u);
            out->swz[3] = (uint8_t)((tok0 >> 10) & 0x3u);
        } else if (out->sel_mode == SB_SEL_SELECT1) {
            uint8_t c = (uint8_t)((tok0 >> 4) & 0x3u);
            out->mask = 0xFu;
            out->swz[0] = c; out->swz[1] = c; out->swz[2] = c; out->swz[3] = c;
        } else {
            return DXBC_ERR_BAD_OPERAND;
        }
    } else {
        out->mask = (out->num_comp == SB_COMP_1) ? 0x1u : 0x0u;
        out->swz[0] = 0u; out->swz[1] = 0u; out->swz[2] = 0u; out->swz[3] = 0u;
    }

    /* Walk extended operand tokens (bounded to 4). */
    uint32_t ext_flag = tok0 & 0x80000000u;
    for (uint32_t ext_n = 0u; ext_flag != 0u; ++ext_n) {
        if (ext_n >= 4u || *pos >= end)
            return DXBC_ERR_BAD_OPERAND;
        uint32_t etok = tokens[(*pos)++];
        uint32_t etype = etok & 0x3Fu;
        if (etype == SB_EXT_OPERAND_MODIFIER) {
            out->modifier = (uint8_t)((etok >> 6) & 0xFFu);
        }
        ext_flag = etok & 0x80000000u;
    }

    if (out->type == SB_TYPE_IMMEDIATE32) {
        uint32_t cnt = (out->num_comp == SB_COMP_4) ? 4u : 1u;
        if (*pos + cnt > end)
            return DXBC_ERR_BAD_OPERAND;
        for (uint32_t i = 0u; i < cnt; ++i)
            out->imm[i] = tokens[(*pos)++];
        if (cnt == 1u) {
            out->imm[1] = out->imm[0];
            out->imm[2] = out->imm[0];
            out->imm[3] = out->imm[0];
        }
        return DXBC_OK;
    }
    if (out->type == SB_TYPE_IMMEDIATE64) {
        uint32_t cnt = (out->num_comp == SB_COMP_4) ? 8u : 2u;
        if (*pos + cnt > end)
            return DXBC_ERR_BAD_OPERAND;
        *pos += cnt;
        return DXBC_OK;
    }

    for (uint32_t d = 0u; d < out->index_dim; ++d) {
        uint32_t rep = (tok0 >> (22u + 3u * d)) & 0x7u;
        if (rep == SB_IDX_IMM32) {
            if (*pos >= end)
                return DXBC_ERR_BAD_OPERAND;
            out->idx[d] = tokens[(*pos)++];
        } else if (rep == SB_IDX_IMM64) {
            if (*pos + 2u > end)
                return DXBC_ERR_BAD_OPERAND;
            out->idx[d] = tokens[*pos];
            *pos += 2u;
        } else if (rep == SB_IDX_REL || rep == SB_IDX_IMM32_REL || rep == SB_IDX_IMM64_REL) {
            if (rep == SB_IDX_IMM32_REL) {
                if (*pos >= end)
                    return DXBC_ERR_BAD_OPERAND;
                out->idx[d] = tokens[(*pos)++];
            } else if (rep == SB_IDX_IMM64_REL) {
                if (*pos + 2u > end)
                    return DXBC_ERR_BAD_OPERAND;
                out->idx[d] = tokens[*pos];
                *pos += 2u;
            }
            SB_OPERAND rel;
            int rc = sb_decode_operand(tokens, pos, end, depth + 1, &rel);
            if (rc != DXBC_OK)
                return rc;
            out->has_rel[d] = 1u;
            out->rel_type[d] = rel.type;
            out->rel_idx[d] = rel.idx[0];
            out->rel_comp[d] = rel.swz[0];
        } else {
            return DXBC_ERR_BAD_OPERAND;
        }
    }
    return DXBC_OK;
}

/* ---- Signature (ISGN / OSGN) and RDEF chunk parsers ---- */

static void dxbc_copy_cstr_bounded(const uint8_t *base, size_t base_len,
                                   uint32_t offset, char *dst, size_t dst_cap) {
    if (!dst || dst_cap == 0u)
        return;
    dst[0] = '\0';
    if (!base || offset >= base_len)
        return;
    size_t i = 0u;
    while (offset + i < base_len && i + 1u < dst_cap) {
        uint8_t c = base[offset + i];
        if (c == 0u)
            break;
        dst[i++] = (char)c;
    }
    dst[i] = '\0';
}

static int dxbc_parse_sig_chunk(const uint8_t *data, uint32_t len, int is_v1,
                                DXBC_SIG_ELEM *out_elems, uint32_t *out_count) {
    if (len < 8u)
        return DXBC_ERR_BAD_CHUNK;
    uint32_t count = dxbc_rd_u32(data);
    uint32_t elem_size = is_v1 ? 32u : 24u;
    if (count > DXBC_MAX_SIG_ELEMS)
        return DXBC_ERR_LIMIT;
    if (8u + (uint64_t)count * elem_size > len)
        return DXBC_ERR_BAD_CHUNK;

    for (uint32_t i = 0u; i < count; ++i) {
        const uint8_t *e = data + 8u + i * elem_size;
        uint32_t base_off = is_v1 ? 4u : 0u; /* ISG1/OSG1 prefix 4-byte stream index */
        uint32_t name_off = dxbc_rd_u32(e + base_off + 0u);
        DXBC_SIG_ELEM *dst = &out_elems[i];
        dxbc_memzero(dst, sizeof(*dst));
        if (name_off >= len)
            return DXBC_ERR_BAD_CHUNK;
        dxbc_copy_cstr_bounded(data, len, name_off, dst->semantic_name, sizeof(dst->semantic_name));
        dst->semantic_index = dxbc_rd_u32(e + base_off + 4u);
        dst->system_value   = dxbc_rd_u32(e + base_off + 8u);
        dst->component_type = dxbc_rd_u32(e + base_off + 12u);
        dst->reg_index      = dxbc_rd_u32(e + base_off + 16u);
        dst->mask           = e[base_off + 20u];
        dst->rw_mask        = e[base_off + 21u];
    }
    *out_count = count;
    return DXBC_OK;
}

static int dxbc_parse_rdef_chunk(const uint8_t *data, uint32_t len, DXBC_PROGRAM *out) {
    if (len < 28u)
        return DXBC_ERR_BAD_CHUNK;
    uint32_t cb_count   = dxbc_rd_u32(data + 0u);
    uint32_t cb_offset  = dxbc_rd_u32(data + 4u);
    uint32_t rb_count   = dxbc_rd_u32(data + 8u);
    uint32_t rb_offset  = dxbc_rd_u32(data + 12u);

    if (cb_count > DXBC_MAX_RDEF_CBS)
        cb_count = DXBC_MAX_RDEF_CBS;
    if (cb_count > 0u) {
        if ((uint64_t)cb_offset + (uint64_t)cb_count * 24u > len)
            return DXBC_ERR_BAD_CHUNK;
        for (uint32_t i = 0u; i < cb_count; ++i) {
            const uint8_t *c = data + cb_offset + i * 24u;
            uint32_t name_off = dxbc_rd_u32(c + 0u);
            dxbc_copy_cstr_bounded(data, len, name_off, out->rdef_cbs[i].name,
                                   sizeof(out->rdef_cbs[i].name));
            out->rdef_cbs[i].var_count  = dxbc_rd_u32(c + 4u);
            out->rdef_cbs[i].size_bytes = dxbc_rd_u32(c + 12u);
        }
    }
    out->rdef_cb_count = cb_count;

    if (rb_count > DXBC_MAX_RDEF_BINDINGS)
        rb_count = DXBC_MAX_RDEF_BINDINGS;
    if (rb_count > 0u) {
        if ((uint64_t)rb_offset + (uint64_t)rb_count * 32u > len)
            return DXBC_ERR_BAD_CHUNK;
        for (uint32_t i = 0u; i < rb_count; ++i) {
            const uint8_t *b = data + rb_offset + i * 32u;
            uint32_t name_off = dxbc_rd_u32(b + 0u);
            dxbc_copy_cstr_bounded(data, len, name_off, out->rdef_bindings[i].name,
                                   sizeof(out->rdef_bindings[i].name));
            out->rdef_bindings[i].type       = dxbc_rd_u32(b + 4u);
            out->rdef_bindings[i].bind_point = dxbc_rd_u32(b + 16u);
            out->rdef_bindings[i].bind_count = dxbc_rd_u32(b + 20u);
        }
    }
    out->rdef_binding_count = rb_count;
    out->has_rdef = 1u;
    return DXBC_OK;
}

/* ---- Raw SM 4.0 / 4.1 Token Stream Parser & Validator ---- */

static int dxbc_is_dcl_opcode(uint32_t op) {
    return (op >= SB_OP_DCL_RESOURCE && op <= SB_OP_DCL_GLOBAL_FLAGS) ? 1 : 0;
}

static int dxbc_parse_tokens_into(const uint32_t *tokens, uint32_t num_dwords, DXBC_PROGRAM *out) {
    if (!tokens || !out || num_dwords < 2u)
        return DXBC_ERR_TRUNCATED;

    uint32_t ver_tok = tokens[0];
    uint32_t len_tok = tokens[1];
    if (len_tok < 2u || len_tok > num_dwords)
        return DXBC_ERR_TRUNCATED;

    uint32_t prog_type = (ver_tok >> 16) & 0xFFFFu;
    uint32_t sm_major  = (ver_tok >> 4) & 0xFu;
    uint32_t sm_minor  = ver_tok & 0xFu;
    if (prog_type > DXBC_STAGE_CS || sm_major < 4u || sm_major > 5u)
        return DXBC_ERR_BAD_VERSION;

    out->tokens       = tokens;
    out->token_dwords = len_tok;
    out->stage        = (DXBC_STAGE)prog_type;
    out->sm_major     = (uint8_t)sm_major;
    out->sm_minor     = (uint8_t)sm_minor;
    out->code_start_dword = len_tok;
    out->inst_count   = 0u;

    uint32_t pc = 2u;
    while (pc < len_tok) {
        uint32_t op_tok = tokens[pc];
        uint32_t op = op_tok & SB_OP_TYPE_MASK;

        if (op == SB_OP_CUSTOMDATA) {
            if (pc + 2u > len_tok)
                return DXBC_ERR_TRUNCATED;
            uint32_t c_len = tokens[pc + 1u];
            if (c_len < 2u || pc + c_len > len_tok)
                return DXBC_ERR_BAD_OPCODE;
            uint32_t c_class = op_tok >> 11;
            if (c_class == SB_CUST_DCL_ICB) {
                uint32_t payload = c_len - 2u;
                out->icb_dwords = &tokens[pc + 2u];
                out->icb_vec4_count = payload / 4u;
            }
            pc += c_len;
            continue;
        }

        uint32_t inst_len = (op_tok >> 24) & 0x7Fu;
        if (inst_len == 0u || pc + inst_len > len_tok)
            return DXBC_ERR_BAD_OPCODE;

        uint32_t pos = pc + 1u;
        uint32_t end = pc + inst_len;

        /* Skip extended opcode tokens (bounded to 4). */
        uint32_t ext_flag = op_tok & SB_OP_EXT_MASK;
        for (uint32_t ext_n = 0u; ext_flag != 0u; ++ext_n) {
            if (ext_n >= 4u || pos >= end)
                return DXBC_ERR_BAD_OPCODE;
            uint32_t etok = tokens[pos++];
            ext_flag = etok & 0x80000000u;
        }

        if (dxbc_is_dcl_opcode(op)) {
            if (op == SB_OP_DCL_GLOBAL_FLAGS) {
                out->global_flags = op_tok & 0x00FFF800u;
            } else if (op == SB_OP_DCL_TEMPS) {
                if (pos >= end)
                    return DXBC_ERR_BAD_OPERAND;
                uint32_t ntemps = tokens[pos];
                if (ntemps > DXBC_MAX_TEMPS)
                    return DXBC_ERR_LIMIT;
                out->num_temps = ntemps;
            } else if (op == SB_OP_DCL_CONSTANT_BUFFER) {
                SB_OPERAND cb_op;
                int rc = sb_decode_operand(tokens, &pos, end, 0, &cb_op);
                if (rc != DXBC_OK)
                    return rc;
                if (cb_op.idx[0] < DXBC_MAX_CBS) {
                    out->cb_declared[cb_op.idx[0]] = 1u;
                    out->cb_vec4_count[cb_op.idx[0]] = cb_op.idx[1];
                }
            } else if (op == SB_OP_DCL_RESOURCE) {
                SB_OPERAND r_op;
                int rc = sb_decode_operand(tokens, &pos, end, 0, &r_op);
                if (rc != DXBC_OK)
                    return rc;
                if (r_op.idx[0] < DXBC_MAX_RESOURCES) {
                    out->res_declared[r_op.idx[0]] = 1u;
                    out->res_dim[r_op.idx[0]] = (uint8_t)((op_tok >> 11) & 0x1Fu);
                }
            } else if (op == SB_OP_DCL_SAMPLER) {
                SB_OPERAND s_op;
                int rc = sb_decode_operand(tokens, &pos, end, 0, &s_op);
                if (rc != DXBC_OK)
                    return rc;
                if (s_op.idx[0] < DXBC_MAX_SAMPLERS) {
                    out->samp_declared[s_op.idx[0]] = 1u;
                }
            } else if (op == SB_OP_DCL_INPUT || op == SB_OP_DCL_INPUT_SGV ||
                       op == SB_OP_DCL_INPUT_SIV || op == SB_OP_DCL_INPUT_PS ||
                       op == SB_OP_DCL_INPUT_PS_SGV || op == SB_OP_DCL_INPUT_PS_SIV) {
                SB_OPERAND in_op;
                int rc = sb_decode_operand(tokens, &pos, end, 0, &in_op);
                if (rc != DXBC_OK)
                    return rc;
                uint32_t sv = DXBC_SV_UNDEFINED;
                if (op == SB_OP_DCL_INPUT_SGV || op == SB_OP_DCL_INPUT_SIV ||
                    op == SB_OP_DCL_INPUT_PS_SGV || op == SB_OP_DCL_INPUT_PS_SIV) {
                    if (pos < end)
                        sv = tokens[pos] & 0xFFFFu;
                }
                if (in_op.type == SB_TYPE_INPUT && in_op.idx[0] < DXBC_MAX_INPUTS) {
                    DXBC_REG_DCL *d = &out->inputs[in_op.idx[0]];
                    d->declared = 1u;
                    d->mask |= in_op.mask;
                    d->system_value = sv;
                    if (op == SB_OP_DCL_INPUT_PS || op == SB_OP_DCL_INPUT_PS_SIV) {
                        d->interp_mode = (uint8_t)((op_tok >> 11) & 0xFu);
                    } else if (op == SB_OP_DCL_INPUT_PS_SGV) {
                        d->interp_mode = DXBC_INTERP_CONSTANT;
                    }
                }
            } else if (op == SB_OP_DCL_OUTPUT || op == SB_OP_DCL_OUTPUT_SGV ||
                       op == SB_OP_DCL_OUTPUT_SIV) {
                SB_OPERAND out_op;
                int rc = sb_decode_operand(tokens, &pos, end, 0, &out_op);
                if (rc != DXBC_OK)
                    return rc;
                uint32_t sv = DXBC_SV_UNDEFINED;
                if (op == SB_OP_DCL_OUTPUT_SGV || op == SB_OP_DCL_OUTPUT_SIV) {
                    if (pos < end)
                        sv = tokens[pos] & 0xFFFFu;
                }
                if (out_op.type == SB_TYPE_OUTPUT_DEPTH) {
                    out->outputs_depth = 1u;
                } else if (out_op.type == SB_TYPE_OUTPUT && out_op.idx[0] < DXBC_MAX_OUTPUTS) {
                    DXBC_REG_DCL *d = &out->outputs[out_op.idx[0]];
                    d->declared = 1u;
                    d->mask |= out_op.mask;
                    d->system_value = sv;
                }
            }
        } else {
            if (out->code_start_dword == len_tok)
                out->code_start_dword = pc;
            out->inst_count++;
            /* Validate every operand in the instruction stays within [pos, end]. */
            while (pos < end) {
                SB_OPERAND tmp;
                int rc = sb_decode_operand(tokens, &pos, end, 0, &tmp);
                if (rc != DXBC_OK)
                    return rc;
            }
        }

        pc = end;
    }

    return DXBC_OK;
}

int dxbc_parse_tokens(const uint32_t *tokens, uint32_t num_dwords, DXBC_PROGRAM *out) {
    if (!tokens || !out)
        return DXBC_ERR_INVALID_ARG;
    dxbc_memzero(out, sizeof(*out));
    return dxbc_parse_tokens_into(tokens, num_dwords, out);
}

int dxbc_parse_container(const uint8_t *blob, size_t size, DXBC_PROGRAM *out) {
    if (!blob || !out)
        return DXBC_ERR_INVALID_ARG;
    dxbc_memzero(out, sizeof(*out));

    if (size < 32u || (size & 3u) != 0u)
        return DXBC_ERR_TRUNCATED;
    if (blob[0] != 'D' || blob[1] != 'X' || blob[2] != 'B' || blob[3] != 'C')
        return DXBC_ERR_BAD_MAGIC;

    uint16_t ver_major = dxbc_rd_u16(blob + 20u);
    uint16_t ver_minor = dxbc_rd_u16(blob + 22u);
    uint32_t total_size = dxbc_rd_u32(blob + 24u);
    uint32_t part_count = dxbc_rd_u32(blob + 28u);

    if (ver_major != 1u || ver_minor != 0u)
        return DXBC_ERR_BAD_VERSION;
    if (total_size < 32u || total_size > size || (total_size & 3u) != 0u)
        return DXBC_ERR_TRUNCATED;
    if (part_count > 64u || 32u + (uint64_t)part_count * 4u > total_size)
        return DXBC_ERR_BAD_CHUNK;

    out->has_container = 1u;

    /* Verify Microsoft DXBC modified-MD5 checksum. */
    {
        uint8_t calc[16];
        if (dxbc_compute_checksum(blob, total_size, calc) == DXBC_OK) {
            uint8_t match = 1u;
            for (uint32_t i = 0u; i < 16u; ++i) {
                if (calc[i] != blob[4u + i]) {
                    match = 0u;
                    break;
                }
            }
            out->checksum_valid = match;
        }
    }

    const uint8_t *shdr_ptr = NULL;
    uint32_t shdr_len = 0u;
    uint8_t shdr_is_shex = 0u;

    for (uint32_t i = 0u; i < part_count; ++i) {
        uint32_t off = dxbc_rd_u32(blob + 32u + i * 4u);
        if ((off & 3u) != 0u || (uint64_t)off + 8u > total_size)
            return DXBC_ERR_BAD_CHUNK;
        const uint8_t *ch = blob + off;
        uint32_t fourcc = dxbc_rd_u32(ch);
        uint32_t clen = dxbc_rd_u32(ch + 4u);
        if ((clen & 3u) != 0u || (uint64_t)off + 8u + clen > total_size)
            return DXBC_ERR_BAD_CHUNK;
        const uint8_t *payload = ch + 8u;

        /* FourCCs in little-endian: 'ISGN' = 0x4E475349, etc. */
        if (fourcc == 0x4E475349u) { /* ISGN */
            int rc = dxbc_parse_sig_chunk(payload, clen, 0, out->isgn, &out->isgn_count);
            if (rc != DXBC_OK)
                return rc;
            out->has_isgn = 1u;
        } else if (fourcc == 0x31475349u) { /* ISG1 */
            int rc = dxbc_parse_sig_chunk(payload, clen, 1, out->isgn, &out->isgn_count);
            if (rc != DXBC_OK)
                return rc;
            out->has_isgn = 1u;
        } else if (fourcc == 0x4E47534Fu) { /* OSGN */
            int rc = dxbc_parse_sig_chunk(payload, clen, 0, out->osgn, &out->osgn_count);
            if (rc != DXBC_OK)
                return rc;
            out->has_osgn = 1u;
        } else if (fourcc == 0x3147534Fu || fourcc == 0x3547534Fu) { /* OSG1 / OSG5 */
            int rc = dxbc_parse_sig_chunk(payload, clen, 1, out->osgn, &out->osgn_count);
            if (rc != DXBC_OK)
                return rc;
            out->has_osgn = 1u;
        } else if (fourcc == 0x46454452u) { /* RDEF */
            int rc = dxbc_parse_rdef_chunk(payload, clen, out);
            if (rc != DXBC_OK)
                return rc;
        } else if (fourcc == 0x52444853u) { /* SHDR */
            if (!shdr_ptr) {
                shdr_ptr = payload;
                shdr_len = clen;
                shdr_is_shex = 0u;
            }
        } else if (fourcc == 0x58454853u) { /* SHEX */
            shdr_ptr = payload;
            shdr_len = clen;
            shdr_is_shex = 1u;
        }
    }

    if (!shdr_ptr || shdr_len < 8u)
        return DXBC_ERR_NO_SHADER;

    out->is_shex = shdr_is_shex;
    return dxbc_parse_tokens_into((const uint32_t *)shdr_ptr, shdr_len / 4u, out);
}

/* ---- SM 4.0 / 4.1 Executor ---- */

static uint32_t sb_eval_idx(const DXBC_EXEC_STATE *st, const SB_OPERAND *op, uint32_t dim) {
    uint32_t base = op->idx[dim];
    if (!op->has_rel[dim])
        return base;
    int32_t delta = 0;
    uint32_t ridx = op->rel_idx[dim];
    uint8_t rc = op->rel_comp[dim] & 3u;
    if (op->rel_type[dim] == SB_TYPE_TEMP && ridx < DXBC_MAX_TEMPS)
        delta = st->temps[ridx].i[rc];
    else if (op->rel_type[dim] == SB_TYPE_INPUT && ridx < DXBC_MAX_INPUTS)
        delta = st->inputs[ridx].i[rc];
    return (uint32_t)((int32_t)base + delta);
}

static DXBC_VEC4 sb_read_raw(const DXBC_PROGRAM *prog, const DXBC_EXEC_STATE *st,
                             const SB_OPERAND *op) {
    DXBC_VEC4 raw;
    raw.u[0] = 0u; raw.u[1] = 0u; raw.u[2] = 0u; raw.u[3] = 0u;

    switch (op->type) {
    case SB_TYPE_TEMP: {
        uint32_t i = sb_eval_idx(st, op, 0u);
        if (i < DXBC_MAX_TEMPS)
            raw = st->temps[i];
        break;
    }
    case SB_TYPE_INPUT: {
        uint32_t i = sb_eval_idx(st, op, 0u);
        if (i < DXBC_MAX_INPUTS)
            raw = st->inputs[i];
        break;
    }
    case SB_TYPE_OUTPUT: {
        uint32_t i = sb_eval_idx(st, op, 0u);
        if (i < DXBC_MAX_OUTPUTS)
            raw = st->outputs[i];
        break;
    }
    case SB_TYPE_IMMEDIATE32:
        raw.u[0] = op->imm[0];
        raw.u[1] = op->imm[1];
        raw.u[2] = op->imm[2];
        raw.u[3] = op->imm[3];
        break;
    case SB_TYPE_CONSTANT_BUFFER: {
        uint32_t slot = sb_eval_idx(st, op, 0u);
        uint32_t vec  = sb_eval_idx(st, op, 1u);
        if (slot < DXBC_MAX_CBS && st->cbs[slot].data != NULL) {
            uint64_t off = (uint64_t)vec * 16u;
            if (off + 16u <= st->cbs[slot].size_bytes) {
                const uint8_t *p = ((const uint8_t *)st->cbs[slot].data) + off;
                raw.u[0] = dxbc_rd_u32(p + 0u);
                raw.u[1] = dxbc_rd_u32(p + 4u);
                raw.u[2] = dxbc_rd_u32(p + 8u);
                raw.u[3] = dxbc_rd_u32(p + 12u);
            } else if (off < st->cbs[slot].size_bytes) {
                const uint8_t *p = ((const uint8_t *)st->cbs[slot].data) + off;
                uint32_t rem = (uint32_t)(st->cbs[slot].size_bytes - off);
                uint8_t tmp[16];
                dxbc_memzero(tmp, 16u);
                dxbc_memcpy(tmp, p, rem);
                raw.u[0] = dxbc_rd_u32(tmp + 0u);
                raw.u[1] = dxbc_rd_u32(tmp + 4u);
                raw.u[2] = dxbc_rd_u32(tmp + 8u);
                raw.u[3] = dxbc_rd_u32(tmp + 12u);
            }
        }
        break;
    }
    case SB_TYPE_IMMEDIATE_CB: {
        uint32_t vec = sb_eval_idx(st, op, 0u);
        if (prog->icb_dwords && vec < prog->icb_vec4_count) {
            raw.u[0] = prog->icb_dwords[vec * 4u + 0u];
            raw.u[1] = prog->icb_dwords[vec * 4u + 1u];
            raw.u[2] = prog->icb_dwords[vec * 4u + 2u];
            raw.u[3] = prog->icb_dwords[vec * 4u + 3u];
        }
        break;
    }
    case SB_TYPE_INPUT_PRIMID:
        raw.u[0] = st->primitive_id;
        raw.u[1] = st->primitive_id;
        raw.u[2] = st->primitive_id;
        raw.u[3] = st->primitive_id;
        break;
    default:
        break;
    }
    return raw;
}

static DXBC_VEC4 sb_read_src_u(const DXBC_PROGRAM *prog, const DXBC_EXEC_STATE *st,
                               const SB_OPERAND *op) {
    DXBC_VEC4 raw = sb_read_raw(prog, st, op);
    DXBC_VEC4 out;
    for (uint32_t c = 0u; c < 4u; ++c)
        out.u[c] = raw.u[op->swz[c] & 3u];
    return out;
}

static DXBC_VEC4 sb_read_src_f(const DXBC_PROGRAM *prog, const DXBC_EXEC_STATE *st,
                               const SB_OPERAND *op) {
    DXBC_VEC4 out = sb_read_src_u(prog, st, op);
    if (op->modifier != SB_MOD_NONE) {
        for (uint32_t c = 0u; c < 4u; ++c) {
            float f = out.f[c];
            if (op->modifier == SB_MOD_NEG)
                f = -f;
            else if (op->modifier == SB_MOD_ABS)
                f = dxbc_fabsf(f);
            else if (op->modifier == SB_MOD_ABSNEG)
                f = -dxbc_fabsf(f);
            out.f[c] = f;
        }
    }
    return out;
}

static void sb_write_dst_u(DXBC_EXEC_STATE *st, const SB_OPERAND *dst,
                           const DXBC_VEC4 *val, int sat_float) {
    if (dst->type == SB_TYPE_NULL)
        return;
    DXBC_VEC4 w = *val;
    if (sat_float) {
        for (uint32_t c = 0u; c < 4u; ++c)
            w.f[c] = dxbc_clamp01(w.f[c]);
    }
    if (dst->type == SB_TYPE_OUTPUT_DEPTH) {
        st->out_depth = w.f[0];
        st->wrote_depth = 1u;
        return;
    }
    DXBC_VEC4 *target = NULL;
    if (dst->type == SB_TYPE_TEMP) {
        uint32_t i = sb_eval_idx(st, dst, 0u);
        if (i < DXBC_MAX_TEMPS)
            target = &st->temps[i];
    } else if (dst->type == SB_TYPE_OUTPUT) {
        uint32_t i = sb_eval_idx(st, dst, 0u);
        if (i < DXBC_MAX_OUTPUTS)
            target = &st->outputs[i];
    }
    if (!target)
        return;
    for (uint32_t c = 0u; c < 4u; ++c) {
        if (dst->mask & (1u << c))
            target->u[c] = w.u[c];
    }
}

static int sb_test_cond(uint32_t op_tok, const DXBC_VEC4 *cond) {
    int want_nz = (op_tok & SB_OP_TEST_NZ_MASK) != 0u;
    int is_nz = (cond->u[0] != 0u);
    return want_nz ? is_nz : !is_nz;
}

/* Scan forward from `pc` to matching ELSE/ENDIF or ENDLOOP. */
static uint32_t sb_skip_block(const uint32_t *tokens, uint32_t pc, uint32_t end_pc,
                              int stop_at_else, int target_loop) {
    int depth = 0;
    while (pc < end_pc) {
        uint32_t tok = tokens[pc];
        uint32_t op = tok & SB_OP_TYPE_MASK;
        uint32_t step = (op == SB_OP_CUSTOMDATA)
                            ? ((pc + 1u < end_pc) ? tokens[pc + 1u] : end_pc - pc)
                            : ((tok >> 24) & 0x7Fu);
        if (step == 0u || pc + step > end_pc)
            return end_pc;

        if (target_loop) {
            if (op == SB_OP_LOOP) {
                depth++;
            } else if (op == SB_OP_ENDLOOP) {
                if (depth == 0)
                    return pc;
                depth--;
            }
        } else {
            if (op == SB_OP_IF) {
                depth++;
            } else if (op == SB_OP_ELSE) {
                if (depth == 0 && stop_at_else)
                    return pc;
            } else if (op == SB_OP_ENDIF) {
                if (depth == 0)
                    return pc;
                depth--;
            }
        }
        pc += step;
    }
    return end_pc;
}

static int sb_sext4(uint32_t v) {
    v &= 0xFu;
    return (v & 8u) ? (int)(v | ~0xFu) : (int)v;
}

int dxbc_exec(const DXBC_PROGRAM *prog, DXBC_EXEC_STATE *st) {
    if (!prog || !st || !prog->tokens || prog->token_dwords < 2u)
        return DXBC_ERR_INVALID_ARG;

    st->discarded = 0u;
    st->wrote_depth = 0u;
    st->steps_executed = 0u;

    const uint32_t *tokens = prog->tokens;
    uint32_t end_pc = prog->token_dwords;
    uint32_t pc = prog->code_start_dword;

    uint32_t loop_stack[DXBC_MAX_FLOW_DEPTH];
    uint32_t loop_sp = 0u;

    while (pc < end_pc) {
        if (++st->steps_executed > DXBC_MAX_EXEC_STEPS)
            return DXBC_ERR_EXEC_TIMEOUT;

        uint32_t op_tok = tokens[pc];
        uint32_t op = op_tok & SB_OP_TYPE_MASK;
        if (op == SB_OP_CUSTOMDATA) {
            uint32_t clen = tokens[pc + 1u];
            pc += clen;
            continue;
        }
        uint32_t inst_len = (op_tok >> 24) & 0x7Fu;
        uint32_t next_pc = pc + inst_len;
        if (inst_len == 0u || next_pc > end_pc)
            return DXBC_ERR_BAD_OPCODE;

        uint32_t pos = pc + 1u;
        int sat = (op_tok & SB_OP_SAT_MASK) != 0u;
        int off_u = 0, off_v = 0, off_w = 0;

        /* Decode extended opcode tokens (e.g. texel offsets for sample/ld). */
        uint32_t ext_flag = op_tok & SB_OP_EXT_MASK;
        for (uint32_t ext_n = 0u; ext_flag != 0u; ++ext_n) {
            if (ext_n >= 4u || pos >= next_pc)
                return DXBC_ERR_BAD_OPCODE;
            uint32_t etok = tokens[pos++];
            if ((etok & 0x3Fu) == SB_EXT_OP_SAMPLE_CONTROLS) {
                off_u = sb_sext4(etok >> 9);
                off_v = sb_sext4(etok >> 13);
                off_w = sb_sext4(etok >> 17);
            }
            ext_flag = etok & 0x80000000u;
        }

        if (dxbc_is_dcl_opcode(op) || op == SB_OP_NOP || op == SB_OP_LABEL) {
            pc = next_pc;
            continue;
        }

        /* Decode instruction operands into bounded array (max 6 for sample_d). */
        SB_OPERAND ops[6];
        uint32_t nops = 0u;
        while (pos < next_pc && nops < 6u) {
            int rc = sb_decode_operand(tokens, &pos, next_pc, 0, &ops[nops]);
            if (rc != DXBC_OK)
                return rc;
            nops++;
        }

        DXBC_VEC4 res;
        res.u[0] = 0u; res.u[1] = 0u; res.u[2] = 0u; res.u[3] = 0u;

        switch (op) {
        case SB_OP_RET:
            return DXBC_OK;

        case SB_OP_RETC:
            if (nops >= 1u) {
                DXBC_VEC4 c = sb_read_src_u(prog, st, &ops[0]);
                if (sb_test_cond(op_tok, &c))
                    return DXBC_OK;
            }
            break;

        case SB_OP_DISCARD:
            if (nops >= 1u) {
                DXBC_VEC4 c = sb_read_src_u(prog, st, &ops[0]);
                if (sb_test_cond(op_tok, &c)) {
                    st->discarded = 1u;
                    return DXBC_OK;
                }
            }
            break;

        case SB_OP_IF:
            if (nops >= 1u) {
                DXBC_VEC4 c = sb_read_src_u(prog, st, &ops[0]);
                if (!sb_test_cond(op_tok, &c)) {
                    uint32_t target = sb_skip_block(tokens, next_pc, end_pc, 1, 0);
                    if (target < end_pc) {
                        uint32_t tlen = (tokens[target] >> 24) & 0x7Fu;
                        next_pc = target + (tlen ? tlen : 1u);
                    } else {
                        next_pc = end_pc;
                    }
                }
            }
            break;

        case SB_OP_ELSE: {
            uint32_t target = sb_skip_block(tokens, next_pc, end_pc, 0, 0);
            if (target < end_pc) {
                uint32_t tlen = (tokens[target] >> 24) & 0x7Fu;
                next_pc = target + (tlen ? tlen : 1u);
            } else {
                next_pc = end_pc;
            }
            break;
        }

        case SB_OP_ENDIF:
            break;

        case SB_OP_LOOP:
            if (loop_sp < DXBC_MAX_FLOW_DEPTH)
                loop_stack[loop_sp++] = next_pc;
            break;

        case SB_OP_ENDLOOP:
            if (loop_sp > 0u)
                next_pc = loop_stack[loop_sp - 1u];
            break;

        case SB_OP_BREAK: {
            if (loop_sp > 0u)
                loop_sp--;
            uint32_t target = sb_skip_block(tokens, next_pc, end_pc, 0, 1);
            if (target < end_pc) {
                uint32_t tlen = (tokens[target] >> 24) & 0x7Fu;
                next_pc = target + (tlen ? tlen : 1u);
            } else {
                next_pc = end_pc;
            }
            break;
        }

        case SB_OP_BREAKC:
            if (nops >= 1u) {
                DXBC_VEC4 c = sb_read_src_u(prog, st, &ops[0]);
                if (sb_test_cond(op_tok, &c)) {
                    if (loop_sp > 0u)
                        loop_sp--;
                    uint32_t target = sb_skip_block(tokens, next_pc, end_pc, 0, 1);
                    if (target < end_pc) {
                        uint32_t tlen = (tokens[target] >> 24) & 0x7Fu;
                        next_pc = target + (tlen ? tlen : 1u);
                    } else {
                        next_pc = end_pc;
                    }
                }
            }
            break;

        case SB_OP_CONTINUE:
            if (loop_sp > 0u)
                next_pc = loop_stack[loop_sp - 1u];
            break;

        case SB_OP_CONTINUEC:
            if (nops >= 1u && loop_sp > 0u) {
                DXBC_VEC4 c = sb_read_src_u(prog, st, &ops[0]);
                if (sb_test_cond(op_tok, &c))
                    next_pc = loop_stack[loop_sp - 1u];
            }
            break;

        case SB_OP_MOV:
            if (nops >= 2u) {
                res = sb_read_src_f(prog, st, &ops[1]);
                sb_write_dst_u(st, &ops[0], &res, sat);
            }
            break;

        case SB_OP_MOVC:
            if (nops >= 4u) {
                DXBC_VEC4 cond = sb_read_src_u(prog, st, &ops[1]);
                DXBC_VEC4 a = sb_read_src_f(prog, st, &ops[2]);
                DXBC_VEC4 b = sb_read_src_f(prog, st, &ops[3]);
                for (uint32_t c = 0u; c < 4u; ++c)
                    res.u[c] = (cond.u[c] != 0u) ? a.u[c] : b.u[c];
                sb_write_dst_u(st, &ops[0], &res, sat);
            }
            break;

        case SB_OP_ADD:
            if (nops >= 3u) {
                DXBC_VEC4 a = sb_read_src_f(prog, st, &ops[1]);
                DXBC_VEC4 b = sb_read_src_f(prog, st, &ops[2]);
                for (uint32_t c = 0u; c < 4u; ++c)
                    res.f[c] = a.f[c] + b.f[c];
                sb_write_dst_u(st, &ops[0], &res, sat);
            }
            break;

        case SB_OP_MUL:
            if (nops >= 3u) {
                DXBC_VEC4 a = sb_read_src_f(prog, st, &ops[1]);
                DXBC_VEC4 b = sb_read_src_f(prog, st, &ops[2]);
                for (uint32_t c = 0u; c < 4u; ++c)
                    res.f[c] = a.f[c] * b.f[c];
                sb_write_dst_u(st, &ops[0], &res, sat);
            }
            break;

        case SB_OP_MAD:
            if (nops >= 4u) {
                DXBC_VEC4 a = sb_read_src_f(prog, st, &ops[1]);
                DXBC_VEC4 b = sb_read_src_f(prog, st, &ops[2]);
                DXBC_VEC4 d = sb_read_src_f(prog, st, &ops[3]);
                for (uint32_t c = 0u; c < 4u; ++c)
                    res.f[c] = a.f[c] * b.f[c] + d.f[c];
                sb_write_dst_u(st, &ops[0], &res, sat);
            }
            break;

        case SB_OP_DIV:
            if (nops >= 3u) {
                DXBC_VEC4 a = sb_read_src_f(prog, st, &ops[1]);
                DXBC_VEC4 b = sb_read_src_f(prog, st, &ops[2]);
                for (uint32_t c = 0u; c < 4u; ++c)
                    res.f[c] = (b.f[c] != 0.0f) ? (a.f[c] / b.f[c]) : 0.0f;
                sb_write_dst_u(st, &ops[0], &res, sat);
            }
            break;

        case SB_OP_DP2:
            if (nops >= 3u) {
                DXBC_VEC4 a = sb_read_src_f(prog, st, &ops[1]);
                DXBC_VEC4 b = sb_read_src_f(prog, st, &ops[2]);
                float dot = a.f[0] * b.f[0] + a.f[1] * b.f[1];
                res.f[0] = res.f[1] = res.f[2] = res.f[3] = dot;
                sb_write_dst_u(st, &ops[0], &res, sat);
            }
            break;

        case SB_OP_DP3:
            if (nops >= 3u) {
                DXBC_VEC4 a = sb_read_src_f(prog, st, &ops[1]);
                DXBC_VEC4 b = sb_read_src_f(prog, st, &ops[2]);
                float dot = a.f[0] * b.f[0] + a.f[1] * b.f[1] + a.f[2] * b.f[2];
                res.f[0] = res.f[1] = res.f[2] = res.f[3] = dot;
                sb_write_dst_u(st, &ops[0], &res, sat);
            }
            break;

        case SB_OP_DP4:
            if (nops >= 3u) {
                DXBC_VEC4 a = sb_read_src_f(prog, st, &ops[1]);
                DXBC_VEC4 b = sb_read_src_f(prog, st, &ops[2]);
                float dot = a.f[0] * b.f[0] + a.f[1] * b.f[1] +
                            a.f[2] * b.f[2] + a.f[3] * b.f[3];
                res.f[0] = res.f[1] = res.f[2] = res.f[3] = dot;
                sb_write_dst_u(st, &ops[0], &res, sat);
            }
            break;

        case SB_OP_MIN:
            if (nops >= 3u) {
                DXBC_VEC4 a = sb_read_src_f(prog, st, &ops[1]);
                DXBC_VEC4 b = sb_read_src_f(prog, st, &ops[2]);
                for (uint32_t c = 0u; c < 4u; ++c)
                    res.f[c] = (a.f[c] < b.f[c]) ? a.f[c] : b.f[c];
                sb_write_dst_u(st, &ops[0], &res, sat);
            }
            break;

        case SB_OP_MAX:
            if (nops >= 3u) {
                DXBC_VEC4 a = sb_read_src_f(prog, st, &ops[1]);
                DXBC_VEC4 b = sb_read_src_f(prog, st, &ops[2]);
                for (uint32_t c = 0u; c < 4u; ++c)
                    res.f[c] = (a.f[c] > b.f[c]) ? a.f[c] : b.f[c];
                sb_write_dst_u(st, &ops[0], &res, sat);
            }
            break;

        case SB_OP_FRC:
            if (nops >= 2u) {
                DXBC_VEC4 a = sb_read_src_f(prog, st, &ops[1]);
                for (uint32_t c = 0u; c < 4u; ++c)
                    res.f[c] = a.f[c] - dxbc_floorf(a.f[c]);
                sb_write_dst_u(st, &ops[0], &res, sat);
            }
            break;

        case SB_OP_SQRT:
            if (nops >= 2u) {
                DXBC_VEC4 a = sb_read_src_f(prog, st, &ops[1]);
                for (uint32_t c = 0u; c < 4u; ++c)
                    res.f[c] = dxbc_sqrtf(a.f[c]);
                sb_write_dst_u(st, &ops[0], &res, sat);
            }
            break;

        case SB_OP_RSQ:
            if (nops >= 2u) {
                DXBC_VEC4 a = sb_read_src_f(prog, st, &ops[1]);
                for (uint32_t c = 0u; c < 4u; ++c)
                    res.f[c] = dxbc_rsqf(a.f[c]);
                sb_write_dst_u(st, &ops[0], &res, sat);
            }
            break;

        case SB_OP_EXP:
            if (nops >= 2u) {
                DXBC_VEC4 a = sb_read_src_f(prog, st, &ops[1]);
                for (uint32_t c = 0u; c < 4u; ++c)
                    res.f[c] = dxbc_exp2f(a.f[c]);
                sb_write_dst_u(st, &ops[0], &res, sat);
            }
            break;

        case SB_OP_LOG:
            if (nops >= 2u) {
                DXBC_VEC4 a = sb_read_src_f(prog, st, &ops[1]);
                for (uint32_t c = 0u; c < 4u; ++c)
                    res.f[c] = dxbc_log2f(a.f[c]);
                sb_write_dst_u(st, &ops[0], &res, sat);
            }
            break;

        case SB_OP_SINCOS:
            if (nops >= 3u) {
                DXBC_VEC4 a = sb_read_src_f(prog, st, &ops[2]);
                DXBC_VEC4 sv, cv;
                for (uint32_t c = 0u; c < 4u; ++c)
                    dxbc_sincosf(a.f[c], &sv.f[c], &cv.f[c]);
                sb_write_dst_u(st, &ops[0], &sv, sat);
                sb_write_dst_u(st, &ops[1], &cv, sat);
            }
            break;

        case SB_OP_ROUND_NE:
        case SB_OP_ROUND_NI:
        case SB_OP_ROUND_PI:
        case SB_OP_ROUND_Z:
            if (nops >= 2u) {
                DXBC_VEC4 a = sb_read_src_f(prog, st, &ops[1]);
                for (uint32_t c = 0u; c < 4u; ++c) {
                    if (op == SB_OP_ROUND_NE)
                        res.f[c] = dxbc_round_ne(a.f[c]);
                    else if (op == SB_OP_ROUND_NI)
                        res.f[c] = dxbc_floorf(a.f[c]);
                    else if (op == SB_OP_ROUND_PI)
                        res.f[c] = dxbc_ceilf(a.f[c]);
                    else
                        res.f[c] = dxbc_truncf(a.f[c]);
                }
                sb_write_dst_u(st, &ops[0], &res, sat);
            }
            break;

        case SB_OP_EQ:
        case SB_OP_NE:
        case SB_OP_LT:
        case SB_OP_GE:
            if (nops >= 3u) {
                DXBC_VEC4 a = sb_read_src_f(prog, st, &ops[1]);
                DXBC_VEC4 b = sb_read_src_f(prog, st, &ops[2]);
                for (uint32_t c = 0u; c < 4u; ++c) {
                    int t = 0;
                    if (op == SB_OP_EQ) t = (a.f[c] == b.f[c]);
                    else if (op == SB_OP_NE) t = (a.f[c] != b.f[c]);
                    else if (op == SB_OP_LT) t = (a.f[c] < b.f[c]);
                    else t = (a.f[c] >= b.f[c]);
                    res.u[c] = t ? 0xFFFFFFFFu : 0u;
                }
                sb_write_dst_u(st, &ops[0], &res, 0);
            }
            break;

        case SB_OP_AND:
        case SB_OP_OR:
        case SB_OP_XOR:
        case SB_OP_IADD:
        case SB_OP_IMIN:
        case SB_OP_IMAX:
        case SB_OP_UMIN:
        case SB_OP_UMAX:
        case SB_OP_ISHL:
        case SB_OP_ISHR:
        case SB_OP_USHR:
        case SB_OP_IEQ:
        case SB_OP_INE:
        case SB_OP_ILT:
        case SB_OP_IGE:
        case SB_OP_ULT:
        case SB_OP_UGE:
            if (nops >= 3u) {
                DXBC_VEC4 a = sb_read_src_u(prog, st, &ops[1]);
                DXBC_VEC4 b = sb_read_src_u(prog, st, &ops[2]);
                for (uint32_t c = 0u; c < 4u; ++c) {
                    switch (op) {
                    case SB_OP_AND:  res.u[c] = a.u[c] & b.u[c]; break;
                    case SB_OP_OR:   res.u[c] = a.u[c] | b.u[c]; break;
                    case SB_OP_XOR:  res.u[c] = a.u[c] ^ b.u[c]; break;
                    case SB_OP_IADD: res.i[c] = a.i[c] + b.i[c]; break;
                    case SB_OP_IMIN: res.i[c] = (a.i[c] < b.i[c]) ? a.i[c] : b.i[c]; break;
                    case SB_OP_IMAX: res.i[c] = (a.i[c] > b.i[c]) ? a.i[c] : b.i[c]; break;
                    case SB_OP_UMIN: res.u[c] = (a.u[c] < b.u[c]) ? a.u[c] : b.u[c]; break;
                    case SB_OP_UMAX: res.u[c] = (a.u[c] > b.u[c]) ? a.u[c] : b.u[c]; break;
                    case SB_OP_ISHL: res.u[c] = a.u[c] << (b.u[c] & 31u); break;
                    case SB_OP_ISHR: res.i[c] = a.i[c] >> (b.u[c] & 31u); break;
                    case SB_OP_USHR: res.u[c] = a.u[c] >> (b.u[c] & 31u); break;
                    case SB_OP_IEQ:  res.u[c] = (a.i[c] == b.i[c]) ? 0xFFFFFFFFu : 0u; break;
                    case SB_OP_INE:  res.u[c] = (a.i[c] != b.i[c]) ? 0xFFFFFFFFu : 0u; break;
                    case SB_OP_ILT:  res.u[c] = (a.i[c] <  b.i[c]) ? 0xFFFFFFFFu : 0u; break;
                    case SB_OP_IGE:  res.u[c] = (a.i[c] >= b.i[c]) ? 0xFFFFFFFFu : 0u; break;
                    case SB_OP_ULT:  res.u[c] = (a.u[c] <  b.u[c]) ? 0xFFFFFFFFu : 0u; break;
                    case SB_OP_UGE:  res.u[c] = (a.u[c] >= b.u[c]) ? 0xFFFFFFFFu : 0u; break;
                    default: break;
                    }
                }
                sb_write_dst_u(st, &ops[0], &res, 0);
            }
            break;

        case SB_OP_NOT:
        case SB_OP_INEG:
        case SB_OP_FTOI:
        case SB_OP_FTOU:
        case SB_OP_ITOF:
        case SB_OP_UTOF:
            if (nops >= 2u) {
                DXBC_VEC4 a = (op == SB_OP_FTOI || op == SB_OP_FTOU)
                                  ? sb_read_src_f(prog, st, &ops[1])
                                  : sb_read_src_u(prog, st, &ops[1]);
                for (uint32_t c = 0u; c < 4u; ++c) {
                    if (op == SB_OP_NOT)       res.u[c] = ~a.u[c];
                    else if (op == SB_OP_INEG) res.i[c] = -a.i[c];
                    else if (op == SB_OP_FTOI) res.i[c] = (int32_t)a.f[c];
                    else if (op == SB_OP_FTOU) res.u[c] = (a.f[c] > 0.0f) ? (uint32_t)a.f[c] : 0u;
                    else if (op == SB_OP_ITOF) res.f[c] = (float)a.i[c];
                    else                       res.f[c] = (float)a.u[c];
                }
                sb_write_dst_u(st, &ops[0], &res, (op == SB_OP_ITOF || op == SB_OP_UTOF) ? sat : 0);
            }
            break;

        case SB_OP_IMAD:
        case SB_OP_UMAD:
            if (nops >= 4u) {
                DXBC_VEC4 a = sb_read_src_u(prog, st, &ops[1]);
                DXBC_VEC4 b = sb_read_src_u(prog, st, &ops[2]);
                DXBC_VEC4 d = sb_read_src_u(prog, st, &ops[3]);
                for (uint32_t c = 0u; c < 4u; ++c)
                    res.u[c] = a.u[c] * b.u[c] + d.u[c];
                sb_write_dst_u(st, &ops[0], &res, 0);
            }
            break;

        case SB_OP_IMUL:
        case SB_OP_UMUL:
            if (nops >= 4u) {
                DXBC_VEC4 a = sb_read_src_u(prog, st, &ops[2]);
                DXBC_VEC4 b = sb_read_src_u(prog, st, &ops[3]);
                DXBC_VEC4 hi, lo;
                for (uint32_t c = 0u; c < 4u; ++c) {
                    if (op == SB_OP_IMUL) {
                        int64_t p = (int64_t)a.i[c] * (int64_t)b.i[c];
                        lo.u[c] = (uint32_t)((uint64_t)p & 0xFFFFFFFFu);
                        hi.u[c] = (uint32_t)(((uint64_t)p >> 32) & 0xFFFFFFFFu);
                    } else {
                        uint64_t p = (uint64_t)a.u[c] * (uint64_t)b.u[c];
                        lo.u[c] = (uint32_t)(p & 0xFFFFFFFFu);
                        hi.u[c] = (uint32_t)((p >> 32) & 0xFFFFFFFFu);
                    }
                }
                sb_write_dst_u(st, &ops[0], &hi, 0);
                sb_write_dst_u(st, &ops[1], &lo, 0);
            }
            break;

        case SB_OP_SAMPLE:
        case SB_OP_SAMPLE_L:
        case SB_OP_SAMPLE_B:
        case SB_OP_SAMPLE_D:
        case SB_OP_SAMPLE_C:
        case SB_OP_SAMPLE_C_LZ:
            /* sample dst, srcAddress, srcResource(t#), srcSampler(s#)[, lod/bias/ref] */
            if (nops >= 4u) {
                DXBC_VEC4 coord = sb_read_src_f(prog, st, &ops[1]);
                uint32_t tex_slot  = sb_eval_idx(st, &ops[2], 0u);
                uint32_t samp_slot = sb_eval_idx(st, &ops[3], 0u);
                float lod_val = 0.0f;
                if ((op == SB_OP_SAMPLE_L || op == SB_OP_SAMPLE_B) && nops >= 5u) {
                    DXBC_VEC4 lv = sb_read_src_f(prog, st, &ops[4]);
                    lod_val = lv.f[0];
                }
                DXBC_VEC4 raw_tex;
                raw_tex.f[0] = 0.0f; raw_tex.f[1] = 0.0f; raw_tex.f[2] = 0.0f; raw_tex.f[3] = 1.0f;
                if (st->sample_fn) {
                    st->sample_fn(st->sample_ctx, tex_slot, samp_slot,
                                  &coord, lod_val, 0, off_u, off_v, off_w, &raw_tex);
                }
                /* Apply resource operand swizzle (ops[2].swz) before writing dst. */
                for (uint32_t c = 0u; c < 4u; ++c)
                    res.u[c] = raw_tex.u[ops[2].swz[c] & 3u];
                sb_write_dst_u(st, &ops[0], &res, sat);
            }
            break;

        case SB_OP_LD:
            /* ld dst, srcAddress(int), srcResource(t#) */
            if (nops >= 3u) {
                DXBC_VEC4 coord = sb_read_src_u(prog, st, &ops[1]);
                uint32_t tex_slot = sb_eval_idx(st, &ops[2], 0u);
                DXBC_VEC4 raw_tex;
                raw_tex.u[0] = 0u; raw_tex.u[1] = 0u; raw_tex.u[2] = 0u; raw_tex.u[3] = 0u;
                if (st->sample_fn) {
                    st->sample_fn(st->sample_ctx, tex_slot, 0u,
                                  &coord, 0.0f, 1, off_u, off_v, off_w, &raw_tex);
                }
                for (uint32_t c = 0u; c < 4u; ++c)
                    res.u[c] = raw_tex.u[ops[2].swz[c] & 3u];
                sb_write_dst_u(st, &ops[0], &res, 0);
            }
            break;

        case SB_OP_DERIV_RTX:
        case SB_OP_DERIV_RTY:
            /* Scalar pixel execution fallback: zero derivative. */
            if (nops >= 2u) {
                res.f[0] = 0.0f; res.f[1] = 0.0f; res.f[2] = 0.0f; res.f[3] = 0.0f;
                sb_write_dst_u(st, &ops[0], &res, sat);
            }
            break;

        default:
            /* Unhandled optional opcode: no-op safely without faulting. */
            break;
        }

        pc = next_pc;
    }

    return DXBC_OK;
}
