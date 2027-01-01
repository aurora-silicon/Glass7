/* SPDX-License-Identifier: MIT
 * Driver-private SM2 program. Shader creation owns the bounded instruction
 * array and immediates. Device constants stay live across draws. */
#pragma once

#define UMD_SM2_MAX_WORDS         16384u
#define UMD_SM2_MAX_INSNS         256u
#define UMD_SM2_MAX_TEMPS         12u
#define UMD_SM2_MAX_VS_INPUTS     G7_MAX_VS_INPUTS
#define UMD_SM2_MAX_VS_CONSTS     G7_MAX_VS_CONSTS
#define UMD_SM2_MAX_PS_CONSTS     32u
#define UMD_SM2_MAX_DEFS          32u
#define UMD_SM2_MAX_BOOLS         16u
#define UMD_SM2_MAX_PS_TEX        G7_MAX_TEX_STAGES
#define UMD_SM2_MAX_PS_SAMPLERS   G7_MAX_TEX_STAGES
#define UMD_SM2_TEX_COMPONENTS    (4u * UMD_SM2_MAX_PS_TEX)
#define UMD_SM2_REG_INVALID       0xFFu

typedef struct {
    FLOAT pos[4];
    FLOAT color[4];
    FLOAT color1[4];
    FLOAT tex[UMD_SM2_MAX_PS_TEX][4];
    FLOAT fog;
} G7_VS_OUT;

#define G7_SM2_SAMPLER_NONE   0u
#define G7_SM2_SAMPLER_2D     1u
#define G7_SM2_SAMPLER_CUBE   2u
#define G7_SM2_SAMPLER_VOLUME 3u

typedef struct {
    UINT  sampler;
    UINT8 sampler_type;
    FLOAT u, v, w;
    FLOAT du_dx, dv_dx, dw_dx;
    FLOAT du_dy, dv_dy, dw_dy;
    FLOAT lod_bias;
} G7_SM2_TEX_REQ;

typedef void (*G7_SM2_SAMPLE_FN)(void *ctx, const G7_SM2_TEX_REQ *req, FLOAT out[4]);
typedef void (*G7_SM2_SAMPLE2D_FAST_FN)(void *ctx, UINT sampler, FLOAT u, FLOAT v, FLOAT out[4]);

#define G7_SM2_PS_FAST_NONE       0u
#define G7_SM2_PS_FAST_TEX        1u /* oC0 = tex2D(sS, tT) */
#define G7_SM2_PS_FAST_TEX_MUL_V0 2u /* oC0 = tex2D(sS, tT) * v0 */
#define G7_SM2_PS_FAST_TEX_MUL_C  3u /* oC0 = tex2D(sS, tT) * cR */
#define G7_SM2_PS_FAST_SOLID_V0   4u /* oC0 = v0 */
#define G7_SM2_PS_FAST_SOLID_C    5u /* oC0 = cR */

typedef struct {
    FLOAT   oc0[4];
    FLOAT   odepth;
    BOOLEAN oc0_written;
    BOOLEAN odepth_written;
} G7_PS_OUT;

/* ---- Canonical SM 2.0 IR Types ---- */

typedef enum {
    G7_SM2_STAGE_ANY = 0,
    G7_SM2_STAGE_VS  = 1,
    G7_SM2_STAGE_PS  = 2
} G7_SM2_STAGE;

typedef enum {
    G7_SM2_OK = 0,
    G7_SM2_ERR_ARG,
    G7_SM2_ERR_BOUNDS,
    G7_SM2_ERR_VERSION,
    G7_SM2_ERR_TRAILING,
    G7_SM2_ERR_TOO_MANY_INSNS,
    G7_SM2_ERR_INST_FLAGS,
    G7_SM2_ERR_OPCODE,
    G7_SM2_ERR_DCL,
    G7_SM2_ERR_DEF,
    G7_SM2_ERR_FLOW,
    G7_SM2_ERR_DST,
    G7_SM2_ERR_SRC,
    G7_SM2_ERR_OUTPUT
} G7_SM2_ERR;

typedef struct {
    G7_SM2_ERR code;
    UINT       word_index;
} G7_SM2_ERROR;

typedef enum {
    G7_SM2_OP_NOP = 0,
    G7_SM2_OP_MOV,
    G7_SM2_OP_MOVA,
    G7_SM2_OP_ADD,
    G7_SM2_OP_SUB,
    G7_SM2_OP_MUL,
    G7_SM2_OP_MAD,
    G7_SM2_OP_DP2ADD,
    G7_SM2_OP_DP3,
    G7_SM2_OP_DP4,
    G7_SM2_OP_LRP,
    G7_SM2_OP_M4x4,
    G7_SM2_OP_M4x3,
    G7_SM2_OP_M3x4,
    G7_SM2_OP_M3x3,
    G7_SM2_OP_M3x2,
    G7_SM2_OP_MIN,
    G7_SM2_OP_MAX,
    G7_SM2_OP_CMP,
    G7_SM2_OP_CND,
    G7_SM2_OP_SLT,
    G7_SM2_OP_SGE,
    G7_SM2_OP_SGN,
    G7_SM2_OP_FRC,
    G7_SM2_OP_ABS,
    G7_SM2_OP_DST,
    G7_SM2_OP_RCP,
    G7_SM2_OP_RSQ,
    G7_SM2_OP_EXP,
    G7_SM2_OP_EXPP,
    G7_SM2_OP_LOG,
    G7_SM2_OP_LOGP,
    G7_SM2_OP_POW,
    G7_SM2_OP_NRM,
    G7_SM2_OP_CRS,
    G7_SM2_OP_LIT,
    G7_SM2_OP_SINCOS,
    G7_SM2_OP_TEXLD,
    G7_SM2_OP_TEXCOORD,
    G7_SM2_OP_TEXDEPTH,
    G7_SM2_OP_TEXKILL,
    G7_SM2_OP_IF,
    G7_SM2_OP_ELSE,
    G7_SM2_OP_ENDIF
} G7_SM2_OP;

typedef enum {
    G7_SM2_REG_NONE = 0,
    G7_SM2_REG_TEMP,
    G7_SM2_REG_INPUT,
    G7_SM2_REG_CONST,
    G7_SM2_REG_ADDR,
    G7_SM2_REG_TEXTURE,
    G7_SM2_REG_SAMPLER,
    G7_SM2_REG_CONSTBOOL,
    G7_SM2_REG_RASTOUT,
    G7_SM2_REG_ATTROUT,
    G7_SM2_REG_TEXCRDOUT,
    G7_SM2_REG_COLOROUT,
    G7_SM2_REG_DEPTHOUT
} G7_SM2_REG;

typedef enum {
    G7_SM2_SRCMOD_NONE = 0,
    G7_SM2_SRCMOD_NEG,
    G7_SM2_SRCMOD_BIAS,
    G7_SM2_SRCMOD_BIASNEG,
    G7_SM2_SRCMOD_SIGN,
    G7_SM2_SRCMOD_SIGNNEG,
    G7_SM2_SRCMOD_COMP,
    G7_SM2_SRCMOD_X2,
    G7_SM2_SRCMOD_X2NEG,
    G7_SM2_SRCMOD_DZ,
    G7_SM2_SRCMOD_DW,
    G7_SM2_SRCMOD_ABS,
    G7_SM2_SRCMOD_ABSNEG
} G7_SM2_SRCMOD;

#define G7_SM2_DSTMOD_SAT             (1u << 0u)
#define G7_SM2_DSTMOD_PP              (1u << 1u)
#define G7_SM2_DSTMOD_CENTROID        (1u << 2u)
#define G7_SM2_DSTMOD_SHIFT_SHIFT     4u
#define G7_SM2_DSTMOD_SHIFT_MASK      0xF0u

#define G7_SM2_TEXLD_NORMAL           0u
#define G7_SM2_TEXLD_PROJECT          1u
#define G7_SM2_TEXLD_BIAS             2u

#define G7_SM2_SWZ_IDENTITY           0xE4u
#define G7_SM2_SWZ_LANE(swz, c)       (((UINT)(swz) >> ((c) * 2u)) & 3u)
#define G7_SM2_SWZ_IS_REP(swz)        ((swz) == 0x00u || (swz) == 0x55u || \
                                       (swz) == 0xAAu || (swz) == 0xFFu)

#define G7_SM2_INSN_HAS_DST           (1u << 0u)

typedef struct {
    UINT8 reg_type;
    UINT8 reg_num;
    UINT8 write_mask;
    UINT8 dst_mod;
} G7_SM2_DST;

typedef struct {
    UINT8 reg_type;
    UINT8 reg_num;
    UINT8 swizzle;
    UINT8 src_mod;
    UINT8 rel_addr; /* 0 = absolute; 1..4 = +a0.x..+a0.w (VS cN[a0.<c>]) */
} G7_SM2_SRC;

typedef struct {
    UINT8      op;
    UINT8      ctrl;
    UINT8      src_count;
    UINT8      flags;
    G7_SM2_DST dst;
    G7_SM2_SRC src[3];
} G7_SM2_INSN;

/* Program characteristic flags (G7_SM2_INFO.flags) */
#define G7_SM2_FLAG_HAS_FLOW          (1u << 0u)
#define G7_SM2_FLAG_HAS_TEXLD         (1u << 1u)
#define G7_SM2_FLAG_HAS_TEXLDP        (1u << 2u)
#define G7_SM2_FLAG_HAS_TEXLDB        (1u << 3u)
#define G7_SM2_FLAG_HAS_TEXKILL       (1u << 4u)
#define G7_SM2_FLAG_HAS_ODEPTH        (1u << 5u)
#define G7_SM2_FLAG_HAS_OFOG          (1u << 6u)
#define G7_SM2_FLAG_HAS_SATURATE      (1u << 7u)
#define G7_SM2_FLAG_HAS_NONLINEAR_OP  (1u << 8u)
#define G7_SM2_FLAG_HAS_MATRIX_OP     (1u << 9u)
#define G7_SM2_FLAG_HAS_NONFINITE_DEF (1u << 10u)
#define G7_SM2_FLAG_HAS_DEFB          (1u << 11u)
#define G7_SM2_FLAG_OC0_DIRECT_ALU    (1u << 12u)
#define G7_SM2_FLAG_OC0_SAT           (1u << 13u)
#define G7_SM2_FLAG_OC0_PARTIAL       (1u << 14u)
#define G7_SM2_FLAG_HAS_RELADDR       (1u << 15u)

#define G7_SM2_VS_SEM_POS0            (1u << 0u)
#define G7_SM2_VS_SEM_COLOR0          (1u << 1u)
#define G7_SM2_VS_SEM_TEX0            (1u << 2u)
#define G7_SM2_VS_SEM_TEX1            (1u << 3u)

#define G7_SM2_PS_IN_COLOR0           (1u << 0u)
#define G7_SM2_PS_IN_TEX0             (1u << 1u)
#define G7_SM2_PS_IN_COLOR1           (1u << 9u)

#define G7_SM2_PS_OUT_COLOR0          (1u << 0u)
#define G7_SM2_PS_OUT_DEPTH           (1u << 1u)

typedef struct {
    UINT8     stage;
    UINT8     opos_wmask;
    UINT8     ocolor0_wmask;
    UINT8     ocolor1_wmask;
    UINT8     otex_wmask[UMD_SM2_MAX_PS_TEX];
    UINT8     oc0_wmask;
    UINT8     vs_pos0_reg;
    UINT8     vs_color0_reg;
    UINT8     vs_tex0_reg;
    UINT8     vs_tex1_reg;
    UINT8     ps_t_wmask[UMD_SM2_MAX_PS_TEX];
    UINT8     ps_sampler_type[UMD_SM2_MAX_PS_SAMPLERS];
    UINT8     ps_sampler_mask;
    UINT8     ps_sampled_mask;
    UINT8     def_count;
    UINT8     ps_fast_kind;
    UINT8     ps_fast_sampler;
    UINT8     ps_fast_tc;
    UINT8     ps_fast_const_reg;
    UINT8     ps_fast_sat;
    UINT8     ps_blur_candidate;
    UINT8     ps_blur_sampler;
    UINT      version_token;
    UINT      word_count;
    UINT      insn_count;
    UINT      total_ops;
    UINT      flags;
    UINT      input_mask;
    UINT      vs_semantic_mask;
    UINT      output_mask;
    UINT      temp_read_mask;
    UINT      temp_write_mask;
    UINT      bool_read_mask;
    UINT      def_bool_mask;
    UINT      def_bool_values;
    UINT      dynamic_bool_mask;
    UINT32    const_read_bits[8];
    UINT32    def_const_bits[8];
    UINT32    dynamic_const_bits[8];
    UINT      dynamic_const_count;
    UINT      max_const_reg;
    G7_VS_DCL vs_dcls[UMD_SM2_MAX_VS_INPUTS];
} G7_SM2_INFO;

/* Heap / caller-owned compiled SM 2.0 program (~6 KiB; never allocate on stack!). */
typedef struct {
    G7_SM2_INFO info;
    G7_VS_DEF   defs[UMD_SM2_MAX_DEFS];
    UINT        insn_count;
    G7_SM2_INSN insns[UMD_SM2_MAX_INSNS];
} G7_SM2_PROGRAM;
