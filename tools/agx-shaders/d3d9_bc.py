#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Fail-closed Direct3D 9 SM 2.0 (vs_2_0 / ps_2_0) token decoder, validator,
disassembler, C-header extractor, and reference float32 evaluator.

Ingests real D3D9 token streams (including g7d3d_vs20_bytecode and
g7d3d_ps20_bytecode directly from tools/d3dprobe/g7d3d_abi.h) and rejects every
unsupported version, opcode, flag, register bank, addressing mode, or malformed
encoding before translation.
"""

from __future__ import annotations

from dataclasses import dataclass, field
from hashlib import sha256
import math
from pathlib import Path
import re
import struct
from typing import Iterable, Sequence

# ---- D3D9 SM 2.0 Token Constants ----

D3DVS_2_0 = 0xFFFE0200
D3DPS_2_0 = 0xFFFF0200
D3D_END_TOKEN = 0x0000FFFF

MAX_WORDS = 4096
MAX_INSNS = 256
MAX_TEMPS = 12
MAX_CONSTS = 32
MAX_PACKED_CONSTS = 24

OP_MASK = 0x0000FFFF
CTRL_MASK = 0x00FF0000
INSTLEN_SHIFT = 24
INSTLEN_MASK = 0x0F000000
INST_RSVD_MASK = 0xF0000000  # bit 31, co-issue(30), rsvd(29), predicated(28)
COMMENT_SHIFT = 16
COMMENT_MASK = 0x7FFF0000

PARAM_BIT = 0x80000000
ADDRMODE_MASK = 0x00002000  # relative addressing bit 13
PARAM_RSVD_MASK = 0x0000C000
REGNUM_MASK = 0x000007FF
REGTYPE_MASK1 = 0x70000000
REGTYPE_SHIFT1 = 28
REGTYPE_MASK2 = 0x00001800
REGTYPE_SHIFT2 = 8
WRITEMASK_ALL = 0x000F0000
DSTMOD_MASK = 0x00F00000
DSTMOD_SAT = 0x00100000
DSTMOD_PP = 0x00200000
DSTMOD_CENTROID = 0x00400000
DSTSHIFT_MASK = 0x0F000000
SWIZZLE_SHIFT = 16
SWIZZLE_MASK = 0x00FF0000
SRCMOD_MASK = 0x0F000000
SRCMOD_SHIFT = 24

# Register types (split encoding)
RT_TEMP = 0
RT_INPUT = 1
RT_CONST = 2
RT_TEXTURE = 3  # PS texture input / VS addr
RT_RASTOUT = 4  # VS oPos(0), oFog(1), oPts(2)
RT_ATTROUT = 5  # VS oD0(0), oD1(1)
RT_TEXCRDOUT = 6  # VS oT0..oT7
RT_COLOROUT = 8  # PS oC0..oC3
RT_DEPTHOUT = 9
RT_SAMPLER = 10

# DCL usages (VS)
USAGE_POSITION = 0
USAGE_TEXCOORD = 5
USAGE_COLOR = 10

SUPPORTED_VS_USAGES: dict[tuple[int, int], tuple[str, int]] = {
    (USAGE_POSITION, 0): ("POSITION0", 1 << 0),
    (USAGE_COLOR, 0): ("COLOR0", 1 << 1),
    (USAGE_TEXCOORD, 0): ("TEXCOORD0", 1 << 2),
    (USAGE_TEXCOORD, 1): ("TEXCOORD1", 1 << 3),
}

# Semantic bitmasks (matching g7_agx_shader_abi.h)
VS_IN_POS0 = 1 << 0
VS_IN_COLOR0 = 1 << 1
VS_IN_TEX0 = 1 << 2
VS_IN_TEX1 = 1 << 3

VS_OUT_POS = 1 << 0
VS_OUT_COLOR0 = 1 << 1
VS_OUT_TEX0 = 1 << 2
VS_OUT_TEX1 = 1 << 3

PS_IN_COLOR0 = 1 << 0
PS_IN_TEX0 = 1 << 1
PS_IN_TEX1 = 1 << 2

PS_OUT_COLOR0 = 1 << 0

# Opcodes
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
OP_LRP = 0x0012
OP_FRC = 0x0013
OP_M4x4 = 0x0014
OP_M4x3 = 0x0015
OP_M3x4 = 0x0016
OP_M3x3 = 0x0017
OP_M3x2 = 0x0018
OP_DCL = 0x001F
OP_POW = 0x0020
OP_CRS = 0x0021
OP_ABS = 0x0023
OP_NRM = 0x0024
OP_SINCOS = 0x0025
OP_TEXKILL = 0x0041
OP_TEX = 0x0042
OP_DEF = 0x0051
OP_CMP = 0x0058
OP_DP2ADD = 0x0059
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
    OP_LRP: "lrp",
    OP_FRC: "frc",
    OP_M4x4: "m4x4",
    OP_M4x3: "m4x3",
    OP_M3x4: "m3x4",
    OP_M3x3: "m3x3",
    OP_M3x2: "m3x2",
    OP_DCL: "dcl",
    OP_POW: "pow",
    OP_CRS: "crs",
    OP_ABS: "abs",
    OP_NRM: "nrm",
    OP_SINCOS: "sincos",
    OP_DEF: "def",
    OP_CMP: "cmp",
    OP_DP2ADD: "dp2add",
}

MATRIX_SPECS: dict[int, tuple[int, int]] = {
    # opcode -> (rows, dot_len)
    OP_M4x4: (4, 4),
    OP_M4x3: (3, 4),
    OP_M3x4: (4, 3),
    OP_M3x3: (3, 3),
    OP_M3x2: (2, 3),
}

UNARY_OPS = frozenset({
    OP_MOV, OP_RCP, OP_RSQ, OP_EXP, OP_LOG, OP_FRC, OP_ABS, OP_NRM,
})
BINARY_OPS = frozenset({
    OP_ADD, OP_SUB, OP_MUL, OP_DP3, OP_DP4, OP_MIN, OP_MAX, OP_POW, OP_CRS,
})
VS_ONLY_BINARY_OPS = frozenset({OP_SLT, OP_SGE})
PS_ONLY_TERNARY_OPS = frozenset({OP_LRP, OP_CMP, OP_DP2ADD})

# Source modifiers
SRCMOD_NAMES: dict[int, str] = {
    0x0: "none",
    0x1: "neg",
    0x2: "bias",
    0x3: "biasneg",
    0x4: "sign",
    0x5: "signneg",
    0x6: "comp",
    0x7: "x2",
    0x8: "x2neg",
    0xB: "abs",
    0xC: "absneg",
}

CHAN_CHARS = "xyzw"


class D3D9ShaderError(ValueError):
    """Structured fail-closed error raised on invalid or unsupported D3D9 shaders."""

    def __init__(self, code: str, message: str, word_index: int | None = None) -> None:
        self.code = code
        self.word_index = word_index
        suffix = f" (at word {word_index})" if word_index is not None else ""
        super().__init__(f"[{code}] {message}{suffix}")


@dataclass(frozen=True)
class DstOperand:
    reg_type: int
    reg_num: int
    write_mask: int  # 1..15
    saturate: bool
    partial_precision: bool
    raw_token: int


@dataclass(frozen=True)
class SrcOperand:
    reg_type: int
    reg_num: int
    swizzle: tuple[int, int, int, int]  # each in 0..3
    src_mod: int  # 0..12 (key in SRCMOD_NAMES)
    raw_token: int


@dataclass(frozen=True)
class D3D9Decl:
    reg_type: int
    reg_num: int
    semantic: str  # POSITION0, COLOR0, TEXCOORD0, TEXCOORD1
    input_bit: int
    write_mask: int
    centroid: bool


@dataclass(frozen=True)
class D3D9Def:
    reg_num: int
    raw_bits: tuple[int, int, int, int]
    values: tuple[float, float, float, float]


@dataclass(frozen=True)
class D3D9Insn:
    opcode: int
    mnemonic: str
    dst: DstOperand
    srcs: tuple[SrcOperand, ...]
    word_index: int


@dataclass(frozen=True)
class D3D9ShaderProgram:
    stage: str  # "vs" or "ps"
    version_token: int
    words: tuple[int, ...]
    sha256_hex: str
    decls: tuple[D3D9Decl, ...]
    defs: dict[int, D3D9Def]
    insns: tuple[D3D9Insn, ...]
    input_mask: int
    output_mask: int
    const_read_mask: int
    def_const_mask: int
    runtime_const_mask: int
    temp_mask: int
    sampler_mask: int = 0
    vs_vreg_semantic: dict[int, str] = field(default_factory=dict)
    comments_skipped: int = 0

    def to_bytes(self) -> bytes:
        return struct.pack(f"<{len(self.words)}I", *self.words)


def _reg_type(tok: int) -> int:
    return ((tok & REGTYPE_MASK1) >> REGTYPE_SHIFT1) | (
        (tok & REGTYPE_MASK2) >> REGTYPE_SHIFT2
    )


def _reg_num(tok: int) -> int:
    return tok & REGNUM_MASK


def _u32_to_f32(bits: int) -> float:
    return struct.unpack("<f", struct.pack("<I", bits & 0xFFFFFFFF))[0]


def _f32_to_u32(val: float) -> int:
    return struct.unpack("<I", struct.pack("<f", val))[0]


def _f32_bits_is_finite(bits: int) -> bool:
    return (bits & 0x7FFFFFFF) < 0x7F800000


def _decode_swizzle(tok: int) -> tuple[int, int, int, int]:
    swz = (tok & SWIZZLE_MASK) >> SWIZZLE_SHIFT
    return (
        (swz >> 0) & 3,
        (swz >> 2) & 3,
        (swz >> 4) & 3,
        (swz >> 6) & 3,
    )


def _check_dst_bits(tok: int, allowed_mod: int, idx: int) -> DstOperand:
    if (tok & PARAM_BIT) == 0:
        raise D3D9ShaderError("ERR_SYNTAX", "destination parameter missing bit 31", idx)
    if (tok & ADDRMODE_MASK) != 0:
        raise D3D9ShaderError("ERR_MODIFIER", "relative addressing on dst unsupported", idx)
    if (tok & PARAM_RSVD_MASK) != 0:
        raise D3D9ShaderError("ERR_SYNTAX", "reserved bits set on destination token", idx)
    if (tok & DSTSHIFT_MASK) != 0:
        raise D3D9ShaderError("ERR_MODIFIER", "legacy ps_1_x dstshift unsupported", idx)
    dstmod = tok & DSTMOD_MASK
    if (dstmod & ~allowed_mod) != 0:
        raise D3D9ShaderError(
            "ERR_MODIFIER", f"unsupported destination modifier 0x{dstmod:08X}", idx
        )
    wmask = (tok & WRITEMASK_ALL) >> 16
    if wmask == 0:
        raise D3D9ShaderError("ERR_MODIFIER", "empty destination write mask", idx)
    return DstOperand(
        reg_type=_reg_type(tok),
        reg_num=_reg_num(tok),
        write_mask=wmask,
        saturate=bool(dstmod & DSTMOD_SAT),
        partial_precision=bool(dstmod & DSTMOD_PP),
        raw_token=tok,
    )


def _check_src_bits(tok: int, idx: int) -> SrcOperand:
    if (tok & PARAM_BIT) == 0:
        raise D3D9ShaderError("ERR_SYNTAX", "source parameter missing bit 31", idx)
    if (tok & ADDRMODE_MASK) != 0:
        raise D3D9ShaderError("ERR_MODIFIER", "relative addressing (a0) unsupported", idx)
    if (tok & PARAM_RSVD_MASK) != 0:
        raise D3D9ShaderError("ERR_SYNTAX", "reserved bits set on source token", idx)
    srcmod = (tok & SRCMOD_MASK) >> SRCMOD_SHIFT
    if srcmod not in SRCMOD_NAMES:
        raise D3D9ShaderError(
            "ERR_MODIFIER", f"unsupported source modifier 0x{srcmod:X}", idx
        )
    return SrcOperand(
        reg_type=_reg_type(tok),
        reg_num=_reg_num(tok),
        swizzle=_decode_swizzle(tok),
        src_mod=srcmod,
        raw_token=tok,
    )


def decode_d3d9_tokens(
    tokens: Sequence[int] | bytes | bytearray,
    *,
    expected_stage: str | None = None,
) -> D3D9ShaderProgram:
    """Decode and strictly validate a D3D9 SM 2.0 (vs_2_0 / ps_2_0) token stream."""
    if isinstance(tokens, (bytes, bytearray)):
        if len(tokens) == 0 or (len(tokens) & 3) != 0:
            raise D3D9ShaderError(
                "ERR_TRUNCATED", f"bytecode length {len(tokens)} is not a positive multiple of 4"
            )
        words = struct.unpack(f"<{len(tokens) // 4}I", tokens)
    else:
        words = tuple(int(w) & 0xFFFFFFFF for w in tokens)

    word_count = len(words)
    if word_count < 2:
        raise D3D9ShaderError("ERR_TRUNCATED", f"stream too short ({word_count} words)")
    if word_count > MAX_WORDS:
        raise D3D9ShaderError(
            "ERR_TRUNCATED", f"stream length {word_count} exceeds max {MAX_WORDS}"
        )

    ver = words[0]
    if ver == D3DVS_2_0:
        stage = "vs"
        is_ps = False
    elif ver == D3DPS_2_0:
        stage = "ps"
        is_ps = True
    else:
        raise D3D9ShaderError(
            "ERR_VERSION",
            f"unsupported shader version token 0x{ver:08X} (only vs_2_0/ps_2_0 supported)",
            0,
        )

    if expected_stage is not None and stage != expected_stage:
        raise D3D9ShaderError(
            "ERR_VERSION",
            f"expected {expected_stage}_2_0 but got {stage}_2_0 (0x{ver:08X})",
            0,
        )

    decls: list[D3D9Decl] = []
    defs: dict[int, D3D9Def] = {}
    insns: list[D3D9Insn] = []
    vs_vreg_semantic: dict[int, str] = {}

    samplers = sampled = coords_xy = 0
    input_mask = 0
    output_mask = 0
    opos_wmask = 0
    oc0_wmask = 0
    const_read_mask = 0
    def_const_mask = 0
    temp_mask = 0
    comments_skipped = 0
    in_body = False
    insn_total = 0

    def validate_alu_src(tok: int, widx: int) -> SrcOperand:
        nonlocal const_read_mask, temp_mask
        src = _check_src_bits(tok, widx)
        rt, rn = src.reg_type, src.reg_num
        if rt == RT_TEMP:
            if rn >= MAX_TEMPS:
                raise D3D9ShaderError("ERR_REGISTER", f"temp r{rn} out of range (max r11)", widx)
            temp_mask |= 1 << rn
            return src
        if rt == RT_CONST:
            if rn >= MAX_CONSTS:
                raise D3D9ShaderError("ERR_REGISTER", f"const c{rn} out of range (max c31)", widx)
            const_read_mask |= 1 << rn
            return src
        if is_ps:
            if rt == RT_INPUT:
                if rn == 0 and (input_mask & PS_IN_COLOR0):
                    return src
                raise D3D9ShaderError("ERR_REGISTER", f"undeclared/unsupported PS input v{rn}", widx)
            if rt == RT_TEXTURE:
                if rn == 0 and (input_mask & PS_IN_TEX0):
                    return src
                if rn == 1 and (input_mask & PS_IN_TEX1):
                    return src
                raise D3D9ShaderError("ERR_REGISTER", f"undeclared/unsupported PS texcoord t{rn}", widx)
            raise D3D9ShaderError("ERR_REGISTER", f"unsupported PS source regtype {rt} reg {rn}", widx)
        else:
            if rt == RT_INPUT:
                if rn in vs_vreg_semantic:
                    return src
                raise D3D9ShaderError("ERR_REGISTER", f"undeclared VS input v{rn}", widx)
            raise D3D9ShaderError("ERR_REGISTER", f"unsupported VS source regtype {rt} reg {rn}", widx)

    def validate_matrix_src(tok: int, rows: int, widx: int) -> SrcOperand:
        nonlocal const_read_mask, temp_mask
        src = _check_src_bits(tok, widx)
        rt, rn = src.reg_type, src.reg_num
        if rt == RT_CONST:
            if rn > MAX_CONSTS or rows > MAX_CONSTS - rn:
                raise D3D9ShaderError(
                    "ERR_REGISTER", f"matrix source c{rn}+{rows} exceeds c31", widx
                )
            for r in range(rows):
                const_read_mask |= 1 << (rn + r)
            return src
        if rt == RT_TEMP:
            if rn > MAX_TEMPS or rows > MAX_TEMPS - rn:
                raise D3D9ShaderError(
                    "ERR_REGISTER", f"matrix source r{rn}+{rows} exceeds r11", widx
                )
            for r in range(rows):
                temp_mask |= 1 << (rn + r)
            return src
        raise D3D9ShaderError(
            "ERR_REGISTER", f"matrix source must be cN or rN (got regtype {rt})", widx
        )

    def validate_alu_dst(op: int, tok: int, widx: int) -> DstOperand:
        nonlocal output_mask, opos_wmask, oc0_wmask, temp_mask
        dst = _check_dst_bits(tok, DSTMOD_SAT | DSTMOD_PP, widx)
        rt, rn = dst.reg_type, dst.reg_num
        if rt == RT_TEMP:
            if rn >= MAX_TEMPS:
                raise D3D9ShaderError("ERR_REGISTER", f"temp dst r{rn} out of range", widx)
            temp_mask |= 1 << rn
            return dst
        if is_ps:
            if rt == RT_COLOROUT and rn == 0:
                if op != OP_MOV:
                    raise D3D9ShaderError(
                        "ERR_OUTPUT",
                        f"ps_2_0 forbids writing oC0 directly with {OP_NAMES.get(op, hex(op))} (use mov)",
                        widx,
                    )
                if dst.saturate or dst.write_mask != 0xF:
                    raise D3D9ShaderError(
                        "ERR_OUTPUT",
                        "ps_2_0 mov oC0 requires full .xyzw mask and no _sat modifier",
                        widx,
                    )
                oc0_wmask |= dst.write_mask
                output_mask |= PS_OUT_COLOR0
                return dst
            if rt == RT_COLOROUT:
                raise D3D9ShaderError("ERR_REGISTER", f"MRT output oC{rn} unsupported", widx)
            if rt == RT_DEPTHOUT:
                raise D3D9ShaderError("ERR_REGISTER", "oDepth output unsupported", widx)
            raise D3D9ShaderError("ERR_REGISTER", f"invalid PS dst regtype {rt} reg {rn}", widx)
        else:
            if rt == RT_RASTOUT and rn == 0:
                opos_wmask |= dst.write_mask
                output_mask |= VS_OUT_POS
                return dst
            if rt == RT_ATTROUT and rn == 0:
                output_mask |= VS_OUT_COLOR0
                return dst
            if rt == RT_TEXCRDOUT and rn == 0:
                output_mask |= VS_OUT_TEX0
                return dst
            if rt == RT_TEXCRDOUT and rn == 1:
                output_mask |= VS_OUT_TEX1
                return dst
            raise D3D9ShaderError("ERR_REGISTER", f"unsupported VS dst regtype {rt} reg {rn}", widx)

    idx = 1
    while idx < word_count:
        op_idx = idx
        tok = words[idx]
        idx += 1

        if tok == D3D_END_TOKEN:
            if idx != word_count:
                raise D3D9ShaderError(
                    "ERR_SYNTAX",
                    f"{word_count - idx} trailing token(s) after D3DSIO_END",
                    idx,
                )
            if samplers != sampled:
                raise D3D9ShaderError("ERR_UNSUPPORTED_OP", "unused 2D sampler", op_idx)
            if is_ps:
                if oc0_wmask != 0xF:
                    raise D3D9ShaderError("ERR_OUTPUT", "ps_2_0 shader must write oC0.xyzw", op_idx)
            else:
                if opos_wmask != 0xF:
                    raise D3D9ShaderError("ERR_OUTPUT", "vs_2_0 shader must write oPos.xyzw", op_idx)
            runtime_const_mask = const_read_mask & ~def_const_mask
            if bin(runtime_const_mask).count("1") > MAX_PACKED_CONSTS:
                raise D3D9ShaderError(
                    "ERR_CONST_RANGE",
                    f"runtime constant count exceeds max {MAX_PACKED_CONSTS}",
                    op_idx,
                )
            raw_bytes = struct.pack(f"<{len(words)}I", *words)
            return D3D9ShaderProgram(
                stage=stage,
                version_token=ver,
                words=words,
                sha256_hex=sha256(raw_bytes).hexdigest(),
                decls=tuple(decls),
                defs=defs,
                insns=tuple(insns),
                input_mask=input_mask,
                output_mask=output_mask,
                const_read_mask=const_read_mask,
                def_const_mask=def_const_mask,
                runtime_const_mask=runtime_const_mask,
                temp_mask=temp_mask,
                sampler_mask=sampled,
                vs_vreg_semantic=vs_vreg_semantic,
                comments_skipped=comments_skipped,
            )

        op = tok & OP_MASK
        if op == OP_COMMENT:
            if (tok & PARAM_BIT) != 0:
                raise D3D9ShaderError("ERR_SYNTAX", "bit 31 set on D3DSIO_COMMENT", op_idx)
            cwords = (tok & COMMENT_MASK) >> COMMENT_SHIFT
            if cwords > word_count - idx:
                raise D3D9ShaderError("ERR_TRUNCATED", "comment length exceeds stream", op_idx)
            idx += cwords
            comments_skipped += 1
            continue

        if (tok & INST_RSVD_MASK) != 0:
            raise D3D9ShaderError(
                "ERR_MODIFIER",
                f"disallowed instruction flags (co-issue/predicated/reserved) 0x{tok:08X}",
                op_idx,
            )

        inst_len = (tok & INSTLEN_MASK) >> INSTLEN_SHIFT
        ctrl = tok & CTRL_MASK
        if inst_len > word_count - idx:
            raise D3D9ShaderError("ERR_TRUNCATED", "instruction operands exceed stream", op_idx)

        if op == OP_NOP:
            if inst_len != 0 or ctrl != 0:
                raise D3D9ShaderError("ERR_SYNTAX", "malformed nop token", op_idx)
            continue

        if ctrl != 0:
            raise D3D9ShaderError(
                "ERR_MODIFIER",
                f"unsupported opcode-specific control bits 0x{ctrl:08X} on opcode 0x{op:04X}",
                op_idx,
            )

        if insn_total >= MAX_INSNS:
            raise D3D9ShaderError(
                "ERR_TRUNCATED", f"instruction count exceeds max {MAX_INSNS}", op_idx
            )
        insn_total += 1

        if op == OP_DCL:
            if in_body or inst_len != 2:
                raise D3D9ShaderError("ERR_SYNTAX", "dcl must appear before body with len=2", op_idx)
            dcl_tok = words[idx]
            dst_tok = words[idx + 1]
            idx += 2
            if (dcl_tok & PARAM_BIT) == 0:
                raise D3D9ShaderError("ERR_SYNTAX", "dcl semantic token missing bit 31", op_idx + 1)

            if is_ps:
                if dcl_tok == 0x90000000 and dst_tok in (0xa00f0800, 0xa00f0801):
                    bit = 1 << (dst_tok & 1)
                    if samplers & bit:
                        raise D3D9ShaderError("ERR_SYNTAX", "duplicate sampler", op_idx)
                    samplers |= bit
                    continue
                if dcl_tok != PARAM_BIT:
                    raise D3D9ShaderError(
                        "ERR_UNSUPPORTED_OP",
                        f"sampler/texture dcl 0x{dcl_tok:08X} outside the 2D sampler profile",
                        op_idx + 1,
                    )
                dst = _check_dst_bits(dst_tok, DSTMOD_PP | DSTMOD_CENTROID, op_idx + 2)
                centroid = bool(dst_tok & DSTMOD_CENTROID)
                if dst.reg_type == RT_TEXTURE and dst.reg_num < 2 and dst.write_mask & 3 == 3 and not centroid:
                    coords_xy |= 1 << dst.reg_num
                if dst.reg_type == RT_INPUT and dst.reg_num == 0:
                    if input_mask & PS_IN_COLOR0:
                        raise D3D9ShaderError("ERR_SYNTAX", "duplicate dcl v0", op_idx)
                    input_mask |= PS_IN_COLOR0
                    decls.append(D3D9Decl(RT_INPUT, 0, "COLOR0", PS_IN_COLOR0, dst.write_mask, centroid))
                elif dst.reg_type == RT_TEXTURE and dst.reg_num == 0:
                    if input_mask & PS_IN_TEX0:
                        raise D3D9ShaderError("ERR_SYNTAX", "duplicate dcl t0", op_idx)
                    input_mask |= PS_IN_TEX0
                    decls.append(D3D9Decl(RT_TEXTURE, 0, "TEXCOORD0", PS_IN_TEX0, dst.write_mask, centroid))
                elif dst.reg_type == RT_TEXTURE and dst.reg_num == 1:
                    if input_mask & PS_IN_TEX1:
                        raise D3D9ShaderError("ERR_SYNTAX", "duplicate dcl t1", op_idx)
                    input_mask |= PS_IN_TEX1
                    decls.append(D3D9Decl(RT_TEXTURE, 1, "TEXCOORD1", PS_IN_TEX1, dst.write_mask, centroid))
                else:
                    raise D3D9ShaderError(
                        "ERR_REGISTER",
                        f"unsupported PS dcl target regtype={dst.reg_type} reg={dst.reg_num}",
                        op_idx + 2,
                    )
            else:
                if (dcl_tok & ~0x800F001F) != 0:
                    raise D3D9ShaderError(
                        "ERR_SYNTAX", f"reserved bits set in VS dcl token 0x{dcl_tok:08X}", op_idx + 1
                    )
                usage = dcl_tok & 0x1F
                usage_idx = (dcl_tok >> 16) & 0xF
                key = (usage, usage_idx)
                if key not in SUPPORTED_VS_USAGES:
                    raise D3D9ShaderError(
                        "ERR_UNSUPPORTED_OP",
                        f"unsupported VS input usage={usage} index={usage_idx}",
                        op_idx + 1,
                    )
                sem_name, in_bit = SUPPORTED_VS_USAGES[key]
                dst = _check_dst_bits(dst_tok, DSTMOD_PP, op_idx + 2)
                if dst.reg_type != RT_INPUT or dst.reg_num >= 16:
                    raise D3D9ShaderError("ERR_REGISTER", "VS dcl must target v0..v15", op_idx + 2)
                if dst.reg_num in vs_vreg_semantic:
                    raise D3D9ShaderError("ERR_SYNTAX", f"duplicate VS dcl v{dst.reg_num}", op_idx)
                if input_mask & in_bit:
                    raise D3D9ShaderError("ERR_SYNTAX", f"duplicate VS semantic {sem_name}", op_idx)
                vs_vreg_semantic[dst.reg_num] = sem_name
                input_mask |= in_bit
                decls.append(D3D9Decl(RT_INPUT, dst.reg_num, sem_name, in_bit, dst.write_mask, False))
            continue

        if op == OP_DEF:
            if in_body or inst_len != 5:
                raise D3D9ShaderError("ERR_SYNTAX", "def must appear before body with len=5", op_idx)
            dst_tok = words[idx]
            dst = _check_dst_bits(dst_tok, 0, op_idx + 1)
            if dst.write_mask != 0xF:
                raise D3D9ShaderError("ERR_MODIFIER", "def requires full .xyzw mask", op_idx + 1)
            if dst.reg_type != RT_CONST or dst.reg_num >= MAX_CONSTS:
                raise D3D9ShaderError("ERR_REGISTER", "def must target c0..c31", op_idx + 1)
            if dst.reg_num in defs:
                raise D3D9ShaderError("ERR_REGISTER", f"duplicate def c{dst.reg_num}", op_idx)
            raw_bits = (words[idx + 1], words[idx + 2], words[idx + 3], words[idx + 4])
            for c, bits in enumerate(raw_bits):
                if not _f32_bits_is_finite(bits):
                    raise D3D9ShaderError(
                        "ERR_NONFINITE", f"non-finite float 0x{bits:08X} in def c{dst.reg_num}.{CHAN_CHARS[c]}", op_idx + 2 + c
                    )
            vals = tuple(_u32_to_f32(b) for b in raw_bits)
            defs[dst.reg_num] = D3D9Def(dst.reg_num, raw_bits, vals)  # type: ignore[arg-type]
            def_const_mask |= 1 << dst.reg_num
            idx += 5
            continue

        in_body = True

        if op in UNARY_OPS:
            if inst_len != 2:
                raise D3D9ShaderError("ERR_SYNTAX", f"{OP_NAMES[op]} requires len=2", op_idx)
            dst = validate_alu_dst(op, words[idx], idx)
            s0 = validate_alu_src(words[idx + 1], idx + 1)
            insns.append(D3D9Insn(op, OP_NAMES[op], dst, (s0,), op_idx))
            idx += 2
        elif op in BINARY_OPS:
            if inst_len != 3:
                raise D3D9ShaderError("ERR_SYNTAX", f"{OP_NAMES[op]} requires len=3", op_idx)
            dst = validate_alu_dst(op, words[idx], idx)
            s0 = validate_alu_src(words[idx + 1], idx + 1)
            s1 = validate_alu_src(words[idx + 2], idx + 2)
            insns.append(D3D9Insn(op, OP_NAMES[op], dst, (s0, s1), op_idx))
            idx += 3
        elif op in VS_ONLY_BINARY_OPS:
            if is_ps:
                raise D3D9ShaderError("ERR_UNSUPPORTED_OP", f"{OP_NAMES[op]} is VS-only", op_idx)
            if inst_len != 3:
                raise D3D9ShaderError("ERR_SYNTAX", f"{OP_NAMES[op]} requires len=3", op_idx)
            dst = validate_alu_dst(op, words[idx], idx)
            s0 = validate_alu_src(words[idx + 1], idx + 1)
            s1 = validate_alu_src(words[idx + 2], idx + 2)
            insns.append(D3D9Insn(op, OP_NAMES[op], dst, (s0, s1), op_idx))
            idx += 3
        elif op in MATRIX_SPECS:
            if inst_len != 3:
                raise D3D9ShaderError("ERR_SYNTAX", f"{OP_NAMES[op]} requires len=3", op_idx)
            rows, _ = MATRIX_SPECS[op]
            dst = validate_alu_dst(op, words[idx], idx)
            s0 = validate_alu_src(words[idx + 1], idx + 1)
            s1 = validate_matrix_src(words[idx + 2], rows, idx + 2)
            insns.append(D3D9Insn(op, OP_NAMES[op], dst, (s0, s1), op_idx))
            idx += 3
        elif op == OP_MAD:
            if inst_len != 4:
                raise D3D9ShaderError("ERR_SYNTAX", "mad requires len=4", op_idx)
            dst = validate_alu_dst(op, words[idx], idx)
            s0 = validate_alu_src(words[idx + 1], idx + 1)
            s1 = validate_alu_src(words[idx + 2], idx + 2)
            s2 = validate_alu_src(words[idx + 3], idx + 3)
            insns.append(D3D9Insn(op, OP_NAMES[op], dst, (s0, s1, s2), op_idx))
            idx += 4
        elif op in PS_ONLY_TERNARY_OPS:
            if not is_ps:
                raise D3D9ShaderError("ERR_UNSUPPORTED_OP", f"{OP_NAMES[op]} is PS-only", op_idx)
            if inst_len != 4:
                raise D3D9ShaderError("ERR_SYNTAX", f"{OP_NAMES[op]} requires len=4", op_idx)
            dst = validate_alu_dst(op, words[idx], idx)
            s0 = validate_alu_src(words[idx + 1], idx + 1)
            s1 = validate_alu_src(words[idx + 2], idx + 2)
            s2 = validate_alu_src(words[idx + 3], idx + 3)
            insns.append(D3D9Insn(op, OP_NAMES[op], dst, (s0, s1, s2), op_idx))
            idx += 4
        elif op == OP_SINCOS:
            if inst_len != 4:
                raise D3D9ShaderError("ERR_SYNTAX", "SM 2.0 sincos requires len=4", op_idx)
            if (words[idx] & 0x000C0000) != 0:
                raise D3D9ShaderError("ERR_MODIFIER", "sincos dst write mask must be .x, .y, or .xy", idx)
            dst = validate_alu_dst(op, words[idx], idx)
            s0 = validate_alu_src(words[idx + 1], idx + 1)
            s1 = validate_alu_src(words[idx + 2], idx + 2)
            s2 = validate_alu_src(words[idx + 3], idx + 3)
            insns.append(D3D9Insn(op, OP_NAMES[op], dst, (s0, s1, s2), op_idx))
            idx += 4
        elif op == OP_TEX:
            if not is_ps or inst_len != 3:
                raise D3D9ShaderError("ERR_UNSUPPORTED_OP", "expected ps_2_0 texld rN,tN,sN", op_idx)
            dest, coord, sampler = words[idx:idx + 3]
            if (not 0x800f0000 <= dest < 0x800f0000 + MAX_TEMPS
                    or coord not in (0xb0e40000, 0xb0e40001) or not (coords_xy & (1 << (coord & 1)))
                    or sampler not in (0xa0e40800, 0xa0e40801) or not (samplers & (1 << (sampler & 1)))):
                raise D3D9ShaderError("ERR_UNSUPPORTED_OP", "unsupported texld operands", op_idx)
            sampled |= 1 << (sampler & 1)
            dst = validate_alu_dst(op, dest, idx)
            srcs = (validate_alu_src(coord, idx + 1), _check_src_bits(sampler, idx + 2))
            insns.append(D3D9Insn(op, "texld", dst, srcs, op_idx))
            idx += 3
        elif op == OP_TEXKILL:
            raise D3D9ShaderError(
                "ERR_UNSUPPORTED_OP",
                "texkill/discard unsupported on opaque G15C render pipeline",
                op_idx,
            )
        else:
            raise D3D9ShaderError(
                "ERR_UNSUPPORTED_OP", f"unsupported D3D9 opcode 0x{op:04X}", op_idx
            )

    raise D3D9ShaderError("ERR_TRUNCATED", "missing D3DSIO_END terminator")


# ---- Disassembler ----

def _fmt_reg(stage: str, rt: int, rn: int) -> str:
    if rt == RT_TEMP:
        return f"r{rn}"
    if rt == RT_CONST:
        return f"c{rn}"
    if rt == RT_INPUT:
        return f"v{rn}"
    if rt == RT_SAMPLER:
        return f"s{rn}"
    if rt == RT_TEXTURE:
        return f"t{rn}" if stage == "ps" else f"a{rn}"
    if rt == RT_RASTOUT:
        return {0: "oPos", 1: "oFog", 2: "oPts"}.get(rn, f"oRast{rn}")
    if rt == RT_ATTROUT:
        return f"oD{rn}"
    if rt == RT_TEXCRDOUT:
        return f"oT{rn}"
    if rt == RT_COLOROUT:
        return f"oC{rn}"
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


def _fmt_src(stage: str, src: SrcOperand) -> str:
    base = _fmt_reg(stage, src.reg_type, src.reg_num) + _fmt_swizzle(src.swizzle)
    mod = SRCMOD_NAMES[src.src_mod]
    if mod == "none":
        return base
    if mod == "neg":
        return f"-{base}"
    if mod == "abs":
        return f"abs({base})"
    if mod == "absneg":
        return f"-abs({base})"
    return f"{base}_{mod}"


def disassemble_d3d9(prog: D3D9ShaderProgram) -> str:
    """Return canonical human-readable D3D9 SM 2.0 assembly for a validated shader."""
    lines: list[str] = [f"{prog.stage}_2_0"]
    lines.extend(f"dcl_2d s{i}" for i in range(2) if prog.sampler_mask & (1 << i))
    for d in prog.decls:
        if prog.stage == "vs":
            sem = d.semantic.lower()
            lines.append(f"dcl_{sem} v{d.reg_num}{_fmt_wmask(d.write_mask)}")
        else:
            rname = _fmt_reg("ps", d.reg_type, d.reg_num)
            cent = "_centroid" if d.centroid else ""
            lines.append(f"dcl{cent} {rname}{_fmt_wmask(d.write_mask)}")
    for rn in sorted(prog.defs):
        df = prog.defs[rn]
        vals = ", ".join(f"{v:.8g}" for v in df.values)
        lines.append(f"def c{rn}, {vals}")
    for ins in prog.insns:
        sat = "_sat" if ins.dst.saturate else ""
        pp = "_pp" if ins.dst.partial_precision else ""
        dst_s = _fmt_reg(prog.stage, ins.dst.reg_type, ins.dst.reg_num) + _fmt_wmask(ins.dst.write_mask)
        srcs_s = ", ".join(_fmt_src(prog.stage, s) for s in ins.srcs)
        lines.append(f"{ins.mnemonic}{sat}{pp} {dst_s}, {srcs_s}")
    lines.append("end")
    return "\n".join(lines) + "\n"


# ---- Real C Header Ingestion (tools/d3dprobe/g7d3d_abi.h) ----

def _strip_c_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    return text


def extract_c_u32_array(header_path: Path, symbol_name: str) -> tuple[int, ...]:
    """Extract a declared static/const uint32_t C array directly from a header."""
    raw = header_path.read_text(encoding="utf-8")
    clean = _strip_c_comments(raw)
    pat = re.compile(
        rf"uint32_t\s+{re.escape(symbol_name)}\s*\[\s*(\d+)\s*\]\s*=\s*\{{([^}}]+)\}}\s*;",
        re.S,
    )
    m = pat.search(clean)
    if not m:
        raise D3D9ShaderError(
            "ERR_INGEST", f"could not locate uint32_t {symbol_name}[N] in {header_path}"
        )
    declared_len = int(m.group(1))
    body = m.group(2)
    items = [tok.strip() for tok in body.split(",") if tok.strip()]
    words: list[int] = []
    for tok in items:
        tok_clean = re.sub(r"[uUlL]+$", "", tok)
        try:
            val = int(tok_clean, 0)
        except ValueError as exc:
            raise D3D9ShaderError(
                "ERR_INGEST", f"invalid integer literal {tok!r} in {symbol_name}"
            ) from exc
        if val < 0 or val > 0xFFFFFFFF:
            raise D3D9ShaderError(
                "ERR_INGEST", f"out-of-range uint32 literal {tok!r} in {symbol_name}"
            )
        words.append(val)
    if len(words) != declared_len:
        raise D3D9ShaderError(
            "ERR_INGEST",
            f"{symbol_name} declared length {declared_len} != extracted count {len(words)}",
        )
    return tuple(words)


def load_d3dprobe_shaders(
    d3dprobe_abi_h: Path,
) -> tuple[D3D9ShaderProgram, D3D9ShaderProgram, str]:
    """Ingest and validate the real VS/PS SM 2.0 streams from tools/d3dprobe/g7d3d_abi.h."""
    hdr_sha = sha256(d3dprobe_abi_h.read_bytes()).hexdigest()
    vs_words = extract_c_u32_array(d3dprobe_abi_h, "g7d3d_vs20_bytecode")
    ps_words = extract_c_u32_array(d3dprobe_abi_h, "g7d3d_ps20_bytecode")
    vs_prog = decode_d3d9_tokens(vs_words, expected_stage="vs")
    ps_prog = decode_d3d9_tokens(ps_words, expected_stage="ps")
    return vs_prog, ps_prog, hdr_sha


# ---- D3D9 SM 2.0 Reference Float32 Evaluator (for E2E mathematical cross-check) ----

def _f32(x: float) -> float:
    return struct.unpack("<f", struct.pack("<f", x))[0]


def _eval_apply_srcmod(v: float, mod: int) -> float:
    if mod == 0x0:
        return v
    if mod == 0x1:
        return _f32(-v)
    if mod == 0x2:
        return _f32(v - 0.5)
    if mod == 0x3:
        return _f32(-(v - 0.5))
    if mod == 0x4:
        return _f32(2.0 * (v - 0.5))
    if mod == 0x5:
        return _f32(-2.0 * (v - 0.5))
    if mod == 0x6:
        return _f32(1.0 - v)
    if mod == 0x7:
        return _f32(2.0 * v)
    if mod == 0x8:
        return _f32(-2.0 * v)
    if mod == 0xB:
        return _f32(abs(v))
    if mod == 0xC:
        return _f32(-abs(v))
    raise D3D9ShaderError("ERR_MODIFIER", f"unsupported srcmod {mod}")


def _eval_sat(v: float) -> float:
    if math.isnan(v) or v <= 0.0:
        return 0.0
    if v >= 1.0:
        return 1.0
    return _f32(v)


def evaluate_d3d9_program(
    prog: D3D9ShaderProgram,
    *,
    inputs: dict[str, tuple[float, float, float, float]],
    consts: dict[int, tuple[float, float, float, float]] | None = None,
    images: dict[int, tuple[int, int, Sequence[int]]] | None = None,
) -> dict[str, tuple[float, float, float, float]]:
    """Reference D3D9 SM 2.0 evaluator matching exact D3D9 operand semantics."""
    consts = consts or {}
    temps: list[list[float]] = [[0.0, 0.0, 0.0, 0.0] for _ in range(MAX_TEMPS)]
    outputs: dict[str, list[float]] = {
        "oPos": [0.0, 0.0, 0.0, 0.0],
        "oD0": [0.0, 0.0, 0.0, 0.0],
        "oT0": [0.0, 0.0, 0.0, 0.0],
        "oT1": [0.0, 0.0, 0.0, 0.0],
        "oC0": [0.0, 0.0, 0.0, 0.0],
    }

    def read_reg(rt: int, rn: int) -> tuple[float, float, float, float]:
        if rt == RT_TEMP:
            t = temps[rn]
            return (t[0], t[1], t[2], t[3])
        if rt == RT_CONST:
            if rn in prog.defs:
                return prog.defs[rn].values
            return consts.get(rn, (0.0, 0.0, 0.0, 0.0))
        if prog.stage == "vs" and rt == RT_INPUT:
            sem = prog.vs_vreg_semantic[rn]
            return inputs.get(sem, (0.0, 0.0, 0.0, 1.0))
        if prog.stage == "ps" and rt == RT_INPUT and rn == 0:
            return inputs.get("COLOR0", (0.0, 0.0, 0.0, 1.0))
        if prog.stage == "ps" and rt == RT_TEXTURE and rn in (0, 1):
            return inputs.get(f"TEXCOORD{rn}", (0.0, 0.0, 0.0, 1.0))
        raise D3D9ShaderError("ERR_REGISTER", f"unreadable reg ({rt}, {rn})")

    def read_src(src: SrcOperand, reg_offset: int = 0) -> list[float]:
        base = read_reg(src.reg_type, src.reg_num + reg_offset)
        return [_eval_apply_srcmod(_f32(base[c]), src.src_mod) for c in src.swizzle]

    def write_dst(dst: DstOperand, val: Sequence[float]) -> None:
        if dst.reg_type == RT_TEMP:
            target = temps[dst.reg_num]
        elif dst.reg_type == RT_RASTOUT and dst.reg_num == 0:
            target = outputs["oPos"]
        elif dst.reg_type == RT_ATTROUT and dst.reg_num == 0:
            target = outputs["oD0"]
        elif dst.reg_type == RT_TEXCRDOUT and dst.reg_num == 0:
            target = outputs["oT0"]
        elif dst.reg_type == RT_TEXCRDOUT and dst.reg_num == 1:
            target = outputs["oT1"]
        elif dst.reg_type == RT_COLOROUT and dst.reg_num == 0:
            target = outputs["oC0"]
        else:
            raise D3D9ShaderError("ERR_REGISTER", f"unwritable dst ({dst.reg_type}, {dst.reg_num})")
        for c in range(4):
            if dst.write_mask & (1 << c):
                v = _f32(val[c])
                target[c] = _eval_sat(v) if dst.saturate else v

    flt_max = 3.402823466e38

    def safe_rcp(x: float) -> float:
        return flt_max if x == 0.0 else _f32(1.0 / x)

    def safe_rsq(x: float) -> float:
        ax = max(abs(x), 1e-30)
        return _f32(1.0 / math.sqrt(ax))

    def safe_log2(x: float) -> float:
        return _f32(math.log2(max(abs(x), 1e-30)))

    def safe_exp2(x: float) -> float:
        return _f32(math.pow(2.0, max(-126.0, min(127.0, x))))

    for ins in prog.insns:
        op = ins.opcode
        if op == OP_TEX:
            slot = ins.srcs[1].reg_num
            if not images or slot not in images:
                raise D3D9ShaderError("ERR_SAMPLER_STATE", "missing point image")
            width, height, pixels = images[slot]
            if width not in (1, 2, 4, 8, 16) or height not in (1, 2, 4, 8, 16) or len(pixels) != width * height:
                raise D3D9ShaderError("ERR_SAMPLER_STATE", "invalid point image")
            u, v = read_src(ins.srcs[0])[:2]
            x = min(int(_eval_sat(u) * width), width - 1)
            y = min(int(_eval_sat(v) * height), height - 1)
            argb = pixels[y * width + x]
            res = [_f32(((argb >> shift) & 255) / 255.0) for shift in (16, 8, 0, 24)]
        elif op == OP_MOV:
            res = read_src(ins.srcs[0])
        elif op == OP_ADD:
            a, b = read_src(ins.srcs[0]), read_src(ins.srcs[1])
            res = [_f32(a[i] + b[i]) for i in range(4)]
        elif op == OP_SUB:
            a, b = read_src(ins.srcs[0]), read_src(ins.srcs[1])
            res = [_f32(a[i] - b[i]) for i in range(4)]
        elif op == OP_MUL:
            a, b = read_src(ins.srcs[0]), read_src(ins.srcs[1])
            res = [_f32(a[i] * b[i]) for i in range(4)]
        elif op == OP_MAD:
            a, b, c = read_src(ins.srcs[0]), read_src(ins.srcs[1]), read_src(ins.srcs[2])
            res = [_f32(a[i] * b[i] + c[i]) for i in range(4)]
        elif op == OP_DP3:
            a, b = read_src(ins.srcs[0]), read_src(ins.srcs[1])
            d = _f32(a[0] * b[0] + a[1] * b[1] + a[2] * b[2])
            res = [d, d, d, d]
        elif op == OP_DP4:
            a, b = read_src(ins.srcs[0]), read_src(ins.srcs[1])
            d = _f32(a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3])
            res = [d, d, d, d]
        elif op == OP_DP2ADD:
            a, b, c = read_src(ins.srcs[0]), read_src(ins.srcs[1]), read_src(ins.srcs[2])
            d = _f32(a[0] * b[0] + a[1] * b[1] + c[0])
            res = [d, d, d, d]
        elif op == OP_MIN:
            a, b = read_src(ins.srcs[0]), read_src(ins.srcs[1])
            res = [min(a[i], b[i]) for i in range(4)]
        elif op == OP_MAX:
            a, b = read_src(ins.srcs[0]), read_src(ins.srcs[1])
            res = [max(a[i], b[i]) for i in range(4)]
        elif op == OP_SLT:
            a, b = read_src(ins.srcs[0]), read_src(ins.srcs[1])
            res = [1.0 if a[i] < b[i] else 0.0 for i in range(4)]
        elif op == OP_SGE:
            a, b = read_src(ins.srcs[0]), read_src(ins.srcs[1])
            res = [1.0 if a[i] >= b[i] else 0.0 for i in range(4)]
        elif op == OP_LRP:
            a, b, c = read_src(ins.srcs[0]), read_src(ins.srcs[1]), read_src(ins.srcs[2])
            res = [_f32(a[i] * (b[i] - c[i]) + c[i]) for i in range(4)]
        elif op == OP_CMP:
            a, b, c = read_src(ins.srcs[0]), read_src(ins.srcs[1]), read_src(ins.srcs[2])
            res = [b[i] if a[i] >= 0.0 else c[i] for i in range(4)]
        elif op == OP_FRC:
            a = read_src(ins.srcs[0])
            res = [_f32(a[i] - math.floor(a[i])) for i in range(4)]
        elif op == OP_ABS:
            a = read_src(ins.srcs[0])
            res = [_f32(abs(a[i])) for i in range(4)]
        elif op == OP_RCP:
            a = read_src(ins.srcs[0])
            res = [safe_rcp(a[i]) for i in range(4)]
        elif op == OP_RSQ:
            a = read_src(ins.srcs[0])
            res = [safe_rsq(a[i]) for i in range(4)]
        elif op == OP_EXP:
            a = read_src(ins.srcs[0])
            res = [safe_exp2(a[i]) for i in range(4)]
        elif op == OP_LOG:
            a = read_src(ins.srcs[0])
            res = [safe_log2(a[i]) for i in range(4)]
        elif op == OP_POW:
            a, b = read_src(ins.srcs[0]), read_src(ins.srcs[1])
            res = [safe_exp2(_f32(b[i] * safe_log2(a[i]))) for i in range(4)]
        elif op == OP_NRM:
            a = read_src(ins.srcs[0])
            inv = safe_rsq(_f32(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]))
            res = [_f32(a[i] * inv) for i in range(4)]
        elif op == OP_CRS:
            a, b = read_src(ins.srcs[0]), read_src(ins.srcs[1])
            res = [
                _f32(a[1] * b[2] - a[2] * b[1]),
                _f32(a[2] * b[0] - a[0] * b[2]),
                _f32(a[0] * b[1] - a[1] * b[0]),
                0.0,
            ]
        elif op == OP_SINCOS:
            a = read_src(ins.srcs[0])
            res = [_f32(math.cos(a[0])), _f32(math.sin(a[0])), 0.0, 0.0]
        elif op in MATRIX_SPECS:
            rows, dot_len = MATRIX_SPECS[op]
            a = read_src(ins.srcs[0])
            res = [0.0, 0.0, 0.0, 0.0]
            for r in range(rows):
                row_v = read_src(ins.srcs[1], reg_offset=r)
                d = a[0] * row_v[0] + a[1] * row_v[1] + a[2] * row_v[2]
                if dot_len == 4:
                    d += a[3] * row_v[3]
                res[r] = _f32(d)
        else:
            raise D3D9ShaderError("ERR_UNSUPPORTED_OP", f"cannot evaluate op 0x{op:04X}")
        write_dst(ins.dst, res)

    if prog.stage == "vs":
        out = {"oPos": tuple(outputs["oPos"])}
        if prog.output_mask & VS_OUT_COLOR0:
            out["oD0"] = tuple(outputs["oD0"])
        if prog.output_mask & VS_OUT_TEX0:
            out["oT0"] = tuple(outputs["oT0"])
        if prog.output_mask & VS_OUT_TEX1:
            out["oT1"] = tuple(outputs["oT1"])
        return out  # type: ignore[return-value]
    return {"oC0": tuple(outputs["oC0"])}  # type: ignore[return-value]


# ---- Small D3D9 SM 2.0 Token Encoder Helpers (for building valid/negative fixtures) ----

def enc_op(opcode: int, inst_len: int, ctrl: int = 0, flags: int = 0) -> int:
    return (
        (opcode & OP_MASK)
        | ((ctrl & 0xFF) << 16)
        | ((inst_len & 0xF) << INSTLEN_SHIFT)
        | (flags & INST_RSVD_MASK)
    )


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
    tok = enc_reg_bits(reg_type, reg_num) | ((wmask & 0xF) << 16)
    if sat:
        tok |= DSTMOD_SAT
    if pp:
        tok |= DSTMOD_PP
    if centroid:
        tok |= DSTMOD_CENTROID
    if dstshift:
        tok |= (dstshift & 0xF) << 24
    if relative:
        tok |= ADDRMODE_MASK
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
        tok |= ADDRMODE_MASK
    return tok


def enc_dcl_vs(usage: int, usage_idx: int, vreg: int, wmask: int = 0xF) -> list[int]:
    dcl_tok = PARAM_BIT | (usage & 0x1F) | ((usage_idx & 0xF) << 16)
    return [enc_op(OP_DCL, 2), dcl_tok, enc_dst(RT_INPUT, vreg, wmask)]


def enc_dcl_ps(reg_type: int, reg_num: int, wmask: int = 0xF) -> list[int]:
    return [enc_op(OP_DCL, 2), PARAM_BIT, enc_dst(reg_type, reg_num, wmask)]


def enc_def(c_reg: int, x: float, y: float, z: float, w: float) -> list[int]:
    return [
        enc_op(OP_DEF, 5),
        enc_dst(RT_CONST, c_reg, 0xF),
        _f32_to_u32(x),
        _f32_to_u32(y),
        _f32_to_u32(z),
        _f32_to_u32(w),
    ]


def enc_comment(payload_words: Iterable[int]) -> list[int]:
    pw = [int(w) & 0xFFFFFFFF for w in payload_words]
    hdr = OP_COMMENT | ((len(pw) & 0x7FFF) << COMMENT_SHIFT)
    return [hdr, *pw]
