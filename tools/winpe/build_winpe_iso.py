#!/usr/bin/env python3
"""Build a small bootable BIOS x64 WinPE ISO from verified Windows media."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys


TARGETS = {
    "vista": {
        "release": "Windows Vista SP2",
        "arch": "x64",
        "iso_name": "en_windows_vista_sp2_x64_dvd_342267.iso",
        "expected_sha256": "edf9f947c5791469fd7d2d40a5dcce663efa754f91847aa1d28ed7f585675b78",
        "expected_version": "6.0.6002",
        "expected_sp": "2.0",
        "volume_id": "G7PE_VISTA_X64",
    },
    "win7": {
        "release": "Windows 7 SP1",
        "arch": "x64",
        "iso_name": "en_windows_7_professional_with_sp1_x64_dvd_u_676939.iso",
        "expected_sha256": "3dae1a531b90fa72e59b4a86b20216188d398c8c070da4a5c5a44fe08b1b6e55",
        "expected_version": "6.1.7601",
        "expected_sp": "1.0",
        "volume_id": "G7PE_WIN7_X64",
    },
    "win81": {
        "release": "Windows 8.1 Update 3",
        "arch": "x64",
        "iso_name": "en_windows_8.1_with_update_x64_dvd_6051480.iso",
        "expected_sha256": "d8333cf427eb3318ff6ab755eb1dd9d433f0e2ae43745312c1cd23e83ca1ce51",
        "expected_version": "6.3.9600",
        "expected_sp": "0.0",
        "volume_id": "G7PE_WIN81_X64",
    },
}

REQUIRED_ISO_FILES = (
    "bootmgr",
    "boot/etfsboot.com",
    "boot/bcd",
    "boot/boot.sdi",
    "boot/fonts/wgl4_boot.ttf",
    "sources/boot.wim",
)

OPTIONAL_ISO_FILES = (
    "boot/fonts/segmono_boot.ttf",
    "boot/fonts/segoe_slboot.ttf",
    "boot/fonts/segoen_slboot.ttf",
    "boot/resources/bootres.dll",
)

WINPESHL_INI = "[LaunchApps]\r\n%SYSTEMROOT%\\System32\\g7peprobe.exe\r\n"


def require(cond: bool, msg: str) -> None:
    if not cond:
        raise SystemExit(f"ERROR: {msg}")


def run_cmd(cmd: list[str], *, input_text: str | None = None) -> subprocess.CompletedProcess:
    proc = subprocess.run(
        cmd,
        input=input_text,
        text=True,
        capture_output=True,
        check=False,
    )
    if proc.returncode != 0:
        raise SystemExit(
            f"ERROR: command failed ({proc.returncode}): {' '.join(cmd)}\n"
            f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
        )
    return proc


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def first_line(cmd: list[str]) -> str:
    proc = subprocess.run(cmd, text=True, capture_output=True, check=False)
    text = (proc.stdout or proc.stderr or "").strip()
    return text.splitlines()[0] if text else "unknown"


def git_head(repo_dir: Path) -> str:
    proc = subprocess.run(
        ["git", "-C", str(repo_dir), "rev-parse", "HEAD"],
        text=True,
        capture_output=True,
        check=False,
    )
    return proc.stdout.strip() if proc.returncode == 0 else "unknown"


def list_iso_entries(iso_path: Path) -> dict[str, str]:
    """Return lowercase-path -> actual-path mapping from 7z listing."""
    proc = run_cmd(["7z", "l", "-slt", str(iso_path)])
    entries: dict[str, str] = {}
    for line in proc.stdout.splitlines():
        if line.startswith("Path = "):
            rel = line[len("Path = "):].strip().replace("\\", "/")
            if rel and rel != str(iso_path):
                entries[rel.lower()] = rel
    return entries


def parse_wim_info(wim_path: Path) -> dict:
    proc = run_cmd(["wimlib-imagex", "info", str(wim_path)])
    text = proc.stdout
    boot_m = re.search(r"^Boot Index:\s*(\d+)\s*$", text, re.MULTILINE)
    count_m = re.search(r"^Image Count:\s*(\d+)\s*$", text, re.MULTILINE)
    require(boot_m is not None, f"Could not determine Boot Index in {wim_path}")
    require(count_m is not None, f"Could not determine Image Count in {wim_path}")
    boot_index = int(boot_m.group(1))
    image_count = int(count_m.group(1))
    require(1 <= boot_index <= image_count, f"Invalid Boot Index {boot_index} / {image_count}")

    # Parse version/arch of bootable index
    blocks = re.split(r"(?m)^Index:\s+", text)
    boot_meta: dict[str, str] = {}
    for blk in blocks[1:]:
        lines = blk.splitlines()
        if lines and lines[0].strip() == str(boot_index):
            for ln in lines[1:]:
                if ":" in ln:
                    k, v = ln.split(":", 1)
                    boot_meta[k.strip()] = v.strip()
            break
    return {
        "image_count": image_count,
        "boot_index": boot_index,
        "boot_name": boot_meta.get("Name", ""),
        "architecture": boot_meta.get("Architecture", ""),
        "major": boot_meta.get("Major Version", ""),
        "minor": boot_meta.get("Minor Version", ""),
        "build": boot_meta.get("Build", ""),
        "sp_build": boot_meta.get("Service Pack Build", ""),
        "sp_level": boot_meta.get("Service Pack Level", ""),
    }


def compile_probe(probe_src: Path, out_exe: Path, cc64: str) -> str:
    cmd = [
        cc64,
        "-Os",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-ffreestanding",
        "-nostdlib",
        "-fno-builtin",
        "-fno-tree-loop-distribute-patterns",
        "-Wl,--subsystem,console:6.0,--no-insert-timestamp",
        "-Wl,--entry,entry",
        "-o",
        str(out_exe),
        str(probe_src),
        "-lkernel32",
    ]
    run_cmd(cmd)
    require(out_exe.is_file() and out_exe.stat().st_size > 0, "Failed to build g7peprobe.exe")
    raw_exe = out_exe.read_bytes()
    require(b"\x50\x37\x47\x4f" in raw_exe and b"\x0f\xa2" in raw_exe,
            "Compiled g7peprobe.exe missing expected CPUID leaf 0x4f473750 marker")
    return sha256_file(out_exe)


def build_iso(args: argparse.Namespace) -> None:
    preset = TARGETS[args.target]
    script_dir = Path(__file__).resolve().parent
    repo_dir = script_dir.parent.parent
    probe_src = script_dir / "g7peprobe.c"
    require(probe_src.is_file(), f"Missing guest probe source: {probe_src}")

    if args.source_iso:
        source_iso = Path(args.source_iso).resolve()
    else:
        require(bool(args.media_dir), "Specify --media-dir or --source-iso")
        source_iso = (Path(args.media_dir) / preset["iso_name"]).resolve()
    require(source_iso.is_file(), f"Source ISO not found: {source_iso}")

    out_dir = Path(args.out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    out_iso = out_dir / "boot.iso"
    stage_dir = out_dir / "_stage"
    if stage_dir.exists():
        shutil.rmtree(stage_dir)

    try:
        # 1. Verify source ISO integrity unless explicitly skipped.
        source_sha256 = None
        if not args.skip_source_hash:
            source_sha256 = sha256_file(source_iso)
            expected = args.expected_sha256 or preset["expected_sha256"]
            require(
                source_sha256 == expected,
                f"Source ISO SHA-256 mismatch: got {source_sha256}, expected {expected}",
            )
        else:
            source_sha256 = args.expected_sha256 or preset["expected_sha256"]

        # 2. Cross-compile freestanding guest probe into private staging area.
        iso_root = stage_dir / "iso"
        payload_dir = stage_dir / "payload"
        iso_root.mkdir(parents=True)
        payload_dir.mkdir(parents=True)

        probe_exe = payload_dir / "g7peprobe.exe"
        probe_sha256 = compile_probe(probe_src, probe_exe, args.cc64)
        winpeshl_ini = payload_dir / "winpeshl.ini"
        launch = WINPESHL_INI
        if args.initialize_network:
            launch = launch.replace("[LaunchApps]\r\n",
                                    "[LaunchApps]\r\n%SYSTEMROOT%\\System32\\wpeinit.exe\r\n")
        winpeshl_ini.write_bytes(launch.encode("ascii"))

        # 3. Inspect source ISO and extract ONLY whitelisted BIOS boot files.
        iso_entries = list_iso_entries(source_iso)
        to_extract: list[str] = []
        for req in REQUIRED_ISO_FILES:
            require(req in iso_entries, f"Required file missing from source ISO: {req}")
            to_extract.append(iso_entries[req])
        for opt in OPTIONAL_ISO_FILES:
            if opt in iso_entries:
                to_extract.append(iso_entries[opt])

        # Safety check: never extract bootfix.bin or EFI files.
        for item in to_extract:
            low = item.lower()
            require("bootfix.bin" not in low, f"Refusing to stage bootfix.bin: {item}")
            require(not low.startswith("efi/"), f"Refusing to stage EFI file: {item}")

        run_cmd(["7z", "x", "-y", f"-o{iso_root}", str(source_iso), *to_extract])

        # Normalize extracted paths to predictable lowercase layout for mkisofs.
        # (ISO 9660 will write standard uppercase names; Joliet preserves clean names.)
        def find_ci(root: Path, rel: str) -> Path | None:
            cur = root
            for part in rel.split("/"):
                if not cur.is_dir():
                    return None
                matches = [p for p in cur.iterdir() if p.name.lower() == part.lower()]
                if not matches:
                    return None
                cur = matches[0]
            return cur

        etfsboot = find_ci(iso_root, "boot/etfsboot.com")
        bootmgr = find_ci(iso_root, "bootmgr")
        boot_wim = find_ci(iso_root, "sources/boot.wim")
        bootfix = find_ci(iso_root, "boot/bootfix.bin")
        require(etfsboot is not None and etfsboot.is_file(), "Staged boot/etfsboot.com missing")
        require(bootmgr is not None and bootmgr.is_file(), "Staged bootmgr missing")
        require(boot_wim is not None and boot_wim.is_file(), "Staged sources/boot.wim missing")
        require(bootfix is None, "boot/bootfix.bin must be omitted")

        # Ensure writable boot.wim (source files extracted from ISO may be read-only).
        os.chmod(boot_wim, 0o644)

        # 4. Inspect boot.wim and update its bootable index via wimlib-imagex update.
        wim_before = parse_wim_info(boot_wim)
        boot_index = wim_before["boot_index"]
        require(
            wim_before["architecture"].lower() in ("x86_64", "amd64"),
            f"Expected x64 boot.wim, got {wim_before['architecture']}",
        )
        observed_ver = f"{wim_before['major']}.{wim_before['minor']}.{wim_before['build']}"
        require(
            observed_ver == preset["expected_version"],
            f"Unexpected boot.wim version {observed_ver}, expected {preset['expected_version']}",
        )

        update_script = (
            f"add '{probe_exe}' /Windows/System32/g7peprobe.exe\n"
            f"add '{winpeshl_ini}' /Windows/System32/winpeshl.ini\n"
        )
        run_cmd(["wimlib-imagex", "update", str(boot_wim), str(boot_index)], input_text=update_script)

        # Verify boot index and injected files after update.
        wim_after = parse_wim_info(boot_wim)
        require(
            wim_after["boot_index"] == boot_index,
            f"Boot index changed from {boot_index} to {wim_after['boot_index']}",
        )
        dir_proc = run_cmd(["wimlib-imagex", "dir", str(boot_wim), str(boot_index)])
        wim_paths = {ln.strip().lower() for ln in dir_proc.stdout.splitlines()}
        require("/windows/system32/g7peprobe.exe" in wim_paths, "g7peprobe.exe missing after WIM update")
        require("/windows/system32/winpeshl.ini" in wim_paths, "winpeshl.ini missing after WIM update")

        # 5. Compute El Torito load size from etfsboot.com (4 for Vista, 8 for Win7/8.1).
        etfs_bytes = etfsboot.stat().st_size
        require(etfs_bytes > 0 and etfs_bytes % 512 == 0, f"etfsboot.com size not 512B aligned: {etfs_bytes}")
        load_size = etfs_bytes // 512
        require(load_size in (4, 8), f"Unexpected etfsboot.com sector count: {load_size}")

        rel_etfs = etfsboot.relative_to(iso_root).as_posix()

        # 6. Author BIOS-bootable El Torito ISO with xorriso -as mkisofs.
        tmp_iso = stage_dir / "boot.iso"
        xorriso_cmd = [
            "xorriso",
            "-as",
            "mkisofs",
            "-iso-level",
            "3",
            "-d",
            "-N",
            "-J",
            "-joliet-long",
            "-V",
            preset["volume_id"],
            "-no-emul-boot",
            "-boot-load-size",
            str(load_size),
            "-b",
            rel_etfs,
            "-c",
            "boot/boot.cat",
            "--boot-catalog-hide",
            "-o",
            str(tmp_iso),
            str(iso_root),
        ]
        run_cmd(xorriso_cmd)
        require(tmp_iso.is_file() and tmp_iso.stat().st_size > 0, "xorriso did not produce boot.iso")

        # 7. Verify El Torito metadata and absence of bootfix.bin in output ISO.
        et_proc = run_cmd(["xorriso", "-indev", str(tmp_iso), "-report_el_torito", "plain"])
        require(
            re.search(rf"El Torito boot img\s*:\s*1\s+BIOS\s+y\s+none\s+0x0000\s+0x00\s+{load_size}\b",
                      et_proc.stdout) is not None,
            f"Unexpected El Torito catalog in boot.iso:\n{et_proc.stdout}",
        )
        out_entries = list_iso_entries(tmp_iso)
        require("boot/bootfix.bin" not in out_entries and "bootfix.bin" not in out_entries,
                "bootfix.bin unexpectedly present in boot.iso")
        for req in ("bootmgr", "boot/etfsboot.com", "boot/bcd", "boot/boot.sdi", "sources/boot.wim"):
            require(req in out_entries, f"Missing {req} in built boot.iso")

        shutil.move(str(tmp_iso), str(out_iso))
        out_sha256 = sha256_file(out_iso)

        receipt = {
            "target": args.target,
            "initialize_network": args.initialize_network,
            "release": preset["release"],
            "architecture": preset["arch"],
            "build_mode": "host-cross-build-and-iso-authoring",
            "glass7_commit": git_head(repo_dir),
            "source_iso_name": source_iso.name,
            "source_iso_sha256": source_sha256,
            "source_hash_verified": not args.skip_source_hash,
            "volume_id": preset["volume_id"],
            "boot_iso_bytes": out_iso.stat().st_size,
            "boot_iso_sha256": out_sha256,
            "etfsboot_bytes": etfs_bytes,
            "etfsboot_load_sectors": load_size,
            "bootfix_omitted": True,
            "staged_files": sorted(p.lower() for p in to_extract),
            "boot_wim": {
                "image_count": wim_after["image_count"],
                "boot_index": boot_index,
                "name": wim_after["boot_name"],
                "version": observed_ver,
                "sp_level": wim_after["sp_level"],
                "sp_build": wim_after["sp_build"],
                "injected": [
                    "/Windows/System32/g7peprobe.exe",
                    "/Windows/System32/winpeshl.ini",
                ],
            },
            "probe_x64_sha256": probe_sha256,
            "tools": {
                "cc64": first_line([args.cc64, "--version"]),
                "wimlib": first_line(["wimlib-imagex", "--version"]),
                "xorriso": first_line(["xorriso", "-version"]),
            },
        }
        build_json = out_dir / "build.json"
        build_json.write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n", encoding="ascii")
        print(
            f"[OK] {args.target}: built {out_iso.name} ({receipt['boot_iso_bytes']} bytes, "
            f"sha256={out_sha256[:16]}..., boot_index={boot_index}, load_size={load_size})"
        )
    finally:
        if stage_dir.exists() and not args.keep_stage:
            shutil.rmtree(stage_dir)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", required=True, choices=sorted(TARGETS))
    parser.add_argument("--media-dir", help="Directory containing verified reference Windows ISOs")
    parser.add_argument("--source-iso", help="Explicit path to verified source ISO")
    parser.add_argument("--expected-sha256", help="Override expected source ISO SHA-256")
    parser.add_argument("--skip-source-hash", action="store_true",
                        help="Skip recomputing source ISO SHA-256 (not recommended for final builds)")
    parser.add_argument("--out-dir", required=True, help="Output directory for boot.iso and build.json")
    parser.add_argument("--cc64", default="x86_64-w64-mingw32-gcc", help="x64 MinGW-w64 C compiler")
    parser.add_argument("--initialize-network", action="store_true",
                        help="run wpeinit before the user-mode marker for an approved DHCP test")
    parser.add_argument("--keep-stage", action="store_true", help="Keep temporary _stage directory")
    args = parser.parse_args()
    build_iso(args)


if __name__ == "__main__":
    main()
