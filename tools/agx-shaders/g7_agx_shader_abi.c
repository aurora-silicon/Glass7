/* SPDX-License-Identifier: MIT */
/*
 * Freestanding C11 implementation of the Glass7 D3D9 -> G15C AGX3B shader ABI:
 *   - Pure-integer SHA-256 (zero CRT/libcrypto/FP)
 *   - Bounded fail-closed D3D9 SM 2.0 (vs_2_0 / ps_2_0) token validator
 *   - Fail-closed .g7sb binary physical-compatible bundle verifier
 *   - Bounds-checked G7R_DATA_VA constant register staging
 */

#include "g7_agx_shader_abi.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ---- Little-endian & big-endian helpers (strict-align safe) ---- */

static uint32_t ld_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t ld_le64(const uint8_t *p)
{
    return (uint64_t)ld_le32(p) | ((uint64_t)ld_le32(p + 4u) << 32);
}

static void st_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t ld_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}

static void st_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xffu);
    p[1] = (uint8_t)((v >> 16) & 0xffu);
    p[2] = (uint8_t)((v >> 8) & 0xffu);
    p[3] = (uint8_t)(v & 0xffu);
}

static int f32_bits_finite(uint32_t bits)
{
    return (bits & UINT32_C(0x7fffffff)) < UINT32_C(0x7f800000);
}

static uint32_t popcount32(uint32_t x)
{
    uint32_t n = 0u;
    while (x != 0u) {
        x &= x - 1u;
        n++;
    }
    return n;
}

static int const_time_eq32(const uint8_t a[32], const uint8_t b[32])
{
    uint32_t diff = 0u;
    size_t i;
    for (i = 0u; i < 32u; ++i)
        diff |= (uint32_t)(a[i] ^ b[i]);
    return diff == 0u;
}

/* ---- Pure freestanding SHA-256 ---- */

static uint32_t rotr32(uint32_t x, uint32_t n)
{
    return (x >> n) | (x << (32u - n));
}

static const uint32_t g7s_sha256_k[64] = {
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

static void sha256_compress(uint32_t state[8], const uint8_t block[64])
{
    uint32_t w[64];
    uint32_t a, b, c, d, e, f, g, h;
    uint32_t i;

#if defined(__clang__)
#pragma clang loop vectorize(disable) interleave(disable)
#endif
    for (i = 0u; i < 16u; ++i)
        w[i] = ld_be32(block + i * 4u);
#if defined(__clang__)
#pragma clang loop vectorize(disable) interleave(disable)
#endif
    for (i = 16u; i < 64u; ++i) {
        uint32_t s0 = rotr32(w[i - 15u], 7u) ^ rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
        uint32_t s1 = rotr32(w[i - 2u], 17u) ^ rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    a = state[0]; b = state[1]; c = state[2]; d = state[3];
    e = state[4]; f = state[5]; g = state[6]; h = state[7];

#if defined(__clang__)
#pragma clang loop vectorize(disable) interleave(disable)
#endif
    for (i = 0u; i < 64u; ++i) {
        uint32_t S1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + S1 + ch + g7s_sha256_k[i] + w[i];
        uint32_t S0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

void g7s_sha256(const uint8_t *data, size_t len, uint8_t out[32])
{
    uint32_t state[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    uint8_t tail[64];
    size_t pos = 0u;
    size_t rem;
    uint64_t bit_len = (uint64_t)len * UINT64_C(8);
    uint32_t i;

    if (out == NULL)
        return;

    while (len - pos >= 64u) {
        sha256_compress(state, data + pos);
        pos += 64u;
    }

    rem = len - pos;
    memset(tail, 0, sizeof(tail));
    if (rem > 0u && data != NULL)
        memcpy(tail, data + pos, rem);
    tail[rem] = 0x80u;

    if (rem >= 56u) {
        sha256_compress(state, tail);
        memset(tail, 0, sizeof(tail));
    }
    st_be32(tail + 56u, (uint32_t)(bit_len >> 32));
    st_be32(tail + 60u, (uint32_t)(bit_len & UINT64_C(0xffffffff)));
    sha256_compress(state, tail);

    for (i = 0u; i < 8u; ++i)
        st_be32(out + i * 4u, state[i]);
}

/* ---- D3D9 SM 2.0 Token Definitions & Freestanding Validator ---- */

#define D3D_OP_MASK             0x0000FFFFu
#define D3D_CTRL_MASK           0x00FF0000u
#define D3D_INSTLEN_SHIFT       24u
#define D3D_INSTLEN_MASK        0x0F000000u
#define D3D_INST_RSVD_MASK      0xF0000000u /* bit31, coissue(30), rsvd(29), pred(28) */
#define D3D_COMMENT_SHIFT       16u
#define D3D_COMMENT_MASK        0x7FFF0000u

#define D3D_PARAM_BIT           0x80000000u
#define D3D_ADDRMODE_MASK       0x00002000u /* relative addressing bit 13 */
#define D3D_PARAM_RSVD_MASK     0x0000C000u
#define D3D_REGNUM_MASK         0x000007FFu
#define D3D_REGTYPE_MASK1       0x70000000u
#define D3D_REGTYPE_SHIFT1      28u
#define D3D_REGTYPE_MASK2       0x00001800u
#define D3D_REGTYPE_SHIFT2      8u
#define D3D_WRITEMASK_ALL       0x000F0000u
#define D3D_DSTMOD_MASK         0x00F00000u
#define D3D_DSTMOD_SAT          0x00100000u
#define D3D_DSTMOD_PP           0x00200000u
#define D3D_DSTMOD_CENTROID     0x00400000u
#define D3D_DSTSHIFT_MASK       0x0F000000u
#define D3D_SRCMOD_MASK         0x0F000000u

/* Opcodes */
#define D3D_OP_NOP              0x0000u
#define D3D_OP_MOV              0x0001u
#define D3D_OP_ADD              0x0002u
#define D3D_OP_SUB              0x0003u
#define D3D_OP_MAD              0x0004u
#define D3D_OP_MUL              0x0005u
#define D3D_OP_RCP              0x0006u
#define D3D_OP_RSQ              0x0007u
#define D3D_OP_DP3              0x0008u
#define D3D_OP_DP4              0x0009u
#define D3D_OP_MIN              0x000Au
#define D3D_OP_MAX              0x000Bu
#define D3D_OP_SLT              0x000Cu
#define D3D_OP_SGE              0x000Du
#define D3D_OP_EXP              0x000Eu
#define D3D_OP_LOG              0x000Fu
#define D3D_OP_LRP              0x0012u
#define D3D_OP_FRC              0x0013u
#define D3D_OP_M4x4             0x0014u
#define D3D_OP_M4x3             0x0015u
#define D3D_OP_M3x4             0x0016u
#define D3D_OP_M3x3             0x0017u
#define D3D_OP_M3x2             0x0018u
#define D3D_OP_DCL              0x001Fu
#define D3D_OP_TEX              0x0042u
#define D3D_OP_POW              0x0020u
#define D3D_OP_CRS              0x0021u
#define D3D_OP_ABS              0x0023u
#define D3D_OP_NRM              0x0024u
#define D3D_OP_SINCOS           0x0025u
#define D3D_OP_DEF              0x0051u
#define D3D_OP_CMP              0x0058u
#define D3D_OP_DP2ADD           0x0059u
#define D3D_OP_COMMENT          0xFFFEu

/* Register types */
#define D3D_RT_TEMP             0u
#define D3D_RT_INPUT            1u
#define D3D_RT_CONST            2u
#define D3D_RT_TEXTURE          3u  /* PS texture / VS addr */
#define D3D_RT_RASTOUT          4u  /* VS oPos (0), oFog (1), oPts (2) */
#define D3D_RT_ATTROUT          5u  /* VS oD0 (0), oD1 (1) */
#define D3D_RT_TEXCRDOUT        6u  /* VS oT0..oT7 */
#define D3D_RT_COLOROUT         8u  /* PS oC0..oC3 */

/* DCL usages */
#define D3D_USAGE_POSITION      0u
#define D3D_USAGE_TEXCOORD      5u
#define D3D_USAGE_COLOR         10u

static uint32_t d3d_reg_type(uint32_t tok)
{
    return ((tok & D3D_REGTYPE_MASK1) >> D3D_REGTYPE_SHIFT1) |
           ((tok & D3D_REGTYPE_MASK2) >> D3D_REGTYPE_SHIFT2);
}

static uint32_t d3d_reg_num(uint32_t tok)
{
    return tok & D3D_REGNUM_MASK;
}

static int d3d_srcmod_supported(uint32_t mod)
{
    switch (mod >> 24) {
    case 0x0u: /* NONE */
    case 0x1u: /* NEG */
    case 0x2u: /* BIAS */
    case 0x3u: /* BIASNEG */
    case 0x4u: /* SIGN */
    case 0x5u: /* SIGNNEG */
    case 0x6u: /* COMP */
    case 0x7u: /* X2 */
    case 0x8u: /* X2NEG */
    case 0xBu: /* ABS */
    case 0xCu: /* ABSNEG */
        return 1;
    default:
        return 0; /* DZ(9), DW(10), NOT(13), reserved rejected */
    }
}

static int d3d_check_dst_bits(uint32_t tok, uint32_t allowed_mod)
{
    if ((tok & D3D_PARAM_BIT) == 0u)
        return G7S_ERR_SYNTAX;
    if ((tok & D3D_ADDRMODE_MASK) != 0u)
        return G7S_ERR_MODIFIER;
    if ((tok & D3D_PARAM_RSVD_MASK) != 0u)
        return G7S_ERR_SYNTAX;
    if ((tok & D3D_DSTSHIFT_MASK) != 0u)
        return G7S_ERR_MODIFIER;
    if (((tok & D3D_DSTMOD_MASK) & ~allowed_mod) != 0u)
        return G7S_ERR_MODIFIER;
    if ((tok & D3D_WRITEMASK_ALL) == 0u)
        return G7S_ERR_MODIFIER;
    return G7S_OK;
}

static int d3d_check_src_bits(uint32_t tok)
{
    if ((tok & D3D_PARAM_BIT) == 0u)
        return G7S_ERR_SYNTAX;
    if ((tok & D3D_ADDRMODE_MASK) != 0u)
        return G7S_ERR_MODIFIER;
    if ((tok & D3D_PARAM_RSVD_MASK) != 0u)
        return G7S_ERR_SYNTAX;
    if (!d3d_srcmod_supported(tok & D3D_SRCMOD_MASK))
        return G7S_ERR_MODIFIER;
    return G7S_OK;
}

static uint32_t d3d_matrix_rows(uint32_t op)
{
    switch (op) {
    case D3D_OP_M4x4: return 4u;
    case D3D_OP_M4x3: return 3u;
    case D3D_OP_M3x4: return 4u;
    case D3D_OP_M3x3: return 3u;
    case D3D_OP_M3x2: return 2u;
    default:          return 0u;
    }
}

struct d3d_val_state {
    uint32_t is_ps;
    uint32_t vs_dcl_vreg_mask; /* v0..v15 declared */
    uint32_t input_mask;       /* G7S_VS_IN_* or G7S_PS_IN_* */
    uint32_t output_mask;      /* G7S_VS_OUT_* or G7S_PS_OUT_* */
    uint32_t opos_wmask;
    uint32_t oc0_wmask;
    uint32_t const_read_mask;
    uint32_t def_const_mask;
    uint32_t temp_mask;
};

static int d3d_validate_alu_src(struct d3d_val_state *st, uint32_t tok)
{
    uint32_t rt, rn;
    int rc = d3d_check_src_bits(tok);
    if (rc != G7S_OK)
        return rc;
    rt = d3d_reg_type(tok);
    rn = d3d_reg_num(tok);

    if (rt == D3D_RT_TEMP) {
        if (rn >= G7S_D3D9_MAX_TEMPS)
            return G7S_ERR_REGISTER;
        st->temp_mask |= (UINT32_C(1) << rn);
        return G7S_OK;
    }
    if (rt == D3D_RT_CONST) {
        if (rn >= G7S_MAX_CONSTS)
            return G7S_ERR_REGISTER;
        st->const_read_mask |= (UINT32_C(1) << rn);
        return G7S_OK;
    }
    if (st->is_ps) {
        if (rt == D3D_RT_INPUT) {
            if (rn == 0u && (st->input_mask & G7S_PS_IN_COLOR0) != 0u)
                return G7S_OK;
            return G7S_ERR_REGISTER;
        }
        if (rt == D3D_RT_TEXTURE) {
            if (rn == 0u && (st->input_mask & G7S_PS_IN_TEX0) != 0u)
                return G7S_OK;
            if (rn == 1u && (st->input_mask & G7S_PS_IN_TEX1) != 0u)
                return G7S_OK;
            return G7S_ERR_REGISTER;
        }
        return G7S_ERR_REGISTER;
    } else {
        if (rt == D3D_RT_INPUT) {
            if (rn < 16u && (st->vs_dcl_vreg_mask & (UINT32_C(1) << rn)) != 0u)
                return G7S_OK;
            return G7S_ERR_REGISTER;
        }
        return G7S_ERR_REGISTER;
    }
}

static int d3d_validate_matrix_src(struct d3d_val_state *st, uint32_t tok, uint32_t rows)
{
    uint32_t rt, rn, r;
    int rc = d3d_check_src_bits(tok);
    if (rc != G7S_OK)
        return rc;
    rt = d3d_reg_type(tok);
    rn = d3d_reg_num(tok);

    if (rt == D3D_RT_CONST) {
        if (rn > G7S_MAX_CONSTS || rows > G7S_MAX_CONSTS - rn)
            return G7S_ERR_REGISTER;
        for (r = 0u; r < rows; ++r)
            st->const_read_mask |= (UINT32_C(1) << (rn + r));
        return G7S_OK;
    }
    if (rt == D3D_RT_TEMP) {
        if (rn > G7S_D3D9_MAX_TEMPS || rows > G7S_D3D9_MAX_TEMPS - rn)
            return G7S_ERR_REGISTER;
        for (r = 0u; r < rows; ++r)
            st->temp_mask |= (UINT32_C(1) << (rn + r));
        return G7S_OK;
    }
    return G7S_ERR_REGISTER;
}

static int d3d_validate_alu_dst(struct d3d_val_state *st, uint32_t op, uint32_t tok)
{
    uint32_t allowed_mod = D3D_DSTMOD_SAT | D3D_DSTMOD_PP;
    uint32_t rt, rn, wmask;
    int rc = d3d_check_dst_bits(tok, allowed_mod);
    if (rc != G7S_OK)
        return rc;
    rt = d3d_reg_type(tok);
    rn = d3d_reg_num(tok);
    wmask = (tok & D3D_WRITEMASK_ALL) >> 16;

    if (rt == D3D_RT_TEMP) {
        if (rn >= G7S_D3D9_MAX_TEMPS)
            return G7S_ERR_REGISTER;
        st->temp_mask |= (UINT32_C(1) << rn);
        return G7S_OK;
    }
    if (st->is_ps) {
        if (rt == D3D_RT_COLOROUT && rn == 0u) {
            /* Strict ps_2_0 rule: only mov may target oC0, full .xyzw, no sat. */
            if (op != D3D_OP_MOV)
                return G7S_ERR_OUTPUT;
            if ((tok & D3D_DSTMOD_SAT) != 0u || wmask != 0xFu)
                return G7S_ERR_OUTPUT;
            st->oc0_wmask |= wmask;
            st->output_mask |= G7S_PS_OUT_COLOR0;
            return G7S_OK;
        }
        return G7S_ERR_REGISTER;
    } else {
        if (rt == D3D_RT_RASTOUT && rn == 0u) {
            st->opos_wmask |= wmask;
            st->output_mask |= G7S_VS_OUT_POS;
            return G7S_OK;
        }
        if (rt == D3D_RT_ATTROUT && rn == 0u) {
            st->output_mask |= G7S_VS_OUT_COLOR0;
            return G7S_OK;
        }
        if (rt == D3D_RT_TEXCRDOUT && rn == 0u) {
            st->output_mask |= G7S_VS_OUT_TEX0;
            return G7S_OK;
        }
        if (rt == D3D_RT_TEXCRDOUT && rn == 1u) {
            st->output_mask |= G7S_VS_OUT_TEX1;
            return G7S_OK;
        }
        return G7S_ERR_REGISTER;
    }
}

int g7s_d3d9_validate_tokens(const uint32_t *words, size_t word_count,
                             struct g7s_d3d9_token_summary *out)
{
    struct d3d_val_state st;
    size_t idx = 1u;
    uint32_t insns = 0u;
    uint32_t in_body = 0u;
    uint32_t samplers = 0, sampled = 0, coords_xy = 0;
    uint32_t runtime_consts;

    if (words == NULL || out == NULL)
        return G7S_ERR_ARGUMENT;
    if (word_count < 2u || word_count > G7S_D3D9_MAX_WORDS)
        return G7S_ERR_TRUNCATED;

    memset(&st, 0, sizeof(st));
    if (words[0] == G7S_D3D9_VS_2_0) {
        st.is_ps = 0u;
    } else if (words[0] == G7S_D3D9_PS_2_0) {
        st.is_ps = 1u;
    } else {
        return G7S_ERR_VERSION;
    }

    while (idx < word_count) {
        uint32_t tok = words[idx++];
        uint32_t op, inst_len, ctrl;

        if (tok == G7S_D3D9_END_TOKEN) {
            if (idx != word_count)
                return G7S_ERR_SYNTAX;
            if (samplers != sampled)
                return G7S_ERR_UNSUPPORTED_OP;
            if (st.is_ps) {
                if (st.oc0_wmask != 0xFu)
                    return G7S_ERR_OUTPUT;
            } else {
                if (st.opos_wmask != 0xFu)
                    return G7S_ERR_OUTPUT;
            }
            runtime_consts = st.const_read_mask & ~st.def_const_mask;
            if (popcount32(runtime_consts) > G7S_MAX_PACKED_CONSTS)
                return G7S_ERR_CONST_RANGE;

            memset(out, 0, sizeof(*out));
            out->version_token = words[0];
            out->is_pixel_shader = st.is_ps;
            out->word_count = (uint32_t)word_count;
            out->insn_count = insns;
            out->input_mask = st.input_mask;
            out->output_mask = st.output_mask;
            out->const_read_mask = st.const_read_mask;
            out->def_const_mask = st.def_const_mask;
            out->runtime_const_mask = runtime_consts;
            out->temp_mask = st.temp_mask;
            out->sampler_mask = sampled;
            return G7S_OK;
        }

        op = tok & D3D_OP_MASK;
        if (op == D3D_OP_COMMENT) {
            uint32_t cwords;
            if ((tok & D3D_PARAM_BIT) != 0u)
                return G7S_ERR_SYNTAX;
            cwords = (tok & D3D_COMMENT_MASK) >> D3D_COMMENT_SHIFT;
            if (cwords > word_count - idx)
                return G7S_ERR_TRUNCATED;
            idx += (size_t)cwords;
            continue;
        }

        if ((tok & D3D_INST_RSVD_MASK) != 0u)
            return G7S_ERR_MODIFIER;

        inst_len = (tok & D3D_INSTLEN_MASK) >> D3D_INSTLEN_SHIFT;
        ctrl = tok & D3D_CTRL_MASK;
        if (inst_len > word_count - idx)
            return G7S_ERR_TRUNCATED;

        if (op == D3D_OP_NOP) {
            if (inst_len != 0u || ctrl != 0u)
                return G7S_ERR_SYNTAX;
            continue;
        }

        if (ctrl != 0u)
            return G7S_ERR_MODIFIER;

        if (insns >= G7S_D3D9_MAX_INSNS)
            return G7S_ERR_TRUNCATED;
        insns++;

        if (op == D3D_OP_DCL) {
            uint32_t dcl_tok, dst_tok, rt, rn;
            int rc;
            if (in_body || inst_len != 2u)
                return G7S_ERR_SYNTAX;
            dcl_tok = words[idx];
            dst_tok = words[idx + 1u];
            idx += 2u;

            if ((dcl_tok & D3D_PARAM_BIT) == 0u)
                return G7S_ERR_SYNTAX;
            rt = d3d_reg_type(dst_tok);
            rn = d3d_reg_num(dst_tok);

            if (st.is_ps) {
                if (dcl_tok == 0x90000000u && (dst_tok & ~1u) == 0xa00f0800u) {
                    if (samplers & (1u << rn))
                        return G7S_ERR_SYNTAX;
                    samplers |= 1u << rn;
                    continue;
                }
                if (dcl_tok != D3D_PARAM_BIT)
                    return G7S_ERR_UNSUPPORTED_OP;
                if (rt == D3D_RT_TEXTURE && rn < 2 &&
                    (dst_tok & (D3D_DSTMOD_CENTROID | 0x30000u)) == 0x30000u)
                    coords_xy |= 1u << rn;
                rc = d3d_check_dst_bits(dst_tok, D3D_DSTMOD_PP | D3D_DSTMOD_CENTROID);
                if (rc != G7S_OK)
                    return rc;
                if (rt == D3D_RT_INPUT && rn == 0u) {
                    if ((st.input_mask & G7S_PS_IN_COLOR0) != 0u)
                        return G7S_ERR_SYNTAX;
                    st.input_mask |= G7S_PS_IN_COLOR0;
                } else if (rt == D3D_RT_TEXTURE && rn == 0u) {
                    if ((st.input_mask & G7S_PS_IN_TEX0) != 0u)
                        return G7S_ERR_SYNTAX;
                    st.input_mask |= G7S_PS_IN_TEX0;
                } else if (rt == D3D_RT_TEXTURE && rn == 1u) {
                    if ((st.input_mask & G7S_PS_IN_TEX1) != 0u)
                        return G7S_ERR_SYNTAX;
                    st.input_mask |= G7S_PS_IN_TEX1;
                } else {
                    return G7S_ERR_REGISTER;
                }
            } else {
                uint32_t usage = dcl_tok & 0x1Fu;
                uint32_t usage_idx = (dcl_tok >> 16) & 0xFu;
                uint32_t in_bit = 0u;
                if ((dcl_tok & ~UINT32_C(0x800F001F)) != 0u)
                    return G7S_ERR_SYNTAX;
                rc = d3d_check_dst_bits(dst_tok, D3D_DSTMOD_PP);
                if (rc != G7S_OK)
                    return rc;
                if (rt != D3D_RT_INPUT || rn >= 16u)
                    return G7S_ERR_REGISTER;
                if ((st.vs_dcl_vreg_mask & (UINT32_C(1) << rn)) != 0u)
                    return G7S_ERR_SYNTAX;
                if (usage == D3D_USAGE_POSITION && usage_idx == 0u)
                    in_bit = G7S_VS_IN_POS0;
                else if (usage == D3D_USAGE_COLOR && usage_idx == 0u)
                    in_bit = G7S_VS_IN_COLOR0;
                else if (usage == D3D_USAGE_TEXCOORD && usage_idx == 0u)
                    in_bit = G7S_VS_IN_TEX0;
                else if (usage == D3D_USAGE_TEXCOORD && usage_idx == 1u)
                    in_bit = G7S_VS_IN_TEX1;
                else
                    return G7S_ERR_UNSUPPORTED_OP;
                if ((st.input_mask & in_bit) != 0u)
                    return G7S_ERR_SYNTAX;
                st.vs_dcl_vreg_mask |= (UINT32_C(1) << rn);
                st.input_mask |= in_bit;
            }
            continue;
        }

        if (op == D3D_OP_DEF) {
            uint32_t dst_tok, rn, c;
            int rc;
            if (in_body || inst_len != 5u)
                return G7S_ERR_SYNTAX;
            dst_tok = words[idx];
            rc = d3d_check_dst_bits(dst_tok, 0u);
            if (rc != G7S_OK)
                return rc;
            if ((dst_tok & D3D_WRITEMASK_ALL) != D3D_WRITEMASK_ALL)
                return G7S_ERR_MODIFIER;
            if (d3d_reg_type(dst_tok) != D3D_RT_CONST)
                return G7S_ERR_REGISTER;
            rn = d3d_reg_num(dst_tok);
            if (rn >= G7S_MAX_CONSTS || (st.def_const_mask & (UINT32_C(1) << rn)) != 0u)
                return G7S_ERR_REGISTER;
            for (c = 0u; c < 4u; ++c) {
                if (!f32_bits_finite(words[idx + 1u + c]))
                    return G7S_ERR_NONFINITE;
            }
            st.def_const_mask |= (UINT32_C(1) << rn);
            idx += 5u;
            continue;
        }

        in_body = 1u;

        switch (op) {
        case D3D_OP_TEX: {
            uint32_t dst, uv, sampler;
            if (!st.is_ps || inst_len != 3u)
                return G7S_ERR_UNSUPPORTED_OP;
            dst = words[idx];
            uv = words[idx + 1u];
            sampler = words[idx + 2u];
            if (dst < 0x800f0000u || dst >= 0x800f0000u + G7S_D3D9_MAX_TEMPS ||
                (uv & ~1u) != 0xb0e40000u || !(coords_xy & (1u << (uv & 1u))) ||
                (sampler & ~1u) != 0xa0e40800u || !(samplers & (1u << (sampler & 1u))))
                return G7S_ERR_UNSUPPORTED_OP;
            st.temp_mask |= 1u << d3d_reg_num(dst);
            sampled |= 1u << (sampler & 1u);
            idx += 3u;
            break;
        }
        case D3D_OP_MOV:
        case D3D_OP_RCP:
        case D3D_OP_RSQ:
        case D3D_OP_EXP:
        case D3D_OP_LOG:
        case D3D_OP_FRC:
        case D3D_OP_ABS:
        case D3D_OP_NRM: {
            int rc;
            if (inst_len != 2u)
                return G7S_ERR_SYNTAX;
            rc = d3d_validate_alu_dst(&st, op, words[idx]);
            if (rc != G7S_OK) return rc;
            rc = d3d_validate_alu_src(&st, words[idx + 1u]);
            if (rc != G7S_OK) return rc;
            idx += 2u;
            break;
        }
        case D3D_OP_ADD:
        case D3D_OP_SUB:
        case D3D_OP_MUL:
        case D3D_OP_DP3:
        case D3D_OP_DP4:
        case D3D_OP_MIN:
        case D3D_OP_MAX:
        case D3D_OP_POW:
        case D3D_OP_CRS: {
            int rc;
            if (inst_len != 3u)
                return G7S_ERR_SYNTAX;
            rc = d3d_validate_alu_dst(&st, op, words[idx]);
            if (rc != G7S_OK) return rc;
            rc = d3d_validate_alu_src(&st, words[idx + 1u]);
            if (rc != G7S_OK) return rc;
            rc = d3d_validate_alu_src(&st, words[idx + 2u]);
            if (rc != G7S_OK) return rc;
            idx += 3u;
            break;
        }
        case D3D_OP_SLT:
        case D3D_OP_SGE: {
            int rc;
            if (st.is_ps)
                return G7S_ERR_UNSUPPORTED_OP;
            if (inst_len != 3u)
                return G7S_ERR_SYNTAX;
            rc = d3d_validate_alu_dst(&st, op, words[idx]);
            if (rc != G7S_OK) return rc;
            rc = d3d_validate_alu_src(&st, words[idx + 1u]);
            if (rc != G7S_OK) return rc;
            rc = d3d_validate_alu_src(&st, words[idx + 2u]);
            if (rc != G7S_OK) return rc;
            idx += 3u;
            break;
        }
        case D3D_OP_M4x4:
        case D3D_OP_M4x3:
        case D3D_OP_M3x4:
        case D3D_OP_M3x3:
        case D3D_OP_M3x2: {
            int rc;
            if (inst_len != 3u)
                return G7S_ERR_SYNTAX;
            rc = d3d_validate_alu_dst(&st, op, words[idx]);
            if (rc != G7S_OK) return rc;
            rc = d3d_validate_alu_src(&st, words[idx + 1u]);
            if (rc != G7S_OK) return rc;
            rc = d3d_validate_matrix_src(&st, words[idx + 2u], d3d_matrix_rows(op));
            if (rc != G7S_OK) return rc;
            idx += 3u;
            break;
        }
        case D3D_OP_MAD: {
            int rc;
            if (inst_len != 4u)
                return G7S_ERR_SYNTAX;
            rc = d3d_validate_alu_dst(&st, op, words[idx]);
            if (rc != G7S_OK) return rc;
            rc = d3d_validate_alu_src(&st, words[idx + 1u]);
            if (rc != G7S_OK) return rc;
            rc = d3d_validate_alu_src(&st, words[idx + 2u]);
            if (rc != G7S_OK) return rc;
            rc = d3d_validate_alu_src(&st, words[idx + 3u]);
            if (rc != G7S_OK) return rc;
            idx += 4u;
            break;
        }
        case D3D_OP_LRP:
        case D3D_OP_CMP:
        case D3D_OP_DP2ADD: {
            int rc;
            if (!st.is_ps)
                return G7S_ERR_UNSUPPORTED_OP;
            if (inst_len != 4u)
                return G7S_ERR_SYNTAX;
            rc = d3d_validate_alu_dst(&st, op, words[idx]);
            if (rc != G7S_OK) return rc;
            rc = d3d_validate_alu_src(&st, words[idx + 1u]);
            if (rc != G7S_OK) return rc;
            rc = d3d_validate_alu_src(&st, words[idx + 2u]);
            if (rc != G7S_OK) return rc;
            rc = d3d_validate_alu_src(&st, words[idx + 3u]);
            if (rc != G7S_OK) return rc;
            idx += 4u;
            break;
        }
        case D3D_OP_SINCOS: {
            int rc;
            if (inst_len != 4u)
                return G7S_ERR_SYNTAX;
            if ((words[idx] & UINT32_C(0x000C0000)) != 0u) /* only .x, .y, .xy */
                return G7S_ERR_MODIFIER;
            rc = d3d_validate_alu_dst(&st, op, words[idx]);
            if (rc != G7S_OK) return rc;
            rc = d3d_validate_alu_src(&st, words[idx + 1u]);
            if (rc != G7S_OK) return rc;
            rc = d3d_validate_alu_src(&st, words[idx + 2u]);
            if (rc != G7S_OK) return rc;
            rc = d3d_validate_alu_src(&st, words[idx + 3u]);
            if (rc != G7S_OK) return rc;
            idx += 4u;
            break;
        }
        default:
            return G7S_ERR_UNSUPPORTED_OP;
        }
    }

    return G7S_ERR_TRUNCATED;
}

int g7s_d3d9_validate_linkage(const struct g7s_d3d9_token_summary *vs,
                              const struct g7s_d3d9_token_summary *ps)
{
    if (vs == NULL || ps == NULL)
        return G7S_ERR_ARGUMENT;
    if (vs->version_token != G7S_D3D9_VS_2_0 || vs->is_pixel_shader != 0u)
        return G7S_ERR_VERSION;
    if (ps->version_token != G7S_D3D9_PS_2_0 || ps->is_pixel_shader != 1u)
        return G7S_ERR_VERSION;
    if ((vs->output_mask & G7S_VS_OUT_POS) == 0u ||
        (ps->output_mask & G7S_PS_OUT_COLOR0) == 0u)
        return G7S_ERR_OUTPUT;
    if ((ps->input_mask & G7S_PS_IN_COLOR0) != 0u &&
        (vs->output_mask & G7S_VS_OUT_COLOR0) == 0u)
        return G7S_ERR_LINKAGE;
    if ((ps->input_mask & G7S_PS_IN_TEX0) != 0u &&
        (vs->output_mask & G7S_VS_OUT_TEX0) == 0u)
        return G7S_ERR_LINKAGE;
    if ((ps->input_mask & G7S_PS_IN_TEX1) != 0u &&
        (vs->output_mask & G7S_VS_OUT_TEX1) == 0u)
        return G7S_ERR_LINKAGE;
    return G7S_OK;
}

/* ---- Binary .g7sb Bundle Validator & Unpacker ---- */

static int bytes_all_zero(const uint8_t *p, size_t n)
{
    size_t i;
    for (i = 0u; i < n; ++i) {
        if (p[i] != 0u)
            return 0;
    }
    return 1;
}

static void decode_meta(const uint8_t *p, struct g7_render_program_meta *m)
{
    uint32_t i;
    m->magic                  = ld_le32(p + 0u);
    m->version                = ld_le32(p + 4u);
    m->uvs_size               = ld_le32(p + 8u);
    m->uvs_user_size          = ld_le32(p + 12u);
    m->vs_osel                = ld_le32(p + 16u);
    m->counts_32              = ld_le32(p + 20u);
    m->counts_16              = ld_le32(p + 24u);
    m->fs_cf_bindings         = ld_le32(p + 28u);
    m->fs_reads_z             = ld_le32(p + 32u);
    m->fs_fragment_control    = ld_le32(p + 36u);
    m->fs_early_tests         = ld_le32(p + 40u);
    m->fs_depth_layout        = ld_le32(p + 44u);
    m->fs_disable_tri_merging = ld_le32(p + 48u);
    m->vit_bytes              = ld_le32(p + 52u);
    m->rodata_bytes           = ld_le32(p + 56u);
    m->vs_ioto_bytes          = ld_le32(p + 60u);
    m->fs_ioto_bytes          = ld_le32(p + 64u);
    m->bg_ioto_bytes          = ld_le32(p + 68u);
    m->eot_ioto_bytes         = ld_le32(p + 72u);
    m->tile_sample_size_B     = ld_le32(p + 76u);
    m->tile_width_px          = ld_le32(p + 80u);
    m->tile_height_px         = ld_le32(p + 84u);
    m->samples                = ld_le32(p + 88u);
    m->bg_rsrc_spec           = ld_le64(p + 92u);
    m->eot_rsrc_spec          = ld_le64(p + 100u);
    for (i = 0u; i < 7u; ++i)
        m->vdm_state_words[i] = ld_le32(p + 108u + i * 4u);
}

static void decode_abi(const uint8_t *p, struct g7s_d3d9_shader_abi *a)
{
    a->abi_version          = ld_le32(p + 0u);
    a->vs_d3d9_version      = ld_le32(p + 4u);
    a->ps_d3d9_version      = ld_le32(p + 8u);
    a->vertex_stride_bytes  = ld_le32(p + 12u);
    a->vs_input_mask        = ld_le32(p + 16u);
    a->vs_output_mask       = ld_le32(p + 20u);
    a->ps_input_mask        = ld_le32(p + 24u);
    a->ps_output_mask       = ld_le32(p + 28u);
    a->vs_const_mask        = ld_le32(p + 32u);
    a->ps_const_mask        = ld_le32(p + 36u);
    a->vs_const_data_offset = ld_le32(p + 40u);
    a->ps_const_data_offset = ld_le32(p + 44u);
    a->flags                = ld_le32(p + 48u);
    a->reserved             = ld_le32(p + 52u);
    a->vs_const_gpu_va      = ld_le64(p + 56u);
    a->ps_const_gpu_va      = ld_le64(p + 64u);
    memcpy(a->vs_bytecode_sha256, p + 72u, 32u);
    memcpy(a->ps_bytecode_sha256, p + 104u, 32u);
}

static int validate_render_meta_local(const struct g7_render_program_meta *m)
{
    if (m->magic != G7R_BUNDLE_MAGIC || m->version != G7R_BUNDLE_VERSION)
        return 0;
    if (m->uvs_size < 4u || m->uvs_size > 139u || m->uvs_user_size > 125u)
        return 0;
    if (((m->counts_32 | m->counts_16) & UINT32_C(0xff000000)) != 0u)
        return 0;
    if (m->vit_bytes > G7R_VIT_MAX_BYTES || m->rodata_bytes > G7R_RODATA_MAX_BYTES)
        return 0;
    if (m->fs_cf_bindings != 0u && m->vit_bytes < 4u)
        return 0;
    if (m->vs_ioto_bytes == 0u || m->vs_ioto_bytes > G7R_USC_IOTO_SLOT_CAP ||
        m->fs_ioto_bytes == 0u || m->fs_ioto_bytes > G7R_USC_IOTO_SLOT_CAP ||
        m->bg_ioto_bytes == 0u || m->bg_ioto_bytes > G7R_USC_IOTO_SLOT_CAP ||
        m->eot_ioto_bytes == 0u || m->eot_ioto_bytes > G7R_USC_IOTO_SLOT_CAP)
        return 0;
    if (m->tile_sample_size_B != 8u || m->tile_width_px != 32u ||
        m->tile_height_px != 32u || m->samples != 1u)
        return 0;
    if (m->eot_rsrc_spec != 0u || m->bg_rsrc_spec == 0u)
        return 0;
    if (m->vdm_state_words[0] != G7R_VDM_STATE_UPDATE_HEADER)
        return 0;
    if (m->fs_depth_layout > 3u)
        return 0;
    return 1;
}

static int validate_abi_struct(const struct g7s_d3d9_shader_abi *a, uint32_t hdr_flags)
{
    if (a->abi_version != G7S_ABI_VERSION)
        return 0;
    if (a->vs_d3d9_version != G7S_D3D9_VS_2_0 || a->ps_d3d9_version != G7S_D3D9_PS_2_0)
        return 0;
    if (a->vs_input_mask & ~(G7S_VS_IN_POS0 | G7S_VS_IN_COLOR0 |
                             G7S_VS_IN_TEX0 | G7S_VS_IN_TEX1))
        return 0;
    const uint32_t stride = (a->vs_input_mask & G7S_VS_IN_TEX1) ? 64u :
                            (a->vs_input_mask & G7S_VS_IN_TEX0) ? 48u : 32u;
    if (a->vertex_stride_bytes != stride)
        return 0;
    if ((a->vs_output_mask & G7S_VS_OUT_POS) == 0u ||
        (a->ps_output_mask & G7S_PS_OUT_COLOR0) == 0u)
        return 0;
    if ((a->ps_input_mask & G7S_PS_IN_COLOR0) != 0u &&
        (a->vs_output_mask & G7S_VS_OUT_COLOR0) == 0u)
        return 0;
    if ((a->ps_input_mask & G7S_PS_IN_TEX0) != 0u &&
        (a->vs_output_mask & G7S_VS_OUT_TEX0) == 0u)
        return 0;
    if ((a->ps_input_mask & G7S_PS_IN_TEX1) != 0u &&
        (a->vs_output_mask & G7S_VS_OUT_TEX1) == 0u)
        return 0;
    if (popcount32(a->vs_const_mask) > G7S_MAX_PACKED_CONSTS ||
        popcount32(a->ps_const_mask) > G7S_MAX_PACKED_CONSTS)
        return 0;
    if (a->vs_const_data_offset != G7S_VS_CONST_OFF ||
        a->ps_const_data_offset != G7S_PS_CONST_OFF ||
        a->vs_const_gpu_va != G7S_VS_CONST_GPU_VA ||
        a->ps_const_gpu_va != G7S_PS_CONST_GPU_VA)
        return 0;
    if ((a->flags & G7S_POINT_MASK) &&
        !(a->ps_input_mask & (G7S_PS_IN_TEX0 | G7S_PS_IN_TEX1)))
        return 0;
    if ((a->flags & ~G7S_ABI_FLAGS_MASK) != 0u || a->flags != hdr_flags ||
        a->reserved != 0u)
        return 0;
    return 1;
}

int g7s_validate_binary_bundle(const uint8_t *blob, size_t blob_len,
                               const uint8_t expected_sha256[32],
                               uint32_t verify_flags,
                               struct g7s_bundle_view *out)
{
    uint32_t magic, version, chip_id, isa_enc, hdr_bytes, total_bytes, flags, rsvd0;
    uint32_t meta_off, meta_sz, abi_off, abi_sz;
    uint32_t helper_off, helper_sz, code_off, code_sz;
    uint32_t vit_off, vit_sz, rodata_off, rodata_sz;
    uint8_t full_hash[32];
    uint8_t payload_hash[32];
    struct g7s_bundle_view staged;

    if (blob == NULL || out == NULL)
        return G7S_ERR_ARGUMENT;
    if ((verify_flags & ~G7S_VERIFY_ALLOW_SELF_DIGEST) != 0u)
        return G7S_ERR_ARGUMENT;
    if (expected_sha256 == NULL && (verify_flags & G7S_VERIFY_ALLOW_SELF_DIGEST) == 0u)
        return G7S_ERR_UNPINNED;
    if (blob_len < G7S_BUNDLE_HEADER_BYTES || blob_len > UINT32_C(0x200000))
        return G7S_ERR_TRUNCATED;

    magic       = ld_le32(blob + 0u);
    version     = ld_le32(blob + 4u);
    chip_id     = ld_le32(blob + 8u);
    isa_enc     = ld_le32(blob + 12u);
    hdr_bytes   = ld_le32(blob + 16u);
    total_bytes = ld_le32(blob + 20u);
    flags       = ld_le32(blob + 24u);
    rsvd0       = ld_le32(blob + 28u);

    if (magic != G7S_BUNDLE_MAGIC || version != G7S_BUNDLE_VERSION)
        return G7S_ERR_MAGIC;
    if (chip_id != G7S_CHIP_G15C || isa_enc != G7S_ISA_AGX3B)
        return G7S_ERR_TARGET;
    if (hdr_bytes != G7S_BUNDLE_HEADER_BYTES || (size_t)total_bytes != blob_len)
        return G7S_ERR_LAYOUT;
    if ((flags & ~G7S_ABI_FLAGS_MASK) != 0u || rsvd0 != 0u)
        return G7S_ERR_LAYOUT;
    if (!bytes_all_zero(blob + 112u, 16u))
        return G7S_ERR_LAYOUT;

    g7s_sha256(blob, blob_len, full_hash);
    if (expected_sha256 != NULL && !const_time_eq32(full_hash, expected_sha256))
        return G7S_ERR_DIGEST;

    g7s_sha256(blob + 64u, blob_len - 64u, payload_hash);
    if (!const_time_eq32(payload_hash, blob + 32u))
        return G7S_ERR_DIGEST;

    meta_off   = ld_le32(blob + 64u);
    meta_sz    = ld_le32(blob + 68u);
    abi_off    = ld_le32(blob + 72u);
    abi_sz     = ld_le32(blob + 76u);
    helper_off = ld_le32(blob + 80u);
    helper_sz  = ld_le32(blob + 84u);
    code_off   = ld_le32(blob + 88u);
    code_sz    = ld_le32(blob + 92u);
    vit_off    = ld_le32(blob + 96u);
    vit_sz     = ld_le32(blob + 100u);
    rodata_off = ld_le32(blob + 104u);
    rodata_sz  = ld_le32(blob + 108u);

    if (meta_off != G7S_BUNDLE_HEADER_BYTES || meta_sz != G7S_META_WIRE_BYTES)
        return G7S_ERR_LAYOUT;
    if (abi_off < meta_off + meta_sz || abi_sz != G7S_ABI_WIRE_BYTES)
        return G7S_ERR_LAYOUT;
    if (helper_off < abi_off + abi_sz || (helper_off & 63u) != 0u ||
        helper_sz != G7R_USC_HELPER_SIZE)
        return G7S_ERR_LAYOUT;
    if (code_off < helper_off + helper_sz || (code_off & 63u) != 0u ||
        code_sz != G7R_USC_CODE_SIZE)
        return G7S_ERR_LAYOUT;
    if (vit_off < code_off + code_sz || (vit_off & 63u) != 0u ||
        vit_sz > G7R_VIT_MAX_BYTES)
        return G7S_ERR_LAYOUT;
    if (rodata_off < vit_off + vit_sz || (rodata_off & 63u) != 0u ||
        rodata_sz > G7R_RODATA_MAX_BYTES)
        return G7S_ERR_LAYOUT;
    if ((uint64_t)rodata_off + (uint64_t)rodata_sz > (uint64_t)total_bytes)
        return G7S_ERR_LAYOUT;

    /* All inter-section and trailing alignment padding bytes MUST be zero. */
    if (!bytes_all_zero(blob + meta_off + meta_sz, abi_off - (meta_off + meta_sz)) ||
        !bytes_all_zero(blob + abi_off + abi_sz, helper_off - (abi_off + abi_sz)) ||
        !bytes_all_zero(blob + helper_off + helper_sz, code_off - (helper_off + helper_sz)) ||
        !bytes_all_zero(blob + code_off + code_sz, vit_off - (code_off + code_sz)) ||
        !bytes_all_zero(blob + vit_off + vit_sz, rodata_off - (vit_off + vit_sz)) ||
        !bytes_all_zero(blob + rodata_off + rodata_sz, total_bytes - (rodata_off + rodata_sz)))
        return G7S_ERR_LAYOUT;

    memset(&staged, 0, sizeof(staged));
    decode_meta(blob + meta_off, &staged.render_bundle.meta);
    decode_abi(blob + abi_off, &staged.abi);

    if (!validate_render_meta_local(&staged.render_bundle.meta))
        return G7S_ERR_BUNDLE_META;
    if (staged.render_bundle.meta.vit_bytes != vit_sz ||
        staged.render_bundle.meta.rodata_bytes != rodata_sz)
        return G7S_ERR_BUNDLE_META;
    if (!validate_abi_struct(&staged.abi, flags))
        return G7S_ERR_BUNDLE_META;

    /* Sanity-check G15C code container lead sizes (0x340) in USC code image. */
    if (ld_le32(blob + code_off + G7R_USC_VS_CODE_OFF) != 0x340u ||
        ld_le32(blob + code_off + G7R_USC_FS_CODE_OFF) != 0x340u ||
        ld_le32(blob + code_off + G7R_USC_BG_CODE_OFF) != 0x340u ||
        ld_le32(blob + code_off + G7R_USC_EOT_CODE_OFF) != 0x340u)
        return G7S_ERR_BUNDLE_META;

    staged.render_bundle.usc_helper_page = blob + helper_off;
    staged.render_bundle.usc_code_image = blob + code_off;
    staged.render_bundle.vit = vit_sz ? (blob + vit_off) : NULL;
    staged.render_bundle.rodata = rodata_sz ? (blob + rodata_off) : NULL;
    staged.chip_id = chip_id;
    staged.isa_encoding = isa_enc;
    staged.flags = flags;
    memcpy(staged.bundle_sha256, full_hash, 32u);
    memcpy(staged.payload_sha256, payload_hash, 32u);

    *out = staged;
    return G7S_OK;
}

/* ---- G7R_DATA_VA Constant Staging ---- */

static int stage_const_slot(void *data_cpu, uint32_t base_off, uint32_t reg_idx,
                            const uint32_t xyzw_bits[4])
{
    uint8_t *dst;
    uint32_t c;

    if (data_cpu == NULL || xyzw_bits == NULL)
        return G7S_ERR_ARGUMENT;
    if (reg_idx >= G7S_MAX_CONSTS)
        return G7S_ERR_CONST_RANGE;
    for (c = 0u; c < 4u; ++c) {
        if (!f32_bits_finite(xyzw_bits[c]))
            return G7S_ERR_NONFINITE;
    }
    dst = (uint8_t *)data_cpu + base_off + reg_idx * G7S_CONST_SLOT_BYTES;
    for (c = 0u; c < 4u; ++c)
        st_le32(dst + c * 4u, xyzw_bits[c]);
    return G7S_OK;
}

int g7s_stage_point_image(const struct g7s_d3d9_shader_abi *abi, void *data_cpu,
                          uint32_t bank, uint32_t w, uint32_t h,
                          const uint32_t *pixels, size_t count)
{
    uint8_t *tile;
    if (!abi || !data_cpu || !pixels || bank >= 2u ||
        !(abi->flags & (1u << (G7S_POINT_SHIFT + bank))) ||
        !w || w > 16u || (w & (w - 1u)) || !h || h > 16u || (h & (h - 1u)) ||
        count != w * h)
        return G7S_ERR_ARGUMENT;
    if (!validate_abi_struct(abi, abi->flags))
        return G7S_ERR_BUNDLE_META;
    const uintptr_t base = (uintptr_t)data_cpu, src = (uintptr_t)pixels;
    if ((src >= base && src - base < G7R_DATA_SIZE) ||
        (base > src && base - src < count * sizeof(*pixels)))
        return G7S_ERR_ARGUMENT;
    tile = (uint8_t *)data_cpu + G7S_TILE_OFFSET + bank * G7S_TILE_BYTES;
    /* Replication preserves point samples exactly for power-of-two sizes. */
    for (uint32_t y = 0; y < 16; ++y)
        for (uint32_t x = 0; x < 16; ++x)
            st_le32(tile + 4u * (y * 16u + x), pixels[(y * h >> 4) * w + (x * w >> 4)]);
    return G7S_OK;
}

int g7s_stage_vs_const_bits(void *data_cpu, uint32_t reg_idx,
                            const uint32_t xyzw_bits[4])
{
    return stage_const_slot(data_cpu, G7S_VS_CONST_OFF, reg_idx, xyzw_bits);
}

int g7s_stage_ps_const_bits(void *data_cpu, uint32_t reg_idx,
                            const uint32_t xyzw_bits[4])
{
    return stage_const_slot(data_cpu, G7S_PS_CONST_OFF, reg_idx, xyzw_bits);
}

int g7s_stage_consts_from_abi(const struct g7s_d3d9_shader_abi *abi,
                              void *data_cpu,
                              const uint32_t vs_consts[G7S_MAX_CONSTS][4],
                              const uint32_t ps_consts[G7S_MAX_CONSTS][4])
{
    uint32_t k;
    int rc;

    if (abi == NULL || data_cpu == NULL)
        return G7S_ERR_ARGUMENT;
    if (abi->vs_const_data_offset != G7S_VS_CONST_OFF ||
        abi->ps_const_data_offset != G7S_PS_CONST_OFF)
        return G7S_ERR_BUNDLE_META;
    if (abi->vs_const_mask != 0u && vs_consts == NULL)
        return G7S_ERR_ARGUMENT;
    if (abi->ps_const_mask != 0u && ps_consts == NULL)
        return G7S_ERR_ARGUMENT;

    /* Pre-validate all active slots before mutating data_cpu (transactional). */
    for (k = 0u; k < G7S_MAX_CONSTS; ++k) {
        uint32_t c;
        if ((abi->vs_const_mask & (UINT32_C(1) << k)) != 0u) {
            for (c = 0u; c < 4u; ++c) {
                if (!f32_bits_finite(vs_consts[k][c]))
                    return G7S_ERR_NONFINITE;
            }
        }
        if ((abi->ps_const_mask & (UINT32_C(1) << k)) != 0u) {
            for (c = 0u; c < 4u; ++c) {
                if (!f32_bits_finite(ps_consts[k][c]))
                    return G7S_ERR_NONFINITE;
            }
        }
    }

    memset((uint8_t *)data_cpu + G7S_VS_CONST_OFF, 0, G7S_VS_CONST_SIZE);
    memset((uint8_t *)data_cpu + G7S_PS_CONST_OFF, 0, G7S_PS_CONST_SIZE);

    for (k = 0u; k < G7S_MAX_CONSTS; ++k) {
        if ((abi->vs_const_mask & (UINT32_C(1) << k)) != 0u) {
            rc = g7s_stage_vs_const_bits(data_cpu, k, vs_consts[k]);
            if (rc != G7S_OK)
                return rc;
        }
        if ((abi->ps_const_mask & (UINT32_C(1) << k)) != 0u) {
            rc = g7s_stage_ps_const_bits(data_cpu, k, ps_consts[k]);
            if (rc != G7S_OK)
                return rc;
        }
    }
    return G7S_OK;
}
