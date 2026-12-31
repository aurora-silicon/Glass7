#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Dynamic D3D9 -> GLSL -> SPIR-V -> Mesa NIR -> G15C AGX3B compiler,
content-addressed cache, and physical-compatible (.g7sb + g7_render_bundle.h)
exporter.

Strictly read-only with respect to Glass7 and Mesa repositories:
  - All Meson/AGX build objects, shader cache entries, and exported outputs
    MUST reside in private directories outside all Git repositories.
  - Reuses the LLVM-free Aurora Mesa AGX3B compiler pattern from
    firmware/agx/render/compile_g15c_render.py, building g7_agx_shader_compiler
    once into the private mesa_cache and invoking it dynamically on cache miss.
  - Cache entries are written atomically (0600/0700) and verified by full
    SHA-256 on every cache hit (fail-closed against tampering or staleness).
"""

from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile

from .d3d9_bc import (
    D3D9ShaderError,
    D3D9ShaderProgram,
    decode_d3d9_tokens,
    disassemble_d3d9,
)
from .d3d9_to_glsl import (
    G7R_DATA_VA,
    G7S_PS_CONST_OFF,
    G7S_VS_CONST_OFF,
    translate_d3d9_pair,
)

HERE = Path(__file__).resolve().parent
GLASS7_ROOT = HERE.parents[1]
RENDER_DIR = GLASS7_ROOT / "firmware" / "agx" / "render"

CACHE_SCHEMA = "glass7.agx.d3d9-shader-cache.v1"
G7SB_MAGIC = 0x42533747  # "G7SB"
G7SB_VERSION = 1
G7S_ABI_VERSION = 1
G7S_CHIP_G15C = 0x6031
G7S_ISA_AGX3B = 0x3342
G7SB_HEADER_BYTES = 128
G7S_META_WIRE_BYTES = 136
G7S_ABI_WIRE_BYTES = 136
G7R_USC_HELPER_SIZE = 0x4000
G7R_USC_CODE_SIZE = 0x10000
G7S_ABI_FLAG_Y_FLIP = 1 << 0
G7S_POINT_SHIFT = 2

EXCLUDED_LIBAGX_COMPILER_FILES = frozenset({
    "agx_nir_lower_texture.c",
    "agx_nir_gen1_mesh.c",
})

CACHED_ARTIFACTS = (
    "vs.d3d9.asm",
    "ps.d3d9.asm",
    "vs.glsl",
    "ps.glsl",
    "vs.spv",
    "ps.spv",
    "vs.nir",
    "fs.nir",
    "vs.agx.nir",
    "fs.agx.nir",
    "usc_helper.page",
    "usc_code.bin",
    "vit.bin",
    "rodata.bin",
    "vs.agx3b.asm",
    "fs.agx3b.asm",
    "bg_clear.agx3b.asm",
    "eot_store.agx3b.asm",
    "g7_render_bundle.h",
    "program.g7sb",
)


def sha256_bytes(data: bytes) -> str:
    return sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    h = sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _reject_repo_or_symlink(path: Path, forbidden_roots: list[Path], label: str) -> Path:
    if path.is_symlink():
        raise RuntimeError(f"refusing symlink for {label}: {path}")
    resolved = path.resolve()
    for root in forbidden_roots:
        rroot = root.resolve()
        if resolved == rroot or resolved.is_relative_to(rroot):
            raise RuntimeError(f"refusing {label} inside repository/source tree: {resolved}")
    return resolved


def _resolve_tool(env_name: str, candidates: tuple[str, ...]) -> str:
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


def _resolve_python_with_mako() -> str:
    candidates = [
        os.environ.get("MESA_PYTHON"),
        sys.executable,
        shutil.which("python3"),
        "/opt/homebrew/Caskroom/miniforge/base/bin/python3",
        "/usr/bin/python3",
    ]
    for cand in candidates:
        if not cand or not Path(cand).is_file():
            continue
        res = subprocess.run(
            [cand, "-c", "import mako, yaml"],
            capture_output=True,
            text=True,
        )
        if res.returncode == 0:
            return cand
    raise RuntimeError("no Python interpreter with both 'mako' and 'yaml' found")


def _run_checked(cmd: list[str], cwd: Path | None = None) -> str:
    res = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if res.returncode != 0:
        detail = (res.stdout + "\n" + res.stderr).strip()
        raise RuntimeError(f"command failed (rc={res.returncode}): {' '.join(cmd)}\n{detail}")
    return res.stdout


def _git_rev_parse(repo: Path) -> str | None:
    res = subprocess.run(
        ["git", "--no-optional-locks", "-C", str(repo), "rev-parse", "HEAD"],
        capture_output=True,
        text=True,
    )
    return res.stdout.strip() if res.returncode == 0 else None


def _find_agx_subdir(mesa_src: Path) -> Path:
    for name in ("aurora", "asahi"):
        cand = mesa_src / "src" / name
        if (cand / "compiler" / "agx_compile.c").is_file():
            return cand
    raise RuntimeError(f"could not locate src/{{aurora,asahi}}/compiler/agx_compile.c under {mesa_src}")


def _extract_mesa_lead(agx_lib: Path, dest: Path) -> None:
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


def _generate_disasm(isa_dir: Path, xml_name: str, dest_c: Path, py: str) -> None:
    gen = isa_dir / "gen-disasm.py"
    xml = isa_dir / xml_name
    if not gen.is_file() or not xml.is_file():
        raise RuntimeError(f"missing disassembler generator or {xml_name} under {isa_dir}")
    gen_text = gen.read_text(encoding="utf-8")
    cmd = [py, str(gen), str(xml)]
    if "--prefix" in gen_text:
        cmd.extend(["--prefix", xml.stem.lower() + "_"])
    dest_c.write_text(_run_checked(cmd), encoding="utf-8")


def _detect_tib_x_alpha_one(agx_lib: Path) -> int:
    hdr = (agx_lib / "agx_tilebuffer.h").read_text(encoding="utf-8")
    m = re.search(r"agx_nir_lower_tilebuffer_with_conversions\s*\(([^)]+)\)", hdr, re.S)
    return 1 if (m and "x_alpha_one" in m.group(1)) else 0


def _parse_libasahi_agx_files(compiler_meson: Path) -> list[str]:
    text = compiler_meson.read_text(encoding="utf-8")
    m = re.search(r"libasahi_agx_files\s*=\s*files\((.*?)\n\)", text, re.S)
    if not m:
        raise RuntimeError(f"failed to parse libasahi_agx_files from {compiler_meson}")
    names = re.findall(r"'([^']+)'", m.group(1))
    return [
        n for n in names if n.endswith(".c") and n not in EXCLUDED_LIBAGX_COMPILER_FILES
    ]


def _translator_fingerprint() -> str:
    h = sha256()
    for name in (
        "d3d9_bc.py",
        "d3d9_to_glsl.py",
        "compiler.py",
        "g7_agx_shader_abi.h",
        "g7_agx_shader_compiler.c",
    ):
        h.update(name.encode("ascii"))
        h.update(b"\0")
        h.update((HERE / name).read_bytes())
        h.update(b"\0")
    h.update(b"g7_render.h\0")
    h.update((RENDER_DIR / "g7_render.h").read_bytes())
    return h.hexdigest()


# ---- Physical-Compatible .g7sb Binary Packing & Verification ----

def _align_up(val: int, align: int) -> int:
    return (val + align - 1) & ~(align - 1)


def _pack_meta_wire(meta: dict) -> bytes:
    vdm = meta["vdm_state_words"]
    if len(vdm) != 7:
        raise RuntimeError("expected 7 vdm_state_words")
    out = struct.pack(
        "<23I2Q7I",
        meta["magic"],
        meta["version"],
        meta["uvs_size"],
        meta["uvs_user_size"],
        meta["vs_osel"],
        meta["counts_32"],
        meta["counts_16"],
        meta["fs_cf_bindings"],
        meta["fs_reads_z"],
        meta["fs_fragment_control"],
        meta["fs_early_tests"],
        meta["fs_depth_layout"],
        meta["fs_disable_tri_merging"],
        meta["vit_bytes"],
        meta["rodata_bytes"],
        meta["vs_ioto_bytes"],
        meta["fs_ioto_bytes"],
        meta["bg_ioto_bytes"],
        meta["eot_ioto_bytes"],
        meta["tile_sample_size_B"],
        meta["tile_width_px"],
        meta["tile_height_px"],
        meta["samples"],
        meta["bg_rsrc_spec"],
        meta["eot_rsrc_spec"],
        *vdm,
    )
    assert len(out) == G7S_META_WIRE_BYTES
    return out


def _pack_abi_wire(
    vs: D3D9ShaderProgram,
    ps: D3D9ShaderProgram,
    *,
    vertex_stride_bytes: int,
    flags: int,
) -> bytes:
    out = struct.pack(
        "<14I2Q32s32s",
        G7S_ABI_VERSION,
        vs.version_token,
        ps.version_token,
        vertex_stride_bytes,
        vs.input_mask,
        vs.output_mask,
        ps.input_mask,
        ps.output_mask,
        vs.runtime_const_mask,
        ps.runtime_const_mask,
        G7S_VS_CONST_OFF,
        G7S_PS_CONST_OFF,
        flags,
        0,
        G7R_DATA_VA + G7S_VS_CONST_OFF,
        G7R_DATA_VA + G7S_PS_CONST_OFF,
        bytes.fromhex(vs.sha256_hex),
        bytes.fromhex(ps.sha256_hex),
    )
    assert len(out) == G7S_ABI_WIRE_BYTES
    return out


def pack_g7sb_bundle(
    *,
    meta: dict,
    vs: D3D9ShaderProgram,
    ps: D3D9ShaderProgram,
    vertex_stride_bytes: int,
    flags: int,
    usc_helper: bytes,
    usc_code: bytes,
    vit: bytes,
    rodata: bytes,
) -> bytes:
    """Pack a validated G15C AGX3B shader pair into the physical-compatible .g7sb wire format."""
    if len(usc_helper) != G7R_USC_HELPER_SIZE:
        raise RuntimeError(f"usc_helper must be {G7R_USC_HELPER_SIZE} bytes")
    if len(usc_code) != G7R_USC_CODE_SIZE:
        raise RuntimeError(f"usc_code must be {G7R_USC_CODE_SIZE} bytes")
    if len(vit) != meta["vit_bytes"] or len(rodata) != meta["rodata_bytes"]:
        raise RuntimeError("vit/rodata length mismatch with meta")

    meta_wire = _pack_meta_wire(meta)
    abi_wire = _pack_abi_wire(
        vs, ps, vertex_stride_bytes=vertex_stride_bytes, flags=flags
    )

    meta_off = G7SB_HEADER_BYTES
    abi_off = meta_off + len(meta_wire)
    helper_off = _align_up(abi_off + len(abi_wire), 64)
    code_off = _align_up(helper_off + len(usc_helper), 64)
    vit_off = _align_up(code_off + len(usc_code), 64)
    rodata_off = _align_up(vit_off + len(vit), 64)
    total_bytes = _align_up(rodata_off + len(rodata), 64)

    buf = bytearray(total_bytes)
    struct.pack_into(
        "<8I",
        buf,
        0,
        G7SB_MAGIC,
        G7SB_VERSION,
        G7S_CHIP_G15C,
        G7S_ISA_AGX3B,
        G7SB_HEADER_BYTES,
        total_bytes,
        flags,
        0,
    )
    struct.pack_into(
        "<12I",
        buf,
        64,
        meta_off,
        len(meta_wire),
        abi_off,
        len(abi_wire),
        helper_off,
        len(usc_helper),
        code_off,
        len(usc_code),
        vit_off,
        len(vit),
        rodata_off,
        len(rodata),
    )
    buf[meta_off : meta_off + len(meta_wire)] = meta_wire
    buf[abi_off : abi_off + len(abi_wire)] = abi_wire
    buf[helper_off : helper_off + len(usc_helper)] = usc_helper
    buf[code_off : code_off + len(usc_code)] = usc_code
    buf[vit_off : vit_off + len(vit)] = vit
    buf[rodata_off : rodata_off + len(rodata)] = rodata

    payload_digest = sha256(bytes(buf[64:])).digest()
    buf[32:64] = payload_digest
    return bytes(buf)


def verify_g7sb_bundle(
    blob: bytes,
    *,
    expected_sha256: str | None = None,
    allow_self_digest: bool = False,
) -> dict:
    """Fail-closed Python verifier mirroring g7s_validate_binary_bundle()."""
    if expected_sha256 is None and not allow_self_digest:
        raise ValueError("unpinned .g7sb verification refused (pass expected_sha256 or allow_self_digest)")
    if len(blob) < G7SB_HEADER_BYTES:
        raise ValueError("truncated .g7sb header")
    magic, version, chip_id, isa_enc, hdr_bytes, total_bytes, flags, rsvd0 = struct.unpack_from(
        "<8I", blob, 0
    )
    if magic != G7SB_MAGIC or version != G7SB_VERSION:
        raise ValueError(f"bad .g7sb magic/version: 0x{magic:08X} v{version}")
    if chip_id != G7S_CHIP_G15C or isa_enc != G7S_ISA_AGX3B:
        raise ValueError(f"unsupported target chip=0x{chip_id:X} isa=0x{isa_enc:X}")
    if hdr_bytes != G7SB_HEADER_BYTES or total_bytes != len(blob) or rsvd0 != 0:
        raise ValueError("invalid .g7sb header dimensions")
    if (flags & ~(G7S_ABI_FLAG_Y_FLIP | (3 << G7S_POINT_SHIFT))) != 0 or any(blob[112:128]):
        raise ValueError("nonzero reserved flags/bytes in .g7sb header")

    full_sha = sha256_bytes(blob)
    if expected_sha256 is not None and full_sha != expected_sha256.lower():
        raise ValueError(f".g7sb SHA-256 mismatch: got {full_sha}, expected {expected_sha256}")
    payload_sha = sha256_bytes(blob[64:])
    if blob[32:64] != bytes.fromhex(payload_sha):
        raise ValueError(".g7sb internal payload SHA-256 mismatch")

    (
        meta_off, meta_sz, abi_off, abi_sz, helper_off, helper_sz,
        code_off, code_sz, vit_off, vit_sz, rodata_off, rodata_sz,
    ) = struct.unpack_from("<12I", blob, 64)
    if (
        meta_off != G7SB_HEADER_BYTES
        or meta_sz != G7S_META_WIRE_BYTES
        or abi_sz != G7S_ABI_WIRE_BYTES
        or helper_sz != G7R_USC_HELPER_SIZE
        or code_sz != G7R_USC_CODE_SIZE
        or rodata_off + rodata_sz > total_bytes
    ):
        raise ValueError("invalid .g7sb section geometry")

    return {
        "bundle_sha256": full_sha,
        "payload_sha256": payload_sha,
        "total_bytes": total_bytes,
        "chip": "G15C",
        "isa_encoding": "AGX3B",
        "flags": flags,
        "vit_bytes": vit_sz,
        "rodata_bytes": rodata_sz,
    }


# ---- Dynamic Compiler + Content-Addressed Cache ----

@dataclass(frozen=True)
class CompileOptions:
    y_flip: bool = True
    point_clamp: bool = False


@dataclass(frozen=True)
class CompiledShaderProgram:
    cache_key: str
    cache_hit: bool
    cache_dir: Path
    receipt: dict

    def artifact_path(self, name: str) -> Path:
        return self.cache_dir / name

    def export_to(self, dest_dir: Path, *, force: bool = False) -> Path:
        """Copy all verified artifacts + shader_program.json to a private export directory."""
        dest = _reject_repo_or_symlink(dest_dir, [GLASS7_ROOT], "export directory")
        if dest.exists():
            if not force:
                raise RuntimeError(f"export directory exists (pass force=True): {dest}")
            shutil.rmtree(dest)
        dest.mkdir(mode=0o700, parents=True)
        for name in (*CACHED_ARTIFACTS, "shader_program.json"):
            src = self.cache_dir / name
            if src.is_symlink() or not src.is_file():
                raise RuntimeError(f"missing cached artifact {name}")
            shutil.copyfile(src, dest / name)
        return dest


class G15CShaderCache:
    """Content-addressed, SHA-256-verified on-disk shader cache."""

    def __init__(self, cache_root: Path, forbidden_roots: list[Path]) -> None:
        self.root = _reject_repo_or_symlink(cache_root, forbidden_roots, "shader cache")
        self.root.mkdir(mode=0o700, parents=True, exist_ok=True)
        self._mem: dict[str, CompiledShaderProgram] = {}

    def entry_dir(self, key: str) -> Path:
        if not re.fullmatch(r"[0-9a-f]{64}", key):
            raise ValueError(f"invalid cache key: {key!r}")
        return self.root / key

    def lookup(self, key: str, *, expected_mesa_commit: str | None) -> CompiledShaderProgram | None:
        entry = self.entry_dir(key)
        if not entry.exists():
            self._mem.pop(key, None)
            return None
        if entry.is_symlink() or not entry.is_dir():
            raise RuntimeError(f"corrupted cache entry (not a directory): {entry}")

        manifest_path = entry / "shader_program.json"
        if manifest_path.is_symlink() or not manifest_path.is_file():
            raise RuntimeError(f"corrupted cache entry missing manifest: {manifest_path}")
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        if (
            manifest.get("schema") != CACHE_SCHEMA
            or manifest.get("cache_key") != key
            or manifest.get("chip") != "G15C"
            or manifest.get("isa_encoding") != "AGX3B"
            or manifest.get("executed_on_device") is not False
            or manifest.get("mesa_commit") != expected_mesa_commit
            or manifest.get("translator_sha256") != _translator_fingerprint()
        ):
            raise RuntimeError(f"cache provenance mismatch for {key}")

        outputs = manifest.get("outputs") or {}
        for name in CACHED_ARTIFACTS:
            p = entry / name
            if p.is_symlink() or not p.is_file():
                raise RuntimeError(f"cache entry missing artifact {name}")
            expected = outputs.get(name)
            if not expected or sha256_file(p) != expected:
                raise RuntimeError(f"cache integrity mismatch (tampered artifact {name})")

        # Re-verify .g7sb internal + external digest fail-closed.
        verify_g7sb_bundle(
            (entry / "program.g7sb").read_bytes(),
            expected_sha256=outputs["program.g7sb"],
        )

        prog = CompiledShaderProgram(
            cache_key=key,
            cache_hit=True,
            cache_dir=entry,
            receipt=manifest,
        )
        self._mem[key] = prog
        return prog

    def store_atomic(self, key: str, staging_dir: Path, receipt: dict) -> CompiledShaderProgram:
        entry = self.entry_dir(key)
        manifest_path = staging_dir / "shader_program.json"
        manifest_path.write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n", encoding="utf-8")

        if entry.exists():
            # Verify existing entry before accepting race winner.
            existing = self.lookup(key, expected_mesa_commit=receipt.get("mesa_commit"))
            shutil.rmtree(staging_dir, ignore_errors=True)
            assert existing is not None
            return existing

        os.replace(staging_dir, entry)
        prog = CompiledShaderProgram(
            cache_key=key,
            cache_hit=False,
            cache_dir=entry,
            receipt=receipt,
        )
        self._mem[key] = prog
        return prog

    def stats(self) -> dict:
        entries = sorted(
            p.name for p in self.root.iterdir()
            if p.is_dir() and not p.is_symlink() and re.fullmatch(r"[0-9a-f]{64}", p.name)
        )
        return {"entry_count": len(entries), "keys": entries}


class G15CShaderCompiler:
    """Dynamic D3D9 -> GLSL -> SPIR-V -> Mesa NIR -> G15C AGX3B compiler with cache."""

    def __init__(
        self,
        *,
        mesa_src: Path,
        mesa_cache: Path,
        shader_cache: Path,
    ) -> None:
        self.mesa_src = mesa_src.resolve()
        if not self.mesa_src.is_dir():
            raise RuntimeError(f"Mesa source directory does not exist: {self.mesa_src}")
        self.forbidden = [GLASS7_ROOT, self.mesa_src]
        self.mesa_cache = _reject_repo_or_symlink(mesa_cache, self.forbidden, "mesa cache")
        self.cache = G15CShaderCache(shader_cache, self.forbidden)
        self.mesa_commit = _git_rev_parse(self.mesa_src)
        self.glass7_commit = _git_rev_parse(GLASS7_ROOT)
        self.translator_sha = _translator_fingerprint()

        self.glslang = _resolve_tool("GLSLANG", ("/opt/homebrew/bin/glslangValidator", "glslangValidator"))
        self.spirv_val = _resolve_tool("SPIRV_VAL", ("/opt/homebrew/bin/spirv-val", "spirv-val"))
        self.meson = _resolve_tool("MESON", ("/opt/homebrew/bin/meson", "meson"))
        self.ninja = _resolve_tool("NINJA", ("/opt/homebrew/bin/ninja", "ninja"))
        self.py = _resolve_python_with_mako()

        self._compiler_bin: Path | None = None
        self._disasm_c: Path | None = None

    def ensure_native_compiler(self) -> tuple[Path, Path]:
        """Build/reuse minimal LLVM-free Mesa AGX3B static libs + g7_agx_shader_compiler."""
        if self._compiler_bin is not None and self._compiler_bin.is_file():
            assert self._disasm_c is not None
            return self._compiler_bin, self._disasm_c

        cache_dir = self.mesa_cache
        builddir = cache_dir / "meson-build"
        gen_dir = cache_dir / "agx-gen"
        obj_dir = cache_dir / "agx-obj"
        agx_dir = _find_agx_subdir(self.mesa_src)
        compiler_dir = agx_dir / "compiler"
        isa_dir = agx_dir / "isa"
        genxml_dir = agx_dir / "genxml"
        lib_dir = agx_dir / "lib"
        layout_dir = agx_dir / "layout"
        nir_dir = self.mesa_src / "src" / "compiler" / "nir"

        if not (builddir / "build.ninja").is_file():
            cache_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
            _run_checked([
                self.meson,
                "setup",
                str(builddir),
                str(self.mesa_src),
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
            ])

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
        _run_checked([self.ninja, "-C", str(builddir), *targets])

        commands = _run_checked([self.ninja, "-t", "commands", "src/compiler/spirv/spirv2nir"], cwd=builddir)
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

        ld_extra: list[str] = [
            tok for tok in ld_cmd
            if (
                "SPIRV" in tok
                or tok.startswith("-L")
                or tok.startswith("-Wl,-rpath")
                or tok in ("-lc++", "-lstdc++", "-lz", "-lm", "-pthread")
            )
        ]

        gen_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
        gen_pack_dir = gen_dir / agx_dir.name / "genxml"
        gen_pack_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
        obj_dir.mkdir(mode=0o700, parents=True, exist_ok=True)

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

        def gen_if_missing(out_path: Path, cmd: list[str]) -> None:
            if not out_path.is_file():
                out_path.write_text(_run_checked(cmd), encoding="utf-8")

        gen_if_missing(
            gen_pack_dir / "agx_pack.h",
            [self.py, str(genxml_dir / "gen_pack.py"), str(genxml_dir / "cmdbuf.xml"), str(genxml_dir / "agx_pack_header.h")],
        )
        gen_if_missing(gen_dir / "agx_opcodes.h", [self.py, str(compiler_dir / "agx_opcodes.h.py")])
        gen_if_missing(gen_dir / "agx_opcodes.c", [self.py, str(compiler_dir / "agx_opcodes.c.py")])
        gen_if_missing(gen_dir / "agx_builder.h", [self.py, str(compiler_dir / "agx_builder.h.py")])
        gen_if_missing(
            gen_dir / "agx_nir_algebraic.c",
            [self.py, str(compiler_dir / "agx_nir_algebraic.py"), "-p", str(nir_dir)],
        )
        for tbl in ("agx3b", "agx3c", "agx3d"):
            tbl_c = gen_dir / f"{tbl}_tables.c"
            if not tbl_c.is_file():
                _run_checked([
                    self.py,
                    str(compiler_dir / "agx3_compose" / "gen_agx3_tables.py"),
                    str(compiler_dir / "agx3_compose" / f"{tbl}_tables.txt"),
                    "-o",
                    str(tbl_c),
                ])
        for xml_name in ("AGX2.xml", "AGX3b.xml", "AGX3c.xml", "AGX3d.xml"):
            dst = gen_dir / (xml_name[:-4].lower() + "_disasm.c")
            if not dst.is_file():
                _generate_disasm(isa_dir, xml_name, dst, self.py)

        agx_c_files: list[Path] = [
            *(compiler_dir / n for n in _parse_libasahi_agx_files(compiler_dir / "meson.build")),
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
            "-I", str(self.mesa_src / "src"),
            "-I", str(self.mesa_src / "include"),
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
                _run_checked([*cc_flags, *inc_flags, "-c", str(src), "-o", str(obj)])

            workers = max(1, min(os.cpu_count() or 4, 12))
            with ThreadPoolExecutor(max_workers=workers) as pool:
                for _ in pool.map(compile_one, to_compile):
                    pass
            if agx_lib_a.exists():
                agx_lib_a.unlink()

        if not agx_lib_a.is_file():
            ar = _resolve_tool("AR", ("/opt/homebrew/opt/llvm/bin/llvm-ar", "ar"))
            _run_checked([ar, "rcs", str(agx_lib_a), *(str(o) for o in objs)])

        # Build and cache g7_agx_shader_compiler binary keyed by source hash.
        compiler_src = HERE / "g7_agx_shader_compiler.c"
        abi_hdr = HERE / "g7_agx_shader_abi.h"
        render_hdr = RENDER_DIR / "g7_render.h"
        bin_tag = sha256(
            compiler_src.read_bytes()
            + abi_hdr.read_bytes()
            + render_hdr.read_bytes()
            + (self.mesa_commit or "").encode("ascii")
        ).hexdigest()[:12]
        compiler_bin = cache_dir / f"g7_agx_shader_compiler_{bin_tag}"

        if not compiler_bin.is_file():
            lead_dir = cache_dir / "compiler-lead"
            lead_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
            _extract_mesa_lead(lib_dir, lead_dir / "mesa_lead.h")
            x_alpha_one = _detect_tib_x_alpha_one(lib_dir)

            tmp_bin = cache_dir / f".tmp_compiler_{os.getpid()}"
            build_cmd = [
                *cc_flags,
                *inc_flags,
                f"-DG7_MESA_TIB_X_ALPHA_ONE={x_alpha_one}",
                "-DG7_MESA_STANDALONE_NO_LIBAGX=1",
                "-I", str(lead_dir),
                "-I", str(RENDER_DIR),
                "-I", str(HERE),
                str(compiler_src),
                str(agx_lib_a),
                *(str(lib) for lib in mesa_libs),
                *ld_extra,
                "-lc++" if sys.platform == "darwin" else "-lstdc++",
                "-lm",
                "-lz",
                "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections",
                "-o", str(tmp_bin),
            ]
            _run_checked(build_cmd, cwd=builddir)
            os.replace(tmp_bin, compiler_bin)

        self._compiler_bin = compiler_bin
        self._disasm_c = gen_dir / "agx3b_disasm.c"
        return compiler_bin, self._disasm_c

    def compute_cache_key(
        self,
        vs: D3D9ShaderProgram,
        ps: D3D9ShaderProgram,
        options: CompileOptions,
    ) -> str:
        payload = {
            "schema": CACHE_SCHEMA,
            "chip": "G15C",
            "isa_encoding": "AGX3B",
            "mesa_commit": self.mesa_commit,
            "translator_sha256": self.translator_sha,
            "vs_bytecode_sha256": vs.sha256_hex,
            "ps_bytecode_sha256": ps.sha256_hex,
            "y_flip": bool(options.y_flip),
            "point_clamp": bool(options.point_clamp),
        }
        return sha256(json.dumps(payload, sort_keys=True).encode("utf-8")).hexdigest()

    def compile_pair(
        self,
        vs_input: D3D9ShaderProgram | bytes | list[int] | tuple[int, ...],
        ps_input: D3D9ShaderProgram | bytes | list[int] | tuple[int, ...],
        *,
        options: CompileOptions | None = None,
    ) -> CompiledShaderProgram:
        """Dynamically translate, compile, cache, and pack a D3D9 VS+PS pair."""
        opts = options or CompileOptions()
        # Keep the cache identity, sampler declarations and emitted code
        # tied to the same bytes even for an object supplied by a caller.
        vs = decode_d3d9_tokens(vs_input.words if isinstance(vs_input, D3D9ShaderProgram) else vs_input,
                                expected_stage="vs")
        ps = decode_d3d9_tokens(ps_input.words if isinstance(ps_input, D3D9ShaderProgram) else ps_input,
                                expected_stage="ps")

        # Validate linkage & translate to GLSL BEFORE touching cache or Mesa!
        linked = translate_d3d9_pair(vs, ps, y_flip=opts.y_flip, point_clamp=opts.point_clamp)

        key = self.compute_cache_key(vs, ps, opts)
        cached = self.cache.lookup(key, expected_mesa_commit=self.mesa_commit)
        if cached is not None:
            return cached

        compiler_bin, _ = self.ensure_native_compiler()

        staging = Path(tempfile.mkdtemp(prefix=".stage-", dir=self.cache.root))
        try:
            (staging / "vs.d3d9.asm").write_text(disassemble_d3d9(vs), encoding="utf-8")
            (staging / "ps.d3d9.asm").write_text(disassemble_d3d9(ps), encoding="utf-8")
            (staging / "vs.glsl").write_text(linked.vs.glsl_source, encoding="utf-8")
            (staging / "ps.glsl").write_text(linked.ps.glsl_source, encoding="utf-8")

            vs_spv = staging / "vs.spv"
            ps_spv = staging / "ps.spv"
            _run_checked([
                self.glslang, "-V", "--target-env", "vulkan1.2",
                "-S", "vert", "-o", str(vs_spv), str(staging / "vs.glsl"),
            ])
            _run_checked([
                self.glslang, "-V", "--target-env", "vulkan1.2",
                "-S", "frag", "-o", str(ps_spv), str(staging / "ps.glsl"),
            ])
            _run_checked([self.spirv_val, "--target-env", "vulkan1.2", str(vs_spv)])
            _run_checked([self.spirv_val, "--target-env", "vulkan1.2", str(ps_spv)])

            raw_info = _run_checked([
                str(compiler_bin),
                str(vs_spv),
                str(ps_spv),
                f"0x{vs.runtime_const_mask:08x}",
                f"0x{ps.runtime_const_mask:08x}",
                str(staging),
            ])
            shader_info = json.loads(raw_info)

            # Fail-closed sanity checks on compiled stages.
            if shader_info["fs"]["uses_txf"] or shader_info["fs"]["uses_sampler_heap"]:
                raise D3D9ShaderError("ERR_TARGET", "compiled FS unexpectedly uses texture/sampler heap")
            for st_key in ("vs", "fs", "bg_clear", "eot_store"):
                st = shader_info[st_key]
                if st["main_bytes"] <= 0 or st["agx3b_instrs"] <= 0 or st["ioto_bytes"] <= 0:
                    raise D3D9ShaderError("ERR_TARGET", f"invalid compiled stage {st_key}: {st}")

            flags = G7S_ABI_FLAG_Y_FLIP if opts.y_flip else 0
            flags |= ps.sampler_mask << G7S_POINT_SHIFT
            g7sb_bytes = pack_g7sb_bundle(
                meta=shader_info["meta"],
                vs=vs,
                ps=ps,
                vertex_stride_bytes=linked.vertex_stride_bytes,
                flags=flags,
                usc_helper=(staging / "usc_helper.page").read_bytes(),
                usc_code=(staging / "usc_code.bin").read_bytes(),
                vit=(staging / "vit.bin").read_bytes(),
                rodata=(staging / "rodata.bin").read_bytes(),
            )
            (staging / "program.g7sb").write_bytes(g7sb_bytes)
            g7sb_info = verify_g7sb_bundle(g7sb_bytes, allow_self_digest=True)

            outputs = {name: sha256_file(staging / name) for name in CACHED_ARTIFACTS}
            receipt = {
                "schema": CACHE_SCHEMA,
                "cache_key": key,
                "chip": "G15C",
                "isa_encoding": "AGX3B",
                "executed_on_device": False,
                "mesa_commit": self.mesa_commit,
                "glass7_commit": self.glass7_commit,
                "translator_sha256": self.translator_sha,
                "options": {
                    "y_flip": bool(opts.y_flip),
                    "point_clamp": bool(opts.point_clamp),
                    "resident_sampler_mask": ps.sampler_mask,
                },
                "d3d9": {
                    "vs": {
                        "version": f"0x{vs.version_token:08X}",
                        "words": len(vs.words),
                        "insns": len(vs.insns),
                        "sha256": vs.sha256_hex,
                        "input_mask": vs.input_mask,
                        "output_mask": vs.output_mask,
                        "runtime_const_mask": f"0x{vs.runtime_const_mask:08X}",
                        "def_const_mask": f"0x{vs.def_const_mask:08X}",
                        "runtime_const_regs": list(linked.vs.runtime_const_regs),
                    },
                    "ps": {
                        "version": f"0x{ps.version_token:08X}",
                        "words": len(ps.words),
                        "insns": len(ps.insns),
                        "sha256": ps.sha256_hex,
                        "input_mask": ps.input_mask,
                        "output_mask": ps.output_mask,
                        "runtime_const_mask": f"0x{ps.runtime_const_mask:08X}",
                        "def_const_mask": f"0x{ps.def_const_mask:08X}",
                        "runtime_const_regs": list(linked.ps.runtime_const_regs),
                    },
                    "vertex_stride_bytes": linked.vertex_stride_bytes,
                    "vs_const_gpu_va": f"0x{G7R_DATA_VA + G7S_VS_CONST_OFF:x}",
                    "ps_const_gpu_va": f"0x{G7R_DATA_VA + G7S_PS_CONST_OFF:x}",
                },
                "shaders": shader_info,
                "g7sb": g7sb_info,
                "outputs": outputs,
            }
            return self.cache.store_atomic(key, staging, receipt)
        except Exception:
            shutil.rmtree(staging, ignore_errors=True)
            raise
