#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compile real G15C native VS/FS/BG/EOT shaders from public Aurora Mesa sources.

Strictly read-only with respect to Mesa and Glass7 (zero external blobs, zero
source mutation):
  1. Compiles shaders/g7_raster.{vert,frag} to Vulkan 1.2 SPIR-V using
     glslangValidator and validates both modules with spirv-val.
  2. Either reuses a prebuilt Mesa native-tools root (--mesa-tools) OR builds
     only the minimal LLVM-free Mesa NIR/VTN/util static libraries plus Aurora
     AGX3B compiler sources directly from a public Mesa source checkout
     (--mesa-src, optionally caching the Meson/compiler objects in --mesa-cache).
  3. Builds and runs g7_render_compiler, producing real G15C AGX3B code
     containers, 16 KiB 10-core USC helper base page, linked VIT, 4 Ioto stage
     programs, AGX3B disassemblies, g7_render_bundle.h, and render_shaders.json
     in a fresh private output directory outside all repositories.
"""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
GLASS7_ROOT = HERE.parents[2]
VS_SRC = HERE / "shaders" / "g7_raster.vert"
FS_SRC = HERE / "shaders" / "g7_raster.frag"

# These two files are the only compiler TUs that include libagx.h (OpenCL-C
# texture/mesh lowering helpers); our texture-free, mesh-free self-test
# shaders do not invoke them, allowing a pure LLVM-free build from public Mesa.
EXCLUDED_LIBAGX_COMPILER_FILES = frozenset({
    "agx_nir_lower_texture.c",
    "agx_nir_gen1_mesh.c",
})


def digest(path: Path) -> str:
    return sha256(path.read_bytes()).hexdigest()


def resolve_tool(env_name: str, candidates: tuple[str, ...]) -> str:
    env_val = os.environ.get(env_name)
    if env_val:
        found = shutil.which(env_val) or (env_val if Path(env_val).is_file() else None)
        if found:
            return found
        raise RuntimeError(f"{env_name}={env_val!r} not executable")
    for cand in candidates:
        p = Path(cand)
        if p.is_absolute():
            if p.is_file() and os.access(p, os.X_OK):
                return str(p)
        else:
            found = shutil.which(cand)
            if found:
                return found
    raise RuntimeError(f"missing tool for {env_name}: {candidates}")


def resolve_python_with_mako() -> str:
    candidates = [
        os.environ.get("MESA_PYTHON"),
        sys.executable,
        shutil.which("python3"),
        "/usr/bin/python3",
    ]
    for cand in candidates:
        if not cand:
            continue
        res = subprocess.run(
            [cand, "-c", "import mako, yaml"],
            capture_output=True,
            text=True,
        )
        if res.returncode == 0:
            return cand
    raise RuntimeError("no Python interpreter with both 'mako' and 'yaml' found")


def run_checked(cmd: list[str], cwd: Path | None = None) -> str:
    res = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if res.returncode != 0:
        detail = (res.stdout + "\n" + res.stderr).strip()
        raise RuntimeError(f"command failed (rc={res.returncode}): {' '.join(cmd)}\n{detail}")
    return res.stdout


def git_rev_parse(repo: Path) -> str | None:
    res = subprocess.run(
        ["git", "--no-optional-locks", "-C", str(repo), "rev-parse", "HEAD"],
        capture_output=True,
        text=True,
    )
    return res.stdout.strip() if res.returncode == 0 else None


def find_agx_subdir(mesa_src: Path) -> Path:
    for name in ("aurora", "asahi"):
        cand = mesa_src / "src" / name
        if (cand / "compiler" / "agx_compile.c").is_file():
            return cand
    raise RuntimeError(f"could not locate src/{{aurora,asahi}}/compiler/agx_compile.c under {mesa_src}")


def extract_mesa_lead(agx_lib: Path, dest: Path) -> None:
    """Extract only the standalone G15C container-lead and USC base-page helpers."""
    text = (agx_lib / "agx_linker.c").read_text(encoding="utf-8")
    parts = []
    for start, end, close_tok, optional in (
        ("#define AGX3_CONTAINER_LEAD", "agx3_fill_helper_table(", "\n}", False),
        ("static void\nagx3_fill_helper_terminals(", "agx3_fill_helper_terminals(", "\n}", False),
        ("static const uint8_t agx3_nop_06_64[64]", "agx3_nop_06_64[64]", "\n};", True),
        ("void\nagx3_build_container_lead(", "agx3_build_container_lead(", "\n}", False),
        ("void\nagx3_build_usc_base_page(", "agx3_build_usc_base_page(", "\n}", False),
    ):
        idx = text.find(start)
        if idx < 0:
            if optional:
                continue
            raise RuntimeError(f"missing {start!r} in {agx_lib / 'agx_linker.c'}")
        stop = text.index(close_tok, text.index(end, idx))
        chunk = ("static " if start.startswith("void") else "") + text[idx : stop + len(close_tok)]
        parts.append(chunk)
    dest.write_text("\n".join(parts) + "\n", encoding="utf-8")


def generate_disasm(isa_dir: Path, xml_name: str, dest_c: Path, py: str) -> None:
    gen = isa_dir / "gen-disasm.py"
    xml = isa_dir / xml_name
    if not gen.is_file() or not xml.is_file():
        raise RuntimeError(f"missing disassembler generator or {xml_name} under {isa_dir}")
    gen_text = gen.read_text(encoding="utf-8")
    cmd = [py, str(gen), str(xml)]
    if "--prefix" in gen_text:
        prefix = xml.stem.lower() + "_"
        cmd.extend(["--prefix", prefix])
    src = run_checked(cmd)
    dest_c.write_text(src, encoding="utf-8")


def detect_tib_x_alpha_one(agx_lib: Path) -> int:
    hdr = (agx_lib / "agx_tilebuffer.h").read_text(encoding="utf-8")
    m = re.search(
        r"agx_nir_lower_tilebuffer_with_conversions\s*\(([^)]+)\)",
        hdr,
        re.S,
    )
    return 1 if (m and "x_alpha_one" in m.group(1)) else 0


def parse_libasahi_agx_files(compiler_meson: Path) -> list[str]:
    text = compiler_meson.read_text(encoding="utf-8")
    m = re.search(r"libasahi_agx_files\s*=\s*files\((.*?)\n\)", text, re.S)
    if not m:
        raise RuntimeError(f"failed to parse libasahi_agx_files from {compiler_meson}")
    names = re.findall(r"'([^']+)'", m.group(1))
    return [
        n
        for n in names
        if n.endswith(".c") and n not in EXCLUDED_LIBAGX_COMPILER_FILES
    ]


def ensure_mesa_src_cache(
    mesa_src: Path,
    cache_dir: Path,
    py: str,
    meson: str,
    ninja: str,
) -> tuple[Path, list[str], list[str], list[Path], Path]:
    """Configure minimal LLVM-free Mesa NIR/VTN build and compile Aurora AGX3B objects."""
    builddir = cache_dir / "meson-build"
    gen_dir = cache_dir / "agx-gen"
    obj_dir = cache_dir / "agx-obj"
    agx_dir = find_agx_subdir(mesa_src)
    compiler_dir = agx_dir / "compiler"
    isa_dir = agx_dir / "isa"
    genxml_dir = agx_dir / "genxml"
    lib_dir = agx_dir / "lib"
    layout_dir = agx_dir / "layout"
    nir_dir = mesa_src / "src" / "compiler" / "nir"

    if not (builddir / "build.ninja").is_file():
        cache_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
        run_checked(
            [
                meson,
                "setup",
                str(builddir),
                str(mesa_src),
                "-Dplatforms=",
                "-Dglx=disabled",
                "-Dgallium-drivers=softpipe",
                "-Dvulkan-drivers=",
                "-Dtools=nir",
                "-Dllvm=disabled",
                "-Dopengl=true",
                "-Dgles1=disabled",
                "-Dgles2=disabled",
                "-Degl=disabled",
                "-Dgbm=disabled",
                "-Dvalgrind=disabled",
                "-Dlibunwind=disabled",
                "-Dzstd=disabled",
                "--buildtype=release",
                "-Dpython.install_env=auto",
            ]
        )

    mesa_libs = [
        builddir / "src/compiler/spirv/libvtn.a",
        builddir / "src/compiler/nir/libnir.a",
        builddir / "src/compiler/libcompiler.a",
        builddir / "src/util/libmesa_util.a",
        builddir / "src/util/libmesa_util_simd.a",
        builddir / "src/c11/impl/libmesa_util_c11.a",
        builddir / "src/util/blake3/libblake3.a",
    ]
    targets = [
        "src/compiler/spirv/spirv2nir",
        *(str(lib.relative_to(builddir)) for lib in mesa_libs),
    ]
    run_checked([ninja, "-C", str(builddir), *targets])

    # Extract exact configured compiler and linker flags from spirv2nir.
    commands = run_checked([ninja, "-t", "commands", "src/compiler/spirv/spirv2nir"], cwd=builddir)
    cc_cmd = next(
        shlex.split(line)
        for line in commands.splitlines()
        if "spirv2nir.c.o" in line and "-c" in shlex.split(line)
    )
    ld_cmd = next(
        shlex.split(line)
        for line in commands.splitlines()
        if "spirv2nir.c.o" in line and "-c" not in shlex.split(line)
    )
    cc_flags = [
        f
        for f in cc_cmd[: cc_cmd.index("-MD")]
        if f not in ("-Werror", "-Werror=pointer-arith", "-Werror=gnu-empty-initializer", "-Wgnu-pointer-arith")
    ]
    # Normalize relative -I paths from builddir to absolute paths.
    norm_cc: list[str] = []
    i = 0
    while i < len(cc_flags):
        tok = cc_flags[i]
        if tok == "-I" and i + 1 < len(cc_flags):
            p = Path(cc_flags[i + 1])
            norm_cc.extend(["-I", str(p if p.is_absolute() else (builddir / p).resolve())])
            i += 2
        elif tok.startswith("-I") and len(tok) > 2:
            p = Path(tok[2:])
            norm_cc.append("-I" + str(p if p.is_absolute() else (builddir / p).resolve()))
            i += 1
        else:
            norm_cc.append(tok)
            i += 1
    cc_flags = norm_cc

    ld_extra: list[str] = []
    for tok in ld_cmd:
        if (
            "SPIRV" in tok
            or tok.startswith("-L")
            or tok.startswith("-Wl,-rpath")
            or tok in ("-lc++", "-lstdc++", "-lz", "-lm", "-pthread")
        ):
            ld_extra.append(tok)

    # Generate Aurora/Asahi codegen headers and tables into gen_dir.
    gen_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
    gen_pack_dir = gen_dir / agx_dir.name / "genxml"
    gen_pack_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
    obj_dir.mkdir(mode=0o700, parents=True, exist_ok=True)

    # Minimal stub for agx_helpers.h (only referenced by decompression helpers
    # unused by our texture-free self-test shaders).
    stub_libagx_shaders = gen_dir / "libagx_shaders.h"
    stub_text = (
        "#pragma once\n"
        "#include <stdint.h>\n"
        "struct libagx_decompress_args {\n"
        "   uint64_t images;\n"
        "   uint64_t metadata;\n"
        "   uint64_t tile_uncompressed;\n"
        "   uint32_t metadata_layer_stride_tl;\n"
        "   uint32_t layer_stride_sa;\n"
        "   uint16_t metadata_width_tl;\n"
        "   uint16_t metadata_height_tl;\n"
        "};\n"
    )
    if not stub_libagx_shaders.is_file() or stub_libagx_shaders.read_text(encoding="utf-8") != stub_text:
        stub_libagx_shaders.write_text(stub_text, encoding="utf-8")

    def gen_if_missing(out_path: Path, cmd: list[str], capture_stdout: bool = True) -> Path:
        if not out_path.is_file():
            out_text = run_checked(cmd)
            if capture_stdout:
                out_path.write_text(out_text, encoding="utf-8")
        return out_path

    gen_if_missing(
        gen_pack_dir / "agx_pack.h",
        [py, str(genxml_dir / "gen_pack.py"), str(genxml_dir / "cmdbuf.xml"), str(genxml_dir / "agx_pack_header.h")],
    )
    gen_if_missing(gen_dir / "agx_opcodes.h", [py, str(compiler_dir / "agx_opcodes.h.py")])
    gen_if_missing(gen_dir / "agx_opcodes.c", [py, str(compiler_dir / "agx_opcodes.c.py")])
    gen_if_missing(gen_dir / "agx_builder.h", [py, str(compiler_dir / "agx_builder.h.py")])
    gen_if_missing(
        gen_dir / "agx_nir_algebraic.c",
        [py, str(compiler_dir / "agx_nir_algebraic.py"), "-p", str(nir_dir)],
    )
    for tbl in ("agx3b", "agx3c", "agx3d"):
        tbl_c = gen_dir / f"{tbl}_tables.c"
        if not tbl_c.is_file():
            run_checked([
                py,
                str(compiler_dir / "agx3_compose" / "gen_agx3_tables.py"),
                str(compiler_dir / "agx3_compose" / f"{tbl}_tables.txt"),
                "-o",
                str(tbl_c),
            ])
    for xml_name in ("AGX2.xml", "AGX3b.xml", "AGX3c.xml", "AGX3d.xml"):
        dst = gen_dir / (xml_name[:-4].lower() + "_disasm.c")
        if not dst.is_file():
            generate_disasm(isa_dir, xml_name, dst, py)

    # Compile Aurora compiler + compose + disasm + standalone lib objects once into cache.
    agx_c_files: list[Path] = [
        *(compiler_dir / n for n in parse_libasahi_agx_files(compiler_dir / "meson.build")),
        gen_dir / "agx_opcodes.c",
        gen_dir / "agx_nir_algebraic.c",
        compiler_dir / "agx3_compose" / "agx3_compose.c",
        compiler_dir / "agx3_compose" / "agx3_decode.c",
        gen_dir / "agx3b_tables.c",
        gen_dir / "agx3c_tables.c",
        gen_dir / "agx3d_tables.c",
        gen_dir / "agx2_disasm.c",
        gen_dir / "agx3b_disasm.c",
        gen_dir / "agx3c_disasm.c",
        gen_dir / "agx3d_disasm.c",
        lib_dir / "agx_nir_lower_uvs.c",
        lib_dir / "agx_tilebuffer.c",
        lib_dir / "agx_nir_lower_tilebuffer.c",
        lib_dir / "agx_bg_eot_key.c",
        layout_dir / "formats.c",
        *sorted(lib_dir.glob("agx_ioto*_core.c")),
        *sorted(lib_dir.glob("agx3*_core.c")),
        *sorted(lib_dir.glob("agx_vdm_*_core.c")),
        *sorted(lib_dir.glob("agx_ppp_*_core.c")),
        lib_dir / "agx_pbe_agx3_core.c",
    ]
    seen: set[Path] = set()
    unique_c: list[Path] = []
    for p in agx_c_files:
        rp = p.resolve()
        if rp.is_file() and rp not in seen:
            seen.add(rp)
            unique_c.append(rp)

    inc_flags = [
        "-I", str(gen_dir),
        "-I", str(gen_pack_dir),
        "-I", str(mesa_src / "src"),
        "-I", str(mesa_src / "include"),
        "-I", str(agx_dir),
        "-I", str(lib_dir),
        "-I", str(compiler_dir),
        "-I", str(compiler_dir / "agx3_compose"),
        "-I", str(layout_dir),
        "-I", str(isa_dir),
        "-I", str(genxml_dir),
        "-I", str(builddir / "src/compiler/nir"),
        "-I", str(builddir / "src/compiler/spirv"),
        "-I", str(builddir / "src/util/format"),
        "-Wno-c2x-extensions",
        "-Wno-initializer-overrides",
        "-DAGX3_HAVE_AGX3D_TABLE",
    ]

    agx_lib_a = cache_dir / "libg7_aurora_agx.a"
    objs: list[Path] = []
    to_compile: list[tuple[Path, Path]] = []
    for src in unique_c:
        tag = sha256(str(src).encode()).hexdigest()[:8]
        obj = obj_dir / f"{src.stem}_{tag}.o"
        objs.append(obj)
        if not obj.is_file():
            to_compile.append((src, obj))

    if to_compile:
        def compile_one(pair: tuple[Path, Path]) -> None:
            src, obj = pair
            run_checked([*cc_flags, *inc_flags, "-c", str(src), "-o", str(obj)])

        workers = max(1, min(os.cpu_count() or 4, 12))
        with ThreadPoolExecutor(max_workers=workers) as pool:
            for _ in pool.map(compile_one, to_compile):
                pass
        if agx_lib_a.exists():
            agx_lib_a.unlink()

    if not agx_lib_a.is_file():
        ar = resolve_tool("AR", ("/opt/homebrew/opt/llvm/bin/llvm-ar", "ar"))
        run_checked([ar, "rcs", str(agx_lib_a), *(str(o) for o in objs)])

    return builddir, [*cc_flags, *inc_flags], ld_extra, [agx_lib_a, *mesa_libs], gen_dir


def build(
    *,
    out: Path,
    mesa_src: Path | None = None,
    mesa_tools: Path | None = None,
    mesa_cache: Path | None = None,
    force: bool = False,
) -> dict:
    if (mesa_src is None) == (mesa_tools is None):
        raise RuntimeError("specify exactly one of --mesa-src or --mesa-tools")

    out = out.resolve()
    forbidden = [GLASS7_ROOT]
    if mesa_src is not None:
        mesa_src = mesa_src.resolve()
        forbidden.append(mesa_src)
    if mesa_tools is not None:
        mesa_tools = mesa_tools.resolve()
        forbidden.append(mesa_tools)

    for root in forbidden:
        if out == root or out.is_relative_to(root):
            raise RuntimeError(f"refusing output directory inside repo/source tree: {out}")
    if out.exists():
        if not force:
            raise RuntimeError(f"output directory exists (pass --force): {out}")
        shutil.rmtree(out)
    out.mkdir(mode=0o700, parents=True)

    glslang = resolve_tool("GLSLANG", ("/opt/homebrew/bin/glslangValidator", "glslangValidator"))
    spirv_val = resolve_tool("SPIRV_VAL", ("/opt/homebrew/bin/spirv-val", "spirv-val"))
    ninja = resolve_tool("NINJA", ("/opt/homebrew/bin/ninja", "ninja"))
    py = resolve_python_with_mako()

    # 1. Compile and validate Vulkan 1.2 SPIR-V shaders from real GLSL 450 source.
    vs_spv = out / "g7_raster.vert.spv"
    fs_spv = out / "g7_raster.frag.spv"
    run_checked([glslang, "-V", "--target-env", "vulkan1.2", "-o", str(vs_spv), str(VS_SRC)])
    run_checked([glslang, "-V", "--target-env", "vulkan1.2", "-o", str(fs_spv), str(FS_SRC)])
    run_checked([spirv_val, "--target-env", "vulkan1.2", str(vs_spv)])
    run_checked([spirv_val, "--target-env", "vulkan1.2", str(fs_spv)])

    with tempfile.TemporaryDirectory(dir=out) as tmp:
        work = Path(tmp)
        if mesa_src is not None:
            agx_dir = find_agx_subdir(mesa_src)
            agx_lib = agx_dir / "lib"
            mesa_commit = git_rev_parse(mesa_src)
            meson = resolve_tool("MESON", ("/opt/homebrew/bin/meson", "meson"))
            cache = mesa_cache.resolve() if mesa_cache is not None else (work / "mesa-cache")
            if mesa_cache is not None:
                for root in forbidden:
                    if cache == root or cache.is_relative_to(root):
                        raise RuntimeError(f"refusing --mesa-cache inside repo tree: {cache}")
            builddir, cc_flags, ld_extra, link_libs, gen_dir = ensure_mesa_src_cache(
                mesa_src, cache, py, meson, ninja
            )
            shutil.copyfile(gen_dir / "agx3b_disasm.c", out / "agx3b_disasm.c")
            extra_srcs: list[str] = []
        else:
            assert mesa_tools is not None
            builddir = mesa_tools / "build"
            src_root = mesa_tools / "src" / "src"
            agx_dir = find_agx_subdir(mesa_tools / "src")
            agx_lib = agx_dir / "lib"
            agx_layout = agx_dir / "layout"
            agx_compiler = agx_dir / "compiler"
            agx_isa = agx_dir / "isa"
            agx_genxml = builddir / "src" / agx_dir.name / "genxml"
            mesa_commit = git_rev_parse(mesa_tools / "src")

            (clc_src,) = src_root.glob("*/clc/asahi_clc.c")
            clc_target = "src/" + clc_src.parent.relative_to(src_root).as_posix() + "/asahi_clc"
            clc_obj = clc_target + ".p/asahi_clc.c.o"
            commands = run_checked([ninja, "-t", "commands", clc_target], cwd=builddir)
            cc_cmd = next(
                shlex.split(line) for line in commands.splitlines()
                if clc_obj in line and "-c" in shlex.split(line)
            )
            ld_cmd = next(
                shlex.split(line) for line in commands.splitlines()
                if clc_obj in line and "-c" not in shlex.split(line)
            )
            ld_extra = [
                tok for tok in ld_cmd
                if "SPIRV" in tok or tok.startswith("-L") or tok in ("-lc++", "-lstdc++", "-lzstd")
            ]
            cc_flags = [
                *[f for f in cc_cmd[: cc_cmd.index("-MD")] if f != "-Werror"],
                "-I", str(src_root),
                "-I", str(mesa_tools / "src" / "include"),
                "-I", str(agx_dir),
                "-I", str(agx_lib),
                "-I", str(agx_compiler),
                "-I", str(agx_layout),
                "-I", str(agx_isa),
                "-I", str(agx_dir / "genxml"),
                "-I", str(agx_genxml),
                "-I", str(builddir / "src/compiler/nir"),
                "-I", str(builddir / "src/compiler/spirv"),
                "-I", str(builddir / "src/util/format"),
            ]
            disasm_c = out / "agx3b_disasm.c"
            generate_disasm(agx_isa, "AGX3b.xml", disasm_c, py)
            raw_extra = [
                agx_lib / "agx_nir_lower_uvs.c",
                agx_lib / "agx_tilebuffer.c",
                agx_lib / "agx_nir_lower_tilebuffer.c",
                agx_lib / "agx_bg_eot_key.c",
                agx_layout / "formats.c",
                *sorted(agx_lib.glob("agx_ioto*_core.c")),
                *sorted(agx_lib.glob("agx3*_core.c")),
                *sorted(agx_lib.glob("agx_vdm_*_core.c")),
                *sorted(agx_lib.glob("agx_ppp_*_core.c")),
                agx_lib / "agx_pbe_agx3_core.c",
                disasm_c,
            ]
            seen_e: set[Path] = set()
            extra_srcs = []
            for s in raw_extra:
                rp = s.resolve()
                if rp.is_file() and rp not in seen_e:
                    seen_e.add(rp)
                    extra_srcs.append(str(rp))
            arch_b = builddir / "src" / agx_dir.name
            link_libs = [
                arch_b / "compiler/libasahi_compiler.a",
                *(p for p in (arch_b / "compiler/libagx3_compose.a",) if p.is_file()),
                arch_b / "isa/libagx2_disasm.a",
                *(p for p in (arch_b / "isa/libagx3b_disasm.a",) if p.is_file()),
                arch_b / "isa/libagx3c_disasm.a",
                arch_b / "isa/libagx3d_disasm.a",
                builddir / "src/compiler/spirv/libvtn.a",
                builddir / "src/compiler/nir/libnir.a",
                builddir / "src/compiler/libcompiler.a",
                builddir / "src/util/libmesa_util.a",
                builddir / "src/util/libmesa_util_simd.a",
                builddir / "src/c11/impl/libmesa_util_c11.a",
                builddir / "src/util/blake3/libblake3.a",
            ]

        extract_mesa_lead(agx_lib, work / "mesa_lead.h")
        x_alpha_one = detect_tib_x_alpha_one(agx_lib)

        compiler_bin = work / "g7_render_compiler"
        build_cmd = [
            *cc_flags,
            f"-DG7_MESA_TIB_X_ALPHA_ONE={x_alpha_one}",
            *(["-DG7_MESA_STANDALONE_NO_LIBAGX=1"] if mesa_src is not None else []),
            "-I", str(work),
            "-I", str(HERE),
            str(HERE / "g7_render_compiler.c"),
            *extra_srcs,
            *(str(lib) for lib in link_libs),
            *ld_extra,
            "-lc++" if sys.platform == "darwin" else "-lstdc++",
            "-lm",
            "-lz",
            "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections",
            "-o", str(compiler_bin),
        ]
        run_checked(build_cmd, cwd=builddir)
        shader_info = json.loads(
            run_checked([str(compiler_bin), str(vs_spv), str(fs_spv), str(out)])
        )

    outputs = [
        "g7_raster.vert.spv",
        "g7_raster.frag.spv",
        "usc_helper.page",
        "usc_code.bin",
        "vit.bin",
        "g7_render_bundle.h",
        "vs.agx3b.asm",
        "fs.agx3b.asm",
        "bg_clear.agx3b.asm",
        "eot_store.agx3b.asm",
        "agx3b_disasm.c",
    ]
    fs = shader_info["fs"]
    if fs["uses_txf"] or fs["uses_sampler_heap"]:
        raise RuntimeError("unexpected texture or sampler heap usage in self-test FS")
    for stage_key in ("vs", "fs", "bg_clear", "eot_store"):
        st = shader_info[stage_key]
        if st["main_bytes"] <= 0 or st["agx3b_instrs"] <= 0 or st["ioto_bytes"] <= 0:
            raise RuntimeError(f"invalid compiled stage {stage_key}: {st}")

    receipt = {
        "schema": "glass7.agx.render-shaders.v1",
        "chip": "G15C",
        "isa_encoding": "AGX3B",
        "executed_on_device": False,
        "mesa_commit": mesa_commit,
        "glass7_commit": git_rev_parse(GLASS7_ROOT),
        "vs_source_sha256": digest(VS_SRC),
        "fs_source_sha256": digest(FS_SRC),
        "compiler_source_sha256": digest(HERE / "g7_render_compiler.c"),
        "header_source_sha256": digest(HERE / "g7_render.h"),
        "shaders": shader_info,
        "outputs": {name: digest(out / name) for name in outputs},
    }
    (out / "render_shaders.json").write_text(
        json.dumps(receipt, indent=2) + "\n", encoding="utf-8"
    )
    return receipt


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    src_grp = ap.add_mutually_exclusive_group(required=True)
    src_grp.add_argument(
        "--mesa-src",
        type=Path,
        help="public Aurora Mesa source checkout (read-only; LLVM-free build)",
    )
    src_grp.add_argument(
        "--mesa-tools",
        type=Path,
        help="optional prebuilt Mesa native-tools root (bin, build, src; read-only)",
    )
    ap.add_argument(
        "--mesa-cache",
        type=Path,
        help="optional private directory outside repos to cache Meson/AGX compiler objects",
    )
    ap.add_argument(
        "--out",
        required=True,
        type=Path,
        help="fresh private output directory outside all repositories",
    )
    ap.add_argument("--force", action="store_true")
    args = ap.parse_args()
    os.umask(0o077)
    rep = build(
        out=args.out,
        mesa_src=args.mesa_src,
        mesa_tools=args.mesa_tools,
        mesa_cache=args.mesa_cache,
        force=args.force,
    )
    s = rep["shaders"]
    print(
        f"OK G15C AGX3B render shaders: "
        f"VS={s['vs']['main_bytes']}B ({s['vs']['agx3b_instrs']} insns, UVS={s['vs']['uvs_size']}), "
        f"FS={s['fs']['main_bytes']}B ({s['fs']['agx3b_instrs']} insns, CF={s['fs']['cf_bindings']}), "
        f"BG={s['bg_clear']['main_bytes']}B ({s['bg_clear']['agx3b_instrs']} insns), "
        f"EOT={s['eot_store']['main_bytes']}B ({s['eot_store']['agx3b_instrs']} insns)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
