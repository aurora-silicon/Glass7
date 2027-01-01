#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Direct3D 9 SM 2.0 / 2.a / 2.b / 3.0 -> Apple Metal Shading Language (MSL 2.4+).

Targets Glass7's render3d_metal binding ABI:
  - Vertex function `g7_sm3_vs`:
      * `G7Sm3VsIn in [[stage_in]]` with canonical D3D9 semantic attribute slots
        (0=POSITION0, 1=NORMAL0, 2=COLOR0, 3=COLOR1, 4..11=TEXCOORD0..7,
         12=TANGENT0, 13=BINORMAL0, 14=BLENDWEIGHT0, 15=BLENDINDICES0, ...).
      * `constant G7Sm3VsConsts &cb [[buffer(16)]]` (leaving buffer(0..15) free
        for D3D9 SetStreamSource vertex streams 0..15).
      * Optional vertex textures `[[texture(0..3)]]` & `[[sampler(0..3)]]` for
        SM 3.0 vertex texture fetch (`texldl`).
  - Fragment function `g7_sm3_ps`:
      * `G7Sm3StageIO in [[stage_in]]` matched strictly by (D3DDECLUSAGE, index)
        via `[[user(locN)]]`.
      * `constant G7Sm3PsConsts &cb [[buffer(0)]]`.
      * Up to 8 textures `[[texture(0..7)]]` (texture2d/texturecube/texture3d)
        paired with `[[sampler(0..7)]]`.
      * Special SM 3.0 registers: `vPos` (from `in.pos.xy - 0.5f`), `vFace`
        (from `[[front_facing]]`), `oDepth` (`[[depth(any)]]`), MRT `oC0..oC3`
        (`[[color(0..3)]]`), `texkill` (`discard_fragment()`), `dsx`/`dsy`
        (`dfdx`/`dfdy`).
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Sequence

from .d3d9_sm3_bc import (
    CHAN_CHARS,
    CMP_EQ,
    CMP_GE,
    CMP_GT,
    CMP_LE,
    CMP_LT,
    CMP_NE,
    D3D9SM3Error,
    MATRIX_SPECS,
    MAX_MRT_OUTPUTS,
    MISC_VFACE,
    MISC_VPOS,
    OP_ABS,
    OP_ADD,
    OP_BREAK,
    OP_BREAKC,
    OP_BREAKP,
    OP_CALL,
    OP_CALLNZ,
    OP_CMP,
    OP_CND,
    OP_CRS,
    OP_DP2ADD,
    OP_DP3,
    OP_DP4,
    OP_DST,
    OP_DSX,
    OP_DSY,
    OP_ELSE,
    OP_ENDIF,
    OP_ENDLOOP,
    OP_ENDREP,
    OP_EXP,
    OP_EXPP,
    OP_FRC,
    OP_IF,
    OP_IFC,
    OP_LIT,
    OP_LOG,
    OP_LOGP,
    OP_LOOP,
    OP_LRP,
    OP_MAD,
    OP_MAX,
    OP_MIN,
    OP_MOV,
    OP_MOVA,
    OP_MUL,
    OP_NRM,
    OP_POW,
    OP_RCP,
    OP_REP,
    OP_RSQ,
    OP_SETP,
    OP_SGE,
    OP_SGN,
    OP_SINCOS,
    OP_SLT,
    OP_SUB,
    OP_TEX,
    OP_TEXKILL,
    OP_TEXLDD,
    OP_TEXLDL,
    PredicateOperand,
    RT_ADDR,
    RT_ATTROUT,
    RT_COLOROUT,
    RT_CONST,
    RT_DEPTHOUT,
    RT_INPUT,
    RT_LOOP,
    RT_MISCTYPE,
    RT_OUTPUT,
    RT_PREDICATE,
    RT_RASTOUT,
    RT_TEMP,
    RT_TEXTURE,
    SM3Insn,
    SM3LinkInfo,
    SM3ShaderProgram,
    SM3_MAX_LOOP_ITERS,
    SRCMOD_ABS,
    SRCMOD_ABSNEG,
    SRCMOD_BIAS,
    SRCMOD_BIASNEG,
    SRCMOD_COMP,
    SRCMOD_NEG,
    SRCMOD_NONE,
    SRCMOD_NOT,
    SRCMOD_SIGN,
    SRCMOD_SIGNNEG,
    SRCMOD_X2,
    SRCMOD_X2NEG,
    SrcOperand,
    TEXLD_BIAS,
    TEXLD_NORMAL,
    TEXLD_PROJECT,
    TEXTYPE_2D,
    TEXTYPE_CUBE,
    TEXTYPE_VOLUME,
    link_sm3_pair,
)

METAL_VS_CONST_BUFFER_INDEX = 16
METAL_PS_CONST_BUFFER_INDEX = 0

_CMP_OP: dict[int, str] = {
    CMP_GT: ">",
    CMP_EQ: "==",
    CMP_GE: ">=",
    CMP_LT: "<",
    CMP_NE: "!=",
    CMP_LE: "<=",
}

_MSL_TEX_TYPE: dict[int, str] = {
    TEXTYPE_2D: "texture2d<float>",
    TEXTYPE_CUBE: "texturecube<float>",
    TEXTYPE_VOLUME: "texture3d<float>",
}


@dataclass(frozen=True)
class SM3MslTranslation:
    link: SM3LinkInfo
    msl_source: str
    vs_entry: str
    ps_entry: str
    vs_const_buffer_index: int
    ps_const_buffer_index: int
    vs_attributes: tuple[tuple[str, int], ...]  # (semantic_name, attribute_index)
    vs_samplers: dict[int, str]
    ps_samplers: dict[int, str]
    mrt_mask: int
    writes_depth: bool
    uses_discard: bool
    y_flip: bool


def _f32_bits_msl(bits: int) -> str:
    return f"as_type<float>(0x{bits & 0xFFFFFFFF:08x}u)"


def _collect_all_ops(progs: Sequence[SM3ShaderProgram]) -> tuple[set[int], bool, bool]:
    ops: set[int] = set()
    has_sat = False
    has_proj = False
    for prog in progs:
        for seq in (prog.insns, *prog.subroutines.values()):
            for ins in seq:
                ops.add(ins.opcode)
                if ins.dst is not None and ins.dst.saturate:
                    has_sat = True
                if ins.opcode == OP_TEX and ins.ctrl == TEXLD_PROJECT:
                    has_proj = True
    return ops, has_sat, has_proj


def _msl_helpers(vs: SM3ShaderProgram, ps: SM3ShaderProgram) -> list[str]:
    ops, has_sat, has_proj = _collect_all_ops((vs, ps))
    helpers: list[str] = []
    if has_sat:
        helpers.append(
            "static inline float4 g7_sat(float4 x) {\n"
            "    return clamp(select(x, float4(0.0f), isnan(x)), float4(0.0f), float4(1.0f));\n"
            "}\n"
        )
    if has_proj:
        helpers.append(
            "static inline float g7_rcp_scalar(float x) {\n"
            "    return (x == 0.0f) ? 3.402823466e+38f : (1.0f / x);\n"
            "}\n"
        )
    if OP_RCP in ops:
        helpers.append(
            "static inline float4 g7_rcp(float4 x) {\n"
            "    return select(float4(1.0f) / x, float4(3.402823466e+38f), x == float4(0.0f));\n"
            "}\n"
        )
    if OP_RSQ in ops:
        helpers.append(
            "static inline float4 g7_rsq(float4 x) {\n"
            "    return rsqrt(max(abs(x), float4(1e-30f)));\n"
            "}\n"
        )
    if OP_LOG in ops or OP_LOGP in ops or OP_POW in ops or OP_LIT in ops:
        helpers.append(
            "static inline float4 g7_log2(float4 x) {\n"
            "    return log2(max(abs(x), float4(1e-30f)));\n"
            "}\n"
        )
    if OP_EXP in ops or OP_EXPP in ops or OP_POW in ops or OP_LIT in ops:
        helpers.append(
            "static inline float4 g7_exp2(float4 x) {\n"
            "    return exp2(clamp(x, float4(-126.0f), float4(127.0f)));\n"
            "}\n"
        )
    if OP_POW in ops:
        helpers.append(
            "static inline float4 g7_pow(float4 a, float4 b) {\n"
            "    return g7_exp2(b * g7_log2(a));\n"
            "}\n"
        )
    if OP_NRM in ops:
        helpers.append(
            "static inline float4 g7_nrm(float4 x) {\n"
            "    return x * rsqrt(max(dot(x.xyz, x.xyz), 1e-30f));\n"
            "}\n"
        )
    if OP_LIT in ops:
        helpers.append(
            "static inline float4 g7_lit(float4 x) {\n"
            "    float diff = max(x.x, 0.0f);\n"
            "    float p = clamp(x.w, -128.0f, 128.0f);\n"
            "    float spec = (x.x > 0.0f && x.y > 0.0f) ? exp2(clamp(p * log2(max(x.y, 1e-30f)), -126.0f, 127.0f)) : 0.0f;\n"
            "    return float4(1.0f, diff, spec, 1.0f);\n"
            "}\n"
        )
    return helpers


def _reg_var_name(prog: SM3ShaderProgram, rt: int, rn: int) -> str:
    if rt == RT_TEMP:
        return f"r{rn}"
    if rt == RT_INPUT:
        return f"v{rn}"
    if prog.stage == "ps" and rt == RT_TEXTURE:
        return f"t{rn}"
    if prog.stage == "ps" and rt == RT_MISCTYPE:
        return "vPos" if rn == MISC_VPOS else "vFace"
    if prog.stage == "ps" and rt == RT_COLOROUT:
        return f"oC{rn}"
    if prog.stage == "ps" and rt == RT_DEPTHOUT:
        return "oDepth"
    if prog.stage == "vs":
        if rt == RT_ADDR:
            return "a0"
        if rt == RT_RASTOUT:
            return {0: "oPos", 1: "oFog", 2: "oPts"}[rn]
        if rt == RT_ATTROUT:
            return f"oD{rn}"
        if rt == RT_OUTPUT:
            return f"o{rn}" if prog.major == 3 else f"oT{rn}"
    if rt == RT_PREDICATE:
        return "p0"
    raise D3D9SM3Error("ERR_REGISTER", f"untranslatable MSL register (rt={rt}, rn={rn})")


def _const_f_expr(prog: SM3ShaderProgram, src: SrcOperand, reg_offset: int = 0) -> str:
    base_num = src.reg_num + reg_offset
    if src.rel_addr is None:
        if base_num in prog.defs_f:
            df = prog.defs_f[base_num]
            return "float4(" + ", ".join(_f32_bits_msl(b) for b in df.raw_bits) + ")"
        return f"cb.c[{base_num}]"
    idx_var = f"a0.{CHAN_CHARS[src.rel_addr.component]}" if src.rel_addr.reg_type == RT_ADDR else "aL"
    idx_expr = f"({idx_var} + {base_num})" if base_num else idx_var
    return f"cb.c[clamp({idx_expr}, 0, {prog.max_consts - 1})]"


def _src_expr(prog: SM3ShaderProgram, src: SrcOperand, reg_offset: int = 0) -> str:
    if src.reg_type == RT_CONST:
        base = _const_f_expr(prog, src, reg_offset=reg_offset)
    elif src.reg_type == RT_LOOP:
        base = "float4(float(aL))"
    else:
        base = _reg_var_name(prog, src.reg_type, src.reg_num + reg_offset)
    swz = "".join(CHAN_CHARS[c] for c in src.swizzle)
    expr = f"({base}).{swz}"
    m = src.src_mod
    if m == SRCMOD_NONE:
        return expr
    if m == SRCMOD_NEG:
        return f"(-({expr}))"
    if m == SRCMOD_BIAS:
        return f"(({expr}) - float4(0.5f))"
    if m == SRCMOD_BIASNEG:
        return f"(-(({expr}) - float4(0.5f)))"
    if m == SRCMOD_SIGN:
        return f"(float4(2.0f) * (({expr}) - float4(0.5f)))"
    if m == SRCMOD_SIGNNEG:
        return f"(float4(-2.0f) * (({expr}) - float4(0.5f)))"
    if m == SRCMOD_COMP:
        return f"(float4(1.0f) - ({expr}))"
    if m == SRCMOD_X2:
        return f"(float4(2.0f) * ({expr}))"
    if m == SRCMOD_X2NEG:
        return f"(float4(-2.0f) * ({expr}))"
    if m == SRCMOD_ABS:
        return f"abs({expr})"
    if m == SRCMOD_ABSNEG:
        return f"(-abs({expr}))"
    raise D3D9SM3Error("ERR_MODIFIER", f"unsupported MSL ALU srcmod 0x{m:X}")


def _bool_expr(prog: SM3ShaderProgram, src: SrcOperand) -> str:
    rn = src.reg_num
    if rn in prog.defs_b:
        base = "true" if prog.defs_b[rn].value else "false"
    else:
        base = f"((cb.bc.x & {1 << rn}u) != 0u)"
    return f"(!({base}))" if src.src_mod == SRCMOD_NOT else base


def _int_expr(prog: SM3ShaderProgram, src: SrcOperand) -> str:
    rn = src.reg_num
    if rn in prog.defs_i:
        v = prog.defs_i[rn].values
        return f"int4({v[0]}, {v[1]}, {v[2]}, {v[3]})"
    return f"cb.ic[{rn}]"


def _pred_vec_expr(pred: PredicateOperand) -> str:
    swz = "".join(CHAN_CHARS[c] for c in pred.swizzle)
    base = f"(p0).{swz}"
    return f"(!({base}))" if pred.negated else base


def _emit_tex_rhs(prog: SM3ShaderProgram, ins: SM3Insn) -> str:
    coord_s = _src_expr(prog, ins.srcs[0])
    s_idx = ins.srcs[1].reg_num
    tex_type = prog.samplers[s_idx].tex_type
    tname = f"tex{s_idx}"
    sname = f"smp{s_idx}"

    if ins.opcode == OP_TEX:
        if ins.ctrl == TEXLD_NORMAL:
            c = f"({coord_s}).xy" if tex_type == TEXTYPE_2D else f"({coord_s}).xyz"
            return f"{tname}.sample({sname}, {c})"
        if ins.ctrl == TEXLD_PROJECT:
            inv_w = f"g7_rcp_scalar(({coord_s}).w)"
            if tex_type == TEXTYPE_2D:
                return f"{tname}.sample({sname}, ({coord_s}).xy * {inv_w})"
            return f"{tname}.sample({sname}, ({coord_s}).xyz * {inv_w})"
        if ins.ctrl == TEXLD_BIAS:
            c = f"({coord_s}).xy" if tex_type == TEXTYPE_2D else f"({coord_s}).xyz"
            return f"{tname}.sample({sname}, {c}, bias(({coord_s}).w))"
    if ins.opcode == OP_TEXLDL:
        c = f"({coord_s}).xy" if tex_type == TEXTYPE_2D else f"({coord_s}).xyz"
        return f"{tname}.sample({sname}, {c}, level(({coord_s}).w))"
    if ins.opcode == OP_TEXLDD:
        ddx_s = _src_expr(prog, ins.srcs[2])
        ddy_s = _src_expr(prog, ins.srcs[3])
        if tex_type == TEXTYPE_2D:
            return f"{tname}.sample({sname}, ({coord_s}).xy, gradient2d(({ddx_s}).xy, ({ddy_s}).xy))"
        if tex_type == TEXTYPE_CUBE:
            return f"{tname}.sample({sname}, ({coord_s}).xyz, gradientcube(({ddx_s}).xyz, ({ddy_s}).xyz))"
        return f"{tname}.sample({sname}, ({coord_s}).xyz, gradient3d(({ddx_s}).xyz, ({ddy_s}).xyz))"
    raise D3D9SM3Error("ERR_UNSUPPORTED_OP", f"untranslatable MSL tex op {ins.mnemonic}")


def _emit_msl_insns(
    prog: SM3ShaderProgram,
    insns: Sequence[SM3Insn],
    indent: int,
    counter: list[int],
) -> list[str]:
    lines: list[str] = []
    depth = indent
    loop_uid_stack: list[int] = []

    for ins in insns:
        op = ins.opcode

        # ---- Control flow ----
        if op == OP_IF:
            lines.append(f"{'    ' * depth}if ({_bool_expr(prog, ins.srcs[0])}) {{")
            depth += 1
            continue
        if op == OP_IFC:
            s0 = _src_expr(prog, ins.srcs[0])
            s1 = _src_expr(prog, ins.srcs[1])
            lines.append(f"{'    ' * depth}if ((({s0}).x {_CMP_OP[ins.ctrl]} ({s1}).x)) {{")
            depth += 1
            continue
        if op == OP_ELSE:
            depth -= 1
            lines.append(f"{'    ' * depth}}} else {{")
            depth += 1
            continue
        if op == OP_ENDIF:
            depth -= 1
            lines.append(f"{'    ' * depth}}}")
            continue
        if op == OP_REP:
            pad = "    " * depth
            uid = counter[0]
            counter[0] += 1
            ie = _int_expr(prog, ins.srcs[0])
            lines.append(f"{pad}{{")
            lines.append(f"{pad}    int _rep_n_{uid} = clamp(({ie}).x, 0, {SM3_MAX_LOOP_ITERS});")
            lines.append(f"{pad}    for (int _rep_i_{uid} = 0; _rep_i_{uid} < _rep_n_{uid}; ++_rep_i_{uid}) {{")
            depth += 2
            continue
        if op == OP_ENDREP:
            depth -= 2
            pad = "    " * depth
            lines.append(f"{pad}    }}")
            lines.append(f"{pad}}}")
            continue
        if op == OP_LOOP:
            pad = "    " * depth
            uid = counter[0]
            counter[0] += 1
            loop_uid_stack.append(uid)
            ie = _int_expr(prog, ins.srcs[1])
            lines.append(f"{pad}{{")
            lines.append(f"{pad}    int4 _lp_{uid} = {ie};")
            lines.append(f"{pad}    int _lp_n_{uid} = clamp(_lp_{uid}.x, 0, {SM3_MAX_LOOP_ITERS});")
            lines.append(f"{pad}    int _aL_prev_{uid} = aL;")
            lines.append(f"{pad}    aL = _lp_{uid}.y;")
            lines.append(f"{pad}    for (int _lp_i_{uid} = 0; _lp_i_{uid} < _lp_n_{uid}; ++_lp_i_{uid}, aL += _lp_{uid}.z) {{")
            depth += 2
            continue
        if op == OP_ENDLOOP:
            depth -= 2
            uid = loop_uid_stack.pop()
            pad = "    " * depth
            lines.append(f"{pad}    }}")
            lines.append(f"{pad}    aL = _aL_prev_{uid};")
            lines.append(f"{pad}}}")
            continue
        if op == OP_BREAK:
            lines.append(f"{'    ' * depth}break;")
            continue
        if op == OP_BREAKC:
            pad = "    " * depth
            s0 = _src_expr(prog, ins.srcs[0])
            s1 = _src_expr(prog, ins.srcs[1])
            lines.append(f"{pad}if ((({s0}).x {_CMP_OP[ins.ctrl]} ({s1}).x)) {{ break; }}")
            continue
        if op == OP_BREAKP:
            assert ins.predicate is not None
            lines.append(f"{'    ' * depth}if (({_pred_vec_expr(ins.predicate)}).x) {{ break; }}")
            continue
        if op == OP_CALL:
            lbl = ins.srcs[0].reg_num
            pad = "    " * depth
            lines.append(f"{pad}{{ /* call l{lbl} */")
            lines.extend(_emit_msl_insns(prog, prog.subroutines[lbl], depth + 1, counter))
            lines.append(f"{pad}}}")
            continue
        if op == OP_CALLNZ:
            lbl = ins.srcs[0].reg_num
            pad = "    " * depth
            lines.append(f"{pad}if ({_bool_expr(prog, ins.srcs[1])}) {{ /* callnz l{lbl} */")
            lines.extend(_emit_msl_insns(prog, prog.subroutines[lbl], depth + 1, counter))
            lines.append(f"{pad}}}")
            continue

        pad = "    " * depth

        # ---- Special ops ----
        if op == OP_TEXKILL:
            assert ins.dst is not None
            rname = _reg_var_name(prog, ins.dst.reg_type, ins.dst.reg_num)
            cond = f"any(({rname}).xyz < float3(0.0f))"
            if ins.predicate is not None:
                cond = f"(({_pred_vec_expr(ins.predicate)}).x && {cond})"
            lines.append(f"{pad}if ({cond}) {{ discard_fragment(); }}")
            continue

        if op == OP_MOVA:
            assert ins.dst is not None
            s0 = _src_expr(prog, ins.srcs[0])
            mask_str = "".join(CHAN_CHARS[c] for c in range(4) if ins.dst.write_mask & (1 << c))
            lines.append(f"{pad}{{")
            lines.append(f"{pad}    int4 _a = int4(rint({s0}));")
            if ins.predicate is not None:
                lines.append(f"{pad}    bool4 _pm = {_pred_vec_expr(ins.predicate)};")
                lines.append(f"{pad}    a0.{mask_str} = select(a0.{mask_str}, _a.{mask_str}, _pm.{mask_str});")
            else:
                lines.append(f"{pad}    a0.{mask_str} = _a.{mask_str};")
            lines.append(f"{pad}}}")
            continue

        if op == OP_SETP:
            assert ins.dst is not None
            s0 = _src_expr(prog, ins.srcs[0])
            s1 = _src_expr(prog, ins.srcs[1])
            mask_str = "".join(CHAN_CHARS[c] for c in range(4) if ins.dst.write_mask & (1 << c))
            lines.append(f"{pad}{{ bool4 _p = (({s0}) {_CMP_OP[ins.ctrl]} ({s1})); p0.{mask_str} = _p.{mask_str}; }}")
            continue

        # ---- Standard float4 ops ----
        assert ins.dst is not None
        if op in (OP_TEX, OP_TEXLDL, OP_TEXLDD):
            rhs = _emit_tex_rhs(prog, ins)
        elif op == OP_MOV:
            rhs = _src_expr(prog, ins.srcs[0])
        elif op == OP_ADD:
            rhs = f"({_src_expr(prog, ins.srcs[0])} + {_src_expr(prog, ins.srcs[1])})"
        elif op == OP_SUB:
            rhs = f"({_src_expr(prog, ins.srcs[0])} - {_src_expr(prog, ins.srcs[1])})"
        elif op == OP_MUL:
            rhs = f"({_src_expr(prog, ins.srcs[0])} * {_src_expr(prog, ins.srcs[1])})"
        elif op == OP_MAD:
            rhs = f"fma({_src_expr(prog, ins.srcs[0])}, {_src_expr(prog, ins.srcs[1])}, {_src_expr(prog, ins.srcs[2])})"
        elif op == OP_DP3:
            rhs = f"float4(dot(({_src_expr(prog, ins.srcs[0])}).xyz, ({_src_expr(prog, ins.srcs[1])}).xyz))"
        elif op == OP_DP4:
            rhs = f"float4(dot({_src_expr(prog, ins.srcs[0])}, {_src_expr(prog, ins.srcs[1])}))"
        elif op == OP_DP2ADD:
            rhs = (
                f"float4(dot(({_src_expr(prog, ins.srcs[0])}).xy, ({_src_expr(prog, ins.srcs[1])}).xy) + "
                f"({_src_expr(prog, ins.srcs[2])}).x)"
            )
        elif op == OP_MIN:
            rhs = f"min({_src_expr(prog, ins.srcs[0])}, {_src_expr(prog, ins.srcs[1])})"
        elif op == OP_MAX:
            rhs = f"max({_src_expr(prog, ins.srcs[0])}, {_src_expr(prog, ins.srcs[1])})"
        elif op == OP_SLT:
            rhs = f"select(float4(0.0f), float4(1.0f), ({_src_expr(prog, ins.srcs[0])} < {_src_expr(prog, ins.srcs[1])}))"
        elif op == OP_SGE:
            rhs = f"select(float4(0.0f), float4(1.0f), ({_src_expr(prog, ins.srcs[0])} >= {_src_expr(prog, ins.srcs[1])}))"
        elif op == OP_SGN:
            rhs = f"sign({_src_expr(prog, ins.srcs[0])})"
        elif op == OP_LRP:
            s0, s1, s2 = _src_expr(prog, ins.srcs[0]), _src_expr(prog, ins.srcs[1]), _src_expr(prog, ins.srcs[2])
            rhs = f"fma({s0}, ({s1} - {s2}), {s2})"
        elif op == OP_CMP:
            s0, s1, s2 = _src_expr(prog, ins.srcs[0]), _src_expr(prog, ins.srcs[1]), _src_expr(prog, ins.srcs[2])
            rhs = f"select({s2}, {s1}, ({s0}) >= float4(0.0f))"
        elif op == OP_CND:
            s0, s1, s2 = _src_expr(prog, ins.srcs[0]), _src_expr(prog, ins.srcs[1]), _src_expr(prog, ins.srcs[2])
            rhs = f"select({s2}, {s1}, ({s0}) > float4(0.5f))"
        elif op == OP_FRC:
            rhs = f"fract({_src_expr(prog, ins.srcs[0])})"
        elif op == OP_ABS:
            rhs = f"abs({_src_expr(prog, ins.srcs[0])})"
        elif op == OP_RCP:
            rhs = f"g7_rcp({_src_expr(prog, ins.srcs[0])})"
        elif op == OP_RSQ:
            rhs = f"g7_rsq({_src_expr(prog, ins.srcs[0])})"
        elif op in (OP_EXP, OP_EXPP):
            rhs = f"g7_exp2({_src_expr(prog, ins.srcs[0])})"
        elif op in (OP_LOG, OP_LOGP):
            rhs = f"g7_log2({_src_expr(prog, ins.srcs[0])})"
        elif op == OP_POW:
            rhs = f"g7_pow({_src_expr(prog, ins.srcs[0])}, {_src_expr(prog, ins.srcs[1])})"
        elif op == OP_NRM:
            rhs = f"g7_nrm({_src_expr(prog, ins.srcs[0])})"
        elif op == OP_LIT:
            rhs = f"g7_lit({_src_expr(prog, ins.srcs[0])})"
        elif op == OP_DST:
            s0, s1 = _src_expr(prog, ins.srcs[0]), _src_expr(prog, ins.srcs[1])
            rhs = f"float4(1.0f, ({s0}).y * ({s1}).y, ({s0}).z, ({s1}).w)"
        elif op == OP_CRS:
            rhs = f"float4(cross(({_src_expr(prog, ins.srcs[0])}).xyz, ({_src_expr(prog, ins.srcs[1])}).xyz), 0.0f)"
        elif op == OP_SINCOS:
            s0 = _src_expr(prog, ins.srcs[0])
            rhs = f"float4(cos(({s0}).x), sin(({s0}).x), 0.0f, 0.0f)"
        elif op == OP_DSX:
            rhs = f"dfdx({_src_expr(prog, ins.srcs[0])})"
        elif op == OP_DSY:
            rhs = f"dfdy({_src_expr(prog, ins.srcs[0])})"
        elif op in MATRIX_SPECS:
            rows, dot_len = MATRIX_SPECS[op]
            s0 = _src_expr(prog, ins.srcs[0])
            dots: list[str] = []
            for r in range(rows):
                sr = _src_expr(prog, ins.srcs[1], reg_offset=r)
                if dot_len == 4:
                    dots.append(f"dot({s0}, {sr})")
                else:
                    dots.append(f"dot(({s0}).xyz, ({sr}).xyz)")
            while len(dots) < 4:
                dots.append("0.0f")
            rhs = f"float4({', '.join(dots)})"
        else:
            raise D3D9SM3Error("ERR_UNSUPPORTED_OP", f"untranslatable MSL opcode 0x{op:04X}")

        dst_name = _reg_var_name(prog, ins.dst.reg_type, ins.dst.reg_num)
        lines.append(f"{pad}{{")
        lines.append(f"{pad}    float4 _t = {rhs};")
        if ins.dst.saturate:
            lines.append(f"{pad}    _t = g7_sat(_t);")
        if ins.dst.write_mask == 0xF:
            if ins.predicate is not None:
                lines.append(f"{pad}    {dst_name} = select({dst_name}, _t, {_pred_vec_expr(ins.predicate)});")
            else:
                lines.append(f"{pad}    {dst_name} = _t;")
        else:
            mask_str = "".join(CHAN_CHARS[c] for c in range(4) if ins.dst.write_mask & (1 << c))
            if ins.predicate is not None:
                lines.append(f"{pad}    bool4 _pm = {_pred_vec_expr(ins.predicate)};")
                lines.append(f"{pad}    {dst_name}.{mask_str} = select({dst_name}.{mask_str}, _t.{mask_str}, _pm.{mask_str});")
            else:
                lines.append(f"{pad}    {dst_name}.{mask_str} = _t.{mask_str};")
        lines.append(f"{pad}}}")

    return lines


def translate_sm3_pair_to_msl(
    vs: SM3ShaderProgram,
    ps: SM3ShaderProgram,
    *,
    y_flip: bool = False,
    vs_entry: str = "g7_sm3_vs",
    ps_entry: str = "g7_sm3_ps",
) -> SM3MslTranslation:
    """Link VS and PS by D3D9 semantic and emit a complete MSL 2.4+ shader pair."""
    link = link_sm3_pair(vs, ps)
    lines: list[str] = [
        "// SPDX-License-Identifier: MIT",
        f"// Translated from D3D9 {vs.profile} ({vs.sha256_hex[:16]}) + {ps.profile} ({ps.sha256_hex[:16]}).",
        "// Target ABI: Glass7 render3d_metal (MSL 2.4+).",
        "#include <metal_stdlib>",
        "using namespace metal;",
        "",
        "struct G7Sm3VsConsts {",
        "    float4 c[256];",
        "    int4   ic[16];",
        "    uint4  bc;",
        "};",
        "",
        "struct G7Sm3PsConsts {",
        "    float4 c[224];",
        "    int4   ic[16];",
        "    uint4  bc;",
        "};",
        "",
        "struct G7Sm3VsIn {",
    ]

    vs_attrs: list[tuple[str, int]] = []
    if link.vs_inputs:
        for decl, slot in link.vs_inputs:
            lines.append(f"    float4 v{decl.reg_num} [[attribute({slot})]]; // {decl.semantic.name}")
            vs_attrs.append((decl.semantic.name, slot))
    else:
        lines.append("    float4 _unused [[attribute(0)]];")
    lines.extend(["};", "", "struct G7Sm3StageIO {", "    float4 pos [[position]];"])
    if link.vs_psize_reg is not None:
        lines.append("    float  psize [[point_size]];")
    for v in link.varyings:
        qual = " [[centroid_perspective]]" if v.centroid else ""
        lines.append(f"    float4 loc{v.location} [[user(loc{v.location})]]{qual}; // {v.semantic.name}")
    lines.extend(["};", "", "struct G7Sm3PsOut {"])
    for rt_idx in range(MAX_MRT_OUTPUTS):
        if ps.mrt_mask & (1 << rt_idx):
            lines.append(f"    float4 color{rt_idx} [[color({rt_idx})]];")
    if ps.writes_depth:
        lines.append("    float  depth [[depth(any)]];")
    lines.extend(["};", ""])

    for h in _msl_helpers(vs, ps):
        lines.append(h)

    # ---- Vertex Shader ----
    vs_params = [
        "G7Sm3VsIn in [[stage_in]]",
        f"constant G7Sm3VsConsts &cb [[buffer({METAL_VS_CONST_BUFFER_INDEX})]]",
    ]
    vs_samplers: dict[int, str] = {}
    for sidx in sorted(vs.samplers):
        sd = vs.samplers[sidx]
        vs_samplers[sidx] = {TEXTYPE_2D: "2d", TEXTYPE_CUBE: "cube", TEXTYPE_VOLUME: "volume"}[sd.tex_type]
        vs_params.append(f"{_MSL_TEX_TYPE[sd.tex_type]} tex{sidx} [[texture({sidx})]]")
        vs_params.append(f"sampler smp{sidx} [[sampler({sidx})]]")

    lines.append(f"vertex G7Sm3StageIO {vs_entry}(")
    lines.append(",\n".join(f"    {p}" for p in vs_params))
    lines.append(") {")
    lines.append("    (void)cb;")
    for decl, _ in link.vs_inputs:
        lines.append(f"    float4 v{decl.reg_num} = in.v{decl.reg_num};")
    for r in range(vs.max_temps):
        if vs.temp_mask & (1 << r):
            lines.append(f"    float4 r{r} = float4(0.0f);")
    if vs.uses_addr:
        lines.append("    int4 a0 = int4(0);")
    if vs.uses_loop_reg:
        lines.append("    int aL = 0;")
    if vs.uses_predicate:
        lines.append("    bool4 p0 = bool4(false);")
    declared_outs: set[str] = set()
    for decl in vs.outputs:
        oname = _reg_var_name(vs, decl.reg_type, decl.reg_num)
        if oname not in declared_outs:
            declared_outs.add(oname)
            lines.append(f"    float4 {oname} = float4(0.0f);")

    lines.extend(_emit_msl_insns(vs, vs.insns, 1, [0]))

    lines.append("    G7Sm3StageIO out;")
    pos_var = _reg_var_name(vs, link.vs_pos_reg[0], link.vs_pos_reg[1])
    if y_flip:
        lines.append(f"    out.pos = float4({pos_var}.x, -{pos_var}.y, {pos_var}.z, {pos_var}.w);")
    else:
        lines.append(f"    out.pos = {pos_var};")
    if link.vs_psize_reg is not None:
        ps_var = _reg_var_name(vs, link.vs_psize_reg[0], link.vs_psize_reg[1])
        lines.append(f"    out.psize = {ps_var}.x;")
    for v in link.varyings:
        src_out = _reg_var_name(vs, v.vs_reg_type, v.vs_reg_num)
        lines.append(f"    out.loc{v.location} = {src_out};")
    lines.append("    return out;")
    lines.append("}")
    lines.append("")

    # ---- Fragment Shader ----
    ps_params = [
        "G7Sm3StageIO in [[stage_in]]",
        f"constant G7Sm3PsConsts &cb [[buffer({METAL_PS_CONST_BUFFER_INDEX})]]",
    ]
    if ps.uses_vface:
        ps_params.append("bool front_facing [[front_facing]]")
    ps_samplers: dict[int, str] = {}
    for sidx in sorted(ps.samplers):
        sd = ps.samplers[sidx]
        ps_samplers[sidx] = {TEXTYPE_2D: "2d", TEXTYPE_CUBE: "cube", TEXTYPE_VOLUME: "volume"}[sd.tex_type]
        ps_params.append(f"{_MSL_TEX_TYPE[sd.tex_type]} tex{sidx} [[texture({sidx})]]")
        ps_params.append(f"sampler smp{sidx} [[sampler({sidx})]]")

    lines.append(f"fragment G7Sm3PsOut {ps_entry}(")
    lines.append(",\n".join(f"    {p}" for p in ps_params))
    lines.append(") {")
    lines.append("    (void)in;")
    lines.append("    (void)cb;")
    for v in link.varyings:
        in_name = _reg_var_name(ps, v.ps_reg_type, v.ps_reg_num)
        lines.append(f"    float4 {in_name} = in.loc{v.location};")
    if ps.uses_vpos:
        lines.append("    float4 vPos = float4(in.pos.xy - float2(0.5f), in.pos.z, in.pos.w);")
    if ps.uses_vface:
        lines.append("    float4 vFace = float4(front_facing ? 1.0f : -1.0f);")
    for r in range(ps.max_temps):
        if ps.temp_mask & (1 << r):
            lines.append(f"    float4 r{r} = float4(0.0f);")
    if ps.uses_loop_reg:
        lines.append("    int aL = 0;")
    if ps.uses_predicate:
        lines.append("    bool4 p0 = bool4(false);")
    for rt_idx in range(MAX_MRT_OUTPUTS):
        if ps.mrt_mask & (1 << rt_idx):
            lines.append(f"    float4 oC{rt_idx} = float4(0.0f);")
    if ps.writes_depth:
        lines.append("    float4 oDepth = float4(in.pos.z, 0.0f, 0.0f, 0.0f);")

    lines.extend(_emit_msl_insns(ps, ps.insns, 1, [0]))

    lines.append("    G7Sm3PsOut out;")
    for rt_idx in range(MAX_MRT_OUTPUTS):
        if ps.mrt_mask & (1 << rt_idx):
            lines.append(f"    out.color{rt_idx} = oC{rt_idx};")
    if ps.writes_depth:
        lines.append("    out.depth = oDepth.x;")
    lines.append("    return out;")
    lines.append("}")

    return SM3MslTranslation(
        link=link,
        msl_source="\n".join(lines) + "\n",
        vs_entry=vs_entry,
        ps_entry=ps_entry,
        vs_const_buffer_index=METAL_VS_CONST_BUFFER_INDEX,
        ps_const_buffer_index=METAL_PS_CONST_BUFFER_INDEX,
        vs_attributes=tuple(vs_attrs),
        vs_samplers=vs_samplers,
        ps_samplers=ps_samplers,
        mrt_mask=ps.mrt_mask,
        writes_depth=ps.writes_depth,
        uses_discard=ps.uses_discard,
        y_flip=y_flip,
    )
