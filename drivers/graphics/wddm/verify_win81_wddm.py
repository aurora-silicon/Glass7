#!/usr/bin/env python3
"""Repeatable E2E verifier for Glass7's shared WDDM 1.1 + hardware DWM + FL 9_1
driver stack on Windows 8.1 Update x64 (Build 9600) in a disposable QEMU VM.

Verifies the live Glass7 working tree directly without mutating the source tree
or the read-only Windows 8.1 base image:
  1. Copies `drivers/graphics/wddm/` into scratch and compiles `g7w11.sys` +
     `g7umd.dll` for BOTH `PS20=1` and `PS20=0`, plus `D3DCHECK.EXE`.
  2. Signs & packages the driver ISO (dual SHA-1 + SHA-256 PE, NT 6.0-6.3 CAT).
  3. Creates a disposable qcow2 overlay backed by the read-only Win8.1 base disk,
     stages the bootstrap RUN.CMD cluster in the overlay only, and runs Boot 1
     (driver install) + Boot 2 (cold-boot hardware DWM + DXGI/D3D11/D3D10.1/D3D9/
     D3D9Ex/G7GFX E2E verification + live desktop QMP screendump).
  4. Emits a verifiable JSON receipt at `--receipt` (or inside the work dir).
"""
import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time


WDDM_DIR = Path(__file__).resolve().parent
GLASS7_ROOT = WDDM_DIR.parents[2]

# Exact NTFS cluster offset of C:\Glass7\RUN.CMD in the read-only Win8.1 test.raw image.
RUN_CMD_OFFSET = 6528913408
RUN_CMD_SIGNATURE = (
    b"@echo off\r\n"
    b"setlocal EnableExtensions\r\n"
    b"rem Only staged on an offline disposable NT6 x64 image by bundle.py.\r\n"
)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def run_cmd(cmd, *, cwd=None, check=True, capture=False):
    return subprocess.run(
        [str(c) for c in cmd],
        cwd=str(cwd) if cwd else None,
        check=check,
        text=True,
        capture_output=capture,
    )


def require(cond: bool, msg: str):
    if not cond:
        raise AssertionError(msg)


def _resolve_tool(explicit: Path | None, env_var: str, prog: str) -> Path:
    if explicit is not None:
        return explicit
    env_val = os.environ.get(env_var)
    if env_val:
        return Path(env_val)
    found = shutil.which(prog)
    if not found:
        raise FileNotFoundError(f"Required tool '{prog}' not found on PATH (set {env_var} or CLI flag)")
    return Path(found)


def prepare_and_build(work: Path, kits: Path, clang: Path, linker: Path):
    src_dir = work / "verify-src"
    out_ps20 = work / "verify-out-ps20"
    out_ps0 = work / "verify-out-ps0"
    fake_root = work / "verify-root"
    pkg_dir = work / "verify-pkg"

    for d in (src_dir, out_ps20, out_ps0, fake_root, pkg_dir):
        if d.exists():
            shutil.rmtree(d)

    # Copy working-tree drivers/graphics/wddm/ files into scratch.
    shutil.copytree(
        WDDM_DIR,
        src_dir,
        ignore=shutil.ignore_patterns(
            "__pycache__",
            "*.pyc",
            "*.patch",
            "verify_vista_wddm.py",
            "verify_win81_wddm.py",
        ),
    )

    # Compile PS20=1 (full WDDM 1.1 + FL 9_1 + SM2 + DWM stack)
    run_cmd([
        "make", "-C", src_dir,
        f"KITS={kits}", f"CLANG={clang}", f"LINKER={linker}",
        f"OUT={out_ps20}", "PS20=1",
    ], capture=True)

    # Compile PS20=0 (minimal baseline KMD + UMD; must remain clean & warning-free)
    run_cmd([
        "make", "-C", src_dir,
        f"KITS={kits}", f"CLANG={clang}", f"LINKER={linker}",
        f"OUT={out_ps0}", "PS20=0",
    ], capture=True)

    # Compile D3DCHECK.EXE (matching Glass7/drivers/graphics/wddm/Makefile build flags)
    d3dcheck_exe = out_ps20 / "D3DCHECK.EXE"
    run_cmd([
        "x86_64-w64-mingw32-gcc",
        "-Os", "-Wall", "-Wextra", "-Werror", "-ffreestanding", "-nostdlib",
        "-Wl,--subsystem,console:6.0,--no-insert-timestamp",
        "-std=c99", "-Wpedantic", "-Wshadow", "-fno-builtin",
        "-fno-stack-protector", "-fno-tree-loop-distribute-patterns",
        "-DWINVER=0x0600", "-D_WIN32_WINNT=0x0600", "-DWIN32_LEAN_AND_MEAN",
        "-Wl,--entry,entry,--dynamicbase,--nxcompat", "-s",
        "-o", d3dcheck_exe, src_dir / "d3dcheck.c",
        "-lkernel32", "-luser32", "-lgdi32",
    ], capture=True)

    # Stage scratch root so patched package.py signs and builds wddm.iso cleanly
    (fake_root / "build/x64/wddm-ps20").mkdir(parents=True)
    (fake_root / "drivers/graphics/wddm").mkdir(parents=True)
    (fake_root / "tools").mkdir(parents=True)
    os.symlink(GLASS7_ROOT / "tools/netpackage", fake_root / "tools/netpackage")

    for name in ("g7w11.sys", "g7umd.dll"):
        shutil.copyfile(out_ps20 / name, fake_root / "build/x64/wddm-ps20" / name)
    shutil.copyfile(d3dcheck_exe, fake_root / "build/x64/D3DCHECK.EXE")

    for probe in ("G7WDDM.EXE", "G7D3D.EXE", "G7GFX.EXE", "G7GLASS.EXE", "G7D11.EXE"):
        p = GLASS7_ROOT / "build/x64" / probe
        if p.is_file():
            shutil.copyfile(p, fake_root / "build/x64" / probe)

    for fn in ("g7w11.inf", "package.py", "run.cmd"):
        shutil.copyfile(src_dir / fn, fake_root / "drivers/graphics/wddm" / fn)

    run_cmd([
        sys.executable,
        fake_root / "drivers/graphics/wddm/package.py",
        "--out", pkg_dir,
        "--ps20",
    ], capture=True)

    iso_path = pkg_dir / "wddm.iso"
    require(iso_path.is_file(), "package.py did not produce wddm.iso")

    return {
        "iso": iso_path,
        "ps20": {
            "g7w11_sys_sha256": sha256_file(out_ps20 / "g7w11.sys"),
            "g7umd_dll_sha256": sha256_file(out_ps20 / "g7umd.dll"),
            "d3dcheck_exe_sha256": sha256_file(d3dcheck_exe),
        },
        "ps0": {
            "g7w11_sys_sha256": sha256_file(out_ps0 / "g7w11.sys"),
            "g7umd_dll_sha256": sha256_file(out_ps0 / "g7umd.dll"),
        },
        "iso_sha256": sha256_file(iso_path),
    }


def make_bootstrap_cluster(base_image: Path, cluster_path: Path) -> int:
    """Verify the original C:\\Glass7\\RUN.CMD cluster read-only in base_image
    and write a length-preserving 4 KiB bootstrap cluster file for qcow2 staging."""
    with base_image.open("rb") as f:
        f.seek(RUN_CMD_OFFSET)
        orig = f.read(4096)
    require(
        orig.startswith(RUN_CMD_SIGNATURE),
        f"Base image at offset {RUN_CMD_OFFSET} does not start with expected Glass7 RUN.CMD signature",
    )
    orig_len = len(orig.rstrip(b"\x00"))
    body = (
        b"@echo off\r\n"
        b"if exist D:\\run.cmd copy /y D:\\run.cmd C:\\Glass7\\wddm_run.cmd >nul\r\n"
        b"if exist C:\\Glass7\\wddm_run.cmd call C:\\Glass7\\wddm_run.cmd\r\n"
        b"exit /b %errorlevel%\r\n"
    )
    require(len(body) + 6 <= orig_len, "Bootstrap script exceeds original RUN.CMD length")
    pad_len = orig_len - len(body) - 6  # b"rem " + spaces + b"\r\n"
    staged = body + b"rem " + (b" " * pad_len) + b"\r\n"
    require(len(staged) == orig_len, "Bootstrap script length mismatch")
    cluster = staged + (b"\x00" * (4096 - len(staged)))
    cluster_path.write_bytes(cluster)
    return RUN_CMD_OFFSET


def create_overlay(base_image: Path, overlay: Path, cluster_path: Path, offset: int):
    if overlay.exists():
        overlay.unlink()
    run_cmd([
        "qemu-img", "create", "-f", "qcow2",
        "-b", base_image, "-F", "raw", overlay,
    ], capture=True)
    run_cmd([
        "qemu-io", "-f", "qcow2",
        "-c", f"write -s {cluster_path} {offset} 4096",
        overlay,
    ], capture=True)


def run_qemu_boot(qemu: Path, overlay: Path, serial_log: Path, *,
                  iso: Path = None, snapshot: bool = False,
                  timeout_s: int = 180, qmp_sock: Path = None,
                  shot_ppm: Path = None):
    if serial_log.exists():
        serial_log.unlink()
    drive0 = f"file={overlay},format=qcow2,if=ide,index=0,cache=unsafe"
    if snapshot:
        drive0 += ",snapshot=on"
    cmd = [
        str(qemu),
        "-machine", "pc,usb=off",
        "-accel", "tcg,tb-size=1024,thread=multi",
        "-cpu", "SandyBridge,-tsc-deadline",
        "-smp", "2", "-m", "2048", "-rtc", "base=utc",
        "-vga", "std", "-display", "none", "-nic", "none",
        "-drive", drive0,
        "-serial", f"file:{serial_log}",
        "-no-reboot",
    ]
    if iso is not None:
        cmd += ["-drive", f"file={iso},media=cdrom,if=ide,index=2,readonly=on"]
    if qmp_sock is not None:
        if qmp_sock.exists():
            qmp_sock.unlink()
        cmd += ["-qmp", f"unix:{qmp_sock},server,nowait"]

    t0 = time.monotonic()
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    shot_info = None
    sock = None

    try:
        if qmp_sock is not None and shot_ppm is not None:
            deadline = t0 + 15.0
            while time.monotonic() < deadline and proc.poll() is None:
                if qmp_sock.exists():
                    try:
                        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                        sock.settimeout(5.0)
                        sock.connect(str(qmp_sock))
                        sock.recv(4096)
                        sock.sendall(b'{"execute":"qmp_capabilities"}\n')
                        sock.recv(4096)
                        break
                    except OSError:
                        if sock:
                            sock.close()
                            sock = None
                time.sleep(0.3)

        shot_taken = False
        while proc.poll() is None:
            elapsed = time.monotonic() - t0
            if elapsed > timeout_s:
                proc.kill()
                raise TimeoutError(f"QEMU boot timed out after {timeout_s}s")
            # Capture desktop screenshot once COM1 reports shell=1 (live Win8.1 desktop!)
            if sock is not None and shot_ppm is not None and not shot_taken:
                if serial_log.is_file() and b"G7W11 shell=1" in serial_log.read_bytes():
                    time.sleep(1.5)
                    req = json.dumps({
                        "execute": "screendump",
                        "arguments": {"filename": str(shot_ppm)},
                    }) + "\n"
                    try:
                        sock.sendall(req.encode())
                        sock.recv(4096)
                        shot_taken = True
                    except OSError:
                        pass
            time.sleep(0.4)
    finally:
        if sock is not None:
            try:
                sock.close()
            except OSError:
                pass
        if qmp_sock is not None and qmp_sock.exists():
            try:
                qmp_sock.unlink()
            except OSError:
                pass

    elapsed = round(time.monotonic() - t0, 2)
    _, stderr = proc.communicate()
    require(proc.returncode == 0, f"QEMU exited with code {proc.returncode}: {stderr.decode(errors='replace')}")

    if shot_ppm is not None and shot_ppm.is_file():
        with shot_ppm.open("rb") as f:
            _magic = f.readline()
            dims = f.readline().decode("ascii", errors="replace").strip()
            _maxv = f.readline()
            rgb = f.read()
        pxs = [rgb[i:i + 3] for i in range(0, len(rgb), 300)]
        nonblack = sum(1 for x in pxs if x != b"\x00\x00\x00")
        uniq = len(set(pxs))
        png_path = shot_ppm.with_suffix(".png")
        subprocess.run(
            ["sips", "-s", "format", "png", str(shot_ppm), "--out", str(png_path)],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        shot_info = {
            "ppm": str(shot_ppm),
            "png": str(png_path) if png_path.is_file() else None,
            "dimensions": dims,
            "sampled_nonblack": nonblack,
            "sampled_total": len(pxs),
            "sampled_unique_colors": uniq,
        }

    return elapsed, serial_log.read_text(encoding="ascii", errors="replace"), shot_info


def parse_kv_line(line: str) -> dict:
    out = {}
    for tok in line.split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            out[k] = v
    return out


def validate_logs(b1_text: str, b2_text: str, shot_info) -> dict:
    b1_lines = [l.strip() for l in b1_text.splitlines() if l.strip()]
    b2_lines = [l.strip() for l in b2_text.splitlines() if l.strip()]

    # Boot 1: silent pnputil install
    install_lines = [l for l in b1_lines if l.startswith("G7W11 install=")]
    require(len(install_lines) == 1, f"Boot 1 missing G7W11 install= line: {b1_lines}")
    install_rc = int(install_lines[0].split("=", 1)[1])
    require(install_rc in (0, 3010), f"Unexpected pnputil install code: {install_rc}")
    require("G7W11 install_failed" not in b1_text, "Boot 1 reported install_failed")

    # Boot 2: service + KMT + DXGI + D3D10.1/D3D11 FL 9_1 + D3D9/9Ex + G7GFX + live DWM
    require(
        any(re.fullmatch(r"STATE\s+:\s+4\s+RUNNING", l) for l in b2_lines),
        "G7W11 service did not reach STATE 4 RUNNING",
    )

    scalars = {}
    for l in b2_lines:
        if "=" in l and " " not in l:
            k, v = l.split("=", 1)
            scalars.setdefault(k, []).append(v)

    def get_scalar(k: str) -> str:
        vals = scalars.get(k, [])
        require(len(vals) >= 1, f"Missing scalar {k}")
        return vals[0]

    def get_d3dcheck(tag: str) -> dict:
        prefix = f"D3DCHECK {tag} "
        hits = [l for l in b2_lines if l.startswith(prefix)]
        require(len(hits) == 1, f"Expected 1 '{prefix}' line, found {len(hits)}")
        return parse_kv_line(hits[0][len(prefix):])

    # OS & WDDM adapter identity
    require(get_scalar("os_maj") == "6", f"os_maj != 6: {scalars.get('os_maj')}")
    require(get_scalar("os_min") == "3", f"os_min != 3: {scalars.get('os_min')}")
    require(get_scalar("os_bld") == "9600", f"os_bld != 9600: {scalars.get('os_bld')}")
    require(get_scalar("disp_ok") == "1", "disp_ok != 1")
    disp_w = int(get_scalar("disp_w"))
    disp_h = int(get_scalar("disp_h"))
    disp_bpp = int(get_scalar("disp_bpp"))
    vram_mb = int(get_scalar("vram_mb"))
    valid_3frame_modes = {
        (800, 600),
        (1024, 768),
        (1280, 720),
        (1280, 800),
        (1280, 1024),
    }
    require(disp_bpp == 32, f"Unexpected display bpp: {disp_bpp}")
    require(
        (disp_w, disp_h) in valid_3frame_modes,
        f"Unexpected display mode {disp_w}x{disp_h} (valid 3-frame-safe modes: {sorted(valid_3frame_modes)})",
    )
    require(get_scalar("open_ok") == "1", "D3DKMT open_ok != 1")
    require(get_scalar("wddm_ver") == "1105" and get_scalar("wddm_11") == "1",
            "Adapter did not report WDDM 1.1 (1105)")
    require(get_scalar("pci_bdf") == "0x00000200", f"Unexpected pci_bdf: {get_scalar('pci_bdf')}")
    require(vram_mb == 16, f"Unexpected vram_mb: {vram_mb}")
    if vram_mb == 16:
        require(
            disp_w * disp_h * 4 * 3 <= 16 * 1024 * 1024,
            f"Display mode {disp_w}x{disp_h}x32 exceeds 3-primary 16 MiB BAR0 budget",
        )
    atype = int(get_scalar("atype"), 16)
    require((atype & 0x01) != 0 and (atype & 0x02) != 0 and (atype & 0x04) == 0,
            f"AdapterType must be Render|Display and NOT SoftwareDevice: 0x{atype:08X}")
    require(get_scalar("wddm_done") == "1", "wddm_done != 1")

    # Live shell + dwm.exe module verification (proves hardware g7umd.dll, NO WARP!)
    require("G7W11 shell=1" in b2_lines, "Explorer shell did not start")
    dwm_mod_lines = [l for l in b2_lines if l.startswith("G7W11 dwm_umd=")]
    require(len(dwm_mod_lines) == 1, f"Missing G7W11 dwm_umd line: {dwm_mod_lines}")
    dwm_mods = parse_kv_line(dwm_mod_lines[0][len("G7W11 "):])
    require(dwm_mods.get("dwm_umd") == "1", f"dwm.exe did NOT load g7umd.dll: {dwm_mods}")
    require(dwm_mods.get("dwm_warp") == "0", f"dwm.exe fell back to d3d10warp.dll: {dwm_mods}")

    # G7GFX surface readback verification
    live_w = int(get_scalar("LIVE_W"))
    live_h = int(get_scalar("LIVE_H"))
    live_bpp = int(get_scalar("LIVE_BPP"))
    require(
        live_w == disp_w and live_h == disp_h and live_bpp == 32,
        f"G7GFX live geometry mismatch: LIVE={live_w}x{live_h}x{live_bpp} vs disp={disp_w}x{disp_h}x{disp_bpp}",
    )
    require(get_scalar("READBACK_POINTS_PASSED") == "5",
            f"G7GFX READBACK_POINTS_PASSED != 5 ({scalars.get('READBACK_POINTS_PASSED')})")
    require(get_scalar("READBACK_EXIT") == "0",
            f"G7GFX READBACK_EXIT != 0 ({scalars.get('READBACK_EXIT')})")
    require(get_scalar("RESULT") == "PASS", f"G7GFX RESULT != PASS ({scalars.get('RESULT')})")

    # D3DCHECK checks
    env = get_d3dcheck("env")
    kmt = get_d3dcheck("kmt")
    dxgi = get_d3dcheck("dxgi")
    d10 = get_d3dcheck("d3d10_1")
    d11 = get_d3dcheck("d3d11")
    dwm = get_d3dcheck("dwm")
    dwm_col = get_d3dcheck("dwm_col")
    dwm_post = get_d3dcheck("dwm_post")
    d9_dll = get_d3dcheck("d3d9_dll")
    d9_id = get_d3dcheck("d3d9_id")
    d9_caps = get_d3dcheck("d3d9_caps")
    d9_dev = get_d3dcheck("d3d9_dev")
    d9_px = get_d3dcheck("d3d9_px")
    d9ex_id = get_d3dcheck("d3d9ex_id")
    d9ex_dev = get_d3dcheck("d3d9ex_dev")
    d9ex_px = get_d3dcheck("d3d9ex_px")
    summary = get_d3dcheck("summary")

    require(env.get("os") == "6.3.9600", f"Honest RtlGetVersion OS mismatch: {env}")
    require(kmt.get("ok") == "1" and kmt.get("wddm") == "1105" and kmt.get("umd9") == "g7umd.dll",
            f"D3DCHECK kmt mismatch: {kmt}")

    # Primary DXGI adapter MUST be Glass7 (0x1234:0x1111), NEVER Microsoft Basic Render Driver (0x1414:0x008C)!
    require(dxgi.get("fac_hr") == "0x00000000", f"DXGI factory failed: {dxgi}")
    require(dxgi.get("vid") == "0x1234" and dxgi.get("did") == "0x1111",
            f"DXGI primary adapter is NOT Glass7 (WARP/BasicRender fallback?): {dxgi}")
    require(dxgi.get("luid_match") == "1" and dxgi.get("vram_mb") == "16",
            f"DXGI LUID/VRAM mismatch: {dxgi}")

    # D3D10.1 & D3D11 FL 9_1 (including Win8.1 DWM 0x21 flags) on Glass7 adapter
    require(d10.get("fl91_hr") == "0x00000000" and d10.get("level") == "0x00009100",
            f"D3D10CreateDevice1 FL 9_1 failed: {d10}")
    require(d11.get("fl91_hr") == "0x00000000" and d11.get("level") == "0x00009100",
            f"D3D11CreateDevice FL 9_1 failed: {d11}")
    require(d11.get("dwm_hr") == "0x00000000" and d11.get("dwm_level") == "0x00009100",
            f"D3D11CreateDevice Win8.1 DWM flags (0x21) failed: {d11}")

    # Live DWM composition & timing ticks
    require(dwm.get("en") == "1" and dwm.get("nc") == "1", f"DWM not enabled: {dwm}")
    require(dwm_col.get("tim_hr") == "0x00000000" and dwm_col.get("comp_ok") == "1",
            f"DWM timing failed: {dwm_col}")
    require(int(dwm_col.get("dref", "0")) > 0, f"DWM refresh counter did not advance: {dwm_col}")
    require(dwm_post.get("en") == "1" and dwm_post.get("stable") == "1",
            f"DWM not stable post-Present: {dwm_post}")
    require(summary.get("wddm") == "1" and summary.get("dwm") == "1" and
            summary.get("d3d9") == "1" and summary.get("d3d9ex") == "1",
            f"D3DCHECK summary failure: {summary}")

    # D3D9 & D3D9Ex HWVP + pixel readback + Present
    require(d9_dll.get("origin") == "system", f"d3d9.dll not from System32: {d9_dll}")
    require(d9_id.get("vid") == "0x1234" and d9_id.get("did") == "0x1111", f"D3D9 adapter mismatch: {d9_id}")
    require(d9_caps.get("hwrast") == "1" and d9_caps.get("hwtnl") == "1" and
            d9_caps.get("vs") == "2.0" and d9_caps.get("ps") == "2.0",
            f"D3D9 caps mismatch: {d9_caps}")
    require(d9_dev.get("ok") == "1" and d9_dev.get("vp") == "hw", f"D3D9 HWVP failed: {d9_dev}")
    require(d9_px.get("match") == "4/4" and d9_px.get("pres_hr") == "0x00000000" and d9_px.get("ok") == "1",
            f"D3D9 draw/readback/present failed: {d9_px}")
    require(d9ex_id.get("luid_nz") == "1" and d9ex_id.get("luid_match") == "1",
            f"D3D9Ex LUID mismatch: {d9ex_id}")
    require(d9ex_dev.get("ok") == "1" and d9ex_dev.get("vp") == "hw", f"D3D9Ex HWVP failed: {d9ex_dev}")
    require(d9ex_px.get("match") == "4/4" and d9ex_px.get("pres_hr") == "0x00000000" and d9ex_px.get("ok") == "1",
            f"D3D9Ex draw/readback/present failed: {d9ex_px}")

    # G7D3D extended shader, linear/aniso, depth/stencil, and 9Ex checks
    for k, expected in (
        ("wddm_detected", "1"),
        ("d3d9_system", "1"),
        ("d3d9_hal_dev_ok", "1"),
        ("d3d9_ff_ok", "1"),
        ("d3d9_ff_px_match", "5"),
        ("d3d9_shader_ok", "1"),
        ("d3d9_shader_px_match", "2"),
        ("d3d9_shader_branches", "2"),
        ("d3d9_shader_translated", "2"),
        ("d3d9_linear_px_match", "7"),
        ("d3d9_linear_aniso_match", "3"),
        ("d3d9_depth_ok", "1"),
        ("d3d9_depth_px_match", "9"),
        ("d3d9_hal_ok", "1"),
        ("d3d9ex_luid_match_kmt", "1"),
        ("d3d9ex_ok", "1"),
        ("dwm_composed", "1"),
        ("probe_complete", "1"),
    ):
        require(get_scalar(k) == expected, f"G7D3D {k}={scalars.get(k)} != {expected}")

    require("G7W11 end kmt_exit=0" in b2_lines, "Missing G7W11 end kmt_exit=0 marker")

    if shot_info is not None:
        shot_parts = shot_info["dimensions"].split()
        shot_w = int(shot_parts[0]) if len(shot_parts) == 2 else -1
        shot_h = int(shot_parts[1]) if len(shot_parts) == 2 else -1
        require(
            shot_w == disp_w and
            shot_h == disp_h and
            shot_info["sampled_nonblack"] > 1000 and
            shot_info["sampled_unique_colors"] > 100,
            f"Desktop screenshot did not render rich Win8.1 desktop at {disp_w}x{disp_h}: {shot_info}",
        )

    return {
        "boot1_install_rc": install_rc,
        "os": env.get("os"),
        "display_mode": env.get("disp"),
        "service_state": "4 RUNNING",
        "d3dkmt": {
            "open_ok": 1,
            "wddm_ver": 1105,
            "pci_bdf": get_scalar("pci_bdf"),
            "vram_mb": 16,
            "umd9": kmt.get("umd9"),
            "adapter_type": f"0x{atype:08X}",
            "software_device": bool(atype & 0x04),
        },
        "dxgi_primary_adapter": {
            "adapter_count": int(dxgi.get("n", "0")),
            "vid": dxgi.get("vid"),
            "did": dxgi.get("did"),
            "vram_mb": int(dxgi.get("vram_mb", "0")),
            "luid_match": dxgi.get("luid_match") == "1",
            "is_microsoft_basic_render": (dxgi.get("vid") == "0x1414" and dxgi.get("did") == "0x008C"),
        },
        "feature_level_9_1": {
            "d3d10_1_hr": d10.get("fl91_hr"),
            "d3d10_1_level": d10.get("level"),
            "d3d11_hr": d11.get("fl91_hr"),
            "d3d11_level": d11.get("level"),
            "d3d11_dwm_0x21_hr": d11.get("dwm_hr"),
            "d3d11_dwm_0x21_level": d11.get("dwm_level"),
        },
        "dwm_live": {
            "dwm_exe_loaded_g7umd": True,
            "dwm_exe_loaded_warp": False,
            "composition_enabled": True,
            "nc_rendering": True,
            "timing_hr": dwm_col.get("tim_hr"),
            "refresh_hz": int(dwm_col.get("hz", "0")),
            "composition_hz": int(dwm_col.get("comp_hz", "0")),
            "dref": int(dwm_col.get("dref", "0")),
            "comp_ok": True,
            "post_present_stable": True,
            "g7d3d_dwm_composed": True,
        },
        "g7gfx": {
            "live_mode": f"{disp_w}x{disp_h}x{disp_bpp}",
            "readback_points_passed": 5,
            "readback_points_total": 5,
            "readback_exit": 0,
            "result": "PASS",
        },
        "d3d9_and_9ex": {
            "origin": d9_dll.get("origin"),
            "hwrast": True,
            "hwtnl": True,
            "vs": d9_caps.get("vs"),
            "ps": d9_caps.get("ps"),
            "d3d9_vp": d9_dev.get("vp"),
            "d3d9_px_match": d9_px.get("match"),
            "d3d9_present_hr": d9_px.get("pres_hr"),
            "d3d9ex_vp": d9ex_dev.get("vp"),
            "d3d9ex_luid_match": True,
            "d3d9ex_px_match": d9ex_px.get("match"),
            "d3d9ex_present_hr": d9ex_px.get("pres_hr"),
            "g7d3d_ff_px_match": 5,
            "g7d3d_shader_px_match": 2,
            "g7d3d_shader_branches": 2,
            "g7d3d_shader_translated": 2,
            "g7d3d_linear_px_match": 7,
            "g7d3d_linear_aniso_match": 3,
            "g7d3d_depth_px_match": 9,
        },
        "desktop_screenshot": shot_info,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--base-image", type=Path,
                    default=(Path(os.environ["GLASS7_WIN81_IMAGE"])
                             if os.environ.get("GLASS7_WIN81_IMAGE") else None),
                    help="Path to read-only Win8.1 raw disk image (or GLASS7_WIN81_IMAGE env var)")
    ap.add_argument("--kits", type=Path,
                    default=(Path(os.environ["KITS"]) if os.environ.get("KITS") else None),
                    help="Path to Windows WDK/SDK kits root (or KITS env var)")
    ap.add_argument("--clang", type=Path, default=None,
                    help="Path to clang compiler (default: CLANG env or PATH)")
    ap.add_argument("--linker", type=Path, default=None,
                    help="Path to lld-link (default: LINKER env or PATH)")
    ap.add_argument("--qemu", type=Path, default=None,
                    help="Path to qemu-system-x86_64 (default: QEMU env or PATH)")
    ap.add_argument("--work-dir", type=Path, default=None,
                    help="Scratch directory (default: private temporary directory)")
    ap.add_argument("--receipt", type=Path, default=None,
                    help="Output JSON receipt path (default: <work-dir>/win81_wddm_e2e.json)")
    args = ap.parse_args()

    if args.base_image is None:
        ap.error("--base-image (or GLASS7_WIN81_IMAGE) is required")
    if args.kits is None:
        ap.error("--kits (or KITS) is required")

    clang = _resolve_tool(args.clang, "CLANG", "clang")
    linker = _resolve_tool(args.linker, "LINKER", "lld-link")
    qemu = _resolve_tool(args.qemu, "QEMU", "qemu-system-x86_64")
    work_dir = args.work_dir if args.work_dir is not None else Path(
        tempfile.mkdtemp(prefix="glass7-win81-wddm-")
    )
    receipt_path = args.receipt if args.receipt is not None else (work_dir / "win81_wddm_e2e.json")

    require(args.base_image.is_file(), f"Missing read-only Win8.1 base image: {args.base_image}")
    base_stat_before = (args.base_image.stat().st_size, args.base_image.stat().st_mtime_ns)

    work_dir.mkdir(parents=True, exist_ok=True)
    print("[1/4] Staging working tree, compiling (PS20=1, PS20=0, D3DCHECK.EXE), and signing ISO...")
    build_info = prepare_and_build(work_dir, args.kits, clang, linker)

    print("[2/4] Creating disposable qcow2 overlay (read-only base image untouched)...")
    overlay = work_dir / "win81.qcow2"
    cluster_path = work_dir / "verify-bootstrap.bin"
    offset = make_bootstrap_cluster(args.base_image, cluster_path)
    create_overlay(args.base_image, overlay, cluster_path, offset)

    print("[3/4] Running Boot 1 (driver install) + Boot 2 (cold-boot Win8.1 WDDM & DWM E2E)...")
    b1_log = work_dir / "verify-b1-com1.log"
    b2_log = work_dir / "verify-b2-com1.log"
    qmp_sock = work_dir / "verify-qmp.sock"
    shot_ppm = work_dir / "win81_desktop.ppm"

    b1_sec, b1_text, _ = run_qemu_boot(
        qemu, overlay, b1_log, iso=build_info["iso"], snapshot=False, timeout_s=180,
    )
    b2_sec, b2_text, shot_info = run_qemu_boot(
        qemu, overlay, b2_log, snapshot=True, timeout_s=180,
        qmp_sock=qmp_sock, shot_ppm=shot_ppm,
    )

    print("[4/4] Validating Windows 8.1 E2E invariants and writing receipt...")
    e2e = validate_logs(b1_text, b2_text, shot_info)

    base_stat_after = (args.base_image.stat().st_size, args.base_image.stat().st_mtime_ns)
    require(base_stat_before == base_stat_after, "Base image stat changed during verification!")

    receipt = {
        "schema": "glass7-win81-wddm-e2e-v2",
        "timestamp_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "status": "PASS",
        "builds": {
            "ps20_1": build_info["ps20"],
            "ps20_0": build_info["ps0"],
            "iso_sha256": build_info["iso_sha256"],
        },
        "base_image": {
            "path": str(args.base_image),
            "size_bytes": base_stat_before[0],
            "mtime_ns": base_stat_before[1],
            "untouched": True,
        },
        "qemu_run": {
            "qemu_binary": str(qemu),
            "overlay_qcow2": str(overlay),
            "boot1_seconds": b1_sec,
            "boot2_seconds": b2_sec,
            "boot1_com1_log": str(b1_log),
            "boot2_com1_log": str(b2_log),
        },
        "e2e_verification": e2e,
    }

    receipt_path.parent.mkdir(parents=True, exist_ok=True)
    receipt_path.write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
    print(f"PASS! Receipt written to {receipt_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
