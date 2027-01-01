#!/usr/bin/env python3
"""Repeatable E2E verification for Windows Vista SP2 x64 WDDM & Live Aero Glass.

Verifies the live Glass7 working tree directly without mutating the source tree
or the read-only Windows Vista SP2 base image:
  1. Clean build of both PS20=1 and PS20=0 (`g7w11.sys`, `g7umd.dll`) from a
     scratch copy of `drivers/graphics/wddm/`, checking PE OS/Subsystem 6.00
     headers and (when `--inspect-dir` is supplied) 0 missing Vista SP2 imports
     (`ntoskrnl.exe`, `hal.dll`, `ntdll.dll`).
  2. Signed `--ps20 --aero` ISO packaging via `package.py`.
  3. Disposable 2-boot Windows Vista SP2 x64 QEMU E2E (install + snapshot cold
     boot) using a CoW clone of the read-only Vista base image (verified
     untouched), asserting:
       - `G7W11` service `STATE : 4 RUNNING` and `umd9=g7umd.dll`
       - `winsat dwm` (`winsat_rc=0`)
       - `G7GFX.EXE` (`RESULT=PASS`, 5/5 readback points)
       - `D3DCHECK` (`wddm=1 d3d9=1 d3d9ex=1 dwm=1 glass_cfg=1 glass_live=1`,
         `dwm_post en=1 stable=1`, `glass ok=1 dr>0 db>0`)
       - `G7D3D` (`d3d9_hal_ok=1 d3d9ex_ok=1 dwm_composed=1 aero_glass_ok=1`)
       - `G7GLASS` (`composition=1 themed=1 opaque=0 red_delta>0 blue_delta>0 verified=1`)
       - `dwm.exe` live process, `uxsms` RUNNING, and ZERO Application Error 1000 crashes
  4. Emits a verifiable JSON receipt at `--out` (or inside the scratch work dir).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from datetime import datetime, timezone

WDDM_DIR = pathlib.Path(__file__).resolve().parent
GLASS7_ROOT = WDDM_DIR.parents[2]


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            b = f.read(65536)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def parse_pe_info(path: pathlib.Path) -> dict:
    data = path.read_bytes()
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe_off:pe_off + 4] != b"PE\0\0":
        raise ValueError(f"{path} is not a PE image")
    _mach, nsec, _ts, _, _, opt_sz, _chars = struct.unpack_from("<HHIIIHH", data, pe_off + 4)
    opt_off = pe_off + 24
    magic = struct.unpack_from("<H", data, opt_off)[0]
    if magic != 0x20B:
        raise ValueError(f"{path} is not PE32+ (magic=0x{magic:x})")
    maj_os, min_os, maj_img, min_img, maj_sub, min_sub = struct.unpack_from(
        "<HHHHHH", data, opt_off + 40
    )
    dd_off = opt_off + 112
    exp_rva, _exp_sz = struct.unpack_from("<II", data, dd_off)
    imp_rva, _imp_sz = struct.unpack_from("<II", data, dd_off + 8)
    secs = []
    sec_off = opt_off + opt_sz
    for i in range(nsec):
        _name, vsz, va, rsz, rptr = struct.unpack_from("<8sIIII", data, sec_off + i * 40)
        secs.append((va, max(vsz, rsz), rptr))

    def rva_to_off(rva: int) -> int:
        for va, sz, rptr in secs:
            if va <= rva < va + sz:
                return rptr + (rva - va)
        raise ValueError(f"RVA 0x{rva:x} unmapped in {path}")

    def read_cstr(rva: int) -> str:
        off = rva_to_off(rva)
        end = data.index(b"\0", off)
        return data[off:end].decode("ascii", "replace")

    imports: dict[str, list[str]] = {}
    if imp_rva:
        off = rva_to_off(imp_rva)
        while True:
            ilt, _td, _fc, name_rva, iat = struct.unpack_from("<IIIII", data, off)
            if not name_rva:
                break
            dll = read_cstr(name_rva).lower()
            toff = rva_to_off(ilt or iat)
            fns: list[str] = []
            while True:
                val = struct.unpack_from("<Q", data, toff)[0]
                if not val:
                    break
                if val & (1 << 63):
                    fns.append(f"#{val & 0xFFFF}")
                else:
                    fns.append(read_cstr(val + 2))
                toff += 8
            imports[dll] = fns
            off += 20

    exports: set[str] = set()
    if exp_rva:
        off = rva_to_off(exp_rva)
        _, _, _, _, _, _, _nfuncs, nnames, _, name_ptr_rva, _ = struct.unpack_from(
            "<IIHHIIIIIII", data, off
        )
        noff = rva_to_off(name_ptr_rva)
        for i in range(nnames):
            nrva = struct.unpack_from("<I", data, noff + i * 4)[0]
            exports.add(read_cstr(nrva))

    return {
        "os_version": f"{maj_os}.{min_os:02d}",
        "image_version": f"{maj_img}.{min_img:02d}",
        "subsystem_version": f"{maj_sub}.{min_sub:02d}",
        "imports": imports,
        "exports": exports,
    }


def prepare_scratch_tree(work_dir: pathlib.Path, probes_dir: pathlib.Path | None = None) -> pathlib.Path:
    """Create a minimal scratch Glass7 root copying the live working tree of drivers/graphics/wddm."""
    fake_root = work_dir / "fake-root"
    if fake_root.exists():
        shutil.rmtree(fake_root)
    dst_wddm = fake_root / "drivers" / "graphics" / "wddm"
    dst_wddm.parent.mkdir(parents=True, exist_ok=True)

    shutil.copytree(
        WDDM_DIR,
        dst_wddm,
        ignore=shutil.ignore_patterns("__pycache__", "*.pyc", "*.patch"),
    )

    # Symlink tools/ and guest probe binaries needed by package.py
    (fake_root / "tools").symlink_to(GLASS7_ROOT / "tools")
    (fake_root / "build" / "x64").mkdir(parents=True)
    probe_root = probes_dir if probes_dir is not None else (GLASS7_ROOT / "build" / "x64")
    for tool_bin in ("G7WDDM.EXE", "D3DCHECK.EXE", "G7D3D.EXE", "G7GFX.EXE", "G7GLASS.EXE"):
        src_bin = probe_root / tool_bin
        if not src_bin.exists():
            raise FileNotFoundError(f"Missing guest probe binary: {src_bin}")
        (fake_root / "build" / "x64" / tool_bin).symlink_to(src_bin)

    return fake_root


def _resolve_tool(explicit: pathlib.Path | None, env_var: str, prog: str) -> str:
    if explicit is not None:
        return str(explicit)
    env_val = os.environ.get(env_var)
    if env_val:
        return env_val
    found = shutil.which(prog)
    if not found:
        raise FileNotFoundError(f"Required tool '{prog}' not found on PATH (set --{prog} or {env_var})")
    return found


def build_and_verify_binaries(
    fake_root: pathlib.Path,
    kits: pathlib.Path,
    inspect_dir: pathlib.Path | None,
    clang: str,
    linker: str,
    windres: str,
) -> dict:
    wddm_src = fake_root / "drivers" / "graphics" / "wddm"

    vista_exports: dict[str, set[str]] = {}
    if inspect_dir is not None:
        for dll in ("ntoskrnl.exe", "hal.dll", "ntdll.dll"):
            p = inspect_dir / dll
            if p.exists():
                vista_exports[dll] = parse_pe_info(p)["exports"]

    results: dict[str, dict] = {}
    for label, ps20_val, out_sub in (
        ("ps20", "1", "wddm-ps20"),
        ("base", "0", "wddm"),
    ):
        out_dir = fake_root / "build" / "x64" / out_sub
        out_dir.mkdir(parents=True, exist_ok=True)
        cmd = [
            "make", "-C", str(wddm_src),
            f"KITS={kits}",
            f"CLANG={clang}",
            f"LINKER={linker}",
            f"WINDRES={windres}",
            f"PS20={ps20_val}",
            f"OUT={out_dir}",
            "all",
        ]
        proc = subprocess.run(cmd, capture_output=True, text=True)
        if proc.returncode != 0:
            raise RuntimeError(f"Build {label} (PS20={ps20_val}) failed:\n{proc.stdout}\n{proc.stderr}")

        bins = {}
        all_ok = True
        for bname in ("g7w11.sys", "g7umd.dll"):
            bp = out_dir / bname
            pe = parse_pe_info(bp)
            missing = []
            for dll, fns in pe["imports"].items():
                if dll in vista_exports:
                    for fn in fns:
                        if fn not in vista_exports[dll]:
                            missing.append(f"{dll}!{fn}")
            ver_ok = (
                pe["os_version"] == "6.00"
                and pe["image_version"] == "6.00"
                and pe["subsystem_version"] == "6.00"
            )
            imp_ok = (len(missing) == 0) if vista_exports else True
            if not (ver_ok and imp_ok):
                all_ok = False
            bins[bname] = {
                "size": bp.stat().st_size,
                "sha256": sha256_file(bp),
                "os_version": pe["os_version"],
                "image_version": pe["image_version"],
                "subsystem_version": pe["subsystem_version"],
                "import_count": sum(len(v) for v in pe["imports"].values()),
                "missing_vista_imports": missing,
                "pe_600_ok": ver_ok,
                "vista_imports_checked": len(vista_exports) == 3,
                "vista_imports_ok": imp_ok,
            }
        results[label] = {"ps20": int(ps20_val), "passed": all_ok, "binaries": bins}
    return results


def package_aero_iso(fake_root: pathlib.Path, work_dir: pathlib.Path) -> tuple[pathlib.Path, pathlib.Path]:
    pkg_dir = work_dir / "pkg-e2e"
    if pkg_dir.exists():
        shutil.rmtree(pkg_dir)
    pkg_py = fake_root / "drivers" / "graphics" / "wddm" / "package.py"
    proc = subprocess.run(
        [sys.executable, "-B", str(pkg_py), "--out", str(pkg_dir), "--ps20", "--aero"],
        capture_output=True, text=True,
    )
    if proc.returncode != 0:
        raise RuntimeError(f"package.py failed:\n{proc.stdout}\n{proc.stderr}")
    iso = pkg_dir / "wddm.iso"
    run_cmd = pkg_dir / "media" / "run.cmd"
    if not iso.exists() or not run_cmd.exists():
        raise FileNotFoundError("package.py did not emit wddm.iso and media/run.cmd")
    return iso, run_cmd


def augment_run_cmd_with_dwm_audit(packaged_run_cmd: pathlib.Path, out_path: pathlib.Path) -> None:
    """Append non-intrusive DWM process & Application Event 1000 audit right after G7GLASS."""
    text = packaged_run_cmd.read_text(encoding="ascii").replace("\r\n", "\n")
    marker = 'findstr /b /l "G7GLASS" glass.txt >\\\\.\\COM1\n'
    if marker not in text:
        raise RuntimeError("Expected G7GLASS line not found in packaged run.cmd")
    audit_block = (
        marker
        + "echo G7VISTA_DWM_CHECK_BEGIN >\\\\.\\COM1\n"
        + 'tasklist /fi "IMAGENAME eq dwm.exe" /nh >dwm_proc.txt 2>&1\n'
        + "type dwm_proc.txt >\\\\.\\COM1\n"
        + 'sc.exe query uxsms | findstr /c:"STATE" >\\\\.\\COM1\n'
        + 'wevtutil qe Application /q:"*[System[(EventID=1000)]]" /c:5 /rd:true /f:text >app1000.txt 2>&1\n'
        + "echo G7VISTA_APP1000_BEGIN >\\\\.\\COM1\n"
        + "type app1000.txt >\\\\.\\COM1\n"
        + "echo G7VISTA_APP1000_END >\\\\.\\COM1\n"
        + "echo G7VISTA_DWM_CHECK_END >\\\\.\\COM1\n"
    )
    augmented = text.replace(marker, audit_block, 1).replace("\n", "\r\n")
    out_path.write_bytes(augmented.encode("ascii"))


def run_qemu_boot(
    qemu_bin: pathlib.Path,
    img: pathlib.Path,
    iso: pathlib.Path,
    com1_log: pathlib.Path,
    ddi_log: pathlib.Path,
    qemu_log: pathlib.Path,
    snapshot: bool,
    timeout_s: int = 240,
) -> float:
    drive_opt = f"file={img},format=raw,if=ide,index=0"
    if snapshot:
        drive_opt += ",snapshot=on"
    cmd = [
        str(qemu_bin),
        "-machine", "pc",
        "-cpu", "Westmere",
        "-smp", "4",
        "-m", "2048",
        "-drive", drive_opt,
        "-cdrom", str(iso),
        "-vga", "std",
        "-nic", "none",
        "-display", "none",
        "-no-reboot",
        "-serial", f"file:{com1_log}",
        "-debugcon", f"file:{ddi_log}",
        "-global", "isa-debugcon.iobase=0xe9",
    ]
    t0 = time.monotonic()
    with qemu_log.open("wb") as ql:
        proc = subprocess.run(cmd, stderr=ql, stdout=subprocess.DEVNULL, timeout=timeout_s)
    elapsed = round(time.monotonic() - t0, 2)
    if proc.returncode != 0:
        raise RuntimeError(f"QEMU exited with code {proc.returncode} (see {qemu_log})")
    return elapsed


def parse_kv_line(line: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for tok in line.split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            out[k] = v
    return out


def parse_vista_logs(inst_log: pathlib.Path, cold_log: pathlib.Path) -> dict:
    inst_txt = inst_log.read_text(encoding="latin-1", errors="replace").replace("\r", "")
    cold_txt = cold_log.read_text(encoding="latin-1", errors="replace").replace("\r", "")
    lines = [ln.strip() for ln in cold_txt.splitlines()]

    install_ok = "G7W11 install=0" in inst_txt

    # Service state immediately after G7W11 begin
    g7w11_state_running = False
    for idx, ln in enumerate(lines):
        if ln == "G7W11 begin":
            for nxt in lines[idx + 1:idx + 5]:
                if "STATE" in nxt and "4" in nxt and "RUNNING" in nxt:
                    g7w11_state_running = True
                    break
            break

    winsat_match = re.search(r"G7W11 winsat_rc=(\d+)", cold_txt)
    winsat_rc = int(winsat_match.group(1)) if winsat_match else None

    # G7GFX
    gfx_kv: dict[str, str] = {}
    for ln in lines:
        if ln.startswith(("LIVE_", "READBACK_", "RESULT=", "REASON=")):
            gfx_kv.update(parse_kv_line(ln))
    gfx_ok = (
        gfx_kv.get("RESULT") == "PASS"
        and gfx_kv.get("READBACK_POINTS_PASSED") == "5"
        and gfx_kv.get("READBACK_POINTS_TOTAL") == "5"
    )

    # D3DCHECK sections
    d3dcheck: dict[str, dict[str, str]] = {}
    for ln in lines:
        if ln.startswith("D3DCHECK "):
            parts = ln.split(None, 2)
            if len(parts) == 3:
                d3dcheck[parts[1]] = parse_kv_line(parts[2])

    kmt = d3dcheck.get("kmt", {})
    env = d3dcheck.get("env", {})
    dwm = d3dcheck.get("dwm", {})
    dwm_col = d3dcheck.get("dwm_col", {})
    dwm_post = d3dcheck.get("dwm_post", {})
    dc_glass = d3dcheck.get("glass", {})
    dc_summary = d3dcheck.get("summary", {})
    dc_d3d9_caps = d3dcheck.get("d3d9_caps", {})
    dc_d3d9_px = d3dcheck.get("d3d9_px", {})
    dc_d3d9ex_px = d3dcheck.get("d3d9ex_px", {})

    d3dcheck_ok = (
        env.get("os") == "6.0.6002"
        and kmt.get("ok") == "1"
        and kmt.get("umd9") == "g7umd.dll"
        and dwm.get("en") == "1"
        and dwm_col.get("opq") == "0"
        and dwm_col.get("comp_ok") == "1"
        and dwm_post.get("en") == "1"
        and dwm_post.get("stable") == "1"
        and dc_glass.get("ok") == "1"
        and int(dc_glass.get("dr", "0")) > 0
        and int(dc_glass.get("db", "0")) > 0
        and dc_d3d9_caps.get("vs") == "2.0"
        and dc_d3d9_caps.get("ps") == "2.0"
        and dc_d3d9_px.get("ok") == "1"
        and dc_d3d9ex_px.get("ok") == "1"
        and dc_summary.get("wddm") == "1"
        and dc_summary.get("d3d9") == "1"
        and dc_summary.get("d3d9ex") == "1"
        and dc_summary.get("dwm") == "1"
        and dc_summary.get("glass_cfg") == "1"
        and dc_summary.get("glass_live") == "1"
    )

    # G7D3D
    g7d3d: dict[str, str] = {}
    for ln in lines:
        if "=" in ln and not ln.startswith(("D3DCHECK ", "G7", "LIVE_", "READBACK_", "RESULT=", "GLASS7_")):
            k, v = ln.split("=", 1)
            if k.isidentifier():
                g7d3d[k] = v

    g7d3d_ok = (
        g7d3d.get("wddm_detected") == "1"
        and g7d3d.get("d3dkmt_umd_dx9") == "1"
        and g7d3d.get("d3d9_hal_dev_ok") == "1"
        and g7d3d.get("d3d9_ff_ok") == "1"
        and g7d3d.get("d3d9_shader_ok") == "1"
        and g7d3d.get("d3d9_linear_px_match") == "7"
        and g7d3d.get("d3d9_depth_ok") == "1"
        and g7d3d.get("d3d9_hal_ok") == "1"
        and g7d3d.get("d3d9ex_ok") == "1"
        and g7d3d.get("dwm_composed") == "1"
        and g7d3d.get("aero_glass_ok") == "1"
        and g7d3d.get("probe_complete") == "1"
    )

    # G7GLASS
    glass_line = next((ln for ln in lines if ln.startswith("G7GLASS ")), "")
    g7glass = parse_kv_line(glass_line[len("G7GLASS "):]) if glass_line else {}
    g7glass_ok = (
        g7glass.get("composition") == "1"
        and g7glass.get("themed") == "1"
        and g7glass.get("opaque") == "0"
        and int(g7glass.get("red_delta", "0")) > 0
        and int(g7glass.get("blue_delta", "0")) > 0
        and g7glass.get("verified") == "1"
    )

    # DWM process + zero Application Error 1000 crashes
    dwm_proc_alive = False
    uxsms_running = False
    app1000_lines: list[str] = []
    in_dwm_chk = False
    in_app1000 = False
    for ln in lines:
        if ln == "G7VISTA_DWM_CHECK_BEGIN":
            in_dwm_chk = True
            continue
        if ln == "G7VISTA_DWM_CHECK_END":
            in_dwm_chk = False
            continue
        if not in_dwm_chk:
            continue
        if ln == "G7VISTA_APP1000_BEGIN":
            in_app1000 = True
            continue
        if ln == "G7VISTA_APP1000_END":
            in_app1000 = False
            continue
        if in_app1000:
            if ln:
                app1000_lines.append(ln)
        else:
            if ln.lower().startswith("dwm.exe"):
                dwm_proc_alive = True
            if "STATE" in ln and "4" in ln and "RUNNING" in ln:
                uxsms_running = True

    app_error_1000_count = sum(1 for ln in app1000_lines if "Event ID: 1000" in ln or "Faulting application" in ln)
    dwm_stability_ok = dwm_proc_alive and uxsms_running and app_error_1000_count == 0

    return {
        "install_ok": install_ok,
        "g7w11_service_running": g7w11_state_running,
        "winsat_rc": winsat_rc,
        "winsat_ok": winsat_rc == 0,
        "g7gfx": {"passed": gfx_ok, **gfx_kv},
        "d3dcheck": {
            "passed": d3dcheck_ok,
            "env": env,
            "kmt": kmt,
            "dwm": dwm,
            "dwm_col": dwm_col,
            "dwm_post": dwm_post,
            "glass": dc_glass,
            "d3d9_caps": dc_d3d9_caps,
            "summary": dc_summary,
        },
        "g7d3d": {
            "passed": g7d3d_ok,
            "wddm_detected": g7d3d.get("wddm_detected"),
            "d3dkmt_umd_dx9": g7d3d.get("d3dkmt_umd_dx9"),
            "d3d9_hal_ok": g7d3d.get("d3d9_hal_ok"),
            "d3d9_ff_ok": g7d3d.get("d3d9_ff_ok"),
            "d3d9_shader_ok": g7d3d.get("d3d9_shader_ok"),
            "d3d9_linear_px_match": g7d3d.get("d3d9_linear_px_match"),
            "d3d9_depth_ok": g7d3d.get("d3d9_depth_ok"),
            "d3d9ex_ok": g7d3d.get("d3d9ex_ok"),
            "dwm_composed": g7d3d.get("dwm_composed"),
            "aero_glass_ok": g7d3d.get("aero_glass_ok"),
            "probe_complete": g7d3d.get("probe_complete"),
        },
        "g7glass": {"passed": g7glass_ok, **g7glass},
        "dwm_stability": {
            "passed": dwm_stability_ok,
            "dwm_exe_running": dwm_proc_alive,
            "uxsms_running": uxsms_running,
            "app_error_1000_count": app_error_1000_count,
            "app_error_1000_excerpt": app1000_lines[:10],
        },
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="E2E verifier for Vista SP2 x64 WDDM & Live Aero Glass")
    ap.add_argument("--base-image", type=pathlib.Path,
                    default=(pathlib.Path(os.environ["GLASS7_VISTA_IMAGE"])
                             if os.environ.get("GLASS7_VISTA_IMAGE") else None),
                    help="Path to read-only Windows Vista SP2 x64 raw disk image (or GLASS7_VISTA_IMAGE)")
    ap.add_argument("--kits", type=pathlib.Path,
                    default=(pathlib.Path(os.environ["KITS"])
                             if os.environ.get("KITS") else None),
                    help="Path to Windows WDK/SDK kits root (or KITS env var)")
    ap.add_argument("--ntfs-replace", type=pathlib.Path,
                    default=(pathlib.Path(os.environ["NTFS_REPLACE"])
                             if os.environ.get("NTFS_REPLACE") else None),
                    help="Path to pure-userspace ntfs_replace helper binary (or NTFS_REPLACE env var)")
    ap.add_argument("--qemu", type=pathlib.Path, default=None,
                    help="Path to qemu-system-x86_64 binary (default: QEMU env or PATH)")
    ap.add_argument("--clang", type=pathlib.Path, default=None,
                    help="Path to clang compiler (default: CLANG env or PATH)")
    ap.add_argument("--linker", type=pathlib.Path, default=None,
                    help="Path to lld-link (default: LINKER env or PATH)")
    ap.add_argument("--windres", type=pathlib.Path, default=None,
                    help="Path to x86_64-w64-mingw32-windres (default: WINDRES env or PATH)")
    ap.add_argument("--inspect-dir", type=pathlib.Path, default=None,
                    help="Optional directory with extracted Vista ntoskrnl.exe/hal.dll/ntdll.dll for import audit")
    ap.add_argument("--probes-dir", type=pathlib.Path, default=None,
                    help="Optional override directory containing built guest probe EXEs (default: build/x64)")
    ap.add_argument("--work-dir", type=pathlib.Path, default=None,
                    help="Scratch directory (default: private temporary directory)")
    ap.add_argument("--out", type=pathlib.Path, default=None,
                    help="Output JSON receipt path (default: <work-dir>/vista_wddm_e2e.json)")
    ap.add_argument("--keep-disk", action="store_true", help="Keep disposable cloned Vista raw disk")
    args = ap.parse_args()

    if args.base_image is None:
        ap.error("--base-image (or GLASS7_VISTA_IMAGE) is required")
    if args.kits is None:
        ap.error("--kits (or KITS) is required")
    if args.ntfs_replace is None:
        ap.error("--ntfs-replace (or NTFS_REPLACE) is required")

    work_dir = args.work_dir if args.work_dir is not None else pathlib.Path(
        tempfile.mkdtemp(prefix="glass7-vista-wddm-")
    )
    out_json = args.out if args.out is not None else (work_dir / "vista_wddm_e2e.json")
    qemu_bin = pathlib.Path(_resolve_tool(args.qemu, "QEMU", "qemu-system-x86_64"))
    clang_bin = _resolve_tool(args.clang, "CLANG", "clang")
    linker_bin = _resolve_tool(args.linker, "LINKER", "lld-link")
    windres_bin = _resolve_tool(args.windres, "WINDRES", "x86_64-w64-mingw32-windres")

    work_dir.mkdir(parents=True, exist_ok=True)
    out_json.parent.mkdir(parents=True, exist_ok=True)

    # Record base image stat before touching anything (read-only guarantee)
    pre_stat = args.base_image.stat()

    # 1. Stage scratch working tree, build PS20=1 & PS20=0, verify PE 6.00 (+ optional Vista imports)
    fake_root = prepare_scratch_tree(work_dir, args.probes_dir)
    builds = build_and_verify_binaries(
        fake_root, args.kits, args.inspect_dir, clang_bin, linker_bin, windres_bin
    )

    # 2. Package signed --ps20 --aero ISO
    iso_path, packaged_run_cmd = package_aero_iso(fake_root, work_dir)
    run_cmd_audit = work_dir / "run_audit.cmd"
    augment_run_cmd_with_dwm_audit(packaged_run_cmd, run_cmd_audit)

    # 3. Clone read-only Vista base disk (APFS CoW) and inject audited RUN.CMD
    disk_clone = work_dir / "vista-e2e.raw"
    if disk_clone.exists():
        disk_clone.unlink()
    subprocess.run(["cp", "-c", str(args.base_image), str(disk_clone)], check=True)
    os.chmod(disk_clone, 0o600)

    if not args.ntfs_replace.exists():
        raise FileNotFoundError(f"Missing pure-userspace ntfs_replace helper: {args.ntfs_replace}")
    subprocess.run(
        [str(args.ntfs_replace), str(disk_clone), "Glass7/RUN.CMD", str(run_cmd_audit)],
        check=True,
    )

    inst_com1 = work_dir / "e2e-inst-com1.log"
    inst_ddi = work_dir / "e2e-inst-ddi.log"
    inst_qemu = work_dir / "e2e-inst-qemu.log"
    cold_com1 = work_dir / "e2e-cold-com1.log"
    cold_ddi = work_dir / "e2e-cold-ddi.log"
    cold_qemu = work_dir / "e2e-cold-qemu.log"

    try:
        boot1_s = run_qemu_boot(
            qemu_bin, disk_clone, iso_path, inst_com1, inst_ddi, inst_qemu, snapshot=False
        )
        boot2_s = run_qemu_boot(
            qemu_bin, disk_clone, iso_path, cold_com1, cold_ddi, cold_qemu, snapshot=True
        )
    finally:
        if not args.keep_disk and disk_clone.exists():
            disk_clone.unlink()

    post_stat = args.base_image.stat()
    base_untouched = (
        pre_stat.st_size == post_stat.st_size and pre_stat.st_mtime_ns == post_stat.st_mtime_ns
    )

    guest = parse_vista_logs(inst_com1, cold_com1)

    passed = all([
        builds["ps20"]["passed"],
        builds["base"]["passed"],
        base_untouched,
        guest["install_ok"],
        guest["g7w11_service_running"],
        guest["winsat_ok"],
        guest["g7gfx"]["passed"],
        guest["d3dcheck"]["passed"],
        guest["g7d3d"]["passed"],
        guest["g7glass"]["passed"],
        guest["dwm_stability"]["passed"],
    ])

    receipt = {
        "schema": "glass7.vista_wddm_e2e.v2",
        "timestamp_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "passed": passed,
        "builds": builds,
        "package": {
            "iso_path": str(iso_path),
            "iso_sha256": sha256_file(iso_path),
        },
        "qemu": {
            "binary": str(qemu_bin),
            "boot1_install_seconds": boot1_s,
            "boot2_cold_seconds": boot2_s,
            "base_image": str(args.base_image),
            "base_image_untouched": base_untouched,
            "inst_com1_log": str(inst_com1),
            "cold_com1_log": str(cold_com1),
        },
        "guest": guest,
    }

    out_json.write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({
        "passed": passed,
        "out": str(out_json),
        "ps20_build": builds["ps20"]["passed"],
        "base_build": builds["base"]["passed"],
        "install_ok": guest["install_ok"],
        "g7w11_running": guest["g7w11_service_running"],
        "winsat_rc": guest["winsat_rc"],
        "g7gfx": guest["g7gfx"]["passed"],
        "d3dcheck": guest["d3dcheck"]["passed"],
        "g7d3d": guest["g7d3d"]["passed"],
        "g7glass": guest["g7glass"],
        "dwm_stability": guest["dwm_stability"],
    }, indent=2))
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
