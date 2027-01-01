#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Direct3D 9 SM 2.0 / 2.a / 2.b / 3.0 -> Vulkan 1.2 GLSL 450 translator & linker.

Emits deterministic, strictly typed Vulkan 1.2 GLSL 450 targeting Glass7's
G15C AGX3B Mesa NIR backend:
  - Cross-stage VS <-> PS varying linking strictly by (D3DDECLUSAGE, index).
  - Full 8-sampler PS (set=0, binding=0..7) & 4-sampler VS (set=0, binding=0..3)
    supporting sampler2D, samplerCube, and sampler3D with texld, texldp,
    texldb, texldl, texldd, texkill, dsx, and dsy.
  - Large std140 UBO constant buffers (set=0, binding=8) supporting up to
    256 VS float4s (c0..c255), 224 PS float4s (c0..c223), i0..i15, b0..b15,
    and bounds-clamped relative indexing c[a0.x + N] / c[aL + N].
  - Structured control flow (if, ifc, else, endif, rep, endrep, loop, endloop,
    break, breakc, breakp, call/callnz inline DAG) with hard 255-iteration loop
    bounds, predicate register p0, vPos, vFace, oDepth, and MRT oC0..oC3.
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
    LinkedVarying,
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
    RT_CONSTBOOL,
    RT_CONSTINT,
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

UBO_BINDING = 8

_CMP_SCALAR_OP: dict[int, str] = {
    CMP_GT: ">",
    CMP_EQ: "==",
    CMP_GE: ">=",
    CMP_LT: "<",
    CMP_NE: "!=",
    CMP_LE: "<=",
}

_CMP_VEC_FN: dict[int, str] = {
    CMP_GT: "greaterThan",
    CMP_EQ: "equal",
    CMP_GE: "greaterThanEqual",
    CMP_LT: "lessThan",
    CMP_NE: "notEqual",
    CMP_LE: "lessThanEqual",
}

_GLSL_SAMPLER_TYPE: dict[int, str] = {
    TEXTYPE_2D: "sampler2D",
    TEXTYPE_CUBE: "samplerCube",
    TEXTYPE_VOLUME: "sampler3D",
}


@dataclass(frozen=True)
class SM3GlslStage:
    stage: str
    profile: str
    glsl_source: str
    uses_ubo: bool
    ubo_binding: int
    sampler_bindings: dict[int, str]  # slot -> "2d"|"cube"|"volume"
    mrt_mask: int
    writes_depth: bool
    uses_discard: bool
    uses_derivatives: bool


@dataclass(frozen=True)
class SM3GlslPair:
    link: SM3LinkInfo
    vs: SM3GlslStage
    ps: SM3GlslStage
    y_flip: bool


def _f32_bits_glsl(bits: int) -> str:
    return f"uintBitsToFloat(0x{bits & 0xFFFFFFFF:08x}u)"


def _uses_runtime_ubo(prog: SM3ShaderProgram) -> bool:
    if prog.uses_rel_const:
        return True
    if any(r not in prog.defs_f for r in prog.const_f_read):
        return True
    if any(r not in prog.defs_i for r in prog.const_i_read):
        return True
    if any(r not in prog.defs_b for r in prog.const_b_read):
        return True
    return False


def _collect_all_ops(prog: SM3ShaderProgram) -> tuple[set[int], bool, bool]:
    ops: set[int] = set()
    has_sat = False
    has_proj = False
    for seq in (prog.insns, *prog.subroutines.values()):
        for ins in seq:
            ops.add(ins.opcode)
            if ins.dst is not None and ins.dst.saturate:
                has_sat = True
            if ins.opcode == OP_TEX and ins.ctrl == TEXLD_PROJECT:
                has_proj = True
    return ops, has_sat, has_proj


def _glsl_helpers(prog: SM3ShaderProgram) -> list[str]:
    ops, has_sat, has_proj = _collect_all_ops(prog)
    helpers: list[str] = []
    if has_sat:
        helpers.append(
            "vec4 g7_sat(vec4 x) {\n"
            "    return clamp(mix(x, vec4(0.0), isnan(x)), vec4(0.0), vec4(1.0));\n"
            "}\n"
        )
    if has_proj:
        helpers.append(
            "float g7_rcp_scalar(float x) {\n"
            "    return (x == 0.0) ? 3.402823466e+38 : (1.0 / x);\n"
            "}\n"
        )
    if OP_RCP in ops:
        helpers.append(
            "vec4 g7_rcp(vec4 x) {\n"
            "    return mix(vec4(1.0) / x, vec4(3.402823466e+38), equal(x, vec4(0.0)));\n"
            "}\n"
        )
    if OP_RSQ in ops:
        helpers.append(
            "vec4 g7_rsq(vec4 x) {\n"
            "    return inversesqrt(max(abs(x), vec4(1e-30)));\n"
            "}\n"
        )
    if OP_LOG in ops or OP_LOGP in ops or OP_POW in ops or OP_LIT in ops:
        helpers.append(
            "vec4 g7_log2(vec4 x) {\n"
            "    return log2(max(abs(x), vec4(1e-30)));\n"
            "}\n"
        )
    if OP_EXP in ops or OP_EXPP in ops or OP_POW in ops or OP_LIT in ops:
        helpers.append(
            "vec4 g7_exp2(vec4 x) {\n"
            "    return exp2(clamp(x, vec4(-126.0), vec4(127.0)));\n"
            "}\n"
        )
    if OP_POW in ops:
        helpers.append(
            "vec4 g7_pow(vec4 a, vec4 b) {\n"
            "    return g7_exp2(b * g7_log2(a));\n"
            "}\n"
        )
    if OP_NRM in ops:
        helpers.append(
            "vec4 g7_nrm(vec4 x) {\n"
            "    return x * inversesqrt(max(dot(x.xyz, x.xyz), 1e-30));\n"
            "}\n"
        )
    if OP_LIT in ops:
        helpers.append(
            "vec4 g7_lit(vec4 x) {\n"
            "    float diff = max(x.x, 0.0);\n"
            "    float p = clamp(x.w, -128.0, 128.0);\n"
            "    float spec = (x.x > 0.0 && x.y > 0.0) ? exp2(clamp(p * log2(max(x.y, 1e-30)), -126.0, 127.0)) : 0.0;\n"
            "    return vec4(1.0, diff, spec, 1.0);\n"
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
    raise D3D9SM3Error("ERR_REGISTER", f"untranslatable register (rt={rt}, rn={rn})")


def _const_f_expr(prog: SM3ShaderProgram, src: SrcOperand, reg_offset: int = 0) -> str:
    base_num = src.reg_num + reg_offset
    if src.rel_addr is None:
        if base_num in prog.defs_f:
            df = prog.defs_f[base_num]
            return "vec4(" + ", ".join(_f32_bits_glsl(b) for b in df.raw_bits) + ")"
        return f"ubo.c[{base_num}]"
    idx_var = f"a0.{CHAN_CHARS[src.rel_addr.component]}" if src.rel_addr.reg_type == RT_ADDR else "aL"
    idx_expr = f"({idx_var} + {base_num})" if base_num else idx_var
    return f"ubo.c[clamp({idx_expr}, 0, {prog.max_consts - 1})]"


def _src_expr(prog: SM3ShaderProgram, src: SrcOperand, reg_offset: int = 0) -> str:
    if src.reg_type == RT_CONST:
        base = _const_f_expr(prog, src, reg_offset=reg_offset)
    elif src.reg_type == RT_LOOP:
        base = "vec4(float(aL))"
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
        return f"(({expr}) - vec4(0.5))"
    if m == SRCMOD_BIASNEG:
        return f"(-(({expr}) - vec4(0.5)))"
    if m == SRCMOD_SIGN:
        return f"(vec4(2.0) * (({expr}) - vec4(0.5)))"
    if m == SRCMOD_SIGNNEG:
        return f"(vec4(-2.0) * (({expr}) - vec4(0.5)))"
    if m == SRCMOD_COMP:
        return f"(vec4(1.0) - ({expr}))"
    if m == SRCMOD_X2:
        return f"(vec4(2.0) * ({expr}))"
    if m == SRCMOD_X2NEG:
        return f"(vec4(-2.0) * ({expr}))"
    if m == SRCMOD_ABS:
        return f"abs({expr})"
    if m == SRCMOD_ABSNEG:
        return f"(-abs({expr}))"
    raise D3D9SM3Error("ERR_MODIFIER", f"unsupported ALU srcmod 0x{m:X}")


def _bool_expr(prog: SM3ShaderProgram, src: SrcOperand) -> str:
    rn = src.reg_num
    if rn in prog.defs_b:
        base = "true" if prog.defs_b[rn].value else "false"
    else:
        base = f"((ubo.bc.x & {1 << rn}u) != 0u)"
    return f"(!({base}))" if src.src_mod == SRCMOD_NOT else base


def _int_expr(prog: SM3ShaderProgram, src: SrcOperand) -> str:
    rn = src.reg_num
    if rn in prog.defs_i:
        v = prog.defs_i[rn].values
        return f"ivec4({v[0]}, {v[1]}, {v[2]}, {v[3]})"
    return f"ubo.ic[{rn}]"


def _pred_vec_expr(pred: PredicateOperand) -> str:
    swz = "".join(CHAN_CHARS[c] for c in pred.swizzle)
    base = f"(p0).{swz}"
    return f"not({base})" if pred.negated else base


def _emit_tex_rhs(prog: SM3ShaderProgram, ins: SM3Insn) -> str:
    coord_s = _src_expr(prog, ins.srcs[0])
    s_idx = ins.srcs[1].reg_num
    tex_type = prog.samplers[s_idx].tex_type
    sname = f"s{s_idx}"

    if ins.opcode == OP_TEX:
        if ins.ctrl == TEXLD_NORMAL:
            c = f"({coord_s}).xy" if tex_type == TEXTYPE_2D else f"({coord_s}).xyz"
            return f"texture({sname}, {c})"
        if ins.ctrl == TEXLD_PROJECT:
            inv_w = f"g7_rcp_scalar(({coord_s}).w)"
            if tex_type == TEXTYPE_2D:
                return f"texture({sname}, ({coord_s}).xy * {inv_w})"
            return f"texture({sname}, ({coord_s}).xyz * {inv_w})"
        if ins.ctrl == TEXLD_BIAS:
            c = f"({coord_s}).xy" if tex_type == TEXTYPE_2D else f"({coord_s}).xyz"
            return f"texture({sname}, {c}, ({coord_s}).w)"
    if ins.opcode == OP_TEXLDL:
        c = f"({coord_s}).xy" if tex_type == TEXTYPE_2D else f"({coord_s}).xyz"
        return f"textureLod({sname}, {c}, ({coord_s}).w)"
    if ins.opcode == OP_TEXLDD:
        ddx_s = _src_expr(prog, ins.srcs[2])
        ddy_s = _src_expr(prog, ins.srcs[3])
        if tex_type == TEXTYPE_2D:
            return f"textureGrad({sname}, ({coord_s}).xy, ({ddx_s}).xy, ({ddy_s}).xy)"
        return f"textureGrad({sname}, ({coord_s}).xyz, ({ddx_s}).xyz, ({ddy_s}).xyz)"
    raise D3D9SM3Error("ERR_UNSUPPORTED_OP", f"untranslatable tex op {ins.mnemonic}")


def _emit_insn_seq(
    prog: SM3ShaderProgram,
    insns: Sequence[SM3Insn],
    indent: int,
    counter: list[int],
) -> list[str]:
    lines: list[str] = []
    depth = indent

    for ins in insns:
        op = ins.opcode

        # ---- Control Flow ----
        if op == OP_IF:
            pad = "    " * depth
            lines.append(f"{pad}if ({_bool_expr(prog, ins.srcs[0])}) {{")
            depth += 1
            continue
        if op == OP_IFC:
            pad = "    " * depth
            s0 = _src_expr(prog, ins.srcs[0])
            s1 = _src_expr(prog, ins.srcs[1])
            cmp_op = _CMP_SCALAR_OP[ins.ctrl]
            lines.append(f"{pad}if ((({s0}).x {cmp_op} ({s1}).x)) {{")
            depth += 1
            continue
        if op == OP_ELSE:
            depth -= 1
            pad = "    " * depth
            lines.append(f"{pad}}} else {{")
            depth += 1
            continue
        if op == OP_ENDIF:
            depth -= 1
            pad = "    " * depth
            lines.append(f"{pad}}}")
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
            ie = _int_expr(prog, ins.srcs[1])
            lines.append(f"{pad}{{")
            lines.append(f"{pad}    ivec4 _lp_{uid} = {ie};")
            lines.append(f"{pad}    int _lp_n_{uid} = clamp(_lp_{uid}.x, 0, {SM3_MAX_LOOP_ITERS});")
            lines.append(f"{pad}    int _aL_prev_{uid} = aL;")
            lines.append(f"{pad}    aL = _lp_{uid}.y;")
            lines.append(f"{pad}    for (int _lp_i_{uid} = 0; _lp_i_{uid} < _lp_n_{uid}; ++_lp_i_{uid}, aL += _lp_{uid}.z) {{")
            depth += 2
            continue
        if op == OP_ENDLOOP:
            depth -= 2
            pad = "    " * depth
            lines.append(f"{pad}    }}")
            lines.append(f"{pad}    aL = _aL_prev_{counter[0] - 1};")
            # NOTE: handled cleanly via saved-name stack below!
            raise AssertionError("unreachable - loop end uses stack")
        if op == OP_BREAK:
            lines.append(f"{'    ' * depth}break;")
            continue
        if op == OP_BREAKC:
            pad = "    " * depth
            s0 = _src_expr(prog, ins.srcs[0])
            s1 = _src_expr(prog, ins.srcs[1])
            cmp_op = _CMP_SCALAR_OP[ins.ctrl]
            lines.append(f"{pad}if ((({s0}).x {cmp_op} ({s1}).x)) {{ break; }}")
            continue
        if op == OP_BREAKP:
            assert ins.predicate is not None
            pad = "    " * depth
            lines.append(f"{pad}if (({_pred_vec_expr(ins.predicate)}).x) {{ break; }}")
            continue
        if op == OP_CALL:
            lbl = ins.srcs[0].reg_num
            pad = "    " * depth
            lines.append(f"{pad}{{ /* call l{lbl} */")
            lines.extend(_emit_insn_seq_with_loops(prog, prog.subroutines[lbl], depth + 1, counter))
            lines.append(f"{pad}}}")
            continue
        if op == OP_CALLNZ:
            lbl = ins.srcs[0].reg_num
            pad = "    " * depth
            lines.append(f"{pad}if ({_bool_expr(prog, ins.srcs[1])}) {{ /* callnz l{lbl} */")
            lines.extend(_emit_insn_seq_with_loops(prog, prog.subroutines[lbl], depth + 1, counter))
            lines.append(f"{pad}}}")
            continue

        pad = "    " * depth

        # ---- Special Non-vec4-dst ops ----
        if op == OP_TEXKILL:
            assert ins.dst is not None
            rname = _reg_var_name(prog, ins.dst.reg_type, ins.dst.reg_num)
            cond = f"any(lessThan(({rname}).xyz, vec3(0.0)))"
            if ins.predicate is not None:
                cond = f"(({_pred_vec_expr(ins.predicate)}).x && {cond})"
            lines.append(f"{pad}if ({cond}) {{ discard; }}")
            continue

        if op == OP_MOVA:
            assert ins.dst is not None
            s0 = _src_expr(prog, ins.srcs[0])
            mask_str = "".join(CHAN_CHARS[c] for c in range(4) if ins.dst.write_mask & (1 << c))
            lines.append(f"{pad}{{")
            lines.append(f"{pad}    ivec4 _a = ivec4(roundEven({s0}));")
            if ins.predicate is not None:
                pv = _pred_vec_expr(ins.predicate)
                lines.append(f"{pad}    bvec4 _pm = {pv};")
                lines.append(f"{pad}    a0.{mask_str} = mix(a0.{mask_str}, _a.{mask_str}, _pm.{mask_str});")
            else:
                lines.append(f"{pad}    a0.{mask_str} = _a.{mask_str};")
            lines.append(f"{pad}}}")
            continue

        if op == OP_SETP:
            assert ins.dst is not None
            s0 = _src_expr(prog, ins.srcs[0])
            s1 = _src_expr(prog, ins.srcs[1])
            fn = _CMP_VEC_FN[ins.ctrl]
            mask_str = "".join(CHAN_CHARS[c] for c in range(4) if ins.dst.write_mask & (1 << c))
            lines.append(f"{pad}{{ bvec4 _p = {fn}({s0}, {s1}); p0.{mask_str} = _p.{mask_str}; }}")
            continue

        # ---- Standard vec4 ALU / Texture / Derivative ops ----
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
            rhs = f"vec4(dot(({_src_expr(prog, ins.srcs[0])}).xyz, ({_src_expr(prog, ins.srcs[1])}).xyz))"
        elif op == OP_DP4:
            rhs = f"vec4(dot({_src_expr(prog, ins.srcs[0])}, {_src_expr(prog, ins.srcs[1])}))"
        elif op == OP_DP2ADD:
            rhs = (
                f"vec4(dot(({_src_expr(prog, ins.srcs[0])}).xy, ({_src_expr(prog, ins.srcs[1])}).xy) + "
                f"({_src_expr(prog, ins.srcs[2])}).x)"
            )
        elif op == OP_MIN:
            rhs = f"min({_src_expr(prog, ins.srcs[0])}, {_src_expr(prog, ins.srcs[1])})"
        elif op == OP_MAX:
            rhs = f"max({_src_expr(prog, ins.srcs[0])}, {_src_expr(prog, ins.srcs[1])})"
        elif op == OP_SLT:
            rhs = f"vec4(lessThan({_src_expr(prog, ins.srcs[0])}, {_src_expr(prog, ins.srcs[1])}))"
        elif op == OP_SGE:
            rhs = f"vec4(greaterThanEqual({_src_expr(prog, ins.srcs[0])}, {_src_expr(prog, ins.srcs[1])}))"
        elif op == OP_SGN:
            rhs = f"sign({_src_expr(prog, ins.srcs[0])})"
        elif op == OP_LRP:
            s0, s1, s2 = _src_expr(prog, ins.srcs[0]), _src_expr(prog, ins.srcs[1]), _src_expr(prog, ins.srcs[2])
            rhs = f"fma({s0}, ({s1} - {s2}), {s2})"
        elif op == OP_CMP:
            s0, s1, s2 = _src_expr(prog, ins.srcs[0]), _src_expr(prog, ins.srcs[1]), _src_expr(prog, ins.srcs[2])
            rhs = f"mix({s2}, {s1}, greaterThanEqual({s0}, vec4(0.0)))"
        elif op == OP_CND:
            s0, s1, s2 = _src_expr(prog, ins.srcs[0]), _src_expr(prog, ins.srcs[1]), _src_expr(prog, ins.srcs[2])
            rhs = f"mix({s2}, {s1}, greaterThan({s0}, vec4(0.5)))"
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
            rhs = f"vec4(1.0, ({s0}).y * ({s1}).y, ({s0}).z, ({s1}).w)"
        elif op == OP_CRS:
            rhs = f"vec4(cross(({_src_expr(prog, ins.srcs[0])}).xyz, ({_src_expr(prog, ins.srcs[1])}).xyz), 0.0)"
        elif op == OP_SINCOS:
            s0 = _src_expr(prog, ins.srcs[0])
            rhs = f"vec4(cos(({s0}).x), sin(({s0}).x), 0.0, 0.0)"
        elif op == OP_DSX:
            rhs = f"dFdx({_src_expr(prog, ins.srcs[0])})"
        elif op == OP_DSY:
            rhs = f"dFdy({_src_expr(prog, ins.srcs[0])})"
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
                dots.append("0.0")
            rhs = f"vec4({', '.join(dots)})"
        else:
            raise D3D9SM3Error("ERR_UNSUPPORTED_OP", f"untranslatable GLSL opcode 0x{op:04X}")

        dst_name = _reg_var_name(prog, ins.dst.reg_type, ins.dst.reg_num)
        lines.append(f"{pad}{{")
        lines.append(f"{pad}    vec4 _t = {rhs};")
        if ins.dst.saturate:
            lines.append(f"{pad}    _t = g7_sat(_t);")
        if ins.dst.write_mask == 0xF:
            if ins.predicate is not None:
                lines.append(f"{pad}    {dst_name} = mix({dst_name}, _t, {_pred_vec_expr(ins.predicate)});")
            else:
                lines.append(f"{pad}    {dst_name} = _t;")
        else:
            mask_str = "".join(CHAN_CHARS[c] for c in range(4) if ins.dst.write_mask & (1 << c))
            if ins.predicate is not None:
                pv = _pred_vec_expr(ins.predicate)
                lines.append(f"{pad}    bvec4 _pm = {pv};")
                lines.append(f"{pad}    {dst_name}.{mask_str} = mix({dst_name}.{mask_str}, _t.{mask_str}, _pm.{mask_str});")
            else:
                lines.append(f"{pad}    {dst_name}.{mask_str} = _t.{mask_str};")
        lines.append(f"{pad}}}")

    return lines


def _emit_insn_seq_with_loops(
    prog: SM3ShaderProgram,
    insns: Sequence[SM3Insn],
    indent: int,
    counter: list[int],
) -> list[str]:
    """Emit GLSL statements with proper nested loop aL save/restore tracking."""
    lines: list[str] = []
    depth = indent
    loop_uid_stack: list[int] = []

    i = 0
    while i < len(insns):
        ins = insns[i]
        op = ins.opcode
        if op == OP_LOOP:
            pad = "    " * depth
            uid = counter[0]
            counter[0] += 1
            loop_uid_stack.append(uid)
            ie = _int_expr(prog, ins.srcs[1])
            lines.append(f"{pad}{{")
            lines.append(f"{pad}    ivec4 _lp_{uid} = {ie};")
            lines.append(f"{pad}    int _lp_n_{uid} = clamp(_lp_{uid}.x, 0, {SM3_MAX_LOOP_ITERS});")
            lines.append(f"{pad}    int _aL_prev_{uid} = aL;")
            lines.append(f"{pad}    aL = _lp_{uid}.y;")
            lines.append(f"{pad}    for (int _lp_i_{uid} = 0; _lp_i_{uid} < _lp_n_{uid}; ++_lp_i_{uid}, aL += _lp_{uid}.z) {{")
            depth += 2
            i += 1
            continue
        if op == OP_ENDLOOP:
            depth -= 2
            uid = loop_uid_stack.pop()
            pad = "    " * depth
            lines.append(f"{pad}    }}")
            lines.append(f"{pad}    aL = _aL_prev_{uid};")
            lines.append(f"{pad}}}")
            i += 1
            continue
        if op == OP_IF:
            pad = "    " * depth
            lines.append(f"{pad}if ({_bool_expr(prog, ins.srcs[0])}) {{")
            depth += 1
            i += 1
            continue
        if op == OP_IFC:
            pad = "    " * depth
            s0 = _src_expr(prog, ins.srcs[0])
            s1 = _src_expr(prog, ins.srcs[1])
            cmp_op = _CMP_SCALAR_OP[ins.ctrl]
            lines.append(f"{pad}if ((({s0}).x {cmp_op} ({s1}).x)) {{")
            depth += 1
            i += 1
            continue
        if op == OP_ELSE:
            depth -= 1
            pad = "    " * depth
            lines.append(f"{pad}}} else {{")
            depth += 1
            i += 1
            continue
        if op == OP_ENDIF:
            depth -= 1
            pad = "    " * depth
            lines.append(f"{pad}}}")
            i += 1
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
            i += 1
            continue
        if op == OP_ENDREP:
            depth -= 2
            pad = "    " * depth
            lines.append(f"{pad}    }}")
            lines.append(f"{pad}}}")
            i += 1
            continue

        # Single non-block instruction (delegated cleanly)
        lines.extend(_emit_insn_seq(prog, (ins,), depth, counter))
        i += 1

    return lines


def _emit_vs_glsl(link: SM3LinkInfo, *, y_flip: bool) -> SM3GlslStage:
    vs = link.vs
    uses_ubo = _uses_runtime_ubo(vs)
    lines: list[str] = [
        "#version 450",
        "#extension GL_EXT_buffer_reference : require",
        "#extension GL_EXT_scalar_block_layout : require",
        "",
        f"/* Translated from D3D9 {vs.profile} (sha256={vs.sha256_hex[:16]}, y_flip={int(y_flip)}). */",
        "struct G7Sm3Vertex {",
    ]
    if link.vs_inputs:
        for idx_i, (decl, slot) in enumerate(link.vs_inputs):
            lines.append(f"    vec4 attr{idx_i}; /* {decl.semantic.name} (slot {slot}) */")
    else:
        lines.append("    vec4 attr0;")
    lines.extend([
        "};",
        "",
        "layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer G7Sm3VertexBuffer {",
        "    G7Sm3Vertex verts[];",
        "};",
        "",
        "layout(push_constant, scalar) uniform G7Sm3VsPush {",
        "    G7Sm3VertexBuffer vb;",
        "} pc;",
        "",
    ])

    if uses_ubo:
        lines.extend([
            f"layout(std140, set = 0, binding = {UBO_BINDING}) uniform G7Sm3VsConsts {{",
            f"    vec4  c[{vs.max_consts}];",
            "    ivec4 ic[16];",
            "    uvec4 bc;",
            "} ubo;",
            "",
        ])

    sampler_bindings: dict[int, str] = {}
    for sidx in sorted(vs.samplers):
        sd = vs.samplers[sidx]
        sampler_bindings[sidx] = {TEXTYPE_2D: "2d", TEXTYPE_CUBE: "cube", TEXTYPE_VOLUME: "volume"}[sd.tex_type]
        lines.append(f"layout(set = 0, binding = {sidx}) uniform {_GLSL_SAMPLER_TYPE[sd.tex_type]} s{sidx};")
    if sampler_bindings:
        lines.append("")

    for v in link.varyings:
        lines.append(f"layout(location = {v.location}) out vec4 out_loc{v.location}; /* {v.semantic.name} */")
    if link.varyings:
        lines.append("")

    for h in _glsl_helpers(vs):
        lines.append(h)

    lines.append("void main() {")
    lines.append("    G7Sm3Vertex _v = pc.vb.verts[gl_VertexIndex];")
    for idx_i, (decl, _) in enumerate(link.vs_inputs):
        lines.append(f"    vec4 v{decl.reg_num} = _v.attr{idx_i};")
    for r in range(vs.max_temps):
        if vs.temp_mask & (1 << r):
            lines.append(f"    vec4 r{r} = vec4(0.0);")
    if vs.uses_addr:
        lines.append("    ivec4 a0 = ivec4(0);")
    if vs.uses_loop_reg:
        lines.append("    int aL = 0;")
    if vs.uses_predicate:
        lines.append("    bvec4 p0 = bvec4(false);")

    declared_out_vars: set[str] = set()
    for decl in vs.outputs:
        oname = _reg_var_name(vs, decl.reg_type, decl.reg_num)
        if oname not in declared_out_vars:
            declared_out_vars.add(oname)
            lines.append(f"    vec4 {oname} = vec4(0.0);")

    lines.extend(_emit_insn_seq_with_loops(vs, vs.insns, 1, [0]))

    pos_var = _reg_var_name(vs, link.vs_pos_reg[0], link.vs_pos_reg[1])
    if y_flip:
        lines.append(f"    gl_Position = vec4({pos_var}.x, -{pos_var}.y, {pos_var}.z, {pos_var}.w);")
    else:
        lines.append(f"    gl_Position = {pos_var};")
    if link.vs_psize_reg is not None:
        ps_var = _reg_var_name(vs, link.vs_psize_reg[0], link.vs_psize_reg[1])
        lines.append(f"    gl_PointSize = {ps_var}.x;")
    for v in link.varyings:
        src_out = _reg_var_name(vs, v.vs_reg_type, v.vs_reg_num)
        lines.append(f"    out_loc{v.location} = {src_out};")
    lines.append("}")

    return SM3GlslStage(
        stage="vs",
        profile=vs.profile,
        glsl_source="\n".join(lines) + "\n",
        uses_ubo=uses_ubo,
        ubo_binding=UBO_BINDING,
        sampler_bindings=sampler_bindings,
        mrt_mask=0,
        writes_depth=False,
        uses_discard=False,
        uses_derivatives=False,
    )


def _emit_ps_glsl(link: SM3LinkInfo) -> SM3GlslStage:
    ps = link.ps
    uses_ubo = _uses_runtime_ubo(ps)
    lines: list[str] = [
        "#version 450",
        "",
        f"/* Translated from D3D9 {ps.profile} (sha256={ps.sha256_hex[:16]}). */",
    ]
    if uses_ubo:
        lines.extend([
            f"layout(std140, set = 0, binding = {UBO_BINDING}) uniform G7Sm3PsConsts {{",
            f"    vec4  c[{ps.max_consts}];",
            "    ivec4 ic[16];",
            "    uvec4 bc;",
            "} ubo;",
            "",
        ])

    sampler_bindings: dict[int, str] = {}
    for sidx in sorted(ps.samplers):
        sd = ps.samplers[sidx]
        sampler_bindings[sidx] = {TEXTYPE_2D: "2d", TEXTYPE_CUBE: "cube", TEXTYPE_VOLUME: "volume"}[sd.tex_type]
        lines.append(f"layout(set = 0, binding = {sidx}) uniform {_GLSL_SAMPLER_TYPE[sd.tex_type]} s{sidx};")
    if sampler_bindings:
        lines.append("")

    for v in link.varyings:
        cent = "centroid " if v.centroid else ""
        lines.append(f"layout(location = {v.location}) {cent}in vec4 in_loc{v.location}; /* {v.semantic.name} */")

    for rt_idx in range(MAX_MRT_OUTPUTS):
        if ps.mrt_mask & (1 << rt_idx):
            lines.append(f"layout(location = {rt_idx}) out vec4 out_color{rt_idx};")
    lines.append("")

    for h in _glsl_helpers(ps):
        lines.append(h)

    lines.append("void main() {")
    for v in link.varyings:
        in_name = _reg_var_name(ps, v.ps_reg_type, v.ps_reg_num)
        lines.append(f"    vec4 {in_name} = in_loc{v.location};")
    if ps.uses_vpos:
        lines.append("    vec4 vPos = vec4(gl_FragCoord.xy - vec2(0.5), gl_FragCoord.z, gl_FragCoord.w);")
    if ps.uses_vface:
        lines.append("    vec4 vFace = vec4(gl_FrontFacing ? 1.0 : -1.0);")
    for r in range(ps.max_temps):
        if ps.temp_mask & (1 << r):
            lines.append(f"    vec4 r{r} = vec4(0.0);")
    if ps.uses_loop_reg:
        lines.append("    int aL = 0;")
    if ps.uses_predicate:
        lines.append("    bvec4 p0 = bvec4(false);")
    for rt_idx in range(MAX_MRT_OUTPUTS):
        if ps.mrt_mask & (1 << rt_idx):
            lines.append(f"    vec4 oC{rt_idx} = vec4(0.0);")
    if ps.writes_depth:
        lines.append("    vec4 oDepth = vec4(gl_FragCoord.z, 0.0, 0.0, 0.0);")

    lines.extend(_emit_insn_seq_with_loops(ps, ps.insns, 1, [0]))

    for rt_idx in range(MAX_MRT_OUTPUTS):
        if ps.mrt_mask & (1 << rt_idx):
            lines.append(f"    out_color{rt_idx} = oC{rt_idx};")
    if ps.writes_depth:
        lines.append("    gl_FragDepth = oDepth.x;")
    lines.append("}")

    return SM3GlslStage(
        stage="ps",
        profile=ps.profile,
        glsl_source="\n".join(lines) + "\n",
        uses_ubo=uses_ubo,
        ubo_binding=UBO_BINDING,
        sampler_bindings=sampler_bindings,
        mrt_mask=ps.mrt_mask,
        writes_depth=ps.writes_depth,
        uses_discard=ps.uses_discard,
        uses_derivatives=ps.uses_derivatives,
    )


def translate_sm3_pair_to_glsl(
    vs: SM3ShaderProgram,
    ps: SM3ShaderProgram,
    *,
    y_flip: bool = True,
) -> SM3GlslPair:
    """Link VS and PS by D3D9 semantic and translate both to Vulkan 1.2 GLSL 450."""
    link = link_sm3_pair(vs, ps)
    return SM3GlslPair(
        link=link,
        vs=_emit_vs_glsl(link, y_flip=y_flip),
        ps=_emit_ps_glsl(link),
        y_flip=y_flip,
    )
