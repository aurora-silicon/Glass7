/* SPDX-License-Identifier: MIT
 * Glass7 Direct3D 10 / 10.1 / 11 DXBC Container & SM 4.0 / 4.1 Bytecode Decoder & Executor.
 *
 * Freestanding, zero-CRT C11 implementation supporting:
 *   - Full DXBC container parsing ('DXBC', MD5 checksum verification, RDEF, ISGN, OSGN, SHDR, SHEX)
 *   - Direct raw SM 4.0 / 4.1 tokenized stream parsing (for WDDM D3D10/11 UMD DDI pShaderCode)
 *   - Profiles: vs_4_0, ps_4_0, vs_4_1, ps_4_1, vs_4_0_level_9_1, ps_4_0_level_9_1,
 *     vs_4_0_level_9_3, ps_4_0_level_9_3
 *   - Strict bounds checks on every chunk, signature string, opcode, operand, and register index.
 */
#ifndef G7_DXBC_DECODE_H
#define G7_DXBC_DECODE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Limits ---- */
#define DXBC_MAX_SIG_ELEMS       32u
#define DXBC_MAX_SEMANTIC_LEN    32u
#define DXBC_MAX_RDEF_CBS        16u
#define DXBC_MAX_RDEF_BINDINGS   32u
#define DXBC_MAX_INPUTS          32u
#define DXBC_MAX_OUTPUTS         32u
#define DXBC_MAX_TEMPS           64u
#define DXBC_MAX_CBS             15u
#define DXBC_MAX_RESOURCES       32u
#define DXBC_MAX_SAMPLERS        16u
#define DXBC_MAX_EXEC_STEPS      65536u
#define DXBC_MAX_FLOW_DEPTH      32u

/* ---- Return codes ---- */
#define DXBC_OK                  0
#define DXBC_ERR_INVALID_ARG    -1
#define DXBC_ERR_TRUNCATED      -2
#define DXBC_ERR_BAD_MAGIC      -3
#define DXBC_ERR_BAD_VERSION    -4
#define DXBC_ERR_BAD_CHUNK      -5
#define DXBC_ERR_NO_SHADER      -6
#define DXBC_ERR_BAD_OPCODE     -7
#define DXBC_ERR_BAD_OPERAND    -8
#define DXBC_ERR_LIMIT          -9
#define DXBC_ERR_CHECKSUM       -10
#define DXBC_ERR_EXEC_TIMEOUT   -11

/* ---- Shader stage (matches D3D10_SB_TOKENIZED_PROGRAM_TYPE) ---- */
typedef enum DXBC_STAGE {
    DXBC_STAGE_PS = 0,
    DXBC_STAGE_VS = 1,
    DXBC_STAGE_GS = 2,
    DXBC_STAGE_HS = 3,
    DXBC_STAGE_DS = 4,
    DXBC_STAGE_CS = 5
} DXBC_STAGE;

/* ---- Interpolation mode (matches D3D10_SB_INTERPOLATION_MODE) ---- */
typedef enum DXBC_INTERP_MODE {
    DXBC_INTERP_UNDEFINED                    = 0,
    DXBC_INTERP_CONSTANT                     = 1,
    DXBC_INTERP_LINEAR                       = 2,
    DXBC_INTERP_LINEAR_CENTROID              = 3,
    DXBC_INTERP_LINEAR_NOPERSPECTIVE         = 4,
    DXBC_INTERP_LINEAR_NOPERSPECTIVE_CENTROID = 5,
    DXBC_INTERP_LINEAR_SAMPLE                = 6,
    DXBC_INTERP_LINEAR_NOPERSPECTIVE_SAMPLE  = 7
} DXBC_INTERP_MODE;

/* ---- System value names (matches D3D10_SB_NAME / D3D_NAME) ---- */
#define DXBC_SV_UNDEFINED              0u
#define DXBC_SV_POSITION               1u
#define DXBC_SV_CLIP_DISTANCE          2u
#define DXBC_SV_CULL_DISTANCE          3u
#define DXBC_SV_RT_ARRAY_INDEX         4u
#define DXBC_SV_VP_ARRAY_INDEX         5u
#define DXBC_SV_VERTEX_ID              6u
#define DXBC_SV_PRIMITIVE_ID           7u
#define DXBC_SV_INSTANCE_ID            8u
#define DXBC_SV_IS_FRONT_FACE          9u
#define DXBC_SV_SAMPLE_INDEX           10u
#define DXBC_SV_TARGET                 64u
#define DXBC_SV_DEPTH                  65u

/* ---- Signature element (ISGN / OSGN) ---- */
typedef struct DXBC_SIG_ELEM {
    char     semantic_name[DXBC_MAX_SEMANTIC_LEN];
    uint32_t semantic_index;
    uint32_t system_value;
    uint32_t component_type; /* 1=uint, 2=sint, 3=float */
    uint32_t reg_index;
    uint8_t  mask;
    uint8_t  rw_mask;
    uint8_t  pad[2];
} DXBC_SIG_ELEM;

/* ---- RDEF reflection metadata ---- */
typedef struct DXBC_RDEF_CB {
    char     name[DXBC_MAX_SEMANTIC_LEN];
    uint32_t size_bytes;
    uint32_t var_count;
} DXBC_RDEF_CB;

typedef struct DXBC_RDEF_BINDING {
    char     name[DXBC_MAX_SEMANTIC_LEN];
    uint32_t type;      /* 0=CBUFFER, 2=TEXTURE, 3=SAMPLER */
    uint32_t bind_point;
    uint32_t bind_count;
} DXBC_RDEF_BINDING;

/* ---- Shader declaration metadata ---- */
typedef struct DXBC_REG_DCL {
    uint8_t  declared;
    uint8_t  mask;
    uint8_t  interp_mode; /* DXBC_INTERP_MODE for PS inputs */
    uint8_t  pad;
    uint32_t system_value;
} DXBC_REG_DCL;

/* ---- Decoded DXBC / SM 4.0 / 4.1 Program ---- */
typedef struct DXBC_PROGRAM {
    /* Raw validated SM 4.0/4.1 token stream (caller keeps backing buffer alive) */
    const uint32_t  *tokens;
    uint32_t         token_dwords;
    uint32_t         code_start_dword; /* First executable instruction after DCLs */
    uint32_t         inst_count;

    /* Shader header */
    DXBC_STAGE       stage;
    uint8_t          sm_major;
    uint8_t          sm_minor;
    uint8_t          has_container;
    uint8_t          checksum_valid;
    uint8_t          has_rdef;
    uint8_t          has_isgn;
    uint8_t          has_osgn;
    uint8_t          is_shex;
    uint32_t         global_flags;

    /* Declarations */
    uint32_t         num_temps;
    DXBC_REG_DCL     inputs[DXBC_MAX_INPUTS];
    DXBC_REG_DCL     outputs[DXBC_MAX_OUTPUTS];
    uint8_t          outputs_depth;
    uint8_t          cb_declared[DXBC_MAX_CBS];
    uint32_t         cb_vec4_count[DXBC_MAX_CBS];
    uint8_t          res_declared[DXBC_MAX_RESOURCES];
    uint8_t          res_dim[DXBC_MAX_RESOURCES];
    uint8_t          samp_declared[DXBC_MAX_SAMPLERS];

    /* Immediate constant buffer (CUSTOMDATA ICB) */
    const uint32_t  *icb_dwords;
    uint32_t         icb_vec4_count;

    /* Container signatures */
    uint32_t         isgn_count;
    DXBC_SIG_ELEM    isgn[DXBC_MAX_SIG_ELEMS];
    uint32_t         osgn_count;
    DXBC_SIG_ELEM    osgn[DXBC_MAX_SIG_ELEMS];

    /* RDEF reflection */
    uint32_t         rdef_cb_count;
    DXBC_RDEF_CB     rdef_cbs[DXBC_MAX_RDEF_CBS];
    uint32_t         rdef_binding_count;
    DXBC_RDEF_BINDING rdef_bindings[DXBC_MAX_RDEF_BINDINGS];
} DXBC_PROGRAM;

/* ---- Execution environment & register vector ---- */
typedef union DXBC_VEC4 {
    float    f[4];
    uint32_t u[4];
    int32_t  i[4];
} DXBC_VEC4;

typedef struct DXBC_CB_BINDING {
    const void *data;       /* Pointer to constant buffer bytes (16-byte vec4 elements) */
    uint32_t    size_bytes; /* Valid byte length */
} DXBC_CB_BINDING;

/* Texture sample callback invoked by `sample` / `sample_l` / `sample_b` / `ld`.
 * is_ld != 0 => integer texel fetch (coords in u[0..2], mip in u[3], sampler ignored).
 * is_ld == 0 => normalized UV sample (coords in f[0..2], lod in lod_val). */
typedef void (*DXBC_SAMPLE_FN)(
    void            *user_ctx,
    uint32_t         tex_slot,
    uint32_t         samp_slot,
    const DXBC_VEC4 *coord,
    float            lod_val,
    int              is_ld,
    int              off_u,
    int              off_v,
    int              off_w,
    DXBC_VEC4       *out_color
);

typedef struct DXBC_EXEC_STATE {
    DXBC_VEC4        inputs[DXBC_MAX_INPUTS];
    DXBC_VEC4        outputs[DXBC_MAX_OUTPUTS];
    DXBC_VEC4        temps[DXBC_MAX_TEMPS];
    float            out_depth;
    uint8_t          wrote_depth;
    uint8_t          discarded;
    uint8_t          pad[2];
    uint32_t         primitive_id;
    uint32_t         steps_executed;

    DXBC_CB_BINDING  cbs[DXBC_MAX_CBS];
    DXBC_SAMPLE_FN   sample_fn;
    void            *sample_ctx;
} DXBC_EXEC_STATE;

/* ---- Public API ---- */

/* Compute Microsoft DXBC modified-MD5 checksum over container[20..size). */
int dxbc_compute_checksum(const uint8_t *blob, size_t size, uint8_t out_hash[16]);

/* Parse & validate a full DXBC container (extracts RDEF/ISGN/OSGN/SHDR/SHEX).
 * Note: `out->tokens` points inside `blob`, so `blob` must outlive `out`. */
int dxbc_parse_container(const uint8_t *blob, size_t size, DXBC_PROGRAM *out);

/* Parse & validate a raw SM 4.0 / 4.1 token stream (SHDR/SHEX payload, as passed by D3D10/11 DDI).
 * Note: `out->tokens` points to `tokens`, so `tokens` must outlive `out`. */
int dxbc_parse_tokens(const uint32_t *tokens, uint32_t num_dwords, DXBC_PROGRAM *out);

/* Execute a validated DXBC_PROGRAM against populated inputs / CBs / sampler callback. */
int dxbc_exec(const DXBC_PROGRAM *prog, DXBC_EXEC_STATE *st);

/* Freestanding float math helpers exported for reuse by g7umd10.c. */
float dxbc_sqrtf(float x);
float dxbc_floorf(float x);
float dxbc_ceilf(float x);

#ifdef __cplusplus
}
#endif

#endif /* G7_DXBC_DECODE_H */
