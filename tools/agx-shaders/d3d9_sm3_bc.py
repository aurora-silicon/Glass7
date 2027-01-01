#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Fail-closed Direct3D 9 SM 2.0 / 2.a / 2.b / 3.0 bytecode decoder, validator,
control-flow & call-graph checker, cross-stage semantic linker, disassembler,
and token encoder.

Supports:
  - Profiles: vs_2_0 (0xFFFE0200), vs_2_a (0xFFFE0201), vs_3_0 (0xFFFE0300),
              ps_2_0 (0xFFFF0200), ps_2_a/ps_2_b (0xFFFF0201), ps_3_0 (0xFFFF0300).
  - Arbitrary SM 3.0 VS/PS semantic declarations (dcl_position, dcl_normal,
    dcl_tangent, dcl_binormal, dcl_color0..1, dcl_texcoord0..7, dcl_psize,
    dcl_blendweight, dcl_blendindices, dcl_fog, dcl_positiont) and strict
    cross-stage linkage by (D3DDECLUSAGE, usage_index) rather than register #.
  - Special SM 3.0 registers: vPos, vFace, oDepth, oC0..oC3 (MRT), a0 relative
    indexing (c[a0.x + N]), aL loop counter (c[aL + N]), i0..i15, b0..b15, p0.
  - Full 8-sampler PS / 4-sampler VS texture ops: dcl_2d/dcl_cube/dcl_volume,
    texld, texldp, texldb, texldl, texldd, texkill, dsx, dsy.
  - Structured control flow: if, ifc_<cmp>, else, endif, rep, endrep, loop,
    endloop, break, breakc_<cmp>, breakp, call, callnz, label, ret, setp_<cmp>
    and per-instruction predication (bit 28).
"""

from __future__ import annotations

from dataclasses import dataclass, field
from hashlib import sha256
import struct
from typing import Iterable, Sequence

# ---- D3D9 Version Tokens ----

D3DVS_2_0 = 0xFFFE0200
D3DVS_2_A = 0xFFFE0201
D3DVS_3_0 = 0xFFFE0300
D3DPS_2_0 = 0xFFFF0200
D3DPS_2_X = 0xFFFF0201  # ps_2_a and ps_2_b share 0xFFFF0201 in D3D9 bytecode
D3DPS_3_0 = 0xFFFF0300
D3D_END_TOKEN = 0x0000FFFF

SUPPORTED_VERSIONS: dict[int, tuple[str, int, int, str]] = {
    D3DVS_2_0: ("vs", 2, 0, "vs_2_0"),
    D3DVS_2_A: ("vs", 2, 1, "vs_2_a"),
    D3DVS_3_0: ("vs", 3, 0, "vs_3_0"),
    D3DPS_2_0: ("ps", 2, 0, "ps_2_0"),
    D3DPS_2_X: ("ps", 2, 1, "ps_2_x"),
    D3DPS_3_0: ("ps", 3, 0, "ps_3_0"),
}

# ---- Bounds & Safety Limits ----

SM3_MAX_WORDS = 32768
SM3_MAX_INSNS = 4096
SM3_MAX_CF_DEPTH = 24
SM3_MAX_CALL_DEPTH = 8
SM3_MAX_LOOP_ITERS = 255

MAX_VS_CONSTS = 256
MAX_PS2_CONSTS = 32
MAX_PS3_CONSTS = 224
MAX_INT_CONSTS = 16
MAX_BOOL_CONSTS = 16
MAX_PS_SAMPLERS = 8
MAX_VS_SAMPLERS = 4
MAX_MRT_OUTPUTS = 4
MAX_VS_INPUTS = 16
MAX_VS3_OUTPUTS = 12
MAX_PS3_INPUTS = 10
MAX_LABELS = 2048

# ---- Bitfields (exact d3d9types.h) ----

OP_MASK = 0x0000FFFF
CTRL_SHIFT = 16
CTRL_MASK = 0x00FF0000
INSTLEN_SHIFT = 24
INSTLEN_MASK = 0x0F000000
INST_PREDICATED = 0x10000000
INST_RSVD_29 = 0x20000000
INST_COISSUE = 0x40000000
INST_PARAM_BIT = 0x80000000
INST_DISALLOWED_FLAGS = INST_PARAM_BIT | INST_COISSUE | INST_RSVD_29

COMMENT_SHIFT = 16
COMMENT_MASK = 0x7FFF0000

PARAM_BIT = 0x80000000
ADDRMODE_RELATIVE = 0x00002000
PARAM_RSVD_MASK = 0x0000C000
REGNUM_MASK = 0x000007FF
REGTYPE_MASK1 = 0x70000000
REGTYPE_SHIFT1 = 28
REGTYPE_MASK2 = 0x00001800
REGTYPE_SHIFT2 = 8

WRITEMASK_SHIFT = 16
WRITEMASK_ALL = 0x000F0000
DSTMOD_MASK = 0x00F00000
DSTMOD_SAT = 0x00100000
DSTMOD_PP = 0x00200000
DSTMOD_CENTROID = 0x00400000
DSTSHIFT_MASK = 0x0F000000

SWIZZLE_SHIFT = 16
SWIZZLE_MASK = 0x00FF0000
SRCMOD_SHIFT = 24
SRCMOD_MASK = 0x0F000000

DCL_USAGE_MASK = 0x0000001F
DCL_USAGEIDX_SHIFT = 16
DCL_USAGEIDX_MASK = 0x000F0000
DCL_TEXTYPE_SHIFT = 27
DCL_TEXTYPE_MASK = 0x78000000

# ---- Register Types (D3DSHADER_PARAM_REGISTER_TYPE) ----

RT_TEMP = 0
RT_INPUT = 1
RT_CONST = 2
RT_ADDR = 3       # VS a0
RT_TEXTURE = 3    # PS SM2 t0..t7
RT_RASTOUT = 4    # VS SM2 oPos(0), oFog(1), oPts(2)
RT_ATTROUT = 5    # VS SM2 oD0(0), oD1(1)
RT_TEXCRDOUT = 6  # VS SM2 oT0..oT7
RT_OUTPUT = 6     # VS SM3 o0..o11
RT_CONSTINT = 7   # i0..i15
RT_COLOROUT = 8   # PS oC0..oC3
RT_DEPTHOUT = 9   # PS oDepth
RT_SAMPLER = 10   # s0..s7 (PS) / s0..s3 (VS3)
RT_CONST2 = 11
RT_CONST3 = 12
RT_CONST4 = 13
RT_CONSTBOOL = 14 # b0..b15
RT_LOOP = 15      # aL
RT_TEMPFLOAT16 = 16
RT_MISCTYPE = 17  # PS3 vPos(0), vFace(1)
RT_LABEL = 18     # l0..l2047
RT_PREDICATE = 19 # p0

MISC_VPOS = 0
MISC_VFACE = 1

# ---- Sampler Texture Types (D3DSAMPLER_TEXTURE_TYPE) ----

TEXTYPE_UNKNOWN = 0
TEXTYPE_1D = 1
TEXTYPE_2D = 2
TEXTYPE_CUBE = 3
TEXTYPE_VOLUME = 4

TEXTYPE_NAMES: dict[int, str] = {
    TEXTYPE_2D: "2d",
    TEXTYPE_CUBE: "cube",
    TEXTYPE_VOLUME: "volume",
}

# ---- DCL Usages (D3DDECLUSAGE) ----

USAGE_POSITION = 0
USAGE_BLENDWEIGHT = 1
USAGE_BLENDINDICES = 2
USAGE_NORMAL = 3
USAGE_PSIZE = 4
USAGE_TEXCOORD = 5
USAGE_TANGENT = 6
USAGE_BINORMAL = 7
USAGE_TESSFACTOR = 8
USAGE_POSITIONT = 9
USAGE_COLOR = 10
USAGE_FOG = 11
USAGE_DEPTH = 12
USAGE_SAMPLE = 13

USAGE_NAMES: dict[int, str] = {
    USAGE_POSITION: "POSITION",
    USAGE_BLENDWEIGHT: "BLENDWEIGHT",
    USAGE_BLENDINDICES: "BLENDINDICES",
    USAGE_NORMAL: "NORMAL",
    USAGE_PSIZE: "PSIZE",
    USAGE_TEXCOORD: "TEXCOORD",
    USAGE_TANGENT: "TANGENT",
    USAGE_BINORMAL: "BINORMAL",
    USAGE_TESSFACTOR: "TESSFACTOR",
    USAGE_POSITIONT: "POSITIONT",
    USAGE_COLOR: "COLOR",
    USAGE_FOG: "FOG",
    USAGE_DEPTH: "DEPTH",
    USAGE_SAMPLE: "SAMPLE",
}

# Canonical vertex attribute slot map (shared by GLSL vertex pull & Metal render3d_metal)
CANONICAL_VS_ATTR_SLOTS: dict[tuple[int, int], int] = {
    (USAGE_POSITION, 0): 0,
    (USAGE_NORMAL, 0): 1,
    (USAGE_COLOR, 0): 2,
    (USAGE_COLOR, 1): 3,
    (USAGE_TEXCOORD, 0): 4,
    (USAGE_TEXCOORD, 1): 5,
    (USAGE_TEXCOORD, 2): 6,
    (USAGE_TEXCOORD, 3): 7,
    (USAGE_TEXCOORD, 4): 8,
    (USAGE_TEXCOORD, 5): 9,
    (USAGE_TEXCOORD, 6): 10,
    (USAGE_TEXCOORD, 7): 11,
    (USAGE_TANGENT, 0): 12,
    (USAGE_BINORMAL, 0): 13,
    (USAGE_BLENDWEIGHT, 0): 14,
    (USAGE_BLENDINDICES, 0): 15,
    (USAGE_PSIZE, 0): 16,
    (USAGE_POSITIONT, 0): 17,
    (USAGE_POSITION, 1): 18,
    (USAGE_NORMAL, 1): 19,
    (USAGE_TANGENT, 1): 20,
    (USAGE_BINORMAL, 1): 21,
}

# ---- Comparison Codes (D3DSHADER_COMPARISON) ----

CMP_GT = 1
CMP_EQ = 2
CMP_GE = 3
CMP_LT = 4
CMP_NE = 5
CMP_LE = 6

CMP_NAMES: dict[int, str] = {
    CMP_GT: "gt",
    CMP_EQ: "eq",
    CMP_GE: "ge",
    CMP_LT: "lt",
    CMP_NE: "ne",
    CMP_LE: "le",
}

# ---- Texld Control Bits ----

TEXLD_NORMAL = 0
TEXLD_PROJECT = 1  # D3DSI_TEXLD_PROJECT >> 16
TEXLD_BIAS = 2     # D3DSI_TEXLD_BIAS >> 16

# ---- Exact Opcodes (verified against d3d9types.h) ----

OP_NOP = 0x0000
OP_MOV = 0x0001
OP_ADD = 0x0002
OP_SUB = 0x0003
OP_MAD = 0x0004
OP_MUL = 0x0005
OP_RCP = 0x0006
OP_RSQ = 0x0007
OP_DP3 = 0x0008
OP_DP4 = 0x0009
OP_MIN = 0x000A
OP_MAX = 0x000B
OP_SLT = 0x000C
OP_SGE = 0x000D
OP_EXP = 0x000E
OP_LOG = 0x000F
OP_LIT = 0x0010
OP_DST = 0x0011
OP_LRP = 0x0012
OP_FRC = 0x0013
OP_M4x4 = 0x0014
OP_M4x3 = 0x0015
OP_M3x4 = 0x0016
OP_M3x3 = 0x0017
OP_M3x2 = 0x0018
OP_CALL = 0x0019
OP_CALLNZ = 0x001A
OP_LOOP = 0x001B
OP_RET = 0x001C
OP_ENDLOOP = 0x001D
OP_LABEL = 0x001E
OP_DCL = 0x001F
OP_POW = 0x0020
OP_CRS = 0x0021
OP_SGN = 0x0022
OP_ABS = 0x0023
OP_NRM = 0x0024
OP_SINCOS = 0x0025
OP_REP = 0x0026
OP_ENDREP = 0x0027
OP_IF = 0x0028
OP_IFC = 0x0029
OP_ELSE = 0x002A
OP_ENDIF = 0x002B
OP_BREAK = 0x002C
OP_BREAKC = 0x002D
OP_MOVA = 0x002E
OP_DEFB = 0x002F
OP_DEFI = 0x0030
OP_TEXKILL = 0x0041
OP_TEX = 0x0042
OP_EXPP = 0x004E
OP_LOGP = 0x004F
OP_CND = 0x0050
OP_DEF = 0x0051
OP_CMP = 0x0058
OP_DP2ADD = 0x005A   # 90 in d3d9types.h
OP_DSX = 0x005B      # 91
OP_DSY = 0x005C      # 92
OP_TEXLDD = 0x005D   # 93
OP_SETP = 0x005E     # 94
OP_TEXLDL = 0x005F   # 95
OP_BREAKP = 0x0060   # 96
OP_COMMENT = 0xFFFE

OP_NAMES: dict[int, str] = {
    OP_NOP: "nop",
    OP_MOV: "mov",
    OP_ADD: "add",
    OP_SUB: "sub",
    OP_MAD: "mad",
    OP_MUL: "mul",
    OP_RCP: "rcp",
    OP_RSQ: "rsq",
    OP_DP3: "dp3",
    OP_DP4: "dp4",
    OP_MIN: "min",
    OP_MAX: "max",
    OP_SLT: "slt",
    OP_SGE: "sge",
    OP_EXP: "exp",
    OP_LOG: "log",
    OP_LIT: "lit",
    OP_DST: "dst",
    OP_LRP: "lrp",
    OP_FRC: "frc",
    OP_M4x4: "m4x4",
    OP_M4x3: "m4x3",
    OP_M3x4: "m3x4",
    OP_M3x3: "m3x3",
    OP_M3x2: "m3x2",
    OP_CALL: "call",
    OP_CALLNZ: "callnz",
    OP_LOOP: "loop",
    OP_RET: "ret",
    OP_ENDLOOP: "endloop",
    OP_LABEL: "label",
    OP_DCL: "dcl",
    OP_POW: "pow",
    OP_CRS: "crs",
    OP_SGN: "sgn",
    OP_ABS: "abs",
    OP_NRM: "nrm",
    OP_SINCOS: "sincos",
    OP_REP: "rep",
    OP_ENDREP: "endrep",
    OP_IF: "if",
    OP_IFC: "ifc",
    OP_ELSE: "else",
    OP_ENDIF: "endif",
    OP_BREAK: "break",
    OP_BREAKC: "breakc",
    OP_MOVA: "mova",
    OP_DEFB: "defb",
    OP_DEFI: "defi",
    OP_TEXKILL: "texkill",
    OP_TEX: "texld",
    OP_EXPP: "expp",
    OP_LOGP: "logp",
    OP_CND: "cnd",
    OP_DEF: "def",
    OP_CMP: "cmp",
    OP_DP2ADD: "dp2add",
    OP_DSX: "dsx",
    OP_DSY: "dsy",
    OP_TEXLDD: "texldd",
    OP_SETP: "setp",
    OP_TEXLDL: "texldl",
    OP_BREAKP: "breakp",
}

MATRIX_SPECS: dict[int, tuple[int, int]] = {
    OP_M4x4: (4, 4),
    OP_M4x3: (3, 4),
    OP_M3x4: (4, 3),
    OP_M3x3: (3, 3),
    OP_M3x2: (2, 3),
}

UNARY_ALU_OPS = frozenset({
    OP_MOV, OP_RCP, OP_RSQ, OP_EXP, OP_EXPP, OP_LOG, OP_LOGP,
    OP_LIT, OP_FRC, OP_ABS, OP_NRM,
})
BINARY_ALU_OPS = frozenset({
    OP_ADD, OP_SUB, OP_MUL, OP_DP3, OP_DP4, OP_MIN, OP_MAX,
    OP_SLT, OP_SGE, OP_DST, OP_POW, OP_CRS,
})
TERNARY_ALU_OPS = frozenset({
    OP_MAD, OP_LRP, OP_CMP, OP_CND, OP_DP2ADD,
})
DERIV_OPS = frozenset({OP_DSX, OP_DSY})
NON_PREDICATABLE_OPS = frozenset({
    OP_NOP, OP_DCL, OP_DEF, OP_DEFI, OP_DEFB,
    OP_IF, OP_IFC, OP_ELSE, OP_ENDIF,
    OP_REP, OP_ENDREP, OP_LOOP, OP_ENDLOOP,
    OP_BREAK, OP_BREAKC, OP_BREAKP,
    OP_CALL, OP_CALLNZ, OP_LABEL, OP_RET,
    OP_SETP,
})

# ---- Source Modifiers (D3DSHADER_PARAM_SRCMOD_TYPE) ----

SRCMOD_NONE = 0x0
SRCMOD_NEG = 0x1
SRCMOD_BIAS = 0x2
SRCMOD_BIASNEG = 0x3
SRCMOD_SIGN = 0x4
SRCMOD_SIGNNEG = 0x5
SRCMOD_COMP = 0x6
SRCMOD_X2 = 0x7
SRCMOD_X2NEG = 0x8
SRCMOD_DZ = 0x9
SRCMOD_DW = 0xA
SRCMOD_ABS = 0xB
SRCMOD_ABSNEG = 0xC
SRCMOD_NOT = 0xD

SRCMOD_NAMES: dict[int, str] = {
    SRCMOD_NONE: "none",
    SRCMOD_NEG: "neg",
    SRCMOD_BIAS: "bias",
    SRCMOD_BIASNEG: "biasneg",
    SRCMOD_SIGN: "sign",
    SRCMOD_SIGNNEG: "signneg",
    SRCMOD_COMP: "comp",
    SRCMOD_X2: "x2",
    SRCMOD_X2NEG: "x2neg",
    SRCMOD_DZ: "dz",
    SRCMOD_DW: "dw",
    SRCMOD_ABS: "abs",
    SRCMOD_ABSNEG: "absneg",
    SRCMOD_NOT: "not",
}

CHAN_CHARS = "xyzw"


class D3D9SM3Error(ValueError):
    """Structured fail-closed error for invalid or unsupported SM 2.0/2.x/3.0 shaders."""

    def __init__(self, code: str, message: str, word_index: int | None = None) -> None:
        self.code = code
        self.word_index = word_index
        suffix = f" (at word {word_index})" if word_index is not None else ""
        super().__init__(f"[{code}] {message}{suffix}")


@dataclass(frozen=True)
class RelAddr:
    reg_type: int  # RT_ADDR (a0) or RT_LOOP (aL)
    reg_num: int   # 0
    component: int # 0..3 (.x..w)
    raw_token: int


@dataclass(frozen=True)
class DstOperand:
    reg_type: int
    reg_num: int
    write_mask: int
    saturate: bool
    partial_precision: bool
    centroid: bool
    rel_addr: RelAddr | None
    raw_token: int


@dataclass(frozen=True)
class SrcOperand:
    reg_type: int
    reg_num: int
    swizzle: tuple[int, int, int, int]
    src_mod: int
    rel_addr: RelAddr | None
    raw_token: int


@dataclass(frozen=True)
class PredicateOperand:
    negated: bool
    swizzle: tuple[int, int, int, int]
    raw_token: int


@dataclass(frozen=True)
class SemanticKey:
    usage: int
    index: int

    @property
    def name(self) -> str:
        return f"{USAGE_NAMES.get(self.usage, f'USAGE{self.usage}')}{self.index}"


@dataclass(frozen=True)
class SM3IODecl:
    direction: str  # "in" or "out"
    reg_type: int
    reg_num: int
    semantic: SemanticKey
    write_mask: int
    centroid: bool


@dataclass(frozen=True)
class SM3SamplerDecl:
    reg_num: int
    tex_type: int  # TEXTYPE_2D / TEXTYPE_CUBE / TEXTYPE_VOLUME


@dataclass(frozen=True)
class SM3DefFloat:
    reg_num: int
    raw_bits: tuple[int, int, int, int]
    values: tuple[float, float, float, float]


@dataclass(frozen=True)
class SM3DefInt:
    reg_num: int
    values: tuple[int, int, int, int]


@dataclass(frozen=True)
class SM3DefBool:
    reg_num: int
    value: bool


@dataclass(frozen=True)
class SM3Insn:
    opcode: int
    mnemonic: str
    ctrl: int
    dst: DstOperand | None
    srcs: tuple[SrcOperand, ...]
    predicate: PredicateOperand | None
    word_index: int


@dataclass(frozen=True)
class SM3ShaderProgram:
    stage: str              # "vs" or "ps"
    major: int              # 2 or 3
    minor: int              # 0 or 1
    profile: str            # "vs_2_0", "vs_2_a", "vs_3_0", "ps_2_0", "ps_2_x", "ps_3_0"
    version_token: int
    words: tuple[int, ...]
    sha256_hex: str
    inputs: tuple[SM3IODecl, ...]
    outputs: tuple[SM3IODecl, ...]
    samplers: dict[int, SM3SamplerDecl]
    defs_f: dict[int, SM3DefFloat]
    defs_i: dict[int, SM3DefInt]
    defs_b: dict[int, SM3DefBool]
    insns: tuple[SM3Insn, ...]
    subroutines: dict[int, tuple[SM3Insn, ...]]
    # Resource summary
    max_consts: int
    max_temps: int
    temp_mask: int
    const_f_read: frozenset[int]
    const_i_read: frozenset[int]
    const_b_read: frozenset[int]
    uses_rel_const: bool
    uses_addr: bool
    uses_loop_reg: bool
    uses_predicate: bool
    uses_vpos: bool
    uses_vface: bool
    uses_discard: bool
    uses_derivatives: bool
    writes_depth: bool
    writes_psize: bool
    mrt_mask: int
    sampler_used_mask: int
    output_write_masks: dict[tuple[int, int], int] = field(default_factory=dict)
    comments_skipped: int = 0

    def to_bytes(self) -> bytes:
        return struct.pack(f"<{len(self.words)}I", *self.words)


@dataclass(frozen=True)
class LinkedVarying:
    location: int
    semantic: SemanticKey
    vs_reg_type: int
    vs_reg_num: int
    ps_reg_type: int
    ps_reg_num: int
    centroid: bool


@dataclass(frozen=True)
class SM3LinkInfo:
    vs: SM3ShaderProgram
    ps: SM3ShaderProgram
    varyings: tuple[LinkedVarying, ...]
    vs_pos_reg: tuple[int, int]   # (reg_type, reg_num)
    vs_psize_reg: tuple[int, int] | None
    vs_inputs: tuple[tuple[SM3IODecl, int], ...]  # (decl, canonical_attr_slot)
    vertex_stride_bytes: int


# ---- Helpers ----

def _reg_type(tok: int) -> int:
    return ((tok & REGTYPE_MASK1) >> REGTYPE_SHIFT1) | (
        (tok & REGTYPE_MASK2) >> REGTYPE_SHIFT2
    )


def _reg_num(tok: int) -> int:
    return tok & REGNUM_MASK


def _decode_swizzle(tok: int) -> tuple[int, int, int, int]:
    swz = (tok & SWIZZLE_MASK) >> SWIZZLE_SHIFT
    return (
        (swz >> 0) & 3,
        (swz >> 2) & 3,
        (swz >> 4) & 3,
        (swz >> 6) & 3,
    )


def _u32_to_f32(bits: int) -> float:
    return struct.unpack("<f", struct.pack("<I", bits & 0xFFFFFFFF))[0]


def _f32_to_u32(val: float) -> int:
    return struct.unpack("<I", struct.pack("<f", val))[0]


def _u32_to_i32(bits: int) -> int:
    return struct.unpack("<i", struct.pack("<I", bits & 0xFFFFFFFF))[0]


def _f32_bits_is_finite(bits: int) -> bool:
    return (bits & 0x7FFFFFFF) < 0x7F800000


def _decode_rel_addr(
    tok: int, idx: int, *, allow_a0: bool, allow_al: bool, in_loop: bool
) -> RelAddr:
    if (tok & PARAM_BIT) == 0:
        raise D3D9SM3Error("ERR_SYNTAX", "relative address token missing bit 31", idx)
    if (tok & ADDRMODE_RELATIVE) != 0 or (tok & PARAM_RSVD_MASK) != 0:
        raise D3D9SM3Error("ERR_SYNTAX", "invalid flags on relative address token", idx)
    rt = _reg_type(tok)
    rn = _reg_num(tok)
    swz = _decode_swizzle(tok)
    if (tok & SRCMOD_MASK) != 0:
        raise D3D9SM3Error("ERR_MODIFIER", "source modifier illegal on relative address token", idx)
    if rt == RT_ADDR:
        if not allow_a0 or rn != 0:
            raise D3D9SM3Error("ERR_REGISTER", f"invalid address register a{rn}", idx)
    elif rt == RT_LOOP:
        if not allow_al or rn != 0:
            raise D3D9SM3Error("ERR_REGISTER", "aL relative indexing not allowed here", idx)
        if not in_loop:
            raise D3D9SM3Error("ERR_FLOW", "aL referenced outside enclosing loop/endloop", idx)
    else:
        raise D3D9SM3Error("ERR_REGISTER", f"relative token must use a0 or aL (got rt={rt})", idx)
    return RelAddr(reg_type=rt, reg_num=rn, component=swz[0], raw_token=tok)


def _parse_dst_token(
    words: Sequence[int],
    idx: int,
    end_idx: int,
    allowed_mod: int,
    *,
    allow_rel: bool = False,
    allow_a0: bool = False,
    allow_al: bool = False,
    in_loop: bool = False,
) -> tuple[DstOperand, int]:
    if idx >= end_idx:
        raise D3D9SM3Error("ERR_TRUNCATED", "missing destination token", idx)
    tok = words[idx]
    if (tok & PARAM_BIT) == 0:
        raise D3D9SM3Error("ERR_SYNTAX", "destination token missing bit 31", idx)
    if (tok & PARAM_RSVD_MASK) != 0:
        raise D3D9SM3Error("ERR_SYNTAX", "reserved bits set on destination token", idx)
    if (tok & DSTSHIFT_MASK) != 0:
        raise D3D9SM3Error("ERR_MODIFIER", "legacy ps_1_x dstshift unsupported", idx)
    dstmod = tok & DSTMOD_MASK
    if (dstmod & ~allowed_mod) != 0:
        raise D3D9SM3Error("ERR_MODIFIER", f"disallowed dst modifier 0x{dstmod:08X}", idx)
    wmask = (tok & WRITEMASK_ALL) >> WRITEMASK_SHIFT
    if wmask == 0:
        raise D3D9SM3Error("ERR_MODIFIER", "empty destination write mask", idx)

    next_idx = idx + 1
    rel: RelAddr | None = None
    if tok & ADDRMODE_RELATIVE:
        if not allow_rel:
            raise D3D9SM3Error("ERR_MODIFIER", "relative addressing disallowed on this dst", idx)
        if next_idx >= end_idx:
            raise D3D9SM3Error("ERR_TRUNCATED", "missing relative address token after dst", next_idx)
        rel = _decode_rel_addr(
            words[next_idx], next_idx, allow_a0=allow_a0, allow_al=allow_al, in_loop=in_loop
        )
        next_idx += 1

    return (
        DstOperand(
            reg_type=_reg_type(tok),
            reg_num=_reg_num(tok),
            write_mask=wmask,
            saturate=bool(dstmod & DSTMOD_SAT),
            partial_precision=bool(dstmod & DSTMOD_PP),
            centroid=bool(dstmod & DSTMOD_CENTROID),
            rel_addr=rel,
            raw_token=tok,
        ),
        next_idx,
    )


def _parse_src_token(
    words: Sequence[int],
    idx: int,
    end_idx: int,
    *,
    allow_rel: bool = False,
    allow_a0: bool = False,
    allow_al: bool = False,
    in_loop: bool = False,
    allow_not: bool = False,
) -> tuple[SrcOperand, int]:
    if idx >= end_idx:
        raise D3D9SM3Error("ERR_TRUNCATED", "missing source token", idx)
    tok = words[idx]
    if (tok & PARAM_BIT) == 0:
        raise D3D9SM3Error("ERR_SYNTAX", "source token missing bit 31", idx)
    if (tok & PARAM_RSVD_MASK) != 0:
        raise D3D9SM3Error("ERR_SYNTAX", "reserved bits set on source token", idx)
    srcmod = (tok & SRCMOD_MASK) >> SRCMOD_SHIFT
    if srcmod not in SRCMOD_NAMES:
        raise D3D9SM3Error("ERR_MODIFIER", f"unsupported source modifier 0x{srcmod:X}", idx)
    if srcmod == SRCMOD_NOT and not allow_not:
        raise D3D9SM3Error("ERR_MODIFIER", "NOT source modifier only valid on predicate/bool", idx)
    if srcmod in (SRCMOD_DZ, SRCMOD_DW):
        raise D3D9SM3Error("ERR_MODIFIER", f"legacy ps_1_x source modifier {SRCMOD_NAMES[srcmod]} unsupported", idx)

    next_idx = idx + 1
    rel: RelAddr | None = None
    if tok & ADDRMODE_RELATIVE:
        if not allow_rel:
            raise D3D9SM3Error("ERR_MODIFIER", "relative addressing disallowed on this src", idx)
        if next_idx >= end_idx:
            raise D3D9SM3Error("ERR_TRUNCATED", "missing relative address token after src", next_idx)
        rel = _decode_rel_addr(
            words[next_idx], next_idx, allow_a0=allow_a0, allow_al=allow_al, in_loop=in_loop
        )
        next_idx += 1

    return (
        SrcOperand(
            reg_type=_reg_type(tok),
            reg_num=_reg_num(tok),
            swizzle=_decode_swizzle(tok),
            src_mod=srcmod,
            rel_addr=rel,
            raw_token=tok,
        ),
        next_idx,
    )


def _parse_predicate_token(words: Sequence[int], idx: int, end_idx: int) -> tuple[PredicateOperand, int]:
    if idx >= end_idx:
        raise D3D9SM3Error("ERR_TRUNCATED", "missing predicate token", idx)
    tok = words[idx]
    if (tok & PARAM_BIT) == 0:
        raise D3D9SM3Error("ERR_SYNTAX", "predicate token missing bit 31", idx)
    if (tok & ADDRMODE_RELATIVE) != 0 or (tok & PARAM_RSVD_MASK) != 0:
        raise D3D9SM3Error("ERR_SYNTAX", "invalid flags on predicate token", idx)
    rt = _reg_type(tok)
    rn = _reg_num(tok)
    if rt != RT_PREDICATE or rn != 0:
        raise D3D9SM3Error("ERR_REGISTER", f"predicate operand must be p0 (got rt={rt}, rn={rn})", idx)
    srcmod = (tok & SRCMOD_MASK) >> SRCMOD_SHIFT
    if srcmod not in (SRCMOD_NONE, SRCMOD_NOT):
        raise D3D9SM3Error("ERR_MODIFIER", f"invalid modifier 0x{srcmod:X} on predicate p0", idx)
    return PredicateOperand(negated=(srcmod == SRCMOD_NOT), swizzle=_decode_swizzle(tok), raw_token=tok), idx + 1


# ---- Main Decoder & Strict Validator ----

def decode_sm3_tokens(
    tokens: Sequence[int] | bytes | bytearray,
    *,
    expected_stage: str | None = None,
) -> SM3ShaderProgram:
    """Decode and strictly validate a D3D9 SM 2.0 / 2.a / 2.b / 3.0 token stream."""
    if isinstance(tokens, (bytes, bytearray)):
        if len(tokens) == 0 or (len(tokens) & 3) != 0:
            raise D3D9SM3Error("ERR_TRUNCATED", f"bytecode length {len(tokens)} is not a positive multiple of 4")
        words = struct.unpack(f"<{len(tokens) // 4}I", tokens)
    else:
        words = tuple(int(w) & 0xFFFFFFFF for w in tokens)

    word_count = len(words)
    if word_count < 2:
        raise D3D9SM3Error("ERR_TRUNCATED", f"stream too short ({word_count} words)")
    if word_count > SM3_MAX_WORDS:
        raise D3D9SM3Error("ERR_TRUNCATED", f"stream length {word_count} exceeds max {SM3_MAX_WORDS}")

    ver = words[0]
    if ver not in SUPPORTED_VERSIONS:
        raise D3D9SM3Error(
            "ERR_VERSION",
            f"unsupported D3D9 version token 0x{ver:08X} (supported: vs_2_0/2_a/3_0, ps_2_0/2_x/3_0)",
            0,
        )
    stage, major, minor, profile = SUPPORTED_VERSIONS[ver]
    if expected_stage is not None and stage != expected_stage:
        raise D3D9SM3Error("ERR_VERSION", f"expected stage {expected_stage!r}, got {profile}", 0)

    is_ps = stage == "ps"
    is_sm3 = major == 3
    has_predication = is_sm3 or minor >= 1
    has_derivatives = is_ps and (is_sm3 or minor >= 1)
    has_dynamic_flow = is_sm3 or minor >= 1 or not is_ps  # vs_2_0 has static if/rep/loop/call; ps_2_0 has none except static? Wait: allow if/rep in vs_2_0+, dynamic in 2_a/3_0!
    max_temps = 12 if (major == 2 and minor == 0) else 32
    max_consts = MAX_VS_CONSTS if not is_ps else (MAX_PS3_CONSTS if is_sm3 else MAX_PS2_CONSTS)
    max_samplers = MAX_PS_SAMPLERS if is_ps else (MAX_VS_SAMPLERS if is_sm3 else 0)

    inputs: list[SM3IODecl] = []
    outputs: list[SM3IODecl] = []
    input_regs: dict[tuple[int, int], SM3IODecl] = {}
    output_regs: dict[tuple[int, int], SM3IODecl] = {}
    input_semantics: set[SemanticKey] = set()
    output_semantics: set[SemanticKey] = set()
    samplers: dict[int, SM3SamplerDecl] = {}
    defs_f: dict[int, SM3DefFloat] = {}
    defs_i: dict[int, SM3DefInt] = {}
    defs_b: dict[int, SM3DefBool] = {}

    main_insns: list[SM3Insn] = []
    subroutines: dict[int, list[SM3Insn]] = {}
    current_sub: int | None = None
    main_ended_ret = False
    sub_ended_ret = False

    # Control-flow stack entries: ("IF" | "IF_ELSE" | "REP" | "LOOP", word_idx)
    cf_stack: list[tuple[str, int]] = []
    loop_depth = 0
    calls_made: dict[int | None, list[tuple[int, int]]] = {None: []}

    temp_mask = 0
    const_f_read: set[int] = set()
    const_i_read: set[int] = set()
    const_b_read: set[int] = set()
    uses_rel_const = False
    uses_addr = False
    uses_loop_reg = False
    uses_predicate = False
    uses_vpos = False
    uses_vface = False
    uses_discard = False
    uses_derivatives = False
    writes_depth = False
    writes_psize = False
    mrt_mask = 0
    sampler_used_mask = 0
    output_write_masks: dict[tuple[int, int], int] = {}
    comments_skipped = 0
    in_body = False
    insn_total = 0

    def cur_insn_list() -> list[SM3Insn]:
        return main_insns if current_sub is None else subroutines[current_sub]

    def record_const_read(rn: int, rel: RelAddr | None, widx: int, rows: int = 1) -> None:
        nonlocal uses_rel_const, uses_addr, uses_loop_reg
        if rn >= max_consts or rows > max_consts - rn:
            raise D3D9SM3Error(
                "ERR_REGISTER",
                f"constant c{rn}{f'+{rows}' if rows > 1 else ''} out of range for {profile} (max c{max_consts - 1})",
                widx,
            )
        if rel is not None:
            uses_rel_const = True
            if rel.reg_type == RT_ADDR:
                uses_addr = True
            elif rel.reg_type == RT_LOOP:
                uses_loop_reg = True
        for r in range(rows):
            const_f_read.add(rn + r)

    def validate_alu_src(src: SrcOperand, widx: int, *, matrix_rows: int = 1) -> SrcOperand:
        nonlocal temp_mask, uses_loop_reg
        rt, rn = src.reg_type, src.reg_num
        if rt == RT_TEMP:
            if src.rel_addr is not None:
                raise D3D9SM3Error("ERR_MODIFIER", "relative addressing on temp rN unsupported", widx)
            if rn >= max_temps or matrix_rows > max_temps - rn:
                raise D3D9SM3Error("ERR_REGISTER", f"temp r{rn} out of range for {profile} (max r{max_temps - 1})", widx)
            for r in range(matrix_rows):
                temp_mask |= 1 << (rn + r)
            return src
        if rt == RT_CONST:
            if src.rel_addr is not None and is_ps:
                raise D3D9SM3Error("ERR_MODIFIER", "relative constant indexing unsupported in pixel shaders", widx)
            record_const_read(rn, src.rel_addr, widx, rows=matrix_rows)
            return src
        if matrix_rows > 1:
            raise D3D9SM3Error("ERR_REGISTER", f"matrix operand must be cN or rN (got rt={rt})", widx)
        if rt == RT_INPUT:
            if (rt, rn) not in input_regs:
                raise D3D9SM3Error("ERR_REGISTER", f"undeclared input v{rn}", widx)
            return src
        if is_ps and not is_sm3 and rt == RT_TEXTURE:
            if (rt, rn) not in input_regs:
                raise D3D9SM3Error("ERR_REGISTER", f"undeclared ps_2_x texcoord t{rn}", widx)
            return src
        if is_ps and is_sm3 and rt == RT_MISCTYPE:
            if rn == MISC_VPOS and uses_vpos:
                return src
            if rn == MISC_VFACE and uses_vface:
                return src
            raise D3D9SM3Error("ERR_REGISTER", f"undeclared ps_3_0 misc register {rn}", widx)
        if rt == RT_LOOP and rn == 0:
            if loop_depth <= 0:
                raise D3D9SM3Error("ERR_FLOW", "aL read outside loop/endloop", widx)
            uses_loop_reg = True
            return src
        raise D3D9SM3Error("ERR_REGISTER", f"unsupported ALU source regtype={rt} reg={rn} in {profile}", widx)

    def validate_alu_dst(op: int, dst: DstOperand, widx: int) -> DstOperand:
        nonlocal temp_mask, writes_depth, writes_psize, mrt_mask
        rt, rn = dst.reg_type, dst.reg_num
        if rt == RT_TEMP:
            if rn >= max_temps:
                raise D3D9SM3Error("ERR_REGISTER", f"temp dst r{rn} out of range (max r{max_temps - 1})", widx)
            temp_mask |= 1 << rn
            return dst
        if is_ps:
            if rt == RT_COLOROUT:
                if rn >= MAX_MRT_OUTPUTS:
                    raise D3D9SM3Error("ERR_REGISTER", f"color output oC{rn} exceeds MRT max oC{MAX_MRT_OUTPUTS - 1}", widx)
                if not is_sm3 and minor == 0 and op != OP_MOV:
                    raise D3D9SM3Error("ERR_OUTPUT", f"ps_2_0 requires mov to write oC{rn}", widx)
                mrt_mask |= 1 << rn
                output_write_masks[(rt, rn)] = output_write_masks.get((rt, rn), 0) | dst.write_mask
                return dst
            if rt == RT_DEPTHOUT and rn == 0:
                if dst.write_mask != 0x1 and dst.write_mask != 0xF:
                    raise D3D9SM3Error("ERR_OUTPUT", "oDepth write mask must include .x (or .xyzw)", widx)
                writes_depth = True
                output_write_masks[(rt, 0)] = output_write_masks.get((rt, 0), 0) | 0x1
                return dst
            raise D3D9SM3Error("ERR_REGISTER", f"invalid PS dst regtype={rt} reg={rn}", widx)
        else:
            if is_sm3:
                if rt == RT_OUTPUT:
                    if (rt, rn) not in output_regs:
                        raise D3D9SM3Error("ERR_REGISTER", f"undeclared vs_3_0 output o{rn}", widx)
                    decl = output_regs[(rt, rn)]
                    if decl.semantic == SemanticKey(USAGE_PSIZE, 0):
                        writes_psize = True
                    output_write_masks[(rt, rn)] = output_write_masks.get((rt, rn), 0) | dst.write_mask
                    return dst
                raise D3D9SM3Error("ERR_REGISTER", f"vs_3_0 forbids legacy output regtype={rt} reg={rn} (use dcl oN)", widx)
            else:
                if rt == RT_RASTOUT and rn == 0:
                    key = (rt, 0)
                    if key not in output_regs:
                        decl = SM3IODecl("out", rt, 0, SemanticKey(USAGE_POSITION, 0), 0xF, False)
                        output_regs[key] = decl
                        outputs.append(decl)
                    output_write_masks[key] = output_write_masks.get(key, 0) | dst.write_mask
                    return dst
                if rt == RT_RASTOUT and rn == 1:
                    key = (rt, 1)
                    if key not in output_regs:
                        decl = SM3IODecl("out", rt, 1, SemanticKey(USAGE_FOG, 0), 0x1, False)
                        output_regs[key] = decl
                        outputs.append(decl)
                    output_write_masks[key] = output_write_masks.get(key, 0) | dst.write_mask
                    return dst
                if rt == RT_RASTOUT and rn == 2:
                    key = (rt, 2)
                    if key not in output_regs:
                        decl = SM3IODecl("out", rt, 2, SemanticKey(USAGE_PSIZE, 0), 0x1, False)
                        output_regs[key] = decl
                        outputs.append(decl)
                    writes_psize = True
                    output_write_masks[key] = output_write_masks.get(key, 0) | dst.write_mask
                    return dst
                if rt == RT_ATTROUT and rn in (0, 1):
                    key = (rt, rn)
                    if key not in output_regs:
                        decl = SM3IODecl("out", rt, rn, SemanticKey(USAGE_COLOR, rn), 0xF, False)
                        output_regs[key] = decl
                        outputs.append(decl)
                    output_write_masks[key] = output_write_masks.get(key, 0) | dst.write_mask
                    return dst
                if rt == RT_TEXCRDOUT and rn < 8:
                    key = (rt, rn)
                    if key not in output_regs:
                        decl = SM3IODecl("out", rt, rn, SemanticKey(USAGE_TEXCOORD, rn), 0xF, False)
                        output_regs[key] = decl
                        outputs.append(decl)
                    output_write_masks[key] = output_write_masks.get(key, 0) | dst.write_mask
                    return dst
                raise D3D9SM3Error("ERR_REGISTER", f"unsupported VS SM2 dst regtype={rt} reg={rn}", widx)

    def validate_sampler_src(src: SrcOperand, widx: int) -> SrcOperand:
        nonlocal sampler_used_mask
        if src.reg_type != RT_SAMPLER:
            raise D3D9SM3Error("ERR_SAMPLER", f"expected sampler sN (got rt={src.reg_type})", widx)
        if src.src_mod != SRCMOD_NONE or src.rel_addr is not None:
            raise D3D9SM3Error("ERR_MODIFIER", "modifiers/relative addressing illegal on sampler operand", widx)
        if src.reg_num >= max_samplers:
            raise D3D9SM3Error(
                "ERR_SAMPLER", f"sampler s{src.reg_num} out of range for {profile} (max s{max_samplers - 1})", widx
            )
        if src.reg_num not in samplers:
            raise D3D9SM3Error("ERR_SAMPLER", f"sampling undeclared sampler s{src.reg_num}", widx)
        sampler_used_mask |= 1 << src.reg_num
        return src

    def validate_bool_src(src: SrcOperand, widx: int) -> SrcOperand:
        if src.reg_type != RT_CONSTBOOL or src.reg_num >= MAX_BOOL_CONSTS:
            raise D3D9SM3Error("ERR_REGISTER", f"expected boolean constant b0..b15 (got rt={src.reg_type} rn={src.reg_num})", widx)
        if src.rel_addr is not None:
            raise D3D9SM3Error("ERR_MODIFIER", "relative addressing illegal on bN", widx)
        const_b_read.add(src.reg_num)
        return src

    def validate_int_src(src: SrcOperand, widx: int) -> SrcOperand:
        if src.reg_type != RT_CONSTINT or src.reg_num >= MAX_INT_CONSTS:
            raise D3D9SM3Error("ERR_REGISTER", f"expected integer constant i0..i15 (got rt={src.reg_type} rn={src.reg_num})", widx)
        if src.src_mod != SRCMOD_NONE or src.rel_addr is not None:
            raise D3D9SM3Error("ERR_MODIFIER", "modifiers/relative addressing illegal on iN", widx)
        const_i_read.add(src.reg_num)
        return src

    def validate_label_src(src: SrcOperand, widx: int) -> SrcOperand:
        if src.reg_type != RT_LABEL or src.reg_num >= MAX_LABELS:
            raise D3D9SM3Error("ERR_FLOW", f"expected label lN (got rt={src.reg_type} rn={src.reg_num})", widx)
        if src.src_mod != SRCMOD_NONE or src.rel_addr is not None:
            raise D3D9SM3Error("ERR_MODIFIER", "modifiers illegal on label operand", widx)
        return src

    idx = 1
    while idx < word_count:
        op_idx = idx
        tok = words[idx]
        idx += 1

        if tok == D3D_END_TOKEN:
            if idx != word_count:
                raise D3D9SM3Error("ERR_SYNTAX", f"{word_count - idx} trailing token(s) after D3DSIO_END", idx)
            if cf_stack:
                kind, start_w = cf_stack[-1]
                raise D3D9SM3Error("ERR_FLOW", f"unclosed control-flow block {kind} opened at word {start_w}", op_idx)
            if current_sub is not None and not sub_ended_ret:
                raise D3D9SM3Error("ERR_FLOW", f"subroutine l{current_sub} missing terminating ret", op_idx)

            # Verify call graph: all targets defined & strictly acyclic (DAG) within depth bound.
            for caller, targets in calls_made.items():
                for lbl, cw in targets:
                    if lbl not in subroutines:
                        raise D3D9SM3Error("ERR_FLOW", f"call to undefined label l{lbl}", cw)

            # DFS cycle & depth check
            visiting: set[int | None] = set()
            max_depth_memo: dict[int | None, int] = {}

            def check_dag(node: int | None) -> int:
                if node in max_depth_memo:
                    return max_depth_memo[node]
                if node in visiting:
                    raise D3D9SM3Error("ERR_FLOW", f"recursive subroutine call cycle involving l{node}")
                visiting.add(node)
                best = 0
                for target, cw in calls_made.get(node, ()):
                    d = 1 + check_dag(target)
                    if d > SM3_MAX_CALL_DEPTH:
                        raise D3D9SM3Error("ERR_FLOW", f"subroutine call depth exceeds {SM3_MAX_CALL_DEPTH}", cw)
                    if d > best:
                        best = d
                visiting.remove(node)
                max_depth_memo[node] = best
                return best

            check_dag(None)

            # Mandatory outputs check
            if not is_ps:
                pos_key: tuple[int, int] | None = None
                for k, decl in output_regs.items():
                    if decl.semantic == SemanticKey(USAGE_POSITION, 0):
                        pos_key = k
                        break
                if pos_key is None or output_write_masks.get(pos_key, 0) != 0xF:
                    raise D3D9SM3Error("ERR_OUTPUT", f"{profile} must declare and write POSITION0.xyzw", op_idx)
            else:
                if mrt_mask == 0 and not writes_depth:
                    raise D3D9SM3Error("ERR_OUTPUT", f"{profile} must write at least oC0 or oDepth", op_idx)
                if (mrt_mask & 1) and output_write_masks.get((RT_COLOROUT, 0), 0) != 0xF:
                    raise D3D9SM3Error("ERR_OUTPUT", f"{profile} writes oC0 partially (must write .xyzw)", op_idx)

            raw_bytes = struct.pack(f"<{len(words)}I", *words)
            return SM3ShaderProgram(
                stage=stage,
                major=major,
                minor=minor,
                profile=profile,
                version_token=ver,
                words=words,
                sha256_hex=sha256(raw_bytes).hexdigest(),
                inputs=tuple(inputs),
                outputs=tuple(outputs),
                samplers=samplers,
                defs_f=defs_f,
                defs_i=defs_i,
                defs_b=defs_b,
                insns=tuple(main_insns),
                subroutines={k: tuple(v) for k, v in subroutines.items()},
                max_consts=max_consts,
                max_temps=max_temps,
                temp_mask=temp_mask,
                const_f_read=frozenset(const_f_read),
                const_i_read=frozenset(const_i_read),
                const_b_read=frozenset(const_b_read),
                uses_rel_const=uses_rel_const,
                uses_addr=uses_addr,
                uses_loop_reg=uses_loop_reg,
                uses_predicate=uses_predicate,
                uses_vpos=uses_vpos,
                uses_vface=uses_vface,
                uses_discard=uses_discard,
                uses_derivatives=uses_derivatives,
                writes_depth=writes_depth,
                writes_psize=writes_psize,
                mrt_mask=mrt_mask,
                sampler_used_mask=sampler_used_mask,
                output_write_masks=output_write_masks,
                comments_skipped=comments_skipped,
            )

        op = tok & OP_MASK
        if op == OP_COMMENT:
            if tok & PARAM_BIT:
                raise D3D9SM3Error("ERR_SYNTAX", "bit 31 set on D3DSIO_COMMENT", op_idx)
            cwords = (tok & COMMENT_MASK) >> COMMENT_SHIFT
            if cwords > word_count - idx:
                raise D3D9SM3Error("ERR_TRUNCATED", "comment length overflows stream", op_idx)
            idx += cwords
            comments_skipped += 1
            continue

        if tok & INST_DISALLOWED_FLAGS:
            raise D3D9SM3Error(
                "ERR_MODIFIER",
                f"disallowed instruction flags (co-issue/reserved) 0x{tok:08X}",
                op_idx,
            )

        predicated = bool(tok & INST_PREDICATED)
        if predicated:
            if not has_predication:
                raise D3D9SM3Error("ERR_MODIFIER", f"predication unsupported in {profile}", op_idx)
            if op in NON_PREDICATABLE_OPS:
                raise D3D9SM3Error("ERR_MODIFIER", f"opcode {OP_NAMES.get(op, hex(op))} cannot be predicated", op_idx)
            uses_predicate = True

        inst_len = (tok & INSTLEN_MASK) >> INSTLEN_SHIFT
        ctrl = (tok & CTRL_MASK) >> CTRL_SHIFT
        if inst_len > word_count - idx:
            raise D3D9SM3Error("ERR_TRUNCATED", f"instruction length {inst_len} overflows stream", op_idx)
        end_idx = idx + inst_len

        if op == OP_NOP:
            if inst_len != 0 or ctrl != 0:
                raise D3D9SM3Error("ERR_SYNTAX", "malformed nop token", op_idx)
            continue

        # Control bits check
        if op == OP_TEX:
            if ctrl not in (TEXLD_NORMAL, TEXLD_PROJECT, TEXLD_BIAS):
                raise D3D9SM3Error("ERR_MODIFIER", f"invalid texld control bits 0x{ctrl:02X}", op_idx)
        elif op in (OP_IFC, OP_BREAKC, OP_SETP):
            if ctrl not in CMP_NAMES:
                raise D3D9SM3Error("ERR_MODIFIER", f"invalid comparison code {ctrl} on {OP_NAMES[op]}", op_idx)
        elif ctrl != 0:
            raise D3D9SM3Error("ERR_MODIFIER", f"unexpected control bits 0x{ctrl:02X} on opcode 0x{op:04X}", op_idx)

        if insn_total >= SM3_MAX_INSNS:
            raise D3D9SM3Error("ERR_TRUNCATED", f"instruction count exceeds max {SM3_MAX_INSNS}", op_idx)
        insn_total += 1

        # ---- Declarations & Constant Defs (must precede body) ----

        if op == OP_DCL:
            if in_body or inst_len != 2:
                raise D3D9SM3Error("ERR_SYNTAX", "dcl must precede body with len=2", op_idx)
            dcl_tok = words[idx]
            dst, p = _parse_dst_token(words, idx + 1, end_idx, DSTMOD_PP | DSTMOD_CENTROID)
            assert p == end_idx
            if (dcl_tok & PARAM_BIT) == 0:
                raise D3D9SM3Error("ERR_SYNTAX", "dcl token missing bit 31", op_idx + 1)
            idx = end_idx

            if dst.reg_type == RT_SAMPLER:
                if dst.reg_num >= max_samplers:
                    raise D3D9SM3Error(
                        "ERR_SAMPLER", f"sampler decl s{dst.reg_num} out of range for {profile}", op_idx + 2
                    )
                if dst.reg_num in samplers:
                    raise D3D9SM3Error("ERR_SYNTAX", f"duplicate sampler decl s{dst.reg_num}", op_idx)
                tex_type = (dcl_tok & DCL_TEXTYPE_MASK) >> DCL_TEXTYPE_SHIFT
                if tex_type not in TEXTYPE_NAMES:
                    raise D3D9SM3Error("ERR_SAMPLER", f"unsupported sampler texture type {tex_type}", op_idx + 1)
                if (dcl_tok & ~(PARAM_BIT | DCL_TEXTYPE_MASK)) != 0:
                    raise D3D9SM3Error("ERR_SYNTAX", f"unexpected bits in sampler dcl 0x{dcl_tok:08X}", op_idx + 1)
                samplers[dst.reg_num] = SM3SamplerDecl(reg_num=dst.reg_num, tex_type=tex_type)
                continue

            if not is_ps:
                if (dcl_tok & ~(PARAM_BIT | DCL_USAGE_MASK | DCL_USAGEIDX_MASK)) != 0:
                    raise D3D9SM3Error("ERR_SYNTAX", f"reserved bits set in VS dcl 0x{dcl_tok:08X}", op_idx + 1)
                usage = dcl_tok & DCL_USAGE_MASK
                usage_idx = (dcl_tok & DCL_USAGEIDX_MASK) >> DCL_USAGEIDX_SHIFT
                if usage not in USAGE_NAMES:
                    raise D3D9SM3Error("ERR_UNSUPPORTED_OP", f"unknown DCL usage {usage}", op_idx + 1)
                sem = SemanticKey(usage, usage_idx)
                if dst.reg_type == RT_INPUT:
                    if dst.reg_num >= MAX_VS_INPUTS:
                        raise D3D9SM3Error("ERR_REGISTER", f"VS input v{dst.reg_num} out of range", op_idx + 2)
                    if (RT_INPUT, dst.reg_num) in input_regs:
                        raise D3D9SM3Error("ERR_SYNTAX", f"duplicate VS input dcl v{dst.reg_num}", op_idx)
                    if sem in input_semantics:
                        raise D3D9SM3Error("ERR_SYNTAX", f"duplicate VS input semantic {sem.name}", op_idx)
                    decl = SM3IODecl("in", RT_INPUT, dst.reg_num, sem, dst.write_mask, False)
                    input_regs[(RT_INPUT, dst.reg_num)] = decl
                    input_semantics.add(sem)
                    inputs.append(decl)
                elif dst.reg_type == RT_OUTPUT and is_sm3:
                    if dst.reg_num >= MAX_VS3_OUTPUTS:
                        raise D3D9SM3Error("ERR_REGISTER", f"VS 3.0 output o{dst.reg_num} out of range", op_idx + 2)
                    if (RT_OUTPUT, dst.reg_num) in output_regs:
                        raise D3D9SM3Error("ERR_SYNTAX", f"duplicate VS 3.0 output dcl o{dst.reg_num}", op_idx)
                    if sem in output_semantics:
                        raise D3D9SM3Error("ERR_SYNTAX", f"duplicate VS 3.0 output semantic {sem.name}", op_idx)
                    decl = SM3IODecl("out", RT_OUTPUT, dst.reg_num, sem, dst.write_mask, False)
                    output_regs[(RT_OUTPUT, dst.reg_num)] = decl
                    output_semantics.add(sem)
                    outputs.append(decl)
                else:
                    raise D3D9SM3Error("ERR_REGISTER", f"invalid VS dcl target rt={dst.reg_type} rn={dst.reg_num}", op_idx + 2)
            else:
                if is_sm3:
                    if dst.reg_type == RT_MISCTYPE:
                        if dcl_tok != PARAM_BIT:
                            raise D3D9SM3Error("ERR_SYNTAX", f"unexpected semantic bits on vPos/vFace dcl 0x{dcl_tok:08X}", op_idx + 1)
                        if dst.reg_num == MISC_VPOS:
                            if uses_vpos:
                                raise D3D9SM3Error("ERR_SYNTAX", "duplicate dcl vPos", op_idx)
                            uses_vpos = True
                        elif dst.reg_num == MISC_VFACE:
                            if uses_vface:
                                raise D3D9SM3Error("ERR_SYNTAX", "duplicate dcl vFace", op_idx)
                            uses_vface = True
                        else:
                            raise D3D9SM3Error("ERR_REGISTER", f"unsupported PS 3.0 misc register {dst.reg_num}", op_idx + 2)
                        continue
                    if dst.reg_type != RT_INPUT or dst.reg_num >= MAX_PS3_INPUTS:
                        raise D3D9SM3Error(
                            "ERR_REGISTER", f"ps_3_0 input dcl must target v0..v{MAX_PS3_INPUTS - 1} or vPos/vFace", op_idx + 2
                        )
                    if (dcl_tok & ~(PARAM_BIT | DCL_USAGE_MASK | DCL_USAGEIDX_MASK)) != 0:
                        raise D3D9SM3Error("ERR_SYNTAX", f"reserved bits set in PS 3.0 dcl 0x{dcl_tok:08X}", op_idx + 1)
                    usage = dcl_tok & DCL_USAGE_MASK
                    usage_idx = (dcl_tok & DCL_USAGEIDX_MASK) >> DCL_USAGEIDX_SHIFT
                    if usage not in USAGE_NAMES:
                        raise D3D9SM3Error("ERR_UNSUPPORTED_OP", f"unknown PS 3.0 DCL usage {usage}", op_idx + 1)
                    sem = SemanticKey(usage, usage_idx)
                    if sem == SemanticKey(USAGE_POSITION, 0):
                        raise D3D9SM3Error("ERR_LINKAGE", "POSITION0 is clip output, not a PS varying (use vPos)", op_idx + 1)
                    if (RT_INPUT, dst.reg_num) in input_regs:
                        raise D3D9SM3Error("ERR_SYNTAX", f"duplicate PS 3.0 input dcl v{dst.reg_num}", op_idx)
                    if sem in input_semantics:
                        raise D3D9SM3Error("ERR_SYNTAX", f"duplicate PS 3.0 input semantic {sem.name}", op_idx)
                    decl = SM3IODecl("in", RT_INPUT, dst.reg_num, sem, dst.write_mask, dst.centroid)
                    input_regs[(RT_INPUT, dst.reg_num)] = decl
                    input_semantics.add(sem)
                    inputs.append(decl)
                else:
                    if dcl_tok != PARAM_BIT:
                        raise D3D9SM3Error("ERR_SYNTAX", f"unexpected non-sampler PS 2.x dcl 0x{dcl_tok:08X}", op_idx + 1)
                    if dst.reg_type == RT_INPUT and dst.reg_num in (0, 1):
                        sem = SemanticKey(USAGE_COLOR, dst.reg_num)
                    elif dst.reg_type == RT_TEXTURE and dst.reg_num < 8:
                        sem = SemanticKey(USAGE_TEXCOORD, dst.reg_num)
                    else:
                        raise D3D9SM3Error("ERR_REGISTER", f"unsupported PS 2.x input dcl rt={dst.reg_type} rn={dst.reg_num}", op_idx + 2)
                    if (dst.reg_type, dst.reg_num) in input_regs:
                        raise D3D9SM3Error("ERR_SYNTAX", f"duplicate PS 2.x dcl rt={dst.reg_type} rn={dst.reg_num}", op_idx)
                    decl = SM3IODecl("in", dst.reg_type, dst.reg_num, sem, dst.write_mask, dst.centroid)
                    input_regs[(dst.reg_type, dst.reg_num)] = decl
                    input_semantics.add(sem)
                    inputs.append(decl)
            continue

        if op == OP_DEF:
            if in_body or inst_len != 5:
                raise D3D9SM3Error("ERR_SYNTAX", "def must precede body with len=5", op_idx)
            dst, p = _parse_dst_token(words, idx, end_idx, 0)
            if dst.write_mask != 0xF or dst.reg_type != RT_CONST or dst.reg_num >= max_consts:
                raise D3D9SM3Error("ERR_REGISTER", f"invalid def target c{dst.reg_num} for {profile}", op_idx + 1)
            if dst.reg_num in defs_f:
                raise D3D9SM3Error("ERR_REGISTER", f"duplicate def c{dst.reg_num}", op_idx)
            raw_bits = (words[p], words[p + 1], words[p + 2], words[p + 3])
            for c, bits in enumerate(raw_bits):
                if not _f32_bits_is_finite(bits):
                    raise D3D9SM3Error("ERR_NONFINITE", f"non-finite float 0x{bits:08X} in def c{dst.reg_num}.{CHAN_CHARS[c]}", p + c)
            defs_f[dst.reg_num] = SM3DefFloat(dst.reg_num, raw_bits, tuple(_u32_to_f32(b) for b in raw_bits))  # type: ignore[arg-type]
            idx = end_idx
            continue

        if op == OP_DEFI:
            if in_body or inst_len != 5:
                raise D3D9SM3Error("ERR_SYNTAX", "defi must precede body with len=5", op_idx)
            dst, p = _parse_dst_token(words, idx, end_idx, 0)
            if dst.write_mask != 0xF or dst.reg_type != RT_CONSTINT or dst.reg_num >= MAX_INT_CONSTS:
                raise D3D9SM3Error("ERR_REGISTER", f"invalid defi target i{dst.reg_num}", op_idx + 1)
            if dst.reg_num in defs_i:
                raise D3D9SM3Error("ERR_REGISTER", f"duplicate defi i{dst.reg_num}", op_idx)
            vals = (_u32_to_i32(words[p]), _u32_to_i32(words[p + 1]), _u32_to_i32(words[p + 2]), _u32_to_i32(words[p + 3]))
            defs_i[dst.reg_num] = SM3DefInt(dst.reg_num, vals)
            idx = end_idx
            continue

        if op == OP_DEFB:
            if in_body or inst_len != 2:
                raise D3D9SM3Error("ERR_SYNTAX", "defb must precede body with len=2", op_idx)
            dst, p = _parse_dst_token(words, idx, end_idx, 0)
            if dst.reg_type != RT_CONSTBOOL or dst.reg_num >= MAX_BOOL_CONSTS:
                raise D3D9SM3Error("ERR_REGISTER", f"invalid defb target b{dst.reg_num}", op_idx + 1)
            if dst.reg_num in defs_b:
                raise D3D9SM3Error("ERR_REGISTER", f"duplicate defb b{dst.reg_num}", op_idx)
            defs_b[dst.reg_num] = SM3DefBool(dst.reg_num, words[p] != 0)
            idx = end_idx
            continue

        in_body = True

        # ---- Subroutine Labels & Return ----

        if op == OP_LABEL:
            if cf_stack:
                raise D3D9SM3Error("ERR_FLOW", "label cannot appear inside an open control-flow block", op_idx)
            if current_sub is not None and not sub_ended_ret:
                raise D3D9SM3Error("ERR_FLOW", f"subroutine l{current_sub} missing ret before next label", op_idx)
            s0, p = _parse_src_token(words, idx, end_idx)
            if p != end_idx:
                raise D3D9SM3Error("ERR_SYNTAX", "unexpected extra tokens on label", op_idx)
            s0 = validate_label_src(s0, idx)
            if s0.reg_num in subroutines:
                raise D3D9SM3Error("ERR_FLOW", f"duplicate label l{s0.reg_num}", op_idx)
            current_sub = s0.reg_num
            subroutines[current_sub] = []
            calls_made[current_sub] = []
            sub_ended_ret = False
            idx = end_idx
            continue

        if op == OP_RET:
            if inst_len != 0:
                raise D3D9SM3Error("ERR_SYNTAX", "ret takes 0 operands", op_idx)
            if cf_stack:
                raise D3D9SM3Error("ERR_FLOW", "ret inside open control-flow block unsupported", op_idx)
            if current_sub is None:
                main_ended_ret = True
            else:
                sub_ended_ret = True
            idx = end_idx
            continue

        if current_sub is None and main_ended_ret:
            raise D3D9SM3Error("ERR_FLOW", "executable instruction after main ret (expected label or end)", op_idx)
        if current_sub is not None and sub_ended_ret:
            raise D3D9SM3Error("ERR_FLOW", f"executable instruction after ret in subroutine l{current_sub}", op_idx)

        # ---- Control Flow Instructions ----

        if op == OP_IF:
            if not has_dynamic_flow and is_ps:
                raise D3D9SM3Error("ERR_UNSUPPORTED_OP", f"if unsupported in {profile}", op_idx)
            s0, p = _parse_src_token(words, idx, end_idx, allow_not=True)
            if p != end_idx:
                raise D3D9SM3Error("ERR_SYNTAX", "if takes 1 operand (bN)", op_idx)
            s0 = validate_bool_src(s0, idx)
            if len(cf_stack) >= SM3_MAX_CF_DEPTH:
                raise D3D9SM3Error("ERR_FLOW", f"control-flow nesting exceeds {SM3_MAX_CF_DEPTH}", op_idx)
            cf_stack.append(("IF", op_idx))
            cur_insn_list().append(SM3Insn(op, "if", 0, None, (s0,), None, op_idx))
            idx = end_idx
            continue

        if op == OP_IFC:
            if not has_predication:
                raise D3D9SM3Error("ERR_UNSUPPORTED_OP", f"ifc unsupported in {profile}", op_idx)
            s0, p = _parse_src_token(words, idx, end_idx, allow_rel=not is_ps, allow_a0=not is_ps, allow_al=not is_ps, in_loop=loop_depth > 0)
            s1, p = _parse_src_token(words, p, end_idx, allow_rel=not is_ps, allow_a0=not is_ps, allow_al=not is_ps, in_loop=loop_depth > 0)
            if p != end_idx:
                raise D3D9SM3Error("ERR_SYNTAX", "ifc takes 2 source operands", op_idx)
            s0 = validate_alu_src(s0, idx)
            s1 = validate_alu_src(s1, idx + 1)
            if len(cf_stack) >= SM3_MAX_CF_DEPTH:
                raise D3D9SM3Error("ERR_FLOW", f"control-flow nesting exceeds {SM3_MAX_CF_DEPTH}", op_idx)
            cf_stack.append(("IF", op_idx))
            cur_insn_list().append(SM3Insn(op, f"if_{CMP_NAMES[ctrl]}", ctrl, None, (s0, s1), None, op_idx))
            idx = end_idx
            continue

        if op == OP_ELSE:
            if inst_len != 0:
                raise D3D9SM3Error("ERR_SYNTAX", "else takes 0 operands", op_idx)
            if not cf_stack or cf_stack[-1][0] != "IF":
                raise D3D9SM3Error("ERR_FLOW", "else without matching open if/ifc (or duplicate else)", op_idx)
            _, start_w = cf_stack.pop()
            cf_stack.append(("IF_ELSE", start_w))
            cur_insn_list().append(SM3Insn(op, "else", 0, None, (), None, op_idx))
            idx = end_idx
            continue

        if op == OP_ENDIF:
            if inst_len != 0:
                raise D3D9SM3Error("ERR_SYNTAX", "endif takes 0 operands", op_idx)
            if not cf_stack or cf_stack[-1][0] not in ("IF", "IF_ELSE"):
                raise D3D9SM3Error("ERR_FLOW", "endif without matching if/ifc", op_idx)
            cf_stack.pop()
            cur_insn_list().append(SM3Insn(op, "endif", 0, None, (), None, op_idx))
            idx = end_idx
            continue

        if op == OP_REP:
            if not has_dynamic_flow and is_ps:
                raise D3D9SM3Error("ERR_UNSUPPORTED_OP", f"rep unsupported in {profile}", op_idx)
            s0, p = _parse_src_token(words, idx, end_idx)
            if p != end_idx:
                raise D3D9SM3Error("ERR_SYNTAX", "rep takes 1 operand (iN)", op_idx)
            s0 = validate_int_src(s0, idx)
            if len(cf_stack) >= SM3_MAX_CF_DEPTH:
                raise D3D9SM3Error("ERR_FLOW", f"control-flow nesting exceeds {SM3_MAX_CF_DEPTH}", op_idx)
            cf_stack.append(("REP", op_idx))
            cur_insn_list().append(SM3Insn(op, "rep", 0, None, (s0,), None, op_idx))
            idx = end_idx
            continue

        if op == OP_ENDREP:
            if inst_len != 0:
                raise D3D9SM3Error("ERR_SYNTAX", "endrep takes 0 operands", op_idx)
            if not cf_stack or cf_stack[-1][0] != "REP":
                raise D3D9SM3Error("ERR_FLOW", "endrep without matching rep", op_idx)
            cf_stack.pop()
            cur_insn_list().append(SM3Insn(op, "endrep", 0, None, (), None, op_idx))
            idx = end_idx
            continue

        if op == OP_LOOP:
            if not has_dynamic_flow and is_ps:
                raise D3D9SM3Error("ERR_UNSUPPORTED_OP", f"loop unsupported in {profile}", op_idx)
            s0, p = _parse_src_token(words, idx, end_idx)
            s1, p = _parse_src_token(words, p, end_idx)
            if p != end_idx:
                raise D3D9SM3Error("ERR_SYNTAX", "loop takes 2 operands (aL, iN)", op_idx)
            if s0.reg_type != RT_LOOP or s0.reg_num != 0 or s0.src_mod != SRCMOD_NONE:
                raise D3D9SM3Error("ERR_REGISTER", "loop first operand must be aL", idx)
            s1 = validate_int_src(s1, idx + 1)
            if len(cf_stack) >= SM3_MAX_CF_DEPTH:
                raise D3D9SM3Error("ERR_FLOW", f"control-flow nesting exceeds {SM3_MAX_CF_DEPTH}", op_idx)
            cf_stack.append(("LOOP", op_idx))
            loop_depth += 1
            uses_loop_reg = True
            cur_insn_list().append(SM3Insn(op, "loop", 0, None, (s0, s1), None, op_idx))
            idx = end_idx
            continue

        if op == OP_ENDLOOP:
            if inst_len != 0:
                raise D3D9SM3Error("ERR_SYNTAX", "endloop takes 0 operands", op_idx)
            if not cf_stack or cf_stack[-1][0] != "LOOP":
                raise D3D9SM3Error("ERR_FLOW", "endloop without matching loop", op_idx)
            cf_stack.pop()
            loop_depth -= 1
            cur_insn_list().append(SM3Insn(op, "endloop", 0, None, (), None, op_idx))
            idx = end_idx
            continue

        if op == OP_BREAK:
            if inst_len != 0:
                raise D3D9SM3Error("ERR_SYNTAX", "break takes 0 operands", op_idx)
            if not any(k in ("REP", "LOOP") for k, _ in cf_stack):
                raise D3D9SM3Error("ERR_FLOW", "break outside enclosing rep/loop", op_idx)
            cur_insn_list().append(SM3Insn(op, "break", 0, None, (), None, op_idx))
            idx = end_idx
            continue

        if op == OP_BREAKC:
            if not has_predication:
                raise D3D9SM3Error("ERR_UNSUPPORTED_OP", f"breakc unsupported in {profile}", op_idx)
            if not any(k in ("REP", "LOOP") for k, _ in cf_stack):
                raise D3D9SM3Error("ERR_FLOW", "breakc outside enclosing rep/loop", op_idx)
            s0, p = _parse_src_token(words, idx, end_idx, allow_rel=not is_ps, allow_a0=not is_ps, allow_al=not is_ps, in_loop=loop_depth > 0)
            s1, p = _parse_src_token(words, p, end_idx, allow_rel=not is_ps, allow_a0=not is_ps, allow_al=not is_ps, in_loop=loop_depth > 0)
            if p != end_idx:
                raise D3D9SM3Error("ERR_SYNTAX", "breakc takes 2 operands", op_idx)
            s0 = validate_alu_src(s0, idx)
            s1 = validate_alu_src(s1, idx + 1)
            cur_insn_list().append(SM3Insn(op, f"break_{CMP_NAMES[ctrl]}", ctrl, None, (s0, s1), None, op_idx))
            idx = end_idx
            continue

        if op == OP_BREAKP:
            if not has_predication:
                raise D3D9SM3Error("ERR_UNSUPPORTED_OP", f"breakp unsupported in {profile}", op_idx)
            if not any(k in ("REP", "LOOP") for k, _ in cf_stack):
                raise D3D9SM3Error("ERR_FLOW", "breakp outside enclosing rep/loop", op_idx)
            pred, p = _parse_predicate_token(words, idx, end_idx)
            if p != end_idx:
                raise D3D9SM3Error("ERR_SYNTAX", "breakp takes 1 predicate operand", op_idx)
            uses_predicate = True
            cur_insn_list().append(SM3Insn(op, "breakp", 0, None, (), pred, op_idx))
            idx = end_idx
            continue

        if op == OP_CALL:
            s0, p = _parse_src_token(words, idx, end_idx)
            if p != end_idx:
                raise D3D9SM3Error("ERR_SYNTAX", "call takes 1 label operand", op_idx)
            s0 = validate_label_src(s0, idx)
            calls_made.setdefault(current_sub, []).append((s0.reg_num, op_idx))
            cur_insn_list().append(SM3Insn(op, "call", 0, None, (s0,), None, op_idx))
            idx = end_idx
            continue

        if op == OP_CALLNZ:
            s0, p = _parse_src_token(words, idx, end_idx)
            s1, p = _parse_src_token(words, p, end_idx, allow_not=True)
            if p != end_idx:
                raise D3D9SM3Error("ERR_SYNTAX", "callnz takes 2 operands (lN, bM)", op_idx)
            s0 = validate_label_src(s0, idx)
            s1 = validate_bool_src(s1, idx + 1)
            calls_made.setdefault(current_sub, []).append((s0.reg_num, op_idx))
            cur_insn_list().append(SM3Insn(op, "callnz", 0, None, (s0, s1), None, op_idx))
            idx = end_idx
            continue

        # ---- Special Non-Standard Instructions: texkill, mova, setp ----

        if op == OP_TEXKILL:
            if not is_ps:
                raise D3D9SM3Error("ERR_UNSUPPORTED_OP", "texkill is PS-only", op_idx)
            p = idx
            dst, p = _parse_dst_token(words, p, end_idx, 0)
            pred: PredicateOperand | None = None
            if predicated:
                pred, p = _parse_predicate_token(words, p, end_idx)
            if p != end_idx:
                raise D3D9SM3Error("ERR_SYNTAX", "texkill takes 1 dst-format operand", op_idx)
            # Validate readable register in dst-token format
            rt, rn = dst.reg_type, dst.reg_num
            if rt == RT_TEMP:
                if rn >= max_temps:
                    raise D3D9SM3Error("ERR_REGISTER", f"texkill r{rn} out of range", idx)
                temp_mask |= 1 << rn
            elif (rt, rn) in input_regs:
                pass
            else:
                raise D3D9SM3Error("ERR_REGISTER", f"invalid texkill register rt={rt} rn={rn}", idx)
            uses_discard = True
            cur_insn_list().append(SM3Insn(op, "texkill", 0, dst, (), pred, op_idx))
            idx = end_idx
            continue

        if op == OP_MOVA:
            if is_ps:
                raise D3D9SM3Error("ERR_UNSUPPORTED_OP", "mova is VS-only", op_idx)
            p = idx
            dst, p = _parse_dst_token(words, p, end_idx, 0)
            pred = None
            if predicated:
                pred, p = _parse_predicate_token(words, p, end_idx)
            s0, p = _parse_src_token(words, p, end_idx, allow_rel=True, allow_a0=True, allow_al=True, in_loop=loop_depth > 0)
            if p != end_idx:
                raise D3D9SM3Error("ERR_SYNTAX", "mova operand count mismatch", op_idx)
            if dst.reg_type != RT_ADDR or dst.reg_num != 0:
                raise D3D9SM3Error("ERR_REGISTER", "mova destination must be a0", idx)
            s0 = validate_alu_src(s0, idx + 1)
            uses_addr = True
            cur_insn_list().append(SM3Insn(op, "mova", 0, dst, (s0,), pred, op_idx))
            idx = end_idx
            continue

        if op == OP_SETP:
            if not has_predication:
                raise D3D9SM3Error("ERR_UNSUPPORTED_OP", f"setp unsupported in {profile}", op_idx)
            p = idx
            dst, p = _parse_dst_token(words, p, end_idx, 0)
            s0, p = _parse_src_token(words, p, end_idx, allow_rel=not is_ps, allow_a0=not is_ps, allow_al=not is_ps, in_loop=loop_depth > 0)
            s1, p = _parse_src_token(words, p, end_idx, allow_rel=not is_ps, allow_a0=not is_ps, allow_al=not is_ps, in_loop=loop_depth > 0)
            if p != end_idx:
                raise D3D9SM3Error("ERR_SYNTAX", "setp takes dst p0 and 2 sources", op_idx)
            if dst.reg_type != RT_PREDICATE or dst.reg_num != 0:
                raise D3D9SM3Error("ERR_REGISTER", "setp destination must be p0", idx)
            s0 = validate_alu_src(s0, idx + 1)
            s1 = validate_alu_src(s1, idx + 2)
            uses_predicate = True
            cur_insn_list().append(SM3Insn(op, f"setp_{CMP_NAMES[ctrl]}", ctrl, dst, (s0, s1), None, op_idx))
            idx = end_idx
            continue

        # ---- Texture Operations ----

        if op == OP_TEX:
            if not is_ps:
                raise D3D9SM3Error("ERR_UNSUPPORTED_OP", "implicit-LOD texld/texldp/texldb is PS-only (use texldl in vs_3_0)", op_idx)
            p = idx
            dst, p = _parse_dst_token(words, p, end_idx, DSTMOD_SAT | DSTMOD_PP)
            pred = None
            if predicated:
                pred, p = _parse_predicate_token(words, p, end_idx)
            s0, p = _parse_src_token(words, p, end_idx)
            s1, p = _parse_src_token(words, p, end_idx)
            if p != end_idx:
                raise D3D9SM3Error("ERR_SYNTAX", "texld operand count mismatch", op_idx)
            dst = validate_alu_dst(op, dst, idx)
            s0 = validate_alu_src(s0, idx + 1)
            s1 = validate_sampler_src(s1, idx + 2)
            if ctrl == TEXLD_PROJECT and samplers[s1.reg_num].tex_type == TEXTYPE_CUBE:
                raise D3D9SM3Error("ERR_SAMPLER", "texldp (projective) is illegal on cubemap sampler", op_idx)
            mnem = {TEXLD_NORMAL: "texld", TEXLD_PROJECT: "texldp", TEXLD_BIAS: "texldb"}[ctrl]
            cur_insn_list().append(SM3Insn(op, mnem, ctrl, dst, (s0, s1), pred, op_idx))
            idx = end_idx
            continue

        if op == OP_TEXLDL:
            if not is_sm3:
                raise D3D9SM3Error("ERR_UNSUPPORTED_OP", f"texldl requires SM 3.0 (got {profile})", op_idx)
            p = idx
            dst, p = _parse_dst_token(words, p, end_idx, DSTMOD_SAT | DSTMOD_PP)
            pred = None
            if predicated:
                pred, p = _parse_predicate_token(words, p, end_idx)
            s0, p = _parse_src_token(words, p, end_idx, allow_rel=not is_ps, allow_a0=not is_ps, allow_al=not is_ps, in_loop=loop_depth > 0)
            s1, p = _parse_src_token(words, p, end_idx)
            if p != end_idx:
                raise D3D9SM3Error("ERR_SYNTAX", "texldl operand count mismatch", op_idx)
            dst = validate_alu_dst(op, dst, idx)
            s0 = validate_alu_src(s0, idx + 1)
            s1 = validate_sampler_src(s1, idx + 2)
            cur_insn_list().append(SM3Insn(op, "texldl", 0, dst, (s0, s1), pred, op_idx))
            idx = end_idx
            continue

        if op == OP_TEXLDD:
            if not has_derivatives:
                raise D3D9SM3Error("ERR_UNSUPPORTED_OP", f"texldd requires ps_2_a/ps_3_0 (got {profile})", op_idx)
            p = idx
            dst, p = _parse_dst_token(words, p, end_idx, DSTMOD_SAT | DSTMOD_PP)
            pred = None
            if predicated:
                pred, p = _parse_predicate_token(words, p, end_idx)
            s0, p = _parse_src_token(words, p, end_idx)
            s1, p = _parse_src_token(words, p, end_idx)
            s2, p = _parse_src_token(words, p, end_idx)
            s3, p = _parse_src_token(words, p, end_idx)
            if p != end_idx:
                raise D3D9SM3Error("ERR_SYNTAX", "texldd takes dst, coord, sN, ddx, ddy", op_idx)
            dst = validate_alu_dst(op, dst, idx)
            s0 = validate_alu_src(s0, idx + 1)
            s1 = validate_sampler_src(s1, idx + 2)
            s2 = validate_alu_src(s2, idx + 3)
            s3 = validate_alu_src(s3, idx + 4)
            cur_insn_list().append(SM3Insn(op, "texldd", 0, dst, (s0, s1, s2, s3), pred, op_idx))
            idx = end_idx
            continue

        # ---- Derivatives ----

        if op in DERIV_OPS:
            if not has_derivatives:
                raise D3D9SM3Error("ERR_UNSUPPORTED_OP", f"{OP_NAMES[op]} requires ps_2_a/ps_3_0 (got {profile})", op_idx)
            p = idx
            dst, p = _parse_dst_token(words, p, end_idx, DSTMOD_SAT | DSTMOD_PP)
            pred = None
            if predicated:
                pred, p = _parse_predicate_token(words, p, end_idx)
            s0, p = _parse_src_token(words, p, end_idx)
            if p != end_idx:
                raise D3D9SM3Error("ERR_SYNTAX", f"{OP_NAMES[op]} operand count mismatch", op_idx)
            dst = validate_alu_dst(op, dst, idx)
            s0 = validate_alu_src(s0, idx + 1)
            uses_derivatives = True
            cur_insn_list().append(SM3Insn(op, OP_NAMES[op], 0, dst, (s0,), pred, op_idx))
            idx = end_idx
            continue

        # ---- Standard ALU, Matrix, SINCOS, SGN ----

        rel_ok = not is_ps
        p = idx
        if op in UNARY_ALU_OPS:
            dst, p = _parse_dst_token(words, p, end_idx, DSTMOD_SAT | DSTMOD_PP)
            pred = _parse_predicate_token(words, p, end_idx) if predicated else None
            if pred is not None:
                pred, p = pred  # type: ignore[misc]
            s0, p = _parse_src_token(words, p, end_idx, allow_rel=rel_ok, allow_a0=rel_ok, allow_al=rel_ok, in_loop=loop_depth > 0)
            if p != end_idx:
                raise D3D9SM3Error("ERR_SYNTAX", f"{OP_NAMES[op]} operand count mismatch", op_idx)
            dst = validate_alu_dst(op, dst, idx)
            s0 = validate_alu_src(s0, idx + 1)
            cur_insn_list().append(SM3Insn(op, OP_NAMES[op], 0, dst, (s0,), pred, op_idx))
        elif op in BINARY_ALU_OPS:
            dst, p = _parse_dst_token(words, p, end_idx, DSTMOD_SAT | DSTMOD_PP)
            pred = None
            if predicated:
                pred, p = _parse_predicate_token(words, p, end_idx)
            s0, p = _parse_src_token(words, p, end_idx, allow_rel=rel_ok, allow_a0=rel_ok, allow_al=rel_ok, in_loop=loop_depth > 0)
            s1, p = _parse_src_token(words, p, end_idx, allow_rel=rel_ok, allow_a0=rel_ok, allow_al=rel_ok, in_loop=loop_depth > 0)
            if p != end_idx:
                raise D3D9SM3Error("ERR_SYNTAX", f"{OP_NAMES[op]} operand count mismatch", op_idx)
            dst = validate_alu_dst(op, dst, idx)
            s0 = validate_alu_src(s0, idx + 1)
            s1 = validate_alu_src(s1, idx + 2)
            cur_insn_list().append(SM3Insn(op, OP_NAMES[op], 0, dst, (s0, s1), pred, op_idx))
        elif op in MATRIX_SPECS:
            rows, _ = MATRIX_SPECS[op]
            dst, p = _parse_dst_token(words, p, end_idx, DSTMOD_SAT | DSTMOD_PP)
            pred = None
            if predicated:
                pred, p = _parse_predicate_token(words, p, end_idx)
            s0, p = _parse_src_token(words, p, end_idx, allow_rel=rel_ok, allow_a0=rel_ok, allow_al=rel_ok, in_loop=loop_depth > 0)
            s1, p = _parse_src_token(words, p, end_idx, allow_rel=rel_ok, allow_a0=rel_ok, allow_al=rel_ok, in_loop=loop_depth > 0)
            if p != end_idx:
                raise D3D9SM3Error("ERR_SYNTAX", f"{OP_NAMES[op]} operand count mismatch", op_idx)
            dst = validate_alu_dst(op, dst, idx)
            s0 = validate_alu_src(s0, idx + 1)
            s1 = validate_alu_src(s1, idx + 2, matrix_rows=rows)
            cur_insn_list().append(SM3Insn(op, OP_NAMES[op], 0, dst, (s0, s1), pred, op_idx))
        elif op in TERNARY_ALU_OPS:
            if op in (OP_CMP, OP_CND, OP_DP2ADD) and not is_ps:
                raise D3D9SM3Error("ERR_UNSUPPORTED_OP", f"{OP_NAMES[op]} is PS-only", op_idx)
            dst, p = _parse_dst_token(words, p, end_idx, DSTMOD_SAT | DSTMOD_PP)
            pred = None
            if predicated:
                pred, p = _parse_predicate_token(words, p, end_idx)
            s0, p = _parse_src_token(words, p, end_idx, allow_rel=rel_ok, allow_a0=rel_ok, allow_al=rel_ok, in_loop=loop_depth > 0)
            s1, p = _parse_src_token(words, p, end_idx, allow_rel=rel_ok, allow_a0=rel_ok, allow_al=rel_ok, in_loop=loop_depth > 0)
            s2, p = _parse_src_token(words, p, end_idx, allow_rel=rel_ok, allow_a0=rel_ok, allow_al=rel_ok, in_loop=loop_depth > 0)
            if p != end_idx:
                raise D3D9SM3Error("ERR_SYNTAX", f"{OP_NAMES[op]} operand count mismatch", op_idx)
            dst = validate_alu_dst(op, dst, idx)
            s0 = validate_alu_src(s0, idx + 1)
            s1 = validate_alu_src(s1, idx + 2)
            s2 = validate_alu_src(s2, idx + 3)
            cur_insn_list().append(SM3Insn(op, OP_NAMES[op], 0, dst, (s0, s1, s2), pred, op_idx))
        elif op == OP_SINCOS:
            dst, p = _parse_dst_token(words, p, end_idx, DSTMOD_SAT | DSTMOD_PP)
            if (dst.write_mask & 0xC) != 0:
                raise D3D9SM3Error("ERR_MODIFIER", "sincos dst write mask must be .x, .y, or .xy", idx)
            pred = None
            if predicated:
                pred, p = _parse_predicate_token(words, p, end_idx)
            s0, p = _parse_src_token(words, p, end_idx, allow_rel=rel_ok, allow_a0=rel_ok, allow_al=rel_ok, in_loop=loop_depth > 0)
            if is_sm3:
                if p != end_idx:
                    raise D3D9SM3Error("ERR_SYNTAX", "SM 3.0 sincos takes 2 operands (dst, src)", op_idx)
                srcs = (validate_alu_src(s0, idx + 1),)
            else:
                s1, p = _parse_src_token(words, p, end_idx, allow_rel=rel_ok, allow_a0=rel_ok, allow_al=rel_ok, in_loop=loop_depth > 0)
                s2, p = _parse_src_token(words, p, end_idx, allow_rel=rel_ok, allow_a0=rel_ok, allow_al=rel_ok, in_loop=loop_depth > 0)
                if p != end_idx:
                    raise D3D9SM3Error("ERR_SYNTAX", "SM 2.x sincos takes 4 operands (dst, src, c1, c2)", op_idx)
                srcs = (validate_alu_src(s0, idx + 1), validate_alu_src(s1, idx + 2), validate_alu_src(s2, idx + 3))
            dst = validate_alu_dst(op, dst, idx)
            cur_insn_list().append(SM3Insn(op, "sincos", 0, dst, srcs, pred, op_idx))
        elif op == OP_SGN:
            if is_ps:
                raise D3D9SM3Error("ERR_UNSUPPORTED_OP", "sgn is VS-only", op_idx)
            dst, p = _parse_dst_token(words, p, end_idx, DSTMOD_SAT | DSTMOD_PP)
            pred = None
            if predicated:
                pred, p = _parse_predicate_token(words, p, end_idx)
            s0, p = _parse_src_token(words, p, end_idx, allow_rel=True, allow_a0=True, allow_al=True, in_loop=loop_depth > 0)
            s1, p = _parse_src_token(words, p, end_idx)
            s2, p = _parse_src_token(words, p, end_idx)
            if p != end_idx:
                raise D3D9SM3Error("ERR_SYNTAX", "sgn takes 4 operands (dst, src, tmp1, tmp2)", op_idx)
            dst = validate_alu_dst(op, dst, idx)
            s0 = validate_alu_src(s0, idx + 1)
            s1 = validate_alu_src(s1, idx + 2)
            s2 = validate_alu_src(s2, idx + 3)
            cur_insn_list().append(SM3Insn(op, "sgn", 0, dst, (s0, s1, s2), pred, op_idx))
        else:
            raise D3D9SM3Error("ERR_UNSUPPORTED_OP", f"unsupported D3D9 opcode 0x{op:04X}", op_idx)

        idx = end_idx

    raise D3D9SM3Error("ERR_TRUNCATED", "missing D3DSIO_END terminator")


# ---- Cross-Stage Semantic Linker (SM 2.0 + SM 2.x + SM 3.0) ----

def link_sm3_pair(vs: SM3ShaderProgram, ps: SM3ShaderProgram) -> SM3LinkInfo:
    """Link VS outputs to PS inputs strictly by (D3DDECLUSAGE, usage_index)."""
    if vs.stage != "vs":
        raise D3D9SM3Error("ERR_VERSION", f"first shader must be vertex shader, got {vs.profile}")
    if ps.stage != "ps":
        raise D3D9SM3Error("ERR_VERSION", f"second shader must be pixel shader, got {ps.profile}")

    vs_out_by_sem: dict[SemanticKey, SM3IODecl] = {d.semantic: d for d in vs.outputs}
    pos_decl = vs_out_by_sem.get(SemanticKey(USAGE_POSITION, 0))
    if pos_decl is None:
        raise D3D9SM3Error("ERR_LINKAGE", "VS does not output POSITION0")

    psize_decl = vs_out_by_sem.get(SemanticKey(USAGE_PSIZE, 0))
    vs_psize_reg = (psize_decl.reg_type, psize_decl.reg_num) if psize_decl else None

    varyings: list[LinkedVarying] = []
    for loc, ps_in in enumerate(ps.inputs):
        vs_out = vs_out_by_sem.get(ps_in.semantic)
        if vs_out is None:
            raise D3D9SM3Error(
                "ERR_LINKAGE",
                f"PS declares input {ps_in.semantic.name} (v/t{ps_in.reg_num}) not written by VS",
            )
        written = vs.output_write_masks.get((vs_out.reg_type, vs_out.reg_num), 0)
        if written == 0:
            raise D3D9SM3Error(
                "ERR_LINKAGE",
                f"VS declares {ps_in.semantic.name} on output reg {vs_out.reg_num} but never writes it",
            )
        varyings.append(
            LinkedVarying(
                location=loc,
                semantic=ps_in.semantic,
                vs_reg_type=vs_out.reg_type,
                vs_reg_num=vs_out.reg_num,
                ps_reg_type=ps_in.reg_type,
                ps_reg_num=ps_in.reg_num,
                centroid=ps_in.centroid,
            )
        )

    vs_inputs_slotted: list[tuple[SM3IODecl, int]] = []
    next_extra_slot = 22
    for d in vs.inputs:
        slot = CANONICAL_VS_ATTR_SLOTS.get((d.semantic.usage, d.semantic.index))
        if slot is None:
            slot = next_extra_slot
            next_extra_slot += 1
        vs_inputs_slotted.append((d, slot))

    # Vertex pull buffer stride: dense packed vec4 per declared VS input (16 B each, min 32 B)
    stride = max(32, len(vs_inputs_slotted) * 16)
    return SM3LinkInfo(
        vs=vs,
        ps=ps,
        varyings=tuple(varyings),
        vs_pos_reg=(pos_decl.reg_type, pos_decl.reg_num),
        vs_psize_reg=vs_psize_reg,
        vs_inputs=tuple(vs_inputs_slotted),
        vertex_stride_bytes=stride,
    )


# ---- Disassembler ----

def _fmt_reg(stage: str, major: int, rt: int, rn: int, rel: RelAddr | None = None) -> str:
    if rt == RT_TEMP:
        return f"r{rn}"
    if rt == RT_CONST:
        if rel is not None:
            rbase = "a0" if rel.reg_type == RT_ADDR else "aL"
            rcomp = f".{CHAN_CHARS[rel.component]}" if rel.reg_type == RT_ADDR else ""
            return f"c[{rbase}{rcomp} + {rn}]" if rn else f"c[{rbase}{rcomp}]"
        return f"c{rn}"
    if rt == RT_INPUT:
        return f"v{rn}"
    if rt == RT_SAMPLER:
        return f"s{rn}"
    if rt == RT_CONSTINT:
        return f"i{rn}"
    if rt == RT_CONSTBOOL:
        return f"b{rn}"
    if rt == RT_LOOP:
        return "aL"
    if rt == RT_LABEL:
        return f"l{rn}"
    if rt == RT_PREDICATE:
        return "p0"
    if rt == RT_MISCTYPE:
        return "vPos" if rn == MISC_VPOS else "vFace"
    if rt == RT_TEXTURE:
        return f"t{rn}" if stage == "ps" else f"a{rn}"
    if rt == RT_RASTOUT:
        return {0: "oPos", 1: "oFog", 2: "oPts"}.get(rn, f"oRast{rn}")
    if rt == RT_ATTROUT:
        return f"oD{rn}"
    if rt == RT_OUTPUT:
        return f"o{rn}" if major == 3 else f"oT{rn}"
    if rt == RT_COLOROUT:
        return f"oC{rn}"
    if rt == RT_DEPTHOUT:
        return "oDepth"
    return f"reg{rt}_{rn}"


def _fmt_wmask(mask: int) -> str:
    if mask == 0xF:
        return ""
    return "." + "".join(CHAN_CHARS[i] for i in range(4) if mask & (1 << i))


def _fmt_swizzle(swz: tuple[int, int, int, int]) -> str:
    if swz == (0, 1, 2, 3):
        return ""
    if swz[0] == swz[1] == swz[2] == swz[3]:
        return "." + CHAN_CHARS[swz[0]]
    return "." + "".join(CHAN_CHARS[c] for c in swz)


def _fmt_src(stage: str, major: int, src: SrcOperand) -> str:
    base = _fmt_reg(stage, major, src.reg_type, src.reg_num, src.rel_addr)
    if src.reg_type not in (RT_SAMPLER, RT_LABEL, RT_CONSTBOOL, RT_CONSTINT, RT_LOOP):
        base += _fmt_swizzle(src.swizzle)
    mod = SRCMOD_NAMES[src.src_mod]
    if mod == "none":
        return base
    if mod == "neg":
        return f"-{base}"
    if mod == "not":
        return f"!{base}"
    if mod == "abs":
        return f"abs({base})"
    if mod == "absneg":
        return f"-abs({base})"
    return f"{base}_{mod}"


def _fmt_insn_list(stage: str, major: int, insns: Sequence[SM3Insn], indent: int = 0) -> list[str]:
    out: list[str] = []
    depth = indent
    for ins in insns:
        if ins.opcode in (OP_ELSE, OP_ENDIF, OP_ENDREP, OP_ENDLOOP):
            depth = max(0, depth - 1)
        pad = "  " * depth
        pred_prefix = ""
        if ins.predicate is not None and ins.opcode != OP_BREAKP:
            neg = "!" if ins.predicate.negated else ""
            pred_prefix = f"({neg}p0{_fmt_swizzle(ins.predicate.swizzle)}) "
        parts: list[str] = []
        sat = "_sat" if (ins.dst and ins.dst.saturate) else ""
        pp = "_pp" if (ins.dst and ins.dst.partial_precision) else ""
        if ins.dst is not None:
            parts.append(
                _fmt_reg(stage, major, ins.dst.reg_type, ins.dst.reg_num, ins.dst.rel_addr)
                + _fmt_wmask(ins.dst.write_mask)
            )
        if ins.opcode == OP_BREAKP and ins.predicate is not None:
            neg = "!" if ins.predicate.negated else ""
            parts.append(f"{neg}p0{_fmt_swizzle(ins.predicate.swizzle)}")
        for s in ins.srcs:
            parts.append(_fmt_src(stage, major, s))
        operands = (" " + ", ".join(parts)) if parts else ""
        out.append(f"{pad}{pred_prefix}{ins.mnemonic}{sat}{pp}{operands}")
        if ins.opcode in (OP_IF, OP_IFC, OP_ELSE, OP_REP, OP_LOOP):
            depth += 1
    return out


def disassemble_sm3(prog: SM3ShaderProgram) -> str:
    """Return canonical human-readable D3D9 SM 2.0/2.x/3.0 assembly."""
    lines: list[str] = [prog.profile]
    for sidx in sorted(prog.samplers):
        sd = prog.samplers[sidx]
        lines.append(f"dcl_{TEXTYPE_NAMES[sd.tex_type]} s{sd.reg_num}")
    for d in prog.inputs:
        cent = "_centroid" if d.centroid else ""
        rname = _fmt_reg(prog.stage, prog.major, d.reg_type, d.reg_num)
        if prog.stage == "vs" or prog.major == 3:
            lines.append(f"dcl_{d.semantic.name.lower()}{cent} {rname}{_fmt_wmask(d.write_mask)}")
        else:
            lines.append(f"dcl{cent} {rname}{_fmt_wmask(d.write_mask)}")
    if prog.uses_vpos:
        lines.append("dcl vPos.xy")
    if prog.uses_vface:
        lines.append("dcl vFace")
    if prog.stage == "vs" and prog.major == 3:
        for d in prog.outputs:
            lines.append(f"dcl_{d.semantic.name.lower()} o{d.reg_num}{_fmt_wmask(d.write_mask)}")
    for rn in sorted(prog.defs_f):
        df = prog.defs_f[rn]
        lines.append(f"def c{rn}, " + ", ".join(f"{v:.8g}" for v in df.values))
    for rn in sorted(prog.defs_i):
        di = prog.defs_i[rn]
        lines.append(f"defi i{rn}, " + ", ".join(str(v) for v in di.values))
    for rn in sorted(prog.defs_b):
        db = prog.defs_b[rn]
        lines.append(f"defb b{rn}, {'true' if db.value else 'false'}")

    lines.extend(_fmt_insn_list(prog.stage, prog.major, prog.insns))
    if prog.subroutines:
        lines.append("ret")
        for lbl in sorted(prog.subroutines):
            lines.append(f"label l{lbl}")
            lines.extend(_fmt_insn_list(prog.stage, prog.major, prog.subroutines[lbl], indent=1))
            lines.append("ret")
    lines.append("end")
    return "\n".join(lines) + "\n"


# ---- Token Encoder Helpers (for building real SM 2.0/3.0 shaders & negative tests) ----

def enc_op(opcode: int, inst_len: int, *, ctrl: int = 0, predicated: bool = False, flags: int = 0) -> int:
    tok = (
        (opcode & OP_MASK)
        | ((ctrl & 0xFF) << CTRL_SHIFT)
        | ((inst_len & 0xF) << INSTLEN_SHIFT)
        | (flags & INST_DISALLOWED_FLAGS)
    )
    if predicated:
        tok |= INST_PREDICATED
    return tok


def enc_reg_bits(reg_type: int, reg_num: int) -> int:
    lo = (reg_type & 0x7) << REGTYPE_SHIFT1
    hi = ((reg_type >> 3) & 0x3) << 11
    return PARAM_BIT | lo | hi | (reg_num & REGNUM_MASK)


def enc_dst(
    reg_type: int,
    reg_num: int,
    wmask: int = 0xF,
    *,
    sat: bool = False,
    pp: bool = False,
    centroid: bool = False,
    dstshift: int = 0,
    relative: bool = False,
) -> int:
    tok = enc_reg_bits(reg_type, reg_num) | ((wmask & 0xF) << WRITEMASK_SHIFT)
    if sat:
        tok |= DSTMOD_SAT
    if pp:
        tok |= DSTMOD_PP
    if centroid:
        tok |= DSTMOD_CENTROID
    if dstshift:
        tok |= (dstshift & 0xF) << 24
    if relative:
        tok |= ADDRMODE_RELATIVE
    return tok


def enc_src(
    reg_type: int,
    reg_num: int,
    swizzle: tuple[int, int, int, int] = (0, 1, 2, 3),
    *,
    mod: int = 0,
    relative: bool = False,
) -> int:
    swz = (
        (swizzle[0] & 3)
        | ((swizzle[1] & 3) << 2)
        | ((swizzle[2] & 3) << 4)
        | ((swizzle[3] & 3) << 6)
    )
    tok = (
        enc_reg_bits(reg_type, reg_num)
        | (swz << SWIZZLE_SHIFT)
        | ((mod & 0xF) << SRCMOD_SHIFT)
    )
    if relative:
        tok |= ADDRMODE_RELATIVE
    return tok


def enc_rel(reg_type: int = RT_ADDR, comp: int = 0) -> int:
    return enc_src(reg_type, 0, (comp, comp, comp, comp))


def enc_pred(negated: bool = False, swizzle: tuple[int, int, int, int] = (0, 1, 2, 3)) -> int:
    return enc_src(RT_PREDICATE, 0, swizzle, mod=SRCMOD_NOT if negated else SRCMOD_NONE)


def enc_dcl_semantic(
    usage: int,
    usage_idx: int,
    reg_type: int,
    reg_num: int,
    *,
    wmask: int = 0xF,
    centroid: bool = False,
) -> list[int]:
    dcl_tok = PARAM_BIT | (usage & DCL_USAGE_MASK) | ((usage_idx & 0xF) << DCL_USAGEIDX_SHIFT)
    return [enc_op(OP_DCL, 2), dcl_tok, enc_dst(reg_type, reg_num, wmask, centroid=centroid)]


def enc_dcl_ps2(reg_type: int, reg_num: int, *, wmask: int = 0xF, centroid: bool = False) -> list[int]:
    return [enc_op(OP_DCL, 2), PARAM_BIT, enc_dst(reg_type, reg_num, wmask, centroid=centroid)]


def enc_dcl_misc(misc_reg: int, wmask: int = 0x3) -> list[int]:
    return [enc_op(OP_DCL, 2), PARAM_BIT, enc_dst(RT_MISCTYPE, misc_reg, wmask)]


def enc_dcl_sampler(reg_num: int, tex_type: int = TEXTYPE_2D) -> list[int]:
    dcl_tok = PARAM_BIT | ((tex_type & 0xF) << DCL_TEXTYPE_SHIFT)
    return [enc_op(OP_DCL, 2), dcl_tok, enc_dst(RT_SAMPLER, reg_num, 0xF)]


def enc_def(c_reg: int, x: float, y: float, z: float, w: float) -> list[int]:
    return [
        enc_op(OP_DEF, 5),
        enc_dst(RT_CONST, c_reg, 0xF),
        _f32_to_u32(x),
        _f32_to_u32(y),
        _f32_to_u32(z),
        _f32_to_u32(w),
    ]


def enc_defi(i_reg: int, x: int, y: int, z: int, w: int) -> list[int]:
    return [
        enc_op(OP_DEFI, 5),
        enc_dst(RT_CONSTINT, i_reg, 0xF),
        struct.unpack("<I", struct.pack("<i", x))[0],
        struct.unpack("<I", struct.pack("<i", y))[0],
        struct.unpack("<I", struct.pack("<i", z))[0],
        struct.unpack("<I", struct.pack("<i", w))[0],
    ]


def enc_defb(b_reg: int, val: bool) -> list[int]:
    return [enc_op(OP_DEFB, 2), enc_dst(RT_CONSTBOOL, b_reg, 0xF), 1 if val else 0]


def enc_comment(payload_words: Iterable[int]) -> list[int]:
    pw = [int(w) & 0xFFFFFFFF for w in payload_words]
    return [OP_COMMENT | ((len(pw) & 0x7FFF) << COMMENT_SHIFT), *pw]
