# SPDX-License-Identifier: MIT
"""Glass7 Direct3D 9 (SM 2.0) -> Mesa NIR -> G15C AGX3B shader translator & cache."""

from .d3d9_bc import (
    D3D9ShaderError,
    D3D9ShaderProgram,
    decode_d3d9_tokens,
    disassemble_d3d9,
    evaluate_d3d9_program,
    extract_c_u32_array,
    load_d3dprobe_shaders,
)
from .d3d9_to_glsl import (
    D3D9GlslTranslation,
    D3D9LinkResult,
    translate_d3d9_pair,
    translate_d3d9_shader,
)
from .compiler import (
    CompileOptions,
    CompiledShaderProgram,
    G15CShaderCache,
    G15CShaderCompiler,
    pack_g7sb_bundle,
    verify_g7sb_bundle,
)

__all__ = [
    "CompileOptions",
    "CompiledShaderProgram",
    "D3D9GlslTranslation",
    "D3D9LinkResult",
    "D3D9ShaderError",
    "D3D9ShaderProgram",
    "G15CShaderCache",
    "G15CShaderCompiler",
    "decode_d3d9_tokens",
    "disassemble_d3d9",
    "evaluate_d3d9_program",
    "extract_c_u32_array",
    "load_d3dprobe_shaders",
    "pack_g7sb_bundle",
    "translate_d3d9_pair",
    "translate_d3d9_shader",
    "verify_g7sb_bundle",
]
