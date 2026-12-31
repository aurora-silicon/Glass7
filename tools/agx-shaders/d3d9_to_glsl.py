#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Validated Direct3D 9 SM 2.0 -> Vulkan 1.2 GLSL 450 translator & VS/PS linker.

Produces deterministic GLSL 450 matching Glass7's G15C native render pipeline:
  - Vertex shaders pull vertices from a 64-bit G7VertexBuffer GPU VA passed in
    push constant u0..u3 (G7R_DATA_VA + G7R_VS_UNIFORM_OFF) and read referenced
    runtime D3D9 c0..c31 constants from packed push constants sourced via Ioto
    from G7R_DATA_VA + G7S_VS_CONST_OFF.
  - Pixel shaders interpolate linked varyings (location 0 = COLOR0/v0,
    location 1 = TEXCOORD0/t0, location 2 = TEXCOORD1/t1), read referenced
    runtime D3D9 c0..c31 constants from packed push constants sourced via Ioto
    from G7R_DATA_VA + G7S_PS_CONST_OFF, and store out_color to location 0.
"""

from __future__ import annotations

from dataclasses import dataclass

from .d3d9_bc import (
    CHAN_CHARS,
    D3D9Insn,
    D3D9ShaderError,
    D3D9ShaderProgram,
    MATRIX_SPECS,
    MAX_CONSTS,
    OP_ABS,
    OP_ADD,
    OP_CMP,
    OP_CRS,
    OP_DP2ADD,
    OP_DP3,
    OP_DP4,
    OP_EXP,
    OP_FRC,
    OP_LOG,
    OP_LRP,
    OP_MAD,
    OP_MAX,
    OP_MIN,
    OP_MOV,
    OP_MUL,
    OP_NRM,
    OP_POW,
    OP_RCP,
    OP_RSQ,
    OP_SGE,
    OP_SINCOS,
    OP_SLT,
    OP_SUB,
    OP_TEX,
    PS_IN_COLOR0,
    PS_IN_TEX0,
    PS_IN_TEX1,
    PS_OUT_COLOR0,
    RT_ATTROUT,
    RT_COLOROUT,
    RT_CONST,
    RT_INPUT,
    RT_RASTOUT,
    RT_TEMP,
    RT_TEXCRDOUT,
    RT_TEXTURE,
    SrcOperand,
    VS_IN_TEX0,
    VS_IN_TEX1,
    VS_OUT_COLOR0,
    VS_OUT_POS,
    VS_OUT_TEX0,
    VS_OUT_TEX1,
)

# Fixed G7R_DATA_VA offsets (matching g7_agx_shader_abi.h)
G7R_DATA_VA = 0x40_0000_0000
G7S_VS_CONST_OFF = 0x0400
G7S_PS_CONST_OFF = 0x0600
G7S_CONST_SLOT_BYTES = 16
G7S_TILE_OFFSET = 0x0800
G7S_TILE_BYTES = 1024


@dataclass(frozen=True)
class UniformRangeSpec:
    start_halfs: int
    size_halfs: int
    data_offset: int
    gpu_va: int
    first_const_reg: int
    const_count: int


@dataclass(frozen=True)
class D3D9GlslTranslation:
    stage: str
    glsl_source: str
    runtime_const_regs: tuple[int, ...]
    uniform_ranges: tuple[UniformRangeSpec, ...]
    reserved_halfs: int
    vertex_stride_bytes: int


@dataclass(frozen=True)
class D3D9LinkResult:
    vs: D3D9GlslTranslation
    ps: D3D9GlslTranslation
    vertex_stride_bytes: int
    y_flip: bool


def _runtime_const_regs(prog: D3D9ShaderProgram) -> tuple[int, ...]:
    return tuple(k for k in range(MAX_CONSTS) if prog.runtime_const_mask & (1 << k))


def _build_const_ranges(
    regs: tuple[int, ...],
    *,
    base_half: int,
    data_base_off: int,
) -> tuple[tuple[UniformRangeSpec, ...], int]:
    ranges: list[UniformRangeSpec] = []
    cur_half = base_half
    i = 0
    while i < len(regs):
        start_reg = regs[i]
        j = i + 1
        while j < len(regs) and regs[j] == regs[j - 1] + 1:
            j += 1
        run_len = j - i
        run_halfs = run_len * 8
        off = data_base_off + start_reg * G7S_CONST_SLOT_BYTES
        ranges.append(
            UniformRangeSpec(
                start_halfs=cur_half,
                size_halfs=run_halfs,
                data_offset=off,
                gpu_va=G7R_DATA_VA + off,
                first_const_reg=start_reg,
                const_count=run_len,
            )
        )
        cur_half += run_halfs
        i = j
    return tuple(ranges), cur_half


def _vertex_stride_for_vs(vs: D3D9ShaderProgram) -> int:
    if vs.input_mask & VS_IN_TEX1:
        return 64
    if vs.input_mask & VS_IN_TEX0:
        return 48
    return 32


def _glsl_float_bits(bits: int) -> str:
    return f"uintBitsToFloat(0x{bits & 0xFFFFFFFF:08x}u)"


def _glsl_src_base(prog: D3D9ShaderProgram, rt: int, rn: int) -> str:
    if rt == RT_TEMP:
        return f"r{rn}"
    if rt == RT_CONST:
        if rn in prog.defs:
            df = prog.defs[rn]
            args = ", ".join(_glsl_float_bits(b) for b in df.raw_bits)
            return f"vec4({args})"
        return f"pc.c{rn}"
    if prog.stage == "vs" and rt == RT_INPUT:
        return f"v{rn}"
    if prog.stage == "ps" and rt == RT_INPUT and rn == 0:
        return "v0"
    if prog.stage == "ps" and rt == RT_TEXTURE and rn in (0, 1):
        return f"t{rn}"
    raise D3D9ShaderError("ERR_REGISTER", f"untranslatable source ({rt}, {rn})")


def _glsl_src_expr(prog: D3D9ShaderProgram, src: SrcOperand, reg_offset: int = 0) -> str:
    base = _glsl_src_base(prog, src.reg_type, src.reg_num + reg_offset)
    swz = "".join(CHAN_CHARS[c] for c in src.swizzle)
    expr = f"({base}).{swz}"
    m = src.src_mod
    if m == 0x0:
        return expr
    if m == 0x1:
        return f"(-({expr}))"
    if m == 0x2:
        return f"(({expr}) - vec4(0.5))"
    if m == 0x3:
        return f"(-(({expr}) - vec4(0.5)))"
    if m == 0x4:
        return f"(vec4(2.0) * (({expr}) - vec4(0.5)))"
    if m == 0x5:
        return f"(vec4(-2.0) * (({expr}) - vec4(0.5)))"
    if m == 0x6:
        return f"(vec4(1.0) - ({expr}))"
    if m == 0x7:
        return f"(vec4(2.0) * ({expr}))"
    if m == 0x8:
        return f"(vec4(-2.0) * ({expr}))"
    if m == 0xB:
        return f"abs({expr})"
    if m == 0xC:
        return f"(-abs({expr}))"
    raise D3D9ShaderError("ERR_MODIFIER", f"untranslatable srcmod {m}")


def _glsl_dst_name(prog: D3D9ShaderProgram, rt: int, rn: int) -> str:
    if rt == RT_TEMP:
        return f"r{rn}"
    if prog.stage == "vs":
        if rt == RT_RASTOUT and rn == 0:
            return "oPos"
        if rt == RT_ATTROUT and rn == 0:
            return "oD0"
        if rt == RT_TEXCRDOUT and rn == 0:
            return "oT0"
        if rt == RT_TEXCRDOUT and rn == 1:
            return "oT1"
    else:
        if rt == RT_COLOROUT and rn == 0:
            return "oC0"
    raise D3D9ShaderError("ERR_REGISTER", f"untranslatable dst ({rt}, {rn})")


def _emit_insn_lines(prog: D3D9ShaderProgram, ins: D3D9Insn) -> list[str]:
    op = ins.opcode
    if op == OP_TEX:
        uv, sampler = ins.srcs
        offset = G7S_TILE_OFFSET + sampler.reg_num * G7S_TILE_BYTES
        rhs = f"g7_point(t{uv.reg_num}.xy, {offset}u)"
    elif op == OP_MOV:
        rhs = _glsl_src_expr(prog, ins.srcs[0])
    elif op == OP_ADD:
        rhs = f"({_glsl_src_expr(prog, ins.srcs[0])} + {_glsl_src_expr(prog, ins.srcs[1])})"
    elif op == OP_SUB:
        rhs = f"({_glsl_src_expr(prog, ins.srcs[0])} - {_glsl_src_expr(prog, ins.srcs[1])})"
    elif op == OP_MUL:
        rhs = f"({_glsl_src_expr(prog, ins.srcs[0])} * {_glsl_src_expr(prog, ins.srcs[1])})"
    elif op == OP_MAD:
        rhs = (
            f"fma({_glsl_src_expr(prog, ins.srcs[0])}, "
            f"{_glsl_src_expr(prog, ins.srcs[1])}, "
            f"{_glsl_src_expr(prog, ins.srcs[2])})"
        )
    elif op == OP_DP3:
        rhs = (
            f"vec4(dot(({_glsl_src_expr(prog, ins.srcs[0])}).xyz, "
            f"({_glsl_src_expr(prog, ins.srcs[1])}).xyz))"
        )
    elif op == OP_DP4:
        rhs = (
            f"vec4(dot({_glsl_src_expr(prog, ins.srcs[0])}, "
            f"{_glsl_src_expr(prog, ins.srcs[1])}))"
        )
    elif op == OP_DP2ADD:
        rhs = (
            f"vec4(dot(({_glsl_src_expr(prog, ins.srcs[0])}).xy, "
            f"({_glsl_src_expr(prog, ins.srcs[1])}).xy) + "
            f"({_glsl_src_expr(prog, ins.srcs[2])}).x)"
        )
    elif op == OP_MIN:
        rhs = f"min({_glsl_src_expr(prog, ins.srcs[0])}, {_glsl_src_expr(prog, ins.srcs[1])})"
    elif op == OP_MAX:
        rhs = f"max({_glsl_src_expr(prog, ins.srcs[0])}, {_glsl_src_expr(prog, ins.srcs[1])})"
    elif op == OP_SLT:
        rhs = (
            f"vec4(lessThan({_glsl_src_expr(prog, ins.srcs[0])}, "
            f"{_glsl_src_expr(prog, ins.srcs[1])}))"
        )
    elif op == OP_SGE:
        rhs = (
            f"vec4(greaterThanEqual({_glsl_src_expr(prog, ins.srcs[0])}, "
            f"{_glsl_src_expr(prog, ins.srcs[1])}))"
        )
    elif op == OP_LRP:
        # D3D9: dst = s0 * (s1 - s2) + s2 == mix(s2, s1, s0)
        s0 = _glsl_src_expr(prog, ins.srcs[0])
        s1 = _glsl_src_expr(prog, ins.srcs[1])
        s2 = _glsl_src_expr(prog, ins.srcs[2])
        rhs = f"fma({s0}, ({s1} - {s2}), {s2})"
    elif op == OP_CMP:
        # D3D9: dst = (s0 >= 0.0) ? s1 : s2
        s0 = _glsl_src_expr(prog, ins.srcs[0])
        s1 = _glsl_src_expr(prog, ins.srcs[1])
        s2 = _glsl_src_expr(prog, ins.srcs[2])
        rhs = f"mix({s2}, {s1}, greaterThanEqual({s0}, vec4(0.0)))"
    elif op == OP_FRC:
        rhs = f"fract({_glsl_src_expr(prog, ins.srcs[0])})"
    elif op == OP_ABS:
        rhs = f"abs({_glsl_src_expr(prog, ins.srcs[0])})"
    elif op == OP_RCP:
        rhs = f"g7_rcp({_glsl_src_expr(prog, ins.srcs[0])})"
    elif op == OP_RSQ:
        rhs = f"g7_rsq({_glsl_src_expr(prog, ins.srcs[0])})"
    elif op == OP_EXP:
        rhs = f"g7_exp2({_glsl_src_expr(prog, ins.srcs[0])})"
    elif op == OP_LOG:
        rhs = f"g7_log2({_glsl_src_expr(prog, ins.srcs[0])})"
    elif op == OP_POW:
        rhs = f"g7_pow({_glsl_src_expr(prog, ins.srcs[0])}, {_glsl_src_expr(prog, ins.srcs[1])})"
    elif op == OP_NRM:
        rhs = f"g7_nrm({_glsl_src_expr(prog, ins.srcs[0])})"
    elif op == OP_CRS:
        rhs = (
            f"vec4(cross(({_glsl_src_expr(prog, ins.srcs[0])}).xyz, "
            f"({_glsl_src_expr(prog, ins.srcs[1])}).xyz), 0.0)"
        )
    elif op == OP_SINCOS:
        s0 = _glsl_src_expr(prog, ins.srcs[0])
        rhs = f"vec4(cos(({s0}).x), sin(({s0}).x), 0.0, 0.0)"
    elif op in MATRIX_SPECS:
        rows, dot_len = MATRIX_SPECS[op]
        s0 = _glsl_src_expr(prog, ins.srcs[0])
        dots: list[str] = []
        for r in range(rows):
            sr = _glsl_src_expr(prog, ins.srcs[1], reg_offset=r)
            if dot_len == 4:
                dots.append(f"dot({s0}, {sr})")
            else:
                dots.append(f"dot(({s0}).xyz, ({sr}).xyz)")
        while len(dots) < 4:
            dots.append("0.0")
        rhs = f"vec4({', '.join(dots)})"
    else:
        raise D3D9ShaderError("ERR_UNSUPPORTED_OP", f"untranslatable opcode 0x{op:04X}")

    dst_name = _glsl_dst_name(prog, ins.dst.reg_type, ins.dst.reg_num)
    lines = ["    {", f"        vec4 _t = {rhs};"]
    if ins.dst.saturate:
        lines.append("        _t = clamp(_t, vec4(0.0), vec4(1.0));")
    if ins.dst.write_mask == 0xF:
        lines.append(f"        {dst_name} = _t;")
    else:
        mask_str = "".join(CHAN_CHARS[c] for c in range(4) if ins.dst.write_mask & (1 << c))
        lines.append(f"        {dst_name}.{mask_str} = _t.{mask_str};")
    lines.append("    }")
    return lines


def _needed_helpers(prog: D3D9ShaderProgram) -> list[str]:
    ops = {ins.opcode for ins in prog.insns}
    helpers: list[str] = []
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
    if OP_LOG in ops or OP_POW in ops:
        helpers.append(
            "vec4 g7_log2(vec4 x) {\n"
            "    return log2(max(abs(x), vec4(1e-30)));\n"
            "}\n"
        )
    if OP_EXP in ops or OP_POW in ops:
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
    return helpers


def translate_d3d9_shader(
    prog: D3D9ShaderProgram,
    *,
    y_flip: bool = True,
    linked_ps_input_mask: int | None = None,
    point_clamp: bool = False,
) -> D3D9GlslTranslation:
    """Translate a validated D3D9 SM 2.0 VS or PS program into Vulkan 1.2 GLSL 450."""
    if prog.sampler_mask and not point_clamp:
        raise D3D9ShaderError("ERR_SAMPLER_STATE", "texld requires explicit point/clamp images")
    const_regs = _runtime_const_regs(prog)
    lines: list[str] = [
        "#version 450",
    ]

    if prog.stage == "vs":
        stride = _vertex_stride_for_vs(prog)
        if const_regs:
            ranges, reserved_halfs = _build_const_ranges(
                const_regs, base_half=8, data_base_off=G7S_VS_CONST_OFF
            )
        else:
            ranges, reserved_halfs = (), 4
        lines.append("#extension GL_EXT_buffer_reference : require")
        lines.append("#extension GL_EXT_scalar_block_layout : require")
        lines.append("")
        lines.append(f"/* Translated from D3D9 vs_2_0 (sha256={prog.sha256_hex[:16]}, y_flip={int(y_flip)}). */")
        lines.append("struct G7Vertex {")
        lines.append("    vec4 pos;")
        lines.append("    vec4 color;")
        if stride >= 48:
            lines.append("    vec4 tex0;")
        if stride >= 64:
            lines.append("    vec4 tex1;")
        lines.append("};")
        lines.append("")
        lines.append("layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer G7VertexBuffer {")
        lines.append("    G7Vertex verts[];")
        lines.append("};")
        lines.append("")
        lines.append("layout(push_constant, scalar) uniform G7VsPushConstants {")
        lines.append("    G7VertexBuffer vb;")
        if const_regs:
            lines.append("    uvec2 _pad_vb;")
        for k in const_regs:
            lines.append(f"    vec4 c{k};")
        lines.append("} pc;")
        lines.append("")

        emit_color0 = bool(prog.output_mask & VS_OUT_COLOR0) and (
            linked_ps_input_mask is None or bool(linked_ps_input_mask & PS_IN_COLOR0)
        )
        emit_tex0 = bool(prog.output_mask & VS_OUT_TEX0) and (
            linked_ps_input_mask is None or bool(linked_ps_input_mask & PS_IN_TEX0)
        )
        emit_tex1 = bool(prog.output_mask & VS_OUT_TEX1) and (
            linked_ps_input_mask is None or bool(linked_ps_input_mask & PS_IN_TEX1)
        )

        if emit_color0:
            lines.append("layout(location = 0) out vec4 out_oD0;")
        if emit_tex0:
            lines.append("layout(location = 1) out vec4 out_oT0;")
        if emit_tex1:
            lines.append("layout(location = 2) out vec4 out_oT1;")
        lines.append("")

        for h in _needed_helpers(prog):
            lines.append(h)

        lines.append("void main() {")
        lines.append("    G7Vertex _v = pc.vb.verts[gl_VertexIndex];")
        sem_field = {
            "POSITION0": "_v.pos",
            "COLOR0": "_v.color",
            "TEXCOORD0": "_v.tex0",
            "TEXCOORD1": "_v.tex1",
        }
        for d in prog.decls:
            lines.append(f"    vec4 v{d.reg_num} = {sem_field[d.semantic]};")
        for r in range(12):
            if prog.temp_mask & (1 << r):
                lines.append(f"    vec4 r{r} = vec4(0.0);")
        lines.append("    vec4 oPos = vec4(0.0);")
        if prog.output_mask & VS_OUT_COLOR0:
            lines.append("    vec4 oD0 = vec4(0.0);")
        if prog.output_mask & VS_OUT_TEX0:
            lines.append("    vec4 oT0 = vec4(0.0);")
        if prog.output_mask & VS_OUT_TEX1:
            lines.append("    vec4 oT1 = vec4(0.0);")

        for ins in prog.insns:
            lines.extend(_emit_insn_lines(prog, ins))

        if y_flip:
            lines.append("    gl_Position = vec4(oPos.x, -oPos.y, oPos.z, oPos.w);")
        else:
            lines.append("    gl_Position = oPos;")
        if emit_color0:
            lines.append("    out_oD0 = oD0;")
        if emit_tex0:
            lines.append("    out_oT0 = oT0;")
        if emit_tex1:
            lines.append("    out_oT1 = oT1;")
        lines.append("}")
        return D3D9GlslTranslation(
            stage="vs",
            glsl_source="\n".join(lines) + "\n",
            runtime_const_regs=const_regs,
            uniform_ranges=ranges,
            reserved_halfs=reserved_halfs,
            vertex_stride_bytes=stride,
        )

    # Pixel shader (ps_2_0)
    ranges, reserved_halfs = _build_const_ranges(
        const_regs, base_half=0, data_base_off=G7S_PS_CONST_OFF
    )
    if const_regs or prog.sampler_mask:
        lines.append("#extension GL_EXT_scalar_block_layout : require")
    if prog.sampler_mask:
        lines.extend([
            "#extension GL_EXT_buffer_reference : require",
            "#extension GL_EXT_buffer_reference_uvec2 : require",
            "layout(buffer_reference, scalar, buffer_reference_align=16) readonly buffer Tile { uint bgra[256]; };",
            "vec4 g7_point(vec2 uv, uint offset) {",
            "    uv = mix(uv, vec2(0.0), isnan(uv));",
            "    uvec2 p = min(uvec2(clamp(uv, 0.0, 1.0) * 16.0), uvec2(15));",
            f"    Tile t = Tile(uvec2(offset, {G7R_DATA_VA >> 32}u));",
            "    return unpackUnorm4x8(t.bgra[p.y * 16u + p.x]).bgra;",
            "}",
        ])
    lines.append("")
    lines.append(f"/* Translated from D3D9 ps_2_0 (sha256={prog.sha256_hex[:16]}). */")
    if const_regs:
        lines.append("layout(push_constant, scalar) uniform G7PsPushConstants {")
        for k in const_regs:
            lines.append(f"    vec4 c{k};")
        lines.append("} pc;")
        lines.append("")

    if prog.input_mask & PS_IN_COLOR0:
        lines.append("layout(location = 0) in vec4 in_v0;")
    if prog.input_mask & PS_IN_TEX0:
        lines.append("layout(location = 1) in vec4 in_t0;")
    if prog.input_mask & PS_IN_TEX1:
        lines.append("layout(location = 2) in vec4 in_t1;")
    lines.append("layout(location = 0) out vec4 out_color;")
    lines.append("")

    for h in _needed_helpers(prog):
        lines.append(h)

    lines.append("void main() {")
    if prog.input_mask & PS_IN_COLOR0:
        lines.append("    vec4 v0 = in_v0;")
    if prog.input_mask & PS_IN_TEX0:
        lines.append("    vec4 t0 = in_t0;")
    if prog.input_mask & PS_IN_TEX1:
        lines.append("    vec4 t1 = in_t1;")
    for r in range(12):
        if prog.temp_mask & (1 << r):
            lines.append(f"    vec4 r{r} = vec4(0.0);")
    lines.append("    vec4 oC0 = vec4(0.0);")

    for ins in prog.insns:
        lines.extend(_emit_insn_lines(prog, ins))

    lines.append("    out_color = oC0;")
    lines.append("}")
    return D3D9GlslTranslation(
        stage="ps",
        glsl_source="\n".join(lines) + "\n",
        runtime_const_regs=const_regs,
        uniform_ranges=ranges,
        reserved_halfs=reserved_halfs,
        vertex_stride_bytes=0,
    )


def translate_d3d9_pair(
    vs: D3D9ShaderProgram,
    ps: D3D9ShaderProgram,
    *,
    y_flip: bool = True,
    point_clamp: bool = False,
) -> D3D9LinkResult:
    """Validate cross-stage VS <-> PS linkage and translate both shaders to GLSL 450."""
    if vs.stage != "vs":
        raise D3D9ShaderError("ERR_VERSION", "first shader must be vs_2_0")
    if ps.stage != "ps":
        raise D3D9ShaderError("ERR_VERSION", "second shader must be ps_2_0")
    if (vs.output_mask & VS_OUT_POS) == 0:
        raise D3D9ShaderError("ERR_OUTPUT", "VS does not write oPos")
    if (ps.output_mask & PS_OUT_COLOR0) == 0:
        raise D3D9ShaderError("ERR_OUTPUT", "PS does not write oC0")

    if (ps.input_mask & PS_IN_COLOR0) and not (vs.output_mask & VS_OUT_COLOR0):
        raise D3D9ShaderError("ERR_LINKAGE", "PS reads v0 (COLOR0) but VS never writes oD0")
    if (ps.input_mask & PS_IN_TEX0) and not (vs.output_mask & VS_OUT_TEX0):
        raise D3D9ShaderError("ERR_LINKAGE", "PS reads t0 (TEXCOORD0) but VS never writes oT0")
    if (ps.input_mask & PS_IN_TEX1) and not (vs.output_mask & VS_OUT_TEX1):
        raise D3D9ShaderError("ERR_LINKAGE", "PS reads t1 (TEXCOORD1) but VS never writes oT1")

    vs_tr = translate_d3d9_shader(vs, y_flip=y_flip, linked_ps_input_mask=ps.input_mask)
    ps_tr = translate_d3d9_shader(ps, y_flip=y_flip, point_clamp=point_clamp)
    return D3D9LinkResult(
        vs=vs_tr,
        ps=ps_tr,
        vertex_stride_bytes=vs_tr.vertex_stride_bytes,
        y_flip=y_flip,
    )
