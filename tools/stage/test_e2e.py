#!/usr/bin/env python3
"""End-to-end integration test suite for Glass7 offline NTFS staging (tools/stage).

Uses synthetic throwaway MBR+NTFS disk images created purely in userspace via
mkntfs (no mounts, no sudo, no physical hardware, no live/installing images).
Cross-verifies staged images with three independent NTFS readers:
  1. g7ntfs (built against libntfs-3g)
  2. ntfsprogs (ntfsfix -n, ntfsinfo, ntfsls, ntfscat)
  3. 7z (independent C++ MBR + NTFS parser on the full raw disk image)

Produces a verifiable, repeatable, sanitized JSON E2E artifact.
"""

from __future__ import annotations

import argparse
import fcntl
import getpass
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
from typing import Dict, List, Optional, Sequence, Tuple

sys.dont_write_bytecode = True

SCRIPT_DIR = Path(__file__).resolve().parent
STAGE_PY = SCRIPT_DIR / "stage.py"
SECTOR = 512


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run_cmd(args: Sequence[str], check: bool = True) -> subprocess.CompletedProcess:
    return subprocess.run(
        [str(a) for a in args],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=check,
    )


def build_mbr_sector(entries: Sequence[Tuple[int, int, int, int]]) -> bytes:
    """Build a 512-byte MBR with up to 4 (boot, type, lba_start, lba_count) entries."""
    assert len(entries) <= 4
    mbr = bytearray(SECTOR)
    for idx, (boot, ptype, lba_start, lba_count) in enumerate(entries):
        off = 446 + idx * 16
        mbr[off] = boot & 0xFF
        mbr[off + 1 : off + 4] = b"\x00\x02\x00"  # dummy CHS start
        mbr[off + 4] = ptype & 0xFF
        mbr[off + 5 : off + 8] = b"\xfe\xff\xff"  # dummy CHS end
        struct.pack_into("<II", mbr, off + 8, lba_start, lba_count)
    mbr[510:512] = b"\x55\xaa"
    return bytes(mbr)


def create_throwaway_mbr_ntfs_disk(
    dst: Path,
    mkntfs_bin: Path,
    *,
    total_mib: int = 16,
    lba_start: int = 2048,
    cluster_size: int = 4096,
    extra_partitions: Sequence[Tuple[int, int, int, int]] = (),
    active_index: int = 0,
) -> Tuple[int, int]:
    """Create a synthetic throwaway MBR+NTFS disk image purely in userspace."""
    total_bytes = total_mib * 1024 * 1024
    total_sectors = total_bytes // SECTOR
    if extra_partitions:
        # Place active NTFS partition at lba_start..total_sectors; caller supplies non-overlapping entries.
        part_sectors = total_sectors - lba_start
        part_bytes = part_sectors * SECTOR
    else:
        part_sectors = total_sectors - lba_start
        part_bytes = part_sectors * SECTOR

    with tempfile.TemporaryDirectory(prefix=".mkntfs-", dir=dst.parent) as tmp:
        part_img = Path(tmp) / "part.ntfs"
        with part_img.open("wb") as f:
            f.truncate(part_bytes)
        res = run_cmd(
            [
                str(mkntfs_bin),
                "-F",
                "-Q",
                "-s",
                str(SECTOR),
                "-c",
                str(cluster_size),
                "-p",
                str(lba_start),
                "-H",
                "255",
                "-S",
                "63",
                "-L",
                "G7TEST",
                str(part_img),
            ]
        )
        assert res.returncode == 0, res.stderr.decode()

        entries = list(extra_partitions)
        entries.insert(active_index, (0x80, 0x07, lba_start, part_sectors))
        mbr = build_mbr_sector(entries)

        with dst.open("wb") as out:
            out.truncate(total_bytes)
            out.seek(0)
            out.write(mbr)
            # Fill pre-partition gap / extra partitions with deterministic non-zero sentinel bytes
            # so out-of-partition preservation tests catch any stray byte change.
            sentinel = bytes((i * 37 + 13) & 0xFF for i in range(4096))
            if lba_start > 1:
                out.seek(SECTOR)
                out.write(sentinel[: min(len(sentinel), (lba_start - 1) * SECTOR)])
            for _b, _t, es, ec in extra_partitions:
                out.seek(es * SECTOR)
                remaining = min(ec * SECTOR, 65536)
                while remaining > 0:
                    chunk = sentinel[: min(len(sentinel), remaining)]
                    out.write(chunk)
                    remaining -= len(chunk)
            out.seek(lba_start * SECTOR)
            with part_img.open("rb") as pf:
                shutil.copyfileobj(pf, out, 1 << 20)

    return lba_start * SECTOR, part_bytes


def write_g7_manifest(path: Path, dirs: Sequence[str], files: Sequence[Tuple[str, Path]]) -> None:
    chunks: List[bytes] = []
    for d in dirs:
        chunks.append(b"D\x00" + d.encode("utf-8") + b"\x00")
    for guest_rel, host_path in files:
        data = host_path.read_bytes()
        chunks.append(
            b"F\x00"
            + guest_rel.encode("utf-8")
            + b"\x00"
            + str(len(data)).encode("ascii")
            + b"\x00"
            + sha256_bytes(data).encode("ascii")
            + b"\x00"
            + str(host_path).encode("utf-8")
            + b"\x00"
        )
    path.write_bytes(b"".join(chunks))


def seed_ntfs_tree(
    disk: Path,
    part_offset: int,
    part_len: int,
    backend: Path,
    work_tmp: Path,
    dirs: Sequence[str],
    files_data: Dict[str, bytes],
) -> None:
    """Seed directories/files into a throwaway NTFS disk image using g7ntfs inject."""
    seed_dir = work_tmp / f"seed-{time.time_ns()}"
    seed_dir.mkdir(mode=0o700)
    manifest_files: List[Tuple[str, Path]] = []
    for idx, (guest_rel, content) in enumerate(files_data.items()):
        p = seed_dir / f"f{idx}.bin"
        p.write_bytes(content)
        manifest_files.append((guest_rel, p))
    mpath = seed_dir / "manifest.bin"
    write_g7_manifest(mpath, dirs, manifest_files)
    run_cmd(
        [
            str(backend),
            "inject",
            "--image",
            str(disk),
            "--offset",
            str(part_offset),
            "--length",
            str(part_len),
            "--manifest",
            str(mpath),
        ]
    )


def seed_root_file_via_ntfscp(
    disk: Path,
    part_offset: int,
    part_len: int,
    ntfscp_bin: Path,
    work_tmp: Path,
    guest_name: str,
    content: bytes,
) -> None:
    """Copy a root-level file (e.g. hiberfil.sys) into a throwaway NTFS image via ntfscp."""
    slice_path = work_tmp / f"slice-{time.time_ns()}.ntfs"
    src_file = work_tmp / f"src-{time.time_ns()}.bin"
    src_file.write_bytes(content)
    with disk.open("rb") as d, slice_path.open("wb") as s:
        d.seek(part_offset)
        rem = part_len
        while rem > 0:
            buf = d.read(min(1 << 20, rem))
            assert buf
            s.write(buf)
            rem -= len(buf)
    run_cmd([str(ntfscp_bin), str(slice_path), str(src_file), guest_name])
    with slice_path.open("rb") as s, disk.open("r+b") as d:
        d.seek(part_offset)
        shutil.copyfileobj(s, d, 1 << 20)


def read_vbr_mft_info(disk: Path, part_offset: int) -> Tuple[int, int, int]:
    """Return (cluster_size, mft_offset, mftmirr_offset) inside disk image."""
    with disk.open("rb") as f:
        f.seek(part_offset)
        vbr = f.read(512)
    bps = struct.unpack_from("<H", vbr, 11)[0]
    spc = vbr[13]
    csz = bps * spc
    mft_lcn = struct.unpack_from("<Q", vbr, 48)[0]
    mftmirr_lcn = struct.unpack_from("<Q", vbr, 56)[0]
    return csz, part_offset + mft_lcn * csz, part_offset + mftmirr_lcn * csz


def set_volume_dirty_flag(disk: Path, part_offset: int) -> None:
    """Set VOLUME_IS_DIRTY (0x0001) in MFT record 3 ($Volume) and mirror to $MFTMirr."""
    _csz, mft_off, mirr_off = read_vbr_mft_info(disk, part_offset)
    rec3_off = mft_off + 3 * 1024
    mirr3_off = mirr_off + 3 * 1024
    with disk.open("r+b") as f:
        f.seek(rec3_off)
        rec = bytearray(f.read(1024))
        assert rec[:4] == b"FILE"
        attr_off = struct.unpack_from("<H", rec, 20)[0]
        patched = False
        while attr_off + 16 <= 1024:
            atype = struct.unpack_from("<I", rec, attr_off)[0]
            if atype == 0xFFFFFFFF:
                break
            alen = struct.unpack_from("<I", rec, attr_off + 4)[0]
            assert alen >= 16
            if atype == 0x70:  # AT_VOLUME_INFORMATION (resident)
                val_off = struct.unpack_from("<H", rec, attr_off + 20)[0]
                flags_pos = attr_off + val_off + 10
                assert flags_pos + 2 <= 510
                flags = struct.unpack_from("<H", rec, flags_pos)[0]
                struct.pack_into("<H", rec, flags_pos, flags | 0x0001)
                patched = True
                break
            attr_off += alen
        assert patched, "AT_VOLUME_INFORMATION not found in $Volume"
        f.seek(rec3_off)
        f.write(rec)
        f.seek(mirr3_off)
        f.write(rec)


def corrupt_logfile_unclean(disk: Path, part_offset: int) -> None:
    """Write a non-clean restart marker into $LogFile's first cluster (MFT record 2)."""
    csz, mft_off, _mirr_off = read_vbr_mft_info(disk, part_offset)
    with disk.open("r+b") as f:
        f.seek(mft_off + 2 * 1024)
        rec = f.read(1024)
        assert rec[:4] == b"FILE"
        attr_off = struct.unpack_from("<H", rec, 20)[0]
        first_lcn = None
        while attr_off + 16 <= 1024:
            atype = struct.unpack_from("<I", rec, attr_off)[0]
            if atype == 0xFFFFFFFF:
                break
            alen = struct.unpack_from("<I", rec, attr_off + 4)[0]
            non_res = rec[attr_off + 8]
            if atype == 0x80 and non_res == 1:  # non-resident $DATA
                mp_off = struct.unpack_from("<H", rec, attr_off + 32)[0]
                hdr = rec[attr_off + mp_off]
                len_sz = hdr & 0x0F
                off_sz = (hdr >> 4) & 0x0F
                assert off_sz > 0
                raw_lcn = rec[attr_off + mp_off + 1 + len_sz : attr_off + mp_off + 1 + len_sz + off_sz]
                first_lcn = int.from_bytes(raw_lcn, "little", signed=True)
                break
            attr_off += alen
        assert first_lcn is not None and first_lcn > 0
        # Write a dirty RSTR header (not 0xFF empty, invalid/unclean restart page)
        dirty_page = bytearray(csz)
        dirty_page[0:4] = b"RSTR"
        f.seek(part_offset + first_lcn * csz)
        f.write(dirty_page)


def set_dir_stdinfo_flag(disk: Path, part_offset: int, name_ascii: str, flag_mask: int) -> None:
    """Set a FILE_ATTR_* bit in $STANDARD_INFORMATION of the MFT record matching name_ascii."""
    _csz, mft_off, _mirr_off = read_vbr_mft_info(disk, part_offset)
    needle = name_ascii.encode("utf-16-le")
    with disk.open("r+b") as f:
        for mft_idx in range(24, 128):
            pos = mft_off + mft_idx * 1024
            f.seek(pos)
            rec = bytearray(f.read(1024))
            if rec[:4] != b"FILE":
                continue
            if needle not in rec:
                continue
            attr_off = struct.unpack_from("<H", rec, 20)[0]
            while attr_off + 16 <= 1024:
                atype = struct.unpack_from("<I", rec, attr_off)[0]
                if atype == 0xFFFFFFFF:
                    break
                alen = struct.unpack_from("<I", rec, attr_off + 4)[0]
                if atype == 0x10:  # AT_STANDARD_INFORMATION
                    val_off = struct.unpack_from("<H", rec, attr_off + 20)[0]
                    fa_pos = attr_off + val_off + 32
                    assert fa_pos + 4 <= 510
                    cur = struct.unpack_from("<I", rec, fa_pos)[0]
                    struct.pack_into("<I", rec, fa_pos, cur | flag_mask)
                    f.seek(pos)
                    f.write(rec)
                    return
                attr_off += alen
    raise AssertionError(f"MFT record for {name_ascii} not found")


def assert_no_private_strings(text: str) -> None:
    user = getpass.getuser()
    host = socket.gethostname()
    forbidden = ["/Volumes/", "/Users/", "/private/"]
    if len(user) >= 3:
        forbidden.append(f"/{user}/")
    if len(host) >= 4:
        forbidden.append(host)
    for token in forbidden:
        assert token not in text, f"Private token leaked in output/receipt: {token!r}"


def verify_with_ntfsprogs(
    disk: Path,
    part_offset: int,
    part_len: int,
    ntfs_prefix: Path,
    expected_files: Dict[str, bytes],
    work_tmp: Path,
) -> Dict[str, object]:
    """Independently verify partition slice with ntfsfix -n, ntfsinfo, ntfsls, ntfscat."""
    slice_img = work_tmp / f"verify-slice-{time.time_ns()}.ntfs"
    with disk.open("rb") as d, slice_img.open("wb") as s:
        d.seek(part_offset)
        rem = part_len
        while rem > 0:
            buf = d.read(min(1 << 20, rem))
            assert buf
            s.write(buf)
            rem -= len(buf)

    ntfsfix = ntfs_prefix / "bin" / "ntfsfix"
    ntfsinfo = ntfs_prefix / "bin" / "ntfsinfo"
    ntfsls = ntfs_prefix / "bin" / "ntfsls"
    ntfscat = ntfs_prefix / "bin" / "ntfscat"

    fix_res = run_cmd([str(ntfsfix), "-n", str(slice_img)])
    fix_out = fix_res.stdout.decode("utf-8", errors="replace")
    assert "successfully" in fix_out.lower(), f"ntfsfix -n unexpected output: {fix_out}"

    info_res = run_cmd([str(ntfsinfo), "-m", str(slice_img)])
    info_out = info_res.stdout.decode("utf-8", errors="replace")
    assert "Volume Version: 3.1" in info_out, f"ntfsinfo missing Volume Version 3.1: {info_out}"
    assert "Volume Flags: 0x0000" in info_out, f"ntfsinfo shows non-zero Volume Flags: {info_out}"

    ls_res = run_cmd([str(ntfsls), "-p", "/Glass7", str(slice_img)])
    ls_lines = {line.strip().upper() for line in ls_res.stdout.decode("utf-8").splitlines() if line.strip()}
    assert "RUN.CMD" in ls_lines, f"ntfsls missing RUN.CMD: {ls_lines}"

    for rel_path, expected_bytes in expected_files.items():
        cat_res = run_cmd([str(ntfscat), str(slice_img), rel_path])
        assert cat_res.stdout == expected_bytes, f"ntfscat content mismatch for {rel_path}"

    slice_img.unlink()
    return {
        "ntfsfix_noaction_ok": True,
        "ntfsinfo_3_1_ok": True,
        "ntfscat_files_verified": len(expected_files),
    }


def verify_with_7z(
    disk: Path,
    expected_files: Dict[str, bytes],
    work_tmp: Path,
) -> Dict[str, object]:
    """Independently parse the FULL MBR raw disk image with 7z and verify every file."""
    sevenz = shutil.which("7z")
    assert sevenz, "7z not found on PATH for independent cross-verification"

    extract_dir = work_tmp / f"7z-extract-{time.time_ns()}"
    extract_dir.mkdir(mode=0o700)

    # First list outer MBR partitions; for single-partition raw images 7z opens NTFS directly
    # or exposes 0.ntfs / 1.ntfs. Handle both transparently.
    list_res = run_cmd([sevenz, "l", "-slt", str(disk)])
    list_txt = list_res.stdout.decode("utf-8", errors="replace")

    run_cmd([sevenz, "x", "-y", f"-o{extract_dir}", str(disk)])

    # Check if 7z extracted inner partition image(s) (e.g. 0.ntfs / 1.ntfs) vs direct NTFS tree.
    ntfs_parts = sorted(extract_dir.glob("*.ntfs"))
    tree_root = extract_dir
    if ntfs_parts:
        # Find the partition containing Glass7/RUN.CMD (case-insensitive)
        inner_dir = extract_dir / "_inner_ntfs"
        inner_dir.mkdir(mode=0o700)
        matched_part = False
        for p in ntfs_parts:
            sub = inner_dir / p.stem
            sub.mkdir(mode=0o700)
            run_cmd([sevenz, "x", "-y", f"-o{sub}", str(p)])
            if any(c.name.lower() == "glass7" for c in sub.iterdir()):
                tree_root = sub
                matched_part = True
                break
        assert matched_part, f"7z did not find Glass7 in any extracted NTFS partition: {ntfs_parts}"

    def find_ci(base: Path, rel: str) -> Path:
        cur = base
        for part in rel.split("/"):
            matches = [child for child in cur.iterdir() if child.name.lower() == part.lower()]
            assert len(matches) == 1, f"7z expected unique {part!r} under {cur}, got {matches}"
            cur = matches[0]
        return cur

    for rel_path, expected_bytes in expected_files.items():
        extracted = find_ci(tree_root, rel_path)
        actual = extracted.read_bytes()
        assert actual == expected_bytes, f"7z extracted content mismatch for {rel_path}"

    shutil.rmtree(extract_dir)
    return {
        "sevenz_mbr_ntfs_parse_ok": True,
        "sevenz_files_verified": len(expected_files),
        "sevenz_saw_outer_ntfs_entry": (".ntfs" in list_txt) or ("Glass7" in list_txt),
    }


def make_standard_payload(payload_dir: Path) -> Tuple[Path, Path, Dict[str, bytes]]:
    """Create a realistic RUN.CMD and nested driver folder including >30 files for B+ tree split."""
    payload_dir.mkdir(mode=0o700)
    run_cmd = payload_dir / "RUN.CMD"
    run_cmd_bytes = (
        b"@echo off\r\n"
        b"echo [Glass7] Offline staged runner\r\n"
        b"pnputil -i -a C:\\Glass7\\drivers\\sample.inf\r\n"
    )
    run_cmd.write_bytes(run_cmd_bytes)

    drv = payload_dir / "drv_pkg"
    (drv / "x64").mkdir(parents=True, mode=0o700)
    (drv / "x86").mkdir(parents=True, mode=0o700)
    (drv / "many").mkdir(parents=True, mode=0o700)

    expected: Dict[str, bytes] = {"Glass7/RUN.CMD": run_cmd_bytes}

    files_spec = {
        "sample.inf": b"[Version]\r\nSignature=\"$WINDOWS NT$\"\r\nClass=System\r\n",
        "x64/g7drv.sys": bytes((i * 19 + 7) & 0xFF for i in range(32768)),
        "x64/g7vid.dll": bytes((i * 53 + 29) & 0xFF for i in range(524288)),
        "x86/g7drv.sys": bytes((i * 11 + 3) & 0xFF for i in range(16384)),
        "x86/g7drv.cat": bytes((i * 7 + 1) & 0xFF for i in range(1024)),
        "x86/empty.tag": b"",
    }
    # 35 files in one directory to force NTFS INDEX_ROOT -> INDEX_ALLOCATION B+ tree split.
    for idx in range(35):
        files_spec[f"many/drv_item_{idx:02d}.bin"] = (
            f"G7-ITEM-{idx:02d}:".encode("ascii") + bytes((idx + j) & 0xFF for j in range(120))
        )

    for rel, content in files_spec.items():
        (drv / rel).write_bytes(content)
        expected[f"Glass7/drivers/{rel}"] = content

    return run_cmd, drv, expected


def assert_fail_closed(
    stage_args: Sequence[str],
    expected_substr: str,
    *,
    source_path: Optional[Path] = None,
    source_sha_before: Optional[str] = None,
    output_path: Optional[Path] = None,
    output_existed_before: bool = False,
) -> str:
    res = run_cmd([sys.executable, str(STAGE_PY), *stage_args], check=False)
    stderr = res.stderr.decode("utf-8", errors="replace").strip()
    assert res.returncode != 0, f"Expected fail-closed exit, got 0 (stdout={res.stdout!r})"
    assert expected_substr.lower() in stderr.lower(), (
        f"Expected stderr containing {expected_substr!r}, got: {stderr!r}"
    )
    if source_path is not None and source_sha_before is not None:
        assert sha256_file(source_path) == source_sha_before, "Source modified on failure!"
    if output_path is not None and not output_existed_before:
        assert not os.path.lexists(output_path), f"Output should not exist after failure: {output_path}"
        leftovers = [p for p in output_path.parent.iterdir() if p.name.startswith(".g7stage-")]
        assert not leftovers, f"Leftover temp dirs after failure: {leftovers}"
    return stderr


def run_suite(work_dir: Path, backend: Path, ntfs_prefix: Path, artifact_path: Path) -> dict:
    os.umask(0o077)
    mkntfs_bin = ntfs_prefix / "sbin" / "mkntfs"
    ntfscp_bin = ntfs_prefix / "sbin" / "ntfscp"
    assert mkntfs_bin.is_file(), f"Missing mkntfs at {mkntfs_bin}"
    assert ntfscp_bin.is_file(), f"Missing ntfscp at {ntfscp_bin}"
    assert backend.is_file(), f"Missing g7ntfs at {backend}"

    run_root = work_dir / f"run-{time.time_ns()}"
    run_root.mkdir(mode=0o700)
    results: List[dict] = []

    def record(case_id: str, category: str, detail: dict) -> None:
        results.append({"id": case_id, "category": category, "status": "pass", **detail})
        print(f"[PASS] {case_id}")

    try:
        run_cmd_file, drv_dir, std_expected = make_standard_payload(run_root / "payload")

        # ------------------------------------------------------------------
        # E2E-01: Fresh MBR active NTFS (LBA 2048 Vista/7 alignment)
        # ------------------------------------------------------------------
        e1 = run_root / "e2e_01"
        e1.mkdir(mode=0o700)
        src1 = e1 / "system.raw"
        out1 = e1 / "staged.raw"
        rcpt1 = e1 / "receipt.json"
        off1, len1 = create_throwaway_mbr_ntfs_disk(src1, mkntfs_bin, total_mib=16, lba_start=2048)
        src1_sha = sha256_file(src1)
        src1_st = os.lstat(src1)

        insp1 = run_cmd(
            [
                sys.executable,
                str(STAGE_PY),
                "--backend",
                str(backend),
                "--source",
                str(src1),
                "--inspect-only",
            ]
        )
        insp1_json = json.loads(insp1.stdout.decode())
        assert insp1_json["ntfs"]["clean"] is True
        assert insp1_json["ntfs"]["target_dir_exists"] is False

        res1 = run_cmd(
            [
                sys.executable,
                str(STAGE_PY),
                "--backend",
                str(backend),
                "--source",
                str(src1),
                "--output",
                str(out1),
                "--run-cmd",
                str(run_cmd_file),
                "--drivers-dir",
                str(drv_dir),
                "--receipt",
                str(rcpt1),
            ]
        )
        rcpt1_text = rcpt1.read_text(encoding="utf-8")
        assert_no_private_strings(rcpt1_text)
        assert_no_private_strings(res1.stdout.decode("utf-8"))
        rcpt1_json = json.loads(rcpt1_text)
        assert rcpt1_json["source_sha256"] == src1_sha
        assert rcpt1_json["output_sha256"] == sha256_file(out1)
        assert rcpt1_json["output_sha256"] != src1_sha
        assert rcpt1_json["output_mode"] == "0o400"
        assert (os.lstat(out1).st_mode & 0o777) == 0o400
        assert (os.lstat(rcpt1).st_mode & 0o777) == 0o400
        assert rcpt1_json["checks"]["dirs_reused"] == 0
        assert rcpt1_json["checks"]["preexisting_entries_preserved"] == 0
        assert rcpt1_json["checks"]["files_written"] == len(std_expected)
        assert sha256_file(src1) == src1_sha
        assert os.lstat(src1).st_mtime_ns == src1_st.st_mtime_ns
        assert not [p for p in e1.iterdir() if p.name.startswith(".g7stage-")]

        np1 = verify_with_ntfsprogs(out1, off1, len1, ntfs_prefix, std_expected, e1)
        z1 = verify_with_7z(out1, std_expected, e1)
        record(
            "E2E-01-fresh-mbr-ntfs-lba2048-btree-split",
            "positive",
            {
                "source_sha256": src1_sha,
                "output_sha256": rcpt1_json["output_sha256"],
                "files_written": rcpt1_json["checks"]["files_written"],
                "ntfsprogs": np1,
                "sevenz": z1,
            },
        )

        # ------------------------------------------------------------------
        # E2E-02: Pre-existing C:\Glass7 with AUTORUN.CMD + subdirs, no RUN.CMD
        # ------------------------------------------------------------------
        e2 = run_root / "e2e_02"
        e2.mkdir(mode=0o700)
        src2 = e2 / "system.raw"
        out2 = e2 / "staged.raw"
        rcpt2 = e2 / "receipt.json"
        off2, len2 = create_throwaway_mbr_ntfs_disk(src2, mkntfs_bin, total_mib=16, lba_start=2048)

        win_placeholder = b"Windows 7 placeholder\r\n"
        autorun_bytes = (
            b"@echo off\r\n"
            b"if exist C:\\Glass7\\RUN.CMD call C:\\Glass7\\RUN.CMD\r\n"
        )
        baseline_bytes = b"PCI BDF status problem\r\n00:00.0 0180200A 00000000\r\n"
        pre_sub_keep = b"existing baseline helper\r\n"

        seed_ntfs_tree(
            src2,
            off2,
            len2,
            backend,
            e2,
            ["Windows", "Windows/System32", "Glass7", "Glass7/preexisting_sub"],
            {
                "Windows/System32/placeholder.txt": win_placeholder,
                "Glass7/AUTORUN.CMD": autorun_bytes,
                "Glass7/BASELINE.TXT": baseline_bytes,
                "Glass7/preexisting_sub/keep.txt": pre_sub_keep,
            },
        )
        os.chmod(src2, 0o400)
        src2_sha = sha256_file(src2)

        insp2 = run_cmd(
            [
                sys.executable,
                str(STAGE_PY),
                "--backend",
                str(backend),
                "--source",
                str(src2),
                "--require-windows",
                "--require-readonly-source",
                "--inspect-only",
            ]
        )
        insp2_json = json.loads(insp2.stdout.decode())
        assert insp2_json["ntfs"]["has_windows"] is True
        assert insp2_json["ntfs"]["target_dir_exists"] is True

        run_cmd(
            [
                sys.executable,
                str(STAGE_PY),
                "--backend",
                str(backend),
                "--source",
                str(src2),
                "--output",
                str(out2),
                "--run-cmd",
                str(run_cmd_file),
                "--drivers-dir",
                str(drv_dir),
                "--require-windows",
                "--require-readonly-source",
                "--writable-output",
                "--receipt",
                str(rcpt2),
            ]
        )
        rcpt2_text = rcpt2.read_text(encoding="utf-8")
        assert_no_private_strings(rcpt2_text)
        # Pre-existing filenames in C:\Glass7 must not leak into sanitized receipt.
        assert "AUTORUN.CMD" not in rcpt2_text and "BASELINE.TXT" not in rcpt2_text
        rcpt2_json = json.loads(rcpt2_text)
        assert rcpt2_json["output_mode"] == "0o600"
        assert (os.lstat(out2).st_mode & 0o777) == 0o600
        assert rcpt2_json["ntfs"]["has_windows"] is True
        assert rcpt2_json["checks"]["dirs_reused"] == 1
        assert rcpt2_json["checks"]["preexisting_entries_preserved"] == 3
        assert sha256_file(src2) == src2_sha

        expected_e2 = dict(std_expected)
        expected_e2.update(
            {
                "Windows/System32/placeholder.txt": win_placeholder,
                "Glass7/AUTORUN.CMD": autorun_bytes,
                "Glass7/BASELINE.TXT": baseline_bytes,
                "Glass7/preexisting_sub/keep.txt": pre_sub_keep,
            }
        )
        np2 = verify_with_ntfsprogs(out2, off2, len2, ntfs_prefix, expected_e2, e2)
        z2 = verify_with_7z(out2, expected_e2, e2)
        record(
            "E2E-02-existing-glass7-with-autorun-preserved",
            "positive",
            {
                "source_sha256": src2_sha,
                "output_sha256": rcpt2_json["output_sha256"],
                "dirs_reused": rcpt2_json["checks"]["dirs_reused"],
                "preexisting_entries_preserved": rcpt2_json["checks"]["preexisting_entries_preserved"],
                "ntfsprogs": np2,
                "sevenz": z2,
            },
        )

        # ------------------------------------------------------------------
        # E2E-03: Case-variant existing C:\glass7 + existing C:\glass7\drivers
        # ------------------------------------------------------------------
        e3 = run_root / "e2e_03"
        e3.mkdir(mode=0o700)
        src3 = e3 / "system.raw"
        out3 = e3 / "staged.raw"
        off3, len3 = create_throwaway_mbr_ntfs_disk(src3, mkntfs_bin, total_mib=16, lba_start=2048)
        existing_drv_inf = b"[Existing]\r\nKeepMe=1\r\n"
        seed_ntfs_tree(
            src3,
            off3,
            len3,
            backend,
            e3,
            ["glass7", "glass7/drivers"],
            {
                "glass7/AUTORUN.CMD": autorun_bytes,
                "glass7/drivers/EXISTING.INF": existing_drv_inf,
            },
        )
        src3_sha = sha256_file(src3)
        res3 = run_cmd(
            [
                sys.executable,
                str(STAGE_PY),
                "--backend",
                str(backend),
                "--source",
                str(src3),
                "--output",
                str(out3),
                "--run-cmd",
                str(run_cmd_file),
                "--drivers-dir",
                str(drv_dir),
            ]
        )
        rcpt3 = json.loads(res3.stdout.decode())
        assert rcpt3["checks"]["dirs_reused"] == 2
        assert rcpt3["checks"]["preexisting_entries_preserved"] == 3
        assert sha256_file(src3) == src3_sha

        # Confirm root directory has ONLY one glass7 entry (no duplicate case-variant sibling).
        slice3 = e3 / "slice3.ntfs"
        with out3.open("rb") as d, slice3.open("wb") as s:
            d.seek(off3)
            s.write(d.read(len3))
        root_ls = run_cmd([str(ntfs_prefix / "bin" / "ntfsls"), "-p", "/", str(slice3)])
        g7_entries = [ln.strip() for ln in root_ls.stdout.decode().splitlines() if ln.strip().lower() == "glass7"]
        assert g7_entries == ["glass7"], f"Expected single reused glass7 dir, got {g7_entries}"
        slice3.unlink()

        expected_e3 = {
            "glass7/AUTORUN.CMD": autorun_bytes,
            "glass7/drivers/EXISTING.INF": existing_drv_inf,
            **{k.replace("Glass7/", "glass7/", 1): v for k, v in std_expected.items()},
        }
        z3 = verify_with_7z(out3, expected_e3, e3)
        record(
            "E2E-03-existing-case-variant-glass7-and-drivers",
            "positive",
            {
                "dirs_reused": rcpt3["checks"]["dirs_reused"],
                "preexisting_entries_preserved": rcpt3["checks"]["preexisting_entries_preserved"],
                "sevenz": z3,
            },
        )

        # ------------------------------------------------------------------
        # E2E-04: Multi-partition MBR (active partition 2) + LBA 63 legacy test
        # ------------------------------------------------------------------
        e4 = run_root / "e2e_04"
        e4.mkdir(mode=0o700)
        src4 = e4 / "multi.raw"
        out4 = e4 / "staged_multi.raw"
        off4, len4 = create_throwaway_mbr_ntfs_disk(
            src4,
            mkntfs_bin,
            total_mib=18,
            lba_start=4096,
            extra_partitions=[(0x00, 0x0B, 63, 2000)],
            active_index=1,
        )
        src4_p1_before = src4.read_bytes()[63 * SECTOR : (63 + 2000) * SECTOR]
        res4 = run_cmd(
            [
                sys.executable,
                str(STAGE_PY),
                "--backend",
                str(backend),
                "--source",
                str(src4),
                "--output",
                str(out4),
                "--run-cmd",
                str(run_cmd_file),
                "--drivers-dir",
                str(drv_dir),
                "--drivers-subdir",
                "drv/j516c",
            ]
        )
        rcpt4 = json.loads(res4.stdout.decode())
        assert rcpt4["active_partition"]["index"] == 2
        assert rcpt4["checks"]["outside_partition_preserved"] is True
        assert out4.read_bytes()[63 * SECTOR : (63 + 2000) * SECTOR] == src4_p1_before
        expected_e4 = {
            k.replace("Glass7/drivers/", "Glass7/drv/j516c/", 1): v for k, v in std_expected.items()
        }
        np4 = verify_with_ntfsprogs(out4, off4, len4, ntfs_prefix, expected_e4, e4)
        z4 = verify_with_7z(out4, expected_e4, e4)

        # Also test legacy LBA 63 single-partition alignment
        src4b = e4 / "lba63.raw"
        out4b = e4 / "staged_lba63.raw"
        off4b, len4b = create_throwaway_mbr_ntfs_disk(src4b, mkntfs_bin, total_mib=12, lba_start=63)
        res4b = run_cmd(
            [
                sys.executable,
                str(STAGE_PY),
                "--backend",
                str(backend),
                "--source",
                str(src4b),
                "--output",
                str(out4b),
                "--run-cmd",
                str(run_cmd_file),
                "--drivers-dir",
                str(drv_dir),
            ]
        )
        rcpt4b = json.loads(res4b.stdout.decode())
        assert rcpt4b["active_partition"]["lba_start"] == 63
        z4b = verify_with_7z(out4b, std_expected, e4)
        record(
            "E2E-04-multipartition-and-lba63-custom-subdir",
            "positive",
            {
                "multipart_active_index": 2,
                "partition1_preserved": True,
                "ntfsprogs": np4,
                "sevenz_multi": z4,
                "sevenz_lba63": z4b,
            },
        )

        # ------------------------------------------------------------------
        # Negative fail-closed tests: Host paths & concurrency (FM-PATH-01..09)
        # ------------------------------------------------------------------
        neg_dir = run_root / "neg_paths"
        neg_dir.mkdir(mode=0o700)
        base_args = [
            "--backend",
            str(backend),
            "--run-cmd",
            str(run_cmd_file),
            "--drivers-dir",
            str(drv_dir),
        ]

        # NEG-PATH-01: source symlink
        src_link = neg_dir / "src_link.raw"
        os.symlink(src1, src_link)
        assert_fail_closed(
            [*base_args, "--source", str(src_link), "--output", str(neg_dir / "o1.raw")],
            "symlink",
            source_path=src1,
            source_sha_before=src1_sha,
            output_path=neg_dir / "o1.raw",
        )

        # NEG-PATH-02: /dev/null
        assert_fail_closed(
            [*base_args, "--source", "/dev/null", "--output", str(neg_dir / "o2.raw")],
            "regular file",
            output_path=neg_dir / "o2.raw",
        )

        # NEG-PATH-03: FIFO source
        fifo = neg_dir / "src.fifo"
        os.mkfifo(fifo, 0o600)
        assert_fail_closed(
            [*base_args, "--source", str(fifo), "--output", str(neg_dir / "o3.raw")],
            "regular file",
            output_path=neg_dir / "o3.raw",
        )

        # NEG-PATH-04: existing output file
        existing_out = neg_dir / "exists.raw"
        existing_out.write_bytes(b"do-not-clobber")
        assert_fail_closed(
            [*base_args, "--source", str(src1), "--output", str(existing_out)],
            "already exists",
            source_path=src1,
            source_sha_before=src1_sha,
            output_path=existing_out,
            output_existed_before=True,
        )
        assert existing_out.read_bytes() == b"do-not-clobber"

        # NEG-PATH-05: dangling symlink output
        dangling_target = neg_dir / "dangling_target.raw"
        dangling_link = neg_dir / "dangling.raw"
        os.symlink(dangling_target, dangling_link)
        assert_fail_closed(
            [*base_args, "--source", str(src1), "--output", str(dangling_link)],
            "already exists",
            source_path=src1,
            source_sha_before=src1_sha,
            output_path=dangling_link,
            output_existed_before=True,
        )
        assert not os.path.lexists(dangling_target)

        # NEG-PATH-06: output inside a synthetic .git repo
        fake_repo = neg_dir / "fake_git_repo"
        (fake_repo / ".git").mkdir(parents=True, mode=0o700)
        assert_fail_closed(
            [*base_args, "--source", str(src1), "--output", str(fake_repo / "out.raw")],
            "outside any git repository",
            source_path=src1,
            source_sha_before=src1_sha,
            output_path=fake_repo / "out.raw",
        )

        # NEG-PATH-07: world-writable output directory
        ww_dir = neg_dir / "world_writable"
        ww_dir.mkdir(mode=0o700)
        os.chmod(ww_dir, 0o777)
        try:
            assert_fail_closed(
                [*base_args, "--source", str(src1), "--output", str(ww_dir / "out.raw")],
                "world-writable",
                source_path=src1,
                source_sha_before=src1_sha,
                output_path=ww_dir / "out.raw",
            )
        finally:
            os.chmod(ww_dir, 0o700)

        # NEG-PATH-08: output aliases source (already exists check also catches; verify receipt alias)
        assert_fail_closed(
            [
                *base_args,
                "--source",
                str(src1),
                "--output",
                str(neg_dir / "same.raw"),
                "--receipt",
                str(neg_dir / "same.raw"),
            ],
            "alias",
            source_path=src1,
            source_sha_before=src1_sha,
            output_path=neg_dir / "same.raw",
        )

        # NEG-PATH-09: source locked with POSIX F_WRLCK by another process (simulating active QEMU)
        locker_code = (
            "import fcntl, os, struct, sys, time\n"
            "fd = os.open(sys.argv[1], os.O_RDWR)\n"
            "req = struct.pack('qqihh', 0, 0, 0, fcntl.F_WRLCK, os.SEEK_SET)\n"
            "fcntl.fcntl(fd, fcntl.F_SETLK, req)\n"
            "print('LOCKED', flush=True)\n"
            "time.sleep(30)\n"
        )
        locker = subprocess.Popen(
            [sys.executable, "-c", locker_code, str(src1)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            line = locker.stdout.readline().strip()
            assert line == "LOCKED", f"Locker failed: {locker.stderr.read()}"
            assert_fail_closed(
                [*base_args, "--source", str(src1), "--output", str(neg_dir / "locked.raw")],
                "locked",
                source_path=src1,
                source_sha_before=src1_sha,
                output_path=neg_dir / "locked.raw",
            )
        finally:
            locker.terminate()
            locker.wait(timeout=5)

        # NEG-PATH-10: writable source with --require-readonly-source
        assert_fail_closed(
            [
                *base_args,
                "--source",
                str(src1),
                "--output",
                str(neg_dir / "ro.raw"),
                "--require-readonly-source",
            ],
            "read-only",
            source_path=src1,
            source_sha_before=src1_sha,
            output_path=neg_dir / "ro.raw",
        )

        # NEG-PATH-11: control character in CLI path
        assert_fail_closed(
            [*base_args, "--source", str(src1) + "\n", "--output", str(neg_dir / "ctrl.raw")],
            "control character",
            output_path=neg_dir / "ctrl.raw",
        )

        record("NEG-PATH-01..11", "negative", {"checks": 11})

        # ------------------------------------------------------------------
        # Negative fail-closed tests: MBR geometry (FM-MBR-01..07)
        # ------------------------------------------------------------------
        neg_mbr = run_root / "neg_mbr"
        neg_mbr.mkdir(mode=0o700)

        def clone_src1(name: str) -> Path:
            p = neg_mbr / name
            shutil.copyfile(src1, p)
            return p

        # Bad signature
        m_sig = clone_src1("bad_sig.raw")
        with m_sig.open("r+b") as f:
            f.seek(510)
            f.write(b"\x00\x00")
        assert_fail_closed(
            [*base_args, "--source", str(m_sig), "--output", str(neg_mbr / "o_sig.raw")],
            "signature",
            output_path=neg_mbr / "o_sig.raw",
        )

        # GPT protective MBR (0xEE)
        m_gpt = clone_src1("gpt.raw")
        with m_gpt.open("r+b") as f:
            f.seek(0)
            f.write(build_mbr_sector([(0x00, 0xEE, 1, 32767)]))
        assert_fail_closed(
            [*base_args, "--source", str(m_gpt), "--output", str(neg_mbr / "o_gpt.raw")],
            "gpt",
            output_path=neg_mbr / "o_gpt.raw",
        )

        # Invalid boot indicator
        m_boot = clone_src1("bad_boot.raw")
        with m_boot.open("r+b") as f:
            f.seek(446)
            f.write(b"\x01")
        assert_fail_closed(
            [*base_args, "--source", str(m_boot), "--output", str(neg_mbr / "o_boot.raw")],
            "boot indicator",
            output_path=neg_mbr / "o_boot.raw",
        )

        # Zero active partitions
        m_zero = clone_src1("no_active.raw")
        with m_zero.open("r+b") as f:
            f.seek(446)
            f.write(b"\x00")
        assert_fail_closed(
            [*base_args, "--source", str(m_zero), "--output", str(neg_mbr / "o_zero.raw")],
            "exactly 1 active",
            output_path=neg_mbr / "o_zero.raw",
        )

        # Two active partitions
        m_two = clone_src1("two_active.raw")
        with m_two.open("r+b") as f:
            f.seek(0)
            f.write(build_mbr_sector([(0x80, 0x07, 63, 1000), (0x80, 0x07, 2048, 30720)]))
        assert_fail_closed(
            [*base_args, "--source", str(m_two), "--output", str(neg_mbr / "o_two.raw")],
            "exactly 1 active",
            output_path=neg_mbr / "o_two.raw",
        )

        # Active FAT32 partition (0x0C)
        m_fat = clone_src1("fat32.raw")
        with m_fat.open("r+b") as f:
            f.seek(450)
            f.write(b"\x0c")
        assert_fail_closed(
            [*base_args, "--source", str(m_fat), "--output", str(neg_mbr / "o_fat.raw")],
            "expected 0x07",
            output_path=neg_mbr / "o_fat.raw",
        )

        # Overlapping partitions
        m_ov = clone_src1("overlap.raw")
        with m_ov.open("r+b") as f:
            f.seek(0)
            f.write(build_mbr_sector([(0x80, 0x07, 2048, 10000), (0x00, 0x0B, 5000, 5000)]))
        assert_fail_closed(
            [*base_args, "--source", str(m_ov), "--output", str(neg_mbr / "o_ov.raw")],
            "overlapping",
            output_path=neg_mbr / "o_ov.raw",
        )

        # Partition extending beyond image
        m_oob = clone_src1("oob.raw")
        with m_oob.open("r+b") as f:
            f.seek(0)
            f.write(build_mbr_sector([(0x80, 0x07, 2048, 999999)]))
        assert_fail_closed(
            [*base_args, "--source", str(m_oob), "--output", str(neg_mbr / "o_oob.raw")],
            "beyond image size",
            output_path=neg_mbr / "o_oob.raw",
        )

        # Unaligned image size
        m_unaligned = clone_src1("unaligned.raw")
        with m_unaligned.open("ab") as f:
            f.write(b"\x00")
        assert_fail_closed(
            [*base_args, "--source", str(m_unaligned), "--output", str(neg_mbr / "o_un.raw")],
            "512-byte aligned",
            output_path=neg_mbr / "o_un.raw",
        )

        record("NEG-MBR-01..09", "negative", {"checks": 9})

        # ------------------------------------------------------------------
        # Negative fail-closed tests: NTFS VBR, dirty/hiber/logfile,
        # System Reserved, reparse/EFS, file overwrite collisions, ENOSPC
        # ------------------------------------------------------------------
        neg_ntfs = run_root / "neg_ntfs"
        neg_ntfs.mkdir(mode=0o700)

        def clone_ntfs(name: str, src: Path = src1) -> Path:
            p = neg_ntfs / name
            shutil.copyfile(src, p)
            return p

        # NEG-NTFS-01: exFAT OEM ID on type 0x07
        n_exfat = clone_ntfs("exfat.raw")
        with n_exfat.open("r+b") as f:
            f.seek(off1 + 3)
            f.write(b"EXFAT   ")
        assert_fail_closed(
            [*base_args, "--source", str(n_exfat), "--output", str(neg_ntfs / "o1.raw")],
            "not ntfs",
            output_path=neg_ntfs / "o1.raw",
        )

        # NEG-NTFS-02: hidden_sectors mismatch
        n_hid = clone_ntfs("bad_hidden.raw")
        with n_hid.open("r+b") as f:
            f.seek(off1 + 28)
            f.write(struct.pack("<I", 63))
        assert_fail_closed(
            [*base_args, "--source", str(n_hid), "--output", str(neg_ntfs / "o2.raw")],
            "hidden_sectors",
            output_path=neg_ntfs / "o2.raw",
        )

        # NEG-NTFS-03: corrupted backup boot sector
        n_bak = clone_ntfs("bad_backup.raw")
        with n_bak.open("r+b") as f:
            f.seek(off1 + 40)
            tot_sec = struct.unpack("<Q", f.read(8))[0]
            f.seek(off1 + tot_sec * SECTOR + 3)
            f.write(b"CORRUPT!")
        assert_fail_closed(
            [*base_args, "--source", str(n_bak), "--output", str(neg_ntfs / "o3.raw")],
            "backup boot sector",
            output_path=neg_ntfs / "o3.raw",
        )

        # NEG-NTFS-04: VOLUME_IS_DIRTY set in $Volume
        n_dirty = clone_ntfs("dirty.raw")
        set_volume_dirty_flag(n_dirty, off1)
        dirty_sha = sha256_file(n_dirty)
        assert_fail_closed(
            [*base_args, "--source", str(n_dirty), "--output", str(neg_ntfs / "o4.raw")],
            "VOLUME_IS_DIRTY",
            source_path=n_dirty,
            source_sha_before=dirty_sha,
            output_path=neg_ntfs / "o4.raw",
        )

        # NEG-NTFS-05: Active Windows hibernation (hiberfil.sys starting with 'hibr')
        n_hiber = clone_ntfs("hiber.raw")
        seed_root_file_via_ntfscp(
            n_hiber, off1, len1, ntfscp_bin, neg_ntfs, "hiberfil.sys", b"hibr" + b"\x00" * 4092
        )
        hiber_sha = sha256_file(n_hiber)
        assert_fail_closed(
            [*base_args, "--source", str(n_hiber), "--output", str(neg_ntfs / "o5.raw")],
            "hiber",
            source_path=n_hiber,
            source_sha_before=hiber_sha,
            output_path=neg_ntfs / "o5.raw",
        )

        # NEG-NTFS-06: Unclean $LogFile journal
        n_log = clone_ntfs("unclean_log.raw")
        corrupt_logfile_unclean(n_log, off1)
        log_sha = sha256_file(n_log)
        assert_fail_closed(
            [*base_args, "--source", str(n_log), "--output", str(neg_ntfs / "o6.raw")],
            "$LogFile",
            source_path=n_log,
            source_sha_before=log_sha,
            output_path=neg_ntfs / "o6.raw",
        )

        # NEG-NTFS-07: System Reserved active partition (/Boot/BCD without /Windows)
        n_sysres = clone_ntfs("sysres.raw")
        seed_ntfs_tree(
            n_sysres, off1, len1, backend, neg_ntfs, ["Boot"], {"Boot/BCD": b"regf" + b"\x00" * 60}
        )
        assert_fail_closed(
            [*base_args, "--source", str(n_sysres), "--output", str(neg_ntfs / "o7.raw")],
            "system reserved",
            output_path=neg_ntfs / "o7.raw",
        )

        # NEG-NTFS-08: --require-windows when /Windows absent
        assert_fail_closed(
            [
                *base_args,
                "--source",
                str(src1),
                "--output",
                str(neg_ntfs / "o8.raw"),
                "--require-windows",
            ],
            "/windows",
            source_path=src1,
            source_sha_before=src1_sha,
            output_path=neg_ntfs / "o8.raw",
        )

        # NEG-NTFS-09: Existing C:\Glass7 is a regular FILE (not a directory)
        n_g7file = clone_ntfs("g7_is_file.raw")
        seed_root_file_via_ntfscp(n_g7file, off1, len1, ntfscp_bin, neg_ntfs, "Glass7", b"not a dir")
        assert_fail_closed(
            [*base_args, "--source", str(n_g7file), "--output", str(neg_ntfs / "o9.raw")],
            "collides with an existing file",
            output_path=neg_ntfs / "o9.raw",
        )

        # NEG-NTFS-10: Existing C:\Glass7 is an NTFS reparse point / junction
        n_reparse = clone_ntfs("g7_reparse.raw")
        seed_ntfs_tree(
            n_reparse, off1, len1, backend, neg_ntfs, ["Glass7"], {"Glass7/AUTORUN.CMD": autorun_bytes}
        )
        set_dir_stdinfo_flag(n_reparse, off1, "Glass7", 0x00000400)  # FILE_ATTR_REPARSE_POINT
        assert_fail_closed(
            [*base_args, "--source", str(n_reparse), "--output", str(neg_ntfs / "o10.raw")],
            "reparse point",
            output_path=neg_ntfs / "o10.raw",
        )

        # NEG-NTFS-11: Existing C:\Glass7 is EFS-encrypted
        n_efs = clone_ntfs("g7_efs.raw")
        seed_ntfs_tree(
            n_efs, off1, len1, backend, neg_ntfs, ["Glass7"], {"Glass7/AUTORUN.CMD": autorun_bytes}
        )
        set_dir_stdinfo_flag(n_efs, off1, "Glass7", 0x00004000)  # FILE_ATTR_ENCRYPTED
        assert_fail_closed(
            [*base_args, "--source", str(n_efs), "--output", str(neg_ntfs / "o11.raw")],
            "efs-encrypted",
            output_path=neg_ntfs / "o11.raw",
        )

        # NEG-NTFS-12: Existing C:\Glass7\run.cmd (case-insensitive collision — NEVER overwrite!)
        n_runcmd = clone_ntfs("existing_runcmd.raw")
        seed_ntfs_tree(
            n_runcmd,
            off1,
            len1,
            backend,
            neg_ntfs,
            ["Glass7"],
            {"Glass7/AUTORUN.CMD": autorun_bytes, "Glass7/run.cmd": b"@echo existing\r\n"},
        )
        runcmd_sha = sha256_file(n_runcmd)
        assert_fail_closed(
            [*base_args, "--source", str(n_runcmd), "--output", str(neg_ntfs / "o12.raw")],
            "overwrite",
            source_path=n_runcmd,
            source_sha_before=runcmd_sha,
            output_path=neg_ntfs / "o12.raw",
        )

        # NEG-NTFS-13: Existing driver file collision (case-insensitive SAMPLE.INF — NEVER overwrite!)
        n_drvcol = clone_ntfs("existing_drv_file.raw")
        seed_ntfs_tree(
            n_drvcol,
            off1,
            len1,
            backend,
            neg_ntfs,
            ["Glass7", "Glass7/drivers"],
            {"Glass7/AUTORUN.CMD": autorun_bytes, "Glass7/drivers/SAMPLE.INF": b"old inf\r\n"},
        )
        drvcol_sha = sha256_file(n_drvcol)
        assert_fail_closed(
            [*base_args, "--source", str(n_drvcol), "--output", str(neg_ntfs / "o13.raw")],
            "overwrite",
            source_path=n_drvcol,
            source_sha_before=drvcol_sha,
            output_path=neg_ntfs / "o13.raw",
        )

        # NEG-NTFS-14: Existing C:\Glass7\drivers is a regular FILE colliding with subdir
        n_subfile = clone_ntfs("drivers_is_file.raw")
        seed_ntfs_tree(
            n_subfile,
            off1,
            len1,
            backend,
            neg_ntfs,
            ["Glass7"],
            {"Glass7/AUTORUN.CMD": autorun_bytes, "Glass7/drivers": b"file not dir"},
        )
        assert_fail_closed(
            [*base_args, "--source", str(n_subfile), "--output", str(neg_ntfs / "o14.raw")],
            "collides with an existing file",
            output_path=neg_ntfs / "o14.raw",
        )

        # NEG-NTFS-15: Insufficient NTFS free space
        n_small = neg_ntfs / "tiny.raw"
        create_throwaway_mbr_ntfs_disk(n_small, mkntfs_bin, total_mib=5, lba_start=2048)
        big_drv = neg_ntfs / "big_drv"
        big_drv.mkdir(mode=0o700)
        (big_drv / "huge.sys").write_bytes(b"\x5a" * (4 * 1024 * 1024))
        assert_fail_closed(
            [
                "--backend",
                str(backend),
                "--source",
                str(n_small),
                "--output",
                str(neg_ntfs / "o15.raw"),
                "--run-cmd",
                str(run_cmd_file),
                "--drivers-dir",
                str(big_drv),
            ],
            "insufficient ntfs free space",
            output_path=neg_ntfs / "o15.raw",
        )

        record("NEG-NTFS-01..15", "negative", {"checks": 15})

        # ------------------------------------------------------------------
        # Negative fail-closed tests: Payload validation (FM-PAY-01..07)
        # ------------------------------------------------------------------
        neg_pay = run_root / "neg_pay"
        neg_pay.mkdir(mode=0o700)

        # RUN.CMD symlink
        rc_link = neg_pay / "run_link.cmd"
        os.symlink(run_cmd_file, rc_link)
        assert_fail_closed(
            [
                "--backend",
                str(backend),
                "--source",
                str(src1),
                "--output",
                str(neg_pay / "o1.raw"),
                "--run-cmd",
                str(rc_link),
                "--drivers-dir",
                str(drv_dir),
            ],
            "symlink",
            output_path=neg_pay / "o1.raw",
        )

        # Empty RUN.CMD
        rc_empty = neg_pay / "empty.cmd"
        rc_empty.write_bytes(b"")
        assert_fail_closed(
            [
                "--backend",
                str(backend),
                "--source",
                str(src1),
                "--output",
                str(neg_pay / "o2.raw"),
                "--run-cmd",
                str(rc_empty),
                "--drivers-dir",
                str(drv_dir),
            ],
            "--run-cmd must be",
            output_path=neg_pay / "o2.raw",
        )

        # NUL byte in RUN.CMD
        rc_nul = neg_pay / "nul.cmd"
        rc_nul.write_bytes(b"@echo hi\x00\r\n")
        assert_fail_closed(
            [
                "--backend",
                str(backend),
                "--source",
                str(src1),
                "--output",
                str(neg_pay / "o3.raw"),
                "--run-cmd",
                str(rc_nul),
                "--drivers-dir",
                str(drv_dir),
            ],
            "nul",
            output_path=neg_pay / "o3.raw",
        )

        # Oversized RUN.CMD (> 1 MiB)
        rc_big = neg_pay / "big.cmd"
        rc_big.write_bytes(b"A" * (1024 * 1024 + 1))
        assert_fail_closed(
            [
                "--backend",
                str(backend),
                "--source",
                str(src1),
                "--output",
                str(neg_pay / "o4.raw"),
                "--run-cmd",
                str(rc_big),
                "--drivers-dir",
                str(drv_dir),
            ],
            "--run-cmd must be",
            output_path=neg_pay / "o4.raw",
        )

        # Symlink --drivers-dir
        drv_link = neg_pay / "drv_link"
        os.symlink(drv_dir, drv_link)
        assert_fail_closed(
            [
                "--backend",
                str(backend),
                "--source",
                str(src1),
                "--output",
                str(neg_pay / "o5.raw"),
                "--run-cmd",
                str(run_cmd_file),
                "--drivers-dir",
                str(drv_link),
            ],
            "symlink",
            output_path=neg_pay / "o5.raw",
        )

        # Empty --drivers-dir
        drv_empty = neg_pay / "drv_empty"
        drv_empty.mkdir(mode=0o700)
        assert_fail_closed(
            [
                "--backend",
                str(backend),
                "--source",
                str(src1),
                "--output",
                str(neg_pay / "o6.raw"),
                "--run-cmd",
                str(run_cmd_file),
                "--drivers-dir",
                str(drv_empty),
            ],
            "at least one regular file",
            output_path=neg_pay / "o6.raw",
        )

        # Symlink inside --drivers-dir
        drv_sym = neg_pay / "drv_sym"
        drv_sym.mkdir(mode=0o700)
        (drv_sym / "ok.inf").write_bytes(b"ok")
        os.symlink("/etc/hosts", drv_sym / "escape.sys")
        assert_fail_closed(
            [
                "--backend",
                str(backend),
                "--source",
                str(src1),
                "--output",
                str(neg_pay / "o7.raw"),
                "--run-cmd",
                str(run_cmd_file),
                "--drivers-dir",
                str(drv_sym),
            ],
            "symlink forbidden",
            output_path=neg_pay / "o7.raw",
        )

        # .DS_Store inside --drivers-dir
        drv_ds = neg_pay / "drv_ds"
        drv_ds.mkdir(mode=0o700)
        (drv_ds / "ok.inf").write_bytes(b"ok")
        (drv_ds / ".DS_Store").write_bytes(b"junk")
        assert_fail_closed(
            [
                "--backend",
                str(backend),
                "--source",
                str(src1),
                "--output",
                str(neg_pay / "o8.raw"),
                "--run-cmd",
                str(run_cmd_file),
                "--drivers-dir",
                str(drv_ds),
            ],
            "metadata",
            output_path=neg_pay / "o8.raw",
        )

        # AppleDouble ._ file inside --drivers-dir
        drv_ad = neg_pay / "drv_ad"
        drv_ad.mkdir(mode=0o700)
        (drv_ad / "._ok.sys").write_bytes(b"appledouble")
        assert_fail_closed(
            [
                "--backend",
                str(backend),
                "--source",
                str(src1),
                "--output",
                str(neg_pay / "o9.raw"),
                "--run-cmd",
                str(run_cmd_file),
                "--drivers-dir",
                str(drv_ad),
            ],
            "metadata",
            output_path=neg_pay / "o9.raw",
        )

        # .git inside --drivers-dir
        drv_git = neg_pay / "drv_git"
        (drv_git / ".git").mkdir(parents=True, mode=0o700)
        (drv_git / "ok.inf").write_bytes(b"ok")
        assert_fail_closed(
            [
                "--backend",
                str(backend),
                "--source",
                str(src1),
                "--output",
                str(neg_pay / "o10.raw"),
                "--run-cmd",
                str(run_cmd_file),
                "--drivers-dir",
                str(drv_git),
            ],
            "metadata",
            output_path=neg_pay / "o10.raw",
        )

        # Windows reserved device name (CON.inf)
        drv_res = neg_pay / "drv_reserved"
        drv_res.mkdir(mode=0o700)
        (drv_res / "CON.inf").write_bytes(b"bad")
        assert_fail_closed(
            [
                "--backend",
                str(backend),
                "--source",
                str(src1),
                "--output",
                str(neg_pay / "o11.raw"),
                "--run-cmd",
                str(run_cmd_file),
                "--drivers-dir",
                str(drv_res),
            ],
            "reserved device name",
            output_path=neg_pay / "o11.raw",
        )

        # Forbidden Win32 char ':' and trailing dot
        drv_badc = neg_pay / "drv_badchar"
        drv_badc.mkdir(mode=0o700)
        (drv_badc / "bad:name.sys").write_bytes(b"bad")
        assert_fail_closed(
            [
                "--backend",
                str(backend),
                "--source",
                str(src1),
                "--output",
                str(neg_pay / "o12.raw"),
                "--run-cmd",
                str(run_cmd_file),
                "--drivers-dir",
                str(drv_badc),
            ],
            "forbidden windows/ntfs character",
            output_path=neg_pay / "o12.raw",
        )

        drv_dot = neg_pay / "drv_traildot"
        drv_dot.mkdir(mode=0o700)
        (drv_dot / "bad.").write_bytes(b"bad")
        assert_fail_closed(
            [
                "--backend",
                str(backend),
                "--source",
                str(src1),
                "--output",
                str(neg_pay / "o12b.raw"),
                "--run-cmd",
                str(run_cmd_file),
                "--drivers-dir",
                str(drv_dot),
            ],
            "trailing dot",
            output_path=neg_pay / "o12b.raw",
        )

        # --drivers-subdir colliding with RUN.CMD or using '..'
        assert_fail_closed(
            [*base_args, "--source", str(src1), "--output", str(neg_pay / "o13a.raw"), "--drivers-subdir", "run.cmd"],
            "collide with run.cmd",
            output_path=neg_pay / "o13a.raw",
        )
        assert_fail_closed(
            [*base_args, "--source", str(src1), "--output", str(neg_pay / "o13b.raw"), "--drivers-subdir", "../Windows"],
            "dot path component",
            output_path=neg_pay / "o13b.raw",
        )

        # --max-driver-files and --max-driver-bytes caps
        assert_fail_closed(
            [*base_args, "--source", str(src1), "--output", str(neg_pay / "o14.raw"), "--max-driver-files", "3"],
            "file count limit",
            output_path=neg_pay / "o14.raw",
        )
        assert_fail_closed(
            [*base_args, "--source", str(src1), "--output", str(neg_pay / "o15.raw"), "--max-driver-bytes", "1024"],
            "byte limit",
            output_path=neg_pay / "o15.raw",
        )

        record("NEG-PAY-01..15", "negative", {"checks": 17})

        # Confirm source images stayed bit-for-bit untouched across the entire suite.
        assert sha256_file(src1) == src1_sha
        assert sha256_file(src2) == src2_sha
        assert sha256_file(src3) == src3_sha

        git_head = run_cmd(["git", "-C", str(SCRIPT_DIR), "rev-parse", "HEAD"]).stdout.decode().strip()
        ntfs_ver = run_cmd([str(ntfs_prefix / "bin" / "ntfsinfo"), "-V"], check=False)
        ntfs_lines = [
            ln.strip()
            for ln in (ntfs_ver.stdout + ntfs_ver.stderr).decode("utf-8", errors="replace").splitlines()
            if ln.strip()
        ]
        ntfs_ver_str = ntfs_lines[0] if ntfs_lines else "unknown"
        sevenz_lines = [
            ln.strip()
            for ln in run_cmd(["7z"], check=False).stdout.decode("utf-8", errors="replace").splitlines()
            if ln.strip()
        ]
        sevenz_ver_str = sevenz_lines[0] if sevenz_lines else "unknown"

        artifact = {
            "schema": "glass7.stage.e2e.artifact.v1",
            "execution_scope": "host_synthetic_throwaway_e2e",
            "note": (
                "Host-side userspace integration test against synthetic throwaway MBR+NTFS images; "
                "not an on-device Windows boot run."
            ),
            "git_commit": git_head,
            "host": {
                "os": platform.system(),
                "macos_version": platform.mac_ver()[0],
                "arch": platform.machine(),
                "python": platform.python_version(),
                "ntfsprogs": ntfs_ver_str,
                "sevenz": sevenz_ver_str,
            },
            "tool_digests": {
                "stage.py": sha256_file(STAGE_PY),
                "g7ntfs.c": sha256_file(SCRIPT_DIR / "g7ntfs.c"),
                "build_backend.sh": sha256_file(SCRIPT_DIR / "build_backend.sh"),
                "FAILURE_MODES.md": sha256_file(SCRIPT_DIR / "FAILURE_MODES.md"),
                "test_e2e.py": sha256_file(Path(__file__).resolve()),
                "g7ntfs_binary": sha256_file(backend),
            },
            "summary": {
                "total_groups": len(results),
                "passed_groups": sum(1 for r in results if r["status"] == "pass"),
                "positive_e2e_scenarios": sum(1 for r in results if r["category"] == "positive"),
                "negative_fail_closed_checks": sum(
                    int(r.get("checks", 0)) for r in results if r["category"] == "negative"
                ),
            },
            "cases": results,
        }

        artifact_text = json.dumps(artifact, indent=2, sort_keys=True) + "\n"
        assert_no_private_strings(artifact_text)
        artifact_path.write_text(artifact_text, encoding="utf-8")
        os.chmod(artifact_path, 0o600)
        return artifact
    finally:
        # Clean up throwaway images after verifying and recording artifact.
        shutil.rmtree(run_root, ignore_errors=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work-dir", type=Path, required=True, help="Private test directory outside Git")
    parser.add_argument("--backend", type=Path, required=True, help="Path to compiled g7ntfs binary")
    parser.add_argument("--ntfs3g-prefix", type=Path, required=True, help="Private ntfs-3g prefix containing mkntfs/ntfsprogs")
    parser.add_argument("--artifact", type=Path, required=True, help="Output path for sanitized E2E artifact JSON")
    args = parser.parse_args()

    work_dir = args.work_dir.resolve()
    artifact = args.artifact.resolve()
    for p in (work_dir, artifact.parent):
        if any((anc / ".git").exists() for anc in (p, *p.parents)):
            raise SystemExit(f"Refusing path inside a Git repository: {p}")

    summary = run_suite(work_dir, args.backend.resolve(), args.ntfs3g_prefix.resolve(), artifact)
    print(json.dumps(summary["summary"], indent=2, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
