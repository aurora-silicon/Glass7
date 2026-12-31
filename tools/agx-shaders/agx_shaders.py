#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""CLI for the Glass7 Direct3D 9 -> Mesa NIR -> G15C AGX3B shader translator & cache."""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import sys

# Allow direct invocation as `python3 tools/agx-shaders/agx_shaders.py ...`
_HERE = Path(__file__).resolve().parent
if str(_HERE.parent) not in sys.path:
    sys.path.insert(0, str(_HERE.parent))

import importlib.util  # noqa: E402


def _load_pkg():
    spec = importlib.util.spec_from_file_location(
        "agx_shaders_pkg",
        _HERE / "__init__.py",
        submodule_search_locations=[str(_HERE)],
    )
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    sys.modules["agx_shaders_pkg"] = mod
    spec.loader.exec_module(mod)
    return mod


def _cmd_translate(pkg, args: argparse.Namespace) -> int:
    if args.from_d3dprobe:
        abi_h = Path(args.d3dprobe_abi)
        vs, ps, hdr_sha = pkg.load_d3dprobe_shaders(abi_h)
        source_info = {"d3dprobe_abi_sha256": hdr_sha}
    else:
        vs = pkg.decode_d3d9_tokens(Path(args.vs).read_bytes(), expected_stage="vs")
        ps = pkg.decode_d3d9_tokens(Path(args.ps).read_bytes(), expected_stage="ps")
        source_info = {}

    linked = pkg.translate_d3d9_pair(vs, ps, y_flip=not args.no_y_flip, point_clamp=args.point_clamp)
    out = {
        "schema": "glass7.agx.d3d9-translate.v1",
        **source_info,
        "y_flip": linked.y_flip,
        "vertex_stride_bytes": linked.vertex_stride_bytes,
        "vs_d3d9_asm": pkg.disassemble_d3d9(vs),
        "ps_d3d9_asm": pkg.disassemble_d3d9(ps),
        "vs_glsl": linked.vs.glsl_source,
        "ps_glsl": linked.ps.glsl_source,
        "vs_runtime_consts": list(linked.vs.runtime_const_regs),
        "ps_runtime_consts": list(linked.ps.runtime_const_regs),
    }
    print(json.dumps(out, indent=2))
    return 0


def _cmd_compile(pkg, args: argparse.Namespace) -> int:
    os.umask(0o077)
    if args.from_d3dprobe:
        vs, ps, _ = pkg.load_d3dprobe_shaders(Path(args.d3dprobe_abi))
    else:
        vs = pkg.decode_d3d9_tokens(Path(args.vs).read_bytes(), expected_stage="vs")
        ps = pkg.decode_d3d9_tokens(Path(args.ps).read_bytes(), expected_stage="ps")

    compiler = pkg.G15CShaderCompiler(
        mesa_src=Path(args.mesa_src),
        mesa_cache=Path(args.mesa_cache),
        shader_cache=Path(args.shader_cache),
    )
    compiled = compiler.compile_pair(
        vs, ps, options=pkg.CompileOptions(y_flip=not args.no_y_flip, point_clamp=args.point_clamp)
    )
    if args.export:
        compiled.export_to(Path(args.export), force=args.force)

    summary = {
        "cache_key": compiled.cache_key,
        "cache_hit": compiled.cache_hit,
        "executed_on_device": False,
        "chip": compiled.receipt["chip"],
        "isa_encoding": compiled.receipt["isa_encoding"],
        "mesa_commit": compiled.receipt["mesa_commit"],
        "vs": compiled.receipt["shaders"]["vs"],
        "fs": compiled.receipt["shaders"]["fs"],
        "g7sb": compiled.receipt["g7sb"],
    }
    print(json.dumps(summary, indent=2))
    return 0


def _cmd_verify_bundle(pkg, args: argparse.Namespace) -> int:
    info = pkg.verify_g7sb_bundle(
        Path(args.bundle).read_bytes(),
        expected_sha256=args.expected_sha256,
        allow_self_digest=args.allow_self_digest,
    )
    print(json.dumps(info, indent=2))
    return 0


def main(argv: list[str] | None = None) -> int:
    pkg = _load_pkg()
    default_abi = _HERE.parent / "d3dprobe" / "g7d3d_abi.h"

    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_tr = sub.add_parser("translate", help="Validate & translate D3D9 VS+PS to GLSL 450")
    p_tr.add_argument("--from-d3dprobe", action="store_true")
    p_tr.add_argument("--d3dprobe-abi", default=str(default_abi))
    p_tr.add_argument("--vs", help="Raw D3D9 vs_2_0 bytecode binary")
    p_tr.add_argument("--ps", help="Raw D3D9 ps_2_0 bytecode binary")
    p_tr.add_argument("--no-y-flip", action="store_true")

    p_cc = sub.add_parser("compile", help="Translate, compile to NIR + G15C AGX3B, cache, and export")
    p_cc.add_argument("--from-d3dprobe", action="store_true")
    p_cc.add_argument("--d3dprobe-abi", default=str(default_abi))
    p_cc.add_argument("--vs", help="Raw D3D9 vs_2_0 bytecode binary")
    p_cc.add_argument("--ps", help="Raw D3D9 ps_2_0 bytecode binary")
    p_cc.add_argument("--mesa-src", required=True, help="Pinned local Aurora Mesa source checkout")
    p_cc.add_argument("--mesa-cache", required=True, help="Private Mesa build cache outside repos")
    p_cc.add_argument("--shader-cache", required=True, help="Private shader cache directory outside repos")
    p_cc.add_argument("--export", help="Optional private export directory outside repos")
    p_cc.add_argument("--force", action="store_true")
    p_cc.add_argument("--no-y-flip", action="store_true")
    for command in (p_tr, p_cc):
        command.add_argument("--point-clamp", action="store_true",
                             help="Bind texld to fixed, resident BGRA8 point/clamp image banks")

    p_vb = sub.add_parser("verify-bundle", help="Verify a .g7sb physical-compatible bundle")
    p_vb.add_argument("bundle", help="Path to .g7sb bundle")
    p_vb.add_argument("--expected-sha256", help="Pinned full-file SHA-256 hex digest")
    p_vb.add_argument("--allow-self-digest", action="store_true", help="Host inspection only")

    args = ap.parse_args(argv)
    if args.cmd in ("translate", "compile") and not args.from_d3dprobe:
        if not args.vs or not args.ps:
            ap.error("specify --from-d3dprobe or both --vs and --ps")

    if args.cmd == "translate":
        return _cmd_translate(pkg, args)
    if args.cmd == "compile":
        return _cmd_compile(pkg, args)
    if args.cmd == "verify-bundle":
        return _cmd_verify_bundle(pkg, args)
    return 2


if __name__ == "__main__":
    sys.exit(main())
