#!/usr/bin/env python3
"""Build an independent NT 6 x64 WinPE bridge test ISO from fresh local copies.

Uses ONLY standard supported guest test signing via genuine Windows bcdedit.exe
running inside a disposable offline QEMU TCG WinPE guest on a copied BIOS boot
media BCD. Never modifies parent images in-place, never weakens signing policy,
and never modifies host state.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import time


OSLOADER_GUID = "{7619dcc9-fafe-11d9-b411-000476eba25f}"
BOOTMGR_GUID = "{9dea862c-5cdd-4e70-acc1-f32b344d4795}"
BCD_ELEM_TESTSIGNING = "16000049"
BCD_ELEM_NOINTEGRITY = "16000048"
BCD_ELEM_DEFAULT = "23000003"

REQUIRED_ISO_FILES = (
    "bootmgr",
    "boot/etfsboot.com",
    "boot/bcd",
    "boot/boot.sdi",
    "boot/fonts/wgl4_boot.ttf",
    "sources/boot.wim",
)

REQUIRED_G7LAB_FILES = (
    "G7.SYS",
    "G7CTL.EXE",
    "G7REPORT.EXE",
    "G7SMC.EXE",
    "disposable.nt6",
    "cert/glass7-testsign.cer",
    "cert/thumbprints.txt",
)

FORBIDDEN_KEY_EXTS = {".key", ".pem", ".pfx", ".p12", ".pvk"}

STAGE1_WINPESHL_INI = "[LaunchApps]\r\n%SYSTEMROOT%\\System32\\g7bcdprep.exe\r\n"

FINAL_WINPESHL_INI = "[LaunchApps]\r\n%SYSTEMROOT%\\System32\\g7pebridge.exe\r\n"


def require(cond: bool, msg: str) -> None:
    if not cond:
        raise SystemExit(f"ERROR: {msg}")


def run_cmd(cmd: list[str], *, input_text: str | None = None,
            timeout: int | None = None) -> subprocess.CompletedProcess:
    proc = subprocess.run(
        cmd,
        input=input_text,
        text=True,
        capture_output=True,
        check=False,
        timeout=timeout,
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


def is_inside_git_repo(path: Path) -> bool:
    cur = path.resolve()
    for p in (cur, *cur.parents):
        if (p / ".git").exists():
            return True
    return False


def list_iso_entries(iso_path: Path) -> dict[str, str]:
    proc = run_cmd(["7z", "l", "-slt", str(iso_path)])
    entries: dict[str, str] = {}
    for line in proc.stdout.splitlines():
        if line.startswith("Path = "):
            rel = line[len("Path = "):].strip().replace("\\", "/")
            if rel and rel != str(iso_path):
                entries[rel.lower()] = rel
    return entries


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


def parse_wim_info(wim_path: Path) -> dict:
    proc = run_cmd(["wimlib-imagex", "info", str(wim_path)])
    text = proc.stdout
    boot_m = re.search(r"^Boot Index:\s*(\d+)\s*$", text, re.MULTILINE)
    count_m = re.search(r"^Image Count:\s*(\d+)\s*$", text, re.MULTILINE)
    require(boot_m is not None, f"Could not determine Boot Index in {wim_path}")
    require(count_m is not None, f"Could not determine Image Count in {wim_path}")
    boot_index = int(boot_m.group(1))
    image_count = int(count_m.group(1))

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


def inspect_bcd_hive(bcd_path: Path) -> dict:
    """Read-only hivexsh inspection of a BCD hive."""
    objs_out = run_cmd(["hivexsh", str(bcd_path)], input_text="cd Objects\nls\n").stdout
    objects: dict[str, dict[str, str]] = {}
    for obj in objs_out.splitlines():
        obj = obj.strip()
        if not obj:
            continue
        elems_out = run_cmd(
            ["hivexsh", str(bcd_path)],
            input_text=f"cd Objects\\{obj}\\Elements\nls\n",
        ).stdout
        elems: dict[str, str] = {}
        for el in elems_out.splitlines():
            el = el.strip()
            if not el:
                continue
            val_out = run_cmd(
                ["hivexsh", str(bcd_path)],
                input_text=f"cd Objects\\{obj}\\Elements\\{el}\nlsval\n",
            ).stdout.strip()
            elems[el.lower()] = val_out
        objects[obj.lower()] = elems
    return objects


def audit_g7lab_no_private_keys(g7lab_dir: Path) -> dict[str, str]:
    """Verify required G7LAB files exist and no private key material is present."""
    hashes: dict[str, str] = {}
    for req in REQUIRED_G7LAB_FILES:
        p = g7lab_dir / req
        require(p.is_file(), f"Required G7LAB file missing: {p}")

    for p in sorted(g7lab_dir.rglob("*")):
        require(not p.is_symlink(), "Symlink in driver payload")
        if not p.is_file():
            continue
        rel = p.relative_to(g7lab_dir).as_posix()
        require(p.suffix.lower() not in FORBIDDEN_KEY_EXTS,
                f"Forbidden key/PEM extension in G7LAB: {rel}")
        raw = p.read_bytes()
        require(b"PRIVATE KEY" not in raw, f"Private key material found in G7LAB: {rel}")
        hashes[rel] = hashlib.sha256(raw).hexdigest()
    return hashes


def create_mbr_fat16_scratch_disk(img_path: Path, bcd_src: Path) -> None:
    """Create a 16 MiB MBR + genuine FAT16 raw disk image holding \\BCD_WORK\\BCD."""
    total_sectors = 32768  # 16 MiB
    part_start = 2048      # 1 MiB offset
    part_sectors = total_sectors - part_start
    part_offset_bytes = part_start * 512

    img_path.write_bytes(b"\x00" * (total_sectors * 512))

    # Write MBR with non-zero NT disk signature + partition entry #1 (0x06 FAT16B).
    mbr = bytearray(512)
    mbr[440:444] = struct.pack("<I", 0x47374243)
    entry = struct.pack(
        "<BBBBBBBBII",
        0x00,              # non-bootable
        0x20, 0x21, 0x00,  # CHS start
        0x06,              # FAT16B
        0xFE, 0xFF, 0xFF,  # CHS end
        part_start,
        part_sectors,
    )
    mbr[446:462] = entry
    mbr[510:512] = b"\x55\xAA"
    with img_path.open("r+b") as f:
        f.seek(0)
        f.write(mbr)

    part_spec = f"{img_path}@@{part_offset_bytes}"
    # -c 4 gives 7680 clusters -> genuine FAT16 (not FAT12); -H 2048 sets hidden sectors.
    run_cmd([
        "mformat", "-i", part_spec,
        "-v", "G7BCDWORK",
        "-H", str(part_start),
        "-c", "4",
        "-T", str(part_sectors),
        "::",
    ])
    info_out = run_cmd(["minfo", "-i", part_spec, "::"]).stdout
    require('disk type="FAT16' in info_out, f"Scratch volume is not FAT16:\n{info_out}")
    run_cmd(["mmd", "-i", part_spec, "::/BCD_WORK"])
    run_cmd(["mcopy", "-i", part_spec, str(bcd_src), "::/BCD_WORK/BCD"])
    tag_file = img_path.parent / "_g7bcd.tag"
    tag_file.write_text("G7BCD_SCRATCH_ONLY\r\n", encoding="ascii")
    try:
        run_cmd(["mcopy", "-i", part_spec, str(tag_file), "::/BCD_WORK/G7BCD.TAG"])
    finally:
        if tag_file.exists():
            tag_file.unlink()


def author_bios_iso(iso_root: Path, out_iso: Path, volume_id: str) -> int:
    etfsboot = find_ci(iso_root, "boot/etfsboot.com")
    bootmgr = find_ci(iso_root, "bootmgr")
    boot_wim = find_ci(iso_root, "sources/boot.wim")
    bootfix = find_ci(iso_root, "boot/bootfix.bin")
    require(etfsboot is not None and etfsboot.is_file(), "Staged boot/etfsboot.com missing")
    require(bootmgr is not None and bootmgr.is_file(), "Staged bootmgr missing")
    require(boot_wim is not None and boot_wim.is_file(), "Staged sources/boot.wim missing")
    require(bootfix is None, "boot/bootfix.bin must be omitted")

    etfs_bytes = etfsboot.stat().st_size
    require(etfs_bytes in (2048, 4096), f"Expected a 2048 or 4096 byte etfsboot.com, got {etfs_bytes}")
    load_size = etfs_bytes // 512
    rel_etfs = etfsboot.relative_to(iso_root).as_posix()

    if out_iso.exists():
        out_iso.unlink()

    run_cmd([
        "xorriso",
        "-as", "mkisofs",
        "-iso-level", "3",
        "-d", "-N",
        "-J", "-joliet-long",
        "-V", volume_id,
        "-no-emul-boot",
        "-boot-load-size", str(load_size),
        "-b", rel_etfs,
        "-c", "boot/boot.cat",
        "--boot-catalog-hide",
        "-o", str(out_iso),
        str(iso_root),
    ])

    et_proc = run_cmd(["xorriso", "-indev", str(out_iso), "-report_el_torito", "plain"])
    require(
        re.search(rf"El Torito boot img\s*:\s*1\s+BIOS\s+y\s+none\s+0x0000\s+0x00\s+{load_size}\b",
                  et_proc.stdout) is not None,
        f"Unexpected El Torito catalog in {out_iso}:\n{et_proc.stdout}",
    )
    out_entries = list_iso_entries(out_iso)
    require("boot/bootfix.bin" not in out_entries and "bootfix.bin" not in out_entries,
            f"bootfix.bin unexpectedly present in {out_iso}")
    return load_size


def compile_freestanding_exe(src_c: Path, out_exe: Path, cc64: str,
                             *, require_cpuid_marker: bool) -> str:
    run_cmd([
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
        "-o", str(out_exe),
        str(src_c),
        "-lkernel32",
    ])
    require(out_exe.is_file() and out_exe.stat().st_size > 0, f"Failed to compile {out_exe.name}")
    if require_cpuid_marker:
        raw = out_exe.read_bytes()
        require(b"\x50\x37\x47\x4f" in raw and b"\x0f\xa2" in raw,
                f"Compiled {out_exe.name} missing CPUID leaf 0x4f473750 marker")

    imp_out = run_cmd(["x86_64-w64-mingw32-objdump", "-p", str(out_exe)]).stdout
    dlls = [m.group(1).lower() for m in re.finditer(r"DLL Name:\s*(\S+)", imp_out)]
    require(dlls == ["kernel32.dll"], f"Unexpected DLL imports in {out_exe.name}: {dlls}")
    return sha256_file(out_exe)


def run_stage1_qemu_bcdedit(stage_dir: Path,
                            copied_iso: Path,
                            bcd_in: Path,
                            bcd_out: Path,
                            bcdprep_src: Path,
                            cc64: str,
                            qemu_bin: str,
                            cpu: str,
                            memory: int,
                            smp: int,
                            timeout: int) -> dict:
    """Use genuine Windows bcdedit.exe in a disposable offline QEMU WinPE guest."""
    s1_dir = stage_dir / "stage1_bcd"
    s1_iso_root = s1_dir / "iso"
    s1_payload = s1_dir / "payload"
    s1_iso_root.mkdir(parents=True)
    s1_payload.mkdir(parents=True)

    # Extract only whitelisted files from our local copy of early/<target>/boot.iso.
    iso_entries = list_iso_entries(copied_iso)
    to_extract = [iso_entries[req] for req in REQUIRED_ISO_FILES]
    run_cmd(["7z", "x", "-y", f"-o{s1_iso_root}", str(copied_iso), *to_extract])

    boot_wim = find_ci(s1_iso_root, "sources/boot.wim")
    require(boot_wim is not None, "Stage1 boot.wim missing")
    os.chmod(boot_wim, 0o644)
    wim_info = parse_wim_info(boot_wim)
    boot_index = wim_info["boot_index"]
    require(boot_index == 2, f"Expected WinPE Boot Index 2, got {boot_index}")

    # Cross-compile Stage-1 bcdedit helper and inject via proven [LaunchApps] exe entry.
    winpeshl_ini = s1_payload / "winpeshl.ini"
    prep_exe = s1_payload / "g7bcdprep.exe"
    winpeshl_ini.write_bytes(STAGE1_WINPESHL_INI.encode("ascii"))
    compile_freestanding_exe(bcdprep_src, prep_exe, cc64, require_cpuid_marker=False)

    update_script = (
        f"add '{prep_exe}' /Windows/System32/g7bcdprep.exe\n"
        f"add '{winpeshl_ini}' /Windows/System32/winpeshl.ini\n"
    )
    run_cmd(["wimlib-imagex", "update", str(boot_wim), str(boot_index)],
            input_text=update_script)

    prep_iso = s1_dir / "stage1_prep.iso"
    author_bios_iso(s1_iso_root, prep_iso, "G7BCD_PREP_X64")

    scratch_img = s1_dir / "bcd_scratch.img"
    create_mbr_fat16_scratch_disk(scratch_img, bcd_in)

    # Boot disposable offline QEMU TCG guest (zero host disks, zero network).
    qemu_cmd = [
        qemu_bin,
        "-machine", "pc,accel=tcg",
        "-cpu", cpu,
        "-m", str(memory),
        "-smp", str(smp),
        "-nic", "none",
        "-drive", f"file={scratch_img},format=raw,if=ide,index=0",
        "-drive", f"file={prep_iso},media=cdrom,readonly=on,if=ide,index=2",
        "-boot", "order=d,menu=off",
        "-vga", "std",
        "-display", "none",
        "-serial", "none",
        "-no-reboot",
    ]
    t0 = time.monotonic()
    print(f"[STAGE1] Running disposable offline QEMU WinPE guest for Windows bcdedit...")
    proc = subprocess.run(
        qemu_cmd,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        timeout=timeout,
        check=False,
    )
    elapsed = round(time.monotonic() - t0, 2)
    require(
        proc.returncode == 0,
        f"Stage1 QEMU bcdedit guest failed (rc={proc.returncode}, elapsed={elapsed}s): {proc.stderr}",
    )

    part_spec = f"{scratch_img}@@1048576"
    done_txt = s1_dir / "DONE.TXT"
    log_txt = s1_dir / "BCDEDIT.LOG"
    run_cmd(["mcopy", "-i", part_spec, "::/BCD_WORK/DONE.TXT", str(done_txt)])
    run_cmd(["mcopy", "-i", part_spec, "::/BCD_WORK/BCDEDIT.LOG", str(log_txt)])
    run_cmd(["mcopy", "-i", part_spec, "::/BCD_WORK/BCD", str(bcd_out)])

    done_content = done_txt.read_text(encoding="ascii", errors="replace").strip()
    log_content = log_txt.read_text(encoding="ascii", errors="replace")
    require("DONE_RC=0" in done_content,
            f"Windows bcdedit did not succeed ({done_content}):\n{log_content}")
    require(re.search(r"testsigning\s+Yes", log_content, re.IGNORECASE) is not None,
            f"bcdedit output did not confirm 'testsigning Yes':\n{log_content}")
    require("nointegritychecks" not in log_content.lower(),
            f"Unexpected nointegritychecks in bcdedit output:\n{log_content}")

    # Offline hivexsh verification of the modified BCD hive.
    before_bcd = inspect_bcd_hive(bcd_in)
    after_bcd = inspect_bcd_hive(bcd_out)
    require(BOOTMGR_GUID in after_bcd, "bootmgr missing from modified BCD")
    require(OSLOADER_GUID in after_bcd, "osloader missing from modified BCD")
    require(
        OSLOADER_GUID in after_bcd[BOOTMGR_GUID].get(BCD_ELEM_DEFAULT, "").lower(),
        "bootmgr default does not point to expected WinPE osloader",
    )
    require(
        BCD_ELEM_TESTSIGNING not in before_bcd.get(OSLOADER_GUID, {}),
        "Input BCD already had testsigning set unexpectedly",
    )
    ts_val = after_bcd[OSLOADER_GUID].get(BCD_ELEM_TESTSIGNING, "")
    require(
        "hex(3):01" in ts_val,
        f"Modified BCD missing expected testsigning=01 (16000049), got: {ts_val!r}",
    )
    for obj_id, elems in after_bcd.items():
        require(
            BCD_ELEM_NOINTEGRITY not in elems,
            f"Forbidden nointegritychecks (16000048) present in BCD object {obj_id}",
        )

    print(f"[STAGE1] OK: Windows bcdedit enabled testsigning on {OSLOADER_GUID} in {elapsed}s")
    return {
        "method": "disposable-offline-qemu-winpe-bcdedit",
        "elapsed_seconds": elapsed,
        "osloader_guid": OSLOADER_GUID,
        "bcd_before_sha256": sha256_file(bcd_in),
        "bcd_after_sha256": sha256_file(bcd_out),
        "testsigning_element_16000049": ts_val,
        "nointegritychecks_absent": True,
        "bcdedit_log": log_content,
    }


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-iso", required=True, type=Path,
                        help="Read-only source early/<target>/boot.iso (will be copied locally)")
    parser.add_argument("--g7lab-dir", required=True, type=Path,
                        help="Read-only source bundle/G7LAB directory (will be copied locally)")
    parser.add_argument("--work-dir", required=True, type=Path,
                        help="Owned output root (e.g., .../pebridge)")
    parser.add_argument("--cc64", default="x86_64-w64-mingw32-gcc")
    parser.add_argument("--qemu", default="qemu-system-x86_64")
    parser.add_argument("--cpu", default="SandyBridge")
    parser.add_argument("--memory", type=int, default=2048)
    parser.add_argument("--smp", type=int, default=2)
    parser.add_argument("--stage1-timeout", type=int, default=300)
    parser.add_argument("--keep-stage", action="store_true")
    parser.add_argument("--build-negative-control", action="store_true",
                        help="Also emit _negctrl/boot-unsigned-bcd.iso with stock BCD for KMCS negative control")
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "winpe"))
    from build_winpe_iso import TARGETS
    parser.add_argument("--target", choices=TARGETS, default="win7")
    parser.add_argument("--initialize-network", action="store_true",
                        help="run Wpeinit before the driver launch for an approved DHCP test")
    parser.add_argument("--pcnet-bundle", type=Path,
                        help="test a signed G7NET package from tools/netpackage on a PCnet build")
    args = parser.parse_args()
    if args.pcnet_bundle and not args.initialize_network:
        parser.error("--pcnet-bundle requires --initialize-network")
    release = TARGETS[args.target]["release"]
    version = TARGETS[args.target]["expected_version"]

    script_dir = Path(__file__).resolve().parent
    repo_dir = script_dir.parent.parent
    launcher_src = script_dir / "g7pebridge.c"
    bcdprep_src = script_dir / "g7bcdprep.c"
    require(launcher_src.is_file(), f"Missing launcher source: {launcher_src}")
    require(bcdprep_src.is_file(), f"Missing Stage-1 bcdprep source: {bcdprep_src}")

    src_iso = args.source_iso.resolve()
    src_g7lab = args.g7lab_dir.resolve()
    work_dir = args.work_dir.resolve()
    require(src_iso.is_file(), f"Source ISO not found: {src_iso}")
    require(src_g7lab.is_dir(), f"Source G7LAB dir not found: {src_g7lab}")
    require(not is_inside_git_repo(work_dir),
            f"Refusing to write generated ISO/artifacts inside Git repo: {work_dir}")
    require(src_iso.parent != (work_dir / args.target),
            "Refusing to overwrite source ISO in-place")
    require(src_g7lab != (work_dir / "inputs" / "G7LAB"),
            "Pass the read-only source G7LAB, not work-dir/inputs/G7LAB")

    os.umask(0o077)
    require(not args.work_dir.is_symlink() and not work_dir.exists(),
            "Use a new private --work-dir for each build")
    work_dir.mkdir(parents=True, exist_ok=False)
    inputs_dir = work_dir / "inputs"
    out_dir = work_dir / args.target
    stage_dir = work_dir / "_stage"
    inputs_dir.mkdir(exist_ok=True)
    out_dir.mkdir(exist_ok=True)
    stage_dir.mkdir()

    # 1. Record source hashes and create fresh local COPIES under work_dir/inputs/.
    audit_g7lab_no_private_keys(src_g7lab)
    src_iso_sha_before = sha256_file(src_iso)
    copied_iso = inputs_dir / f"early-{args.target}-boot.iso"
    copied_g7lab = inputs_dir / "G7LAB"
    shutil.copy2(src_iso, copied_iso)
    shutil.copytree(src_g7lab, copied_g7lab, symlinks=False)

    require(sha256_file(copied_iso) == src_iso_sha_before, "Copied ISO hash mismatch")
    require(not (copied_g7lab / "G7NET").exists(), "Use --pcnet-bundle for a network package")
    if args.pcnet_bundle:
        package = args.pcnet_bundle.resolve()
        expected = {}
        for line in (package / "SHA256SUMS.txt").read_text().splitlines():
            sha, name = line.split(None, 1)
            expected[name] = sha
        dest = copied_g7lab / "G7NET"
        for name in ("cert/thumbprints.txt", "cert/glass7-testsign.cer",
                     "package/g7net.sys", "package/g7net.cat", "package/g7net.inf"):
            f = package / name
            require(f.resolve() == f and f.is_file() and sha256_file(f) == expected.get(name),
                    f"Invalid network package file {name}")
            (dest / name).parent.mkdir(exist_ok=True, parents=True)
            shutil.copyfile(f, dest / name)
        shutil.copyfile(repo_dir / "build/x64/g7netbind.exe", dest / "g7netbind.exe")
    g7lab_hashes = audit_g7lab_no_private_keys(copied_g7lab)

    try:
        # 2. Extract final staging ISO tree from our local copy of early-win7-boot.iso.
        iso_root = stage_dir / "final_iso"
        payload_dir = stage_dir / "payload"
        iso_root.mkdir()
        payload_dir.mkdir()

        iso_entries = list_iso_entries(copied_iso)
        to_extract: list[str] = []
        for req in REQUIRED_ISO_FILES:
            require(req in iso_entries, f"Required file missing in copied ISO: {req}")
            to_extract.append(iso_entries[req])
        for item in to_extract:
            low = item.lower()
            require("bootfix.bin" not in low, f"Refusing bootfix.bin: {item}")
            require(not low.startswith("efi/"), f"Refusing EFI path: {item}")

        run_cmd(["7z", "x", "-y", f"-o{iso_root}", str(copied_iso), *to_extract])

        staged_bcd = find_ci(iso_root, "boot/bcd")
        staged_wim = find_ci(iso_root, "sources/boot.wim")
        require(staged_bcd is not None and staged_bcd.is_file(), "Staged boot/bcd missing")
        require(staged_wim is not None and staged_wim.is_file(), "Staged sources/boot.wim missing")
        os.chmod(staged_bcd, 0o644)
        os.chmod(staged_wim, 0o644)

        stock_bcd_copy = stage_dir / "BCD.stock"
        shutil.copy2(staged_bcd, stock_bcd_copy)

        # 3. Stage 1: Enable testsigning on copied BCD via genuine Windows bcdedit in offline QEMU.
        modified_bcd = stage_dir / "BCD.testsigning"
        stage1_info = run_stage1_qemu_bcdedit(
            stage_dir=stage_dir,
            copied_iso=copied_iso,
            bcd_in=stock_bcd_copy,
            bcd_out=modified_bcd,
            bcdprep_src=bcdprep_src,
            cc64=args.cc64,
            qemu_bin=args.qemu,
            cpu=args.cpu,
            memory=args.memory,
            smp=args.smp,
            timeout=args.stage1_timeout,
        )

        # Save sanitized bcdedit log in work_dir/<target>/bcdedit.log for auditability.
        bcdedit_log_path = out_dir / "bcdedit.log"
        bcdedit_log_path.write_text(stage1_info["bcdedit_log"], encoding="ascii")

        # 4. Cross-compile freestanding g7pebridge.exe launcher.
        launcher_exe = payload_dir / "g7pebridge.exe"
        launcher_sha256 = compile_freestanding_exe(
            launcher_src, launcher_exe, args.cc64, require_cpuid_marker=True
        )
        winpeshl_ini = payload_dir / "winpeshl.ini"
        launch = FINAL_WINPESHL_INI
        if args.initialize_network:
            launch = launch.replace("[LaunchApps]\r\n",
                                    "[LaunchApps]\r\n%SYSTEMROOT%\\System32\\wpeinit.exe\r\n")
        winpeshl_ini.write_bytes(launch.encode("ascii"))

        # 5. Inspect and update copied boot.wim Boot Index 2.
        wim_before = parse_wim_info(staged_wim)
        boot_index = wim_before["boot_index"]
        require(boot_index == 2, f"Expected Boot Index 2, got {boot_index}")
        require(wim_before["architecture"].lower() in ("x86_64", "amd64"),
                f"Expected x64 WIM, got {wim_before['architecture']}")
        observed_ver = f"{wim_before['major']}.{wim_before['minor']}.{wim_before['build']}"
        require(observed_ver == version, f"Expected {release} {version}, got {observed_ver}")

        # Verify System32/drivers/G7.SYS is NOT pre-populated (FM-06 / FM-10).
        pre_dir = run_cmd(["wimlib-imagex", "dir", str(staged_wim), str(boot_index)]).stdout
        pre_paths = {ln.strip().lower() for ln in pre_dir.splitlines()}
        require("/windows/system32/drivers/g7.sys" not in pre_paths,
                "Unexpected pre-existing /Windows/System32/drivers/G7.SYS in boot.wim")

        update_lines = [
            f"add '{launcher_exe}' /Windows/System32/g7pebridge.exe",
            f"add '{winpeshl_ini}' /Windows/System32/winpeshl.ini",
            f"add '{copied_g7lab}' /G7LAB",
        ]
        run_cmd(
            ["wimlib-imagex", "update", str(staged_wim), str(boot_index)],
            input_text="\n".join(update_lines) + "\n",
        )

        wim_after = parse_wim_info(staged_wim)
        require(wim_after["boot_index"] == boot_index,
                f"Boot Index drifted from {boot_index} to {wim_after['boot_index']}")
        post_dir = run_cmd(["wimlib-imagex", "dir", str(staged_wim), str(boot_index)]).stdout
        post_paths = {ln.strip().lower() for ln in post_dir.splitlines()}
        for expected_wim_path in (
            "/windows/system32/g7pebridge.exe",
            "/windows/system32/winpeshl.ini",
            "/g7lab/g7.sys",
            "/g7lab/g7ctl.exe",
            "/g7lab/g7report.exe",
            "/g7lab/g7smc.exe",
            "/g7lab/disposable.nt6",
            "/g7lab/cert/glass7-testsign.cer",
            "/g7lab/cert/thumbprints.txt",
        ):
            require(expected_wim_path in post_paths,
                    f"Missing {expected_wim_path} in boot.wim after update")
        require("/windows/system32/drivers/g7.sys" not in post_paths,
                "G7.SYS must not be pre-placed in /Windows/System32/drivers/")

        # 6. Optional negative-control ISO with stock (non-testsigning) BCD + identical WIM.
        neg_iso_sha256 = None
        if args.build_negative_control:
            neg_dir = work_dir / "negctrl"
            neg_dir.mkdir(exist_ok=True)
            neg_iso = neg_dir / "boot-stock-bcd.iso"
            author_bios_iso(iso_root, neg_iso, "G7PE_NEG7_X64")
            neg_iso_sha256 = sha256_file(neg_iso)
            print(f"[NEGCTRL] Built {neg_iso} (sha256={neg_iso_sha256[:16]}...)")

        # 7. Install the bcdedit-modified BCD into staged ISO root and author final boot.iso.
        shutil.copy2(modified_bcd, staged_bcd)
        tmp_iso = stage_dir / "boot.iso"
        load_size = author_bios_iso(iso_root, tmp_iso, "G7PE_BRG7_X64")

        out_iso = out_dir / "boot.iso"
        shutil.move(str(tmp_iso), str(out_iso))
        out_sha256 = sha256_file(out_iso)

        # 8. Confirm original read-only parent source ISO was never modified.
        require(sha256_file(src_iso) == src_iso_sha_before,
                "CRITICAL: source ISO changed during build!")

        receipt = {
            "target": args.target + "-pebridge",
            "initialize_network": args.initialize_network,
            "pcnet": bool(args.pcnet_bundle),
            "release": release,
            "architecture": "x64",
            "build_mode": "host-cross-build-with-offline-qemu-bcdedit",
            "glass7_commit": git_head(repo_dir),
            "source_early_iso_sha256": src_iso_sha_before,
            "source_early_iso_unchanged": True,
            "g7lab_files_sha256": g7lab_hashes,
            "launcher_exe_sha256": launcher_sha256,
            "bcd_testsigning": {
                "method": stage1_info["method"],
                "elapsed_seconds": stage1_info["elapsed_seconds"],
                "osloader_guid": stage1_info["osloader_guid"],
                "bcd_before_sha256": stage1_info["bcd_before_sha256"],
                "bcd_after_sha256": stage1_info["bcd_after_sha256"],
                "testsigning_element_16000049": stage1_info["testsigning_element_16000049"],
                "nointegritychecks_absent": stage1_info["nointegritychecks_absent"],
                "bcdedit_log_sha256": sha256_file(bcdedit_log_path),
            },
            "volume_id": "G7PE_BRG7_X64",
            "boot_iso_bytes": out_iso.stat().st_size,
            "boot_iso_sha256": out_sha256,
            "etfsboot_bytes": load_size * 512,
            "etfsboot_load_sectors": load_size,
            "bootfix_omitted": True,
            "boot_wim": {
                "image_count": wim_after["image_count"],
                "boot_index": boot_index,
                "name": wim_after["boot_name"],
                "version": observed_ver,
                "sp_level": wim_after["sp_level"],
                "sp_build": wim_after["sp_build"],
                "injected": [
                    "/Windows/System32/g7pebridge.exe",
                    "/Windows/System32/winpeshl.ini",
                    "/G7LAB/*",
                ],
            },
            "negative_control_iso_sha256": neg_iso_sha256,
            "tools": {
                "cc64": first_line([args.cc64, "--version"]),
                "wimlib": first_line(["wimlib-imagex", "--version"]),
                "xorriso": first_line(["xorriso", "-version"]),
                "qemu": first_line([args.qemu, "--version"]),
            },
        }
        build_json = out_dir / "build.json"
        build_json.write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n",
                              encoding="ascii")
        print(
            f"[OK] {args.target}-pebridge: built {out_iso} ({receipt['boot_iso_bytes']} bytes, "
            f"sha256={out_sha256[:16]}..., boot_index={boot_index}, load_size={load_size})"
        )
    finally:
        if stage_dir.exists() and not args.keep_stage:
            shutil.rmtree(stage_dir)


if __name__ == "__main__":
    main()
