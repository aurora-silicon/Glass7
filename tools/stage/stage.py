#!/usr/bin/env python3
"""Safely inject C:\\Glass7\\RUN.CMD and a driver folder into a fresh private copy
of a powered-off MBR active NTFS system.raw disk image on macOS.

Pure userspace: never mounts any filesystem, never invokes sudo, never opens
block/character devices, never modifies the source image, and fails closed on
unsafe paths, dirty/hibernated NTFS volumes, or read-back mismatches.
"""

from __future__ import annotations

import argparse
import dataclasses
import fcntl
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
from typing import Dict, List, Optional, Sequence, Tuple

sys.dont_write_bytecode = True

SECTOR_SIZE = 512
MIN_IMAGE_BYTES = 2 * 1024 * 1024
MIN_PART_BYTES = 1 * 1024 * 1024
MAX_RUN_CMD_BYTES = 1 * 1024 * 1024
DEFAULT_MAX_DRIVER_FILES = 2048
DEFAULT_MAX_DRIVER_BYTES = 256 * 1024 * 1024
MAX_GUEST_PATH_LEN = 240
COPY_CHUNK_BYTES = 1 << 20

TARGET_ROOT_DIR = "Glass7"
RUN_CMD_NAME = "RUN.CMD"

WINDOWS_RESERVED_NAMES = frozenset(
    {
        "CON",
        "PRN",
        "AUX",
        "NUL",
        *(f"COM{i}" for i in range(1, 10)),
        *(f"LPT{i}" for i in range(1, 10)),
    }
)

FORBIDDEN_WIN32_CHARS = frozenset('<>:"/\\|?*')

FORBIDDEN_HOST_METADATA_LOWER = frozenset(
    {
        ".ds_store",
        ".git",
        ".spotlight-v100",
        ".trashes",
        ".fseventsd",
    }
)


class StageError(RuntimeError):
    """Fail-closed staging error."""


@dataclasses.dataclass(frozen=True)
class PartitionInfo:
    index: int  # 1..4
    boot_flag: int
    part_type: int
    lba_start: int
    lba_count: int

    @property
    def offset_bytes(self) -> int:
        return self.lba_start * SECTOR_SIZE

    @property
    def length_bytes(self) -> int:
        return self.lba_count * SECTOR_SIZE


@dataclasses.dataclass(frozen=True)
class NtfsGeometry:
    bytes_per_sector: int
    sectors_per_cluster: int
    cluster_size: int
    hidden_sectors: int
    total_sectors: int
    mft_lcn: int
    mftmirr_lcn: int


@dataclasses.dataclass(frozen=True)
class StagedFile:
    guest_rel: str  # POSIX-separated relative to NTFS root, e.g. Glass7/RUN.CMD
    size: int
    sha256: str
    host_path: Path

    @property
    def guest_win_path(self) -> str:
        return "C:\\" + self.guest_rel.replace("/", "\\")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise StageError(message)


def validate_cli_path_string(raw: str, label: str) -> Path:
    require(bool(raw), f"{label} path must not be empty")
    for ch in raw:
        code = ord(ch)
        require(code >= 0x20 and code != 0x7F, f"{label} path contains unsafe control character")
    return Path(raw)


def reject_dev_path(raw: Path, resolved: Path, label: str) -> None:
    for candidate in (str(raw), str(resolved)):
        require(
            candidate != "/dev" and not candidate.startswith("/dev/"),
            f"{label} must not reference /dev",
        )


def is_inside_git_repo(directory: Path) -> bool:
    for ancestor in (directory, *directory.parents):
        if (ancestor / ".git").exists():
            return True
    return False


def check_no_posix_write_lock(fd: int, label: str) -> None:
    """Detect whether another process (e.g. QEMU) holds a POSIX write lock."""
    if platform.system() != "Darwin":
        return
    # Darwin struct flock: int64 l_start, int64 l_len, int32 l_pid, int16 l_type, int16 l_whence
    req = struct.pack("qqihh", 0, 0, 0, fcntl.F_RDLCK, os.SEEK_SET)
    try:
        res = fcntl.fcntl(fd, fcntl.F_GETLK, req)
    except OSError as exc:
        raise StageError(f"failed to probe lock state on {label}: {exc.strerror}") from exc
    _start, _len, pid, l_type, _whence = struct.unpack("qqihh", res)
    require(
        l_type == fcntl.F_UNLCK,
        f"{label} appears locked by another process (pid {pid}); refuse to stage an active disk",
    )


def open_regular_readonly(path: Path, label: str) -> Tuple[int, os.stat_result, Path]:
    validate_cli_path_string(str(path), label)
    try:
        lst = os.lstat(path)
    except OSError as exc:
        raise StageError(f"cannot access {label}: {exc.strerror}") from exc
    require(not stat.S_ISLNK(lst.st_mode), f"{label} must not be a symlink")
    require(stat.S_ISREG(lst.st_mode), f"{label} must be a regular file")

    parent_real = path.parent.resolve(strict=True)
    resolved = parent_real / path.name
    reject_dev_path(path, resolved, label)

    try:
        fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    except OSError as exc:
        raise StageError(f"cannot open {label}: {exc.strerror}") from exc
    try:
        fst = os.fstat(fd)
        require(stat.S_ISREG(fst.st_mode), f"{label} must be a regular file")
        require(
            fst.st_dev == lst.st_dev and fst.st_ino == lst.st_ino,
            f"{label} changed during open",
        )
    except Exception:
        os.close(fd)
        raise
    return fd, fst, resolved


def validate_new_private_output(path: Path, label: str) -> Path:
    validate_cli_path_string(str(path), label)
    require(path.name not in ("", ".", ".."), f"{label} must name a file")
    require(not os.path.lexists(path), f"{label} already exists; refusing to overwrite")

    parent = path.parent if str(path.parent) else Path(".")
    try:
        pst_l = os.lstat(parent)
    except OSError as exc:
        raise StageError(f"{label} parent directory does not exist: {exc.strerror}") from exc
    require(not stat.S_ISLNK(pst_l.st_mode), f"{label} parent directory must not be a symlink")
    require(stat.S_ISDIR(pst_l.st_mode), f"{label} parent must be a directory")

    parent_real = parent.resolve(strict=True)
    pst = os.stat(parent_real)
    require(stat.S_ISDIR(pst.st_mode), f"{label} parent must be a directory")
    require(not (pst.st_mode & 0o002), f"{label} parent directory must not be world-writable")
    require(pst.st_uid == os.getuid(), f"{label} parent directory must be owned by current user")

    resolved = parent_real / path.name
    reject_dev_path(path, resolved, label)
    require(
        not is_inside_git_repo(parent_real),
        f"{label} must be outside any Git repository",
    )
    require(not os.path.lexists(resolved), f"{label} already exists; refusing to overwrite")
    return resolved


def validate_win32_component(name: str, context: str) -> None:
    require(bool(name), f"{context}: empty path component")
    require(name not in (".", ".."), f"{context}: dot path component forbidden")
    require(
        name.lower() not in FORBIDDEN_HOST_METADATA_LOWER and not name.startswith("._"),
        f"{context}: refusing host metadata/VCS entry '{name}'",
    )
    require(
        not name[0].isspace() and not name[-1].isspace() and not name.endswith("."),
        f"{context}: invalid leading/trailing space or trailing dot in '{name}'",
    )
    for ch in name:
        code = ord(ch)
        require(
            code >= 0x20 and code != 0x7F and ch not in FORBIDDEN_WIN32_CHARS,
            f"{context}: forbidden Windows/NTFS character in '{name}'",
        )
    stem = name.split(".", 1)[0].upper()
    require(
        stem not in WINDOWS_RESERVED_NAMES,
        f"{context}: Windows reserved device name forbidden: '{name}'",
    )
    utf16_units = len(name.encode("utf-16-le")) // 2
    require(1 <= utf16_units <= 255, f"{context}: filename exceeds NTFS 255 UTF-16 unit limit")


def validate_guest_rel_components(parts: Sequence[str], context: str) -> str:
    require(len(parts) >= 1, f"{context}: empty guest path")
    for comp in parts:
        validate_win32_component(comp, context)
    rel = "/".join(parts)
    win_len = len("C:\\" + rel.replace("/", "\\"))
    require(
        win_len <= MAX_GUEST_PATH_LEN,
        f"{context}: guest path exceeds {MAX_GUEST_PATH_LEN}-char Win32 safety limit ({win_len})",
    )
    return rel


def validate_drivers_subdir(raw: str) -> List[str]:
    require(bool(raw), "--drivers-subdir must not be empty")
    require(not raw.startswith("/") and not raw.startswith("\\"), "--drivers-subdir must be relative")
    require("\\" not in raw, "--drivers-subdir must use '/' separators")
    parts = raw.split("/")
    for comp in parts:
        validate_win32_component(comp, "--drivers-subdir")
    require(
        parts[0].upper() != RUN_CMD_NAME.upper(),
        "--drivers-subdir must not collide with RUN.CMD",
    )
    validate_guest_rel_components([TARGET_ROOT_DIR, *parts], "--drivers-subdir")
    return parts


def parse_and_validate_mbr(fd: int, image_size: int) -> PartitionInfo:
    require(
        image_size >= MIN_IMAGE_BYTES and image_size % SECTOR_SIZE == 0,
        f"source image must be a 512-byte aligned disk image >= {MIN_IMAGE_BYTES} bytes",
    )
    mbr = os.pread(fd, SECTOR_SIZE, 0)
    require(len(mbr) == SECTOR_SIZE, "truncated MBR")
    require(mbr[510:512] == b"\x55\xaa", "missing MBR boot signature (0x55AA)")

    total_sectors = image_size // SECTOR_SIZE
    partitions: List[PartitionInfo] = []
    active: List[PartitionInfo] = []

    for idx in range(4):
        off = 446 + idx * 16
        entry = mbr[off : off + 16]
        boot = entry[0]
        ptype = entry[4]
        lba_start, lba_count = struct.unpack_from("<II", entry, 8)

        require(boot in (0x00, 0x80), f"invalid MBR boot indicator 0x{boot:02x} in partition {idx + 1}")
        require(ptype != 0xEE, "refusing GPT protective MBR (partition type 0xEE)")

        if ptype == 0x00:
            require(
                boot == 0x00 and lba_start == 0 and lba_count == 0,
                f"malformed empty MBR partition entry {idx + 1}",
            )
            continue

        require(lba_start >= 1 and lba_count >= 1, f"invalid LBA range in MBR partition {idx + 1}")
        require(
            lba_start + lba_count <= total_sectors,
            f"MBR partition {idx + 1} extends beyond image size",
        )
        info = PartitionInfo(
            index=idx + 1,
            boot_flag=boot,
            part_type=ptype,
            lba_start=lba_start,
            lba_count=lba_count,
        )
        partitions.append(info)
        if boot == 0x80:
            active.append(info)

    # Check pairwise non-overlap across all populated MBR entries.
    ordered = sorted(partitions, key=lambda p: p.lba_start)
    for prev, cur in zip(ordered, ordered[1:]):
        require(
            prev.lba_start + prev.lba_count <= cur.lba_start,
            f"overlapping MBR partitions {prev.index} and {cur.index}",
        )

    require(len(active) == 1, f"expected exactly 1 active MBR partition, found {len(active)}")
    part = active[0]
    require(
        part.part_type == 0x07,
        f"active MBR partition {part.index} has type 0x{part.part_type:02x}, expected 0x07 (NTFS)",
    )
    require(
        part.length_bytes >= MIN_PART_BYTES,
        f"active MBR partition too small ({part.length_bytes} bytes)",
    )
    return part


def parse_and_validate_ntfs_vbr(fd: int, part: PartitionInfo) -> NtfsGeometry:
    vbr = os.pread(fd, SECTOR_SIZE, part.offset_bytes)
    require(len(vbr) == SECTOR_SIZE, "truncated NTFS boot sector")
    require(vbr[510:512] == b"\x55\xaa", "missing NTFS VBR signature (0x55AA)")
    require(vbr[3:11] == b"NTFS    ", "active 0x07 partition is not NTFS (OEM ID mismatch)")

    bytes_per_sector = struct.unpack_from("<H", vbr, 11)[0]
    sectors_per_cluster = vbr[13]
    reserved_sectors = struct.unpack_from("<H", vbr, 14)[0]
    fats = vbr[16]
    root_entries = struct.unpack_from("<H", vbr, 17)[0]
    media_desc = vbr[21]
    hidden_sectors = struct.unpack_from("<I", vbr, 28)[0]
    total_sectors = struct.unpack_from("<Q", vbr, 40)[0]
    mft_lcn = struct.unpack_from("<Q", vbr, 48)[0]
    mftmirr_lcn = struct.unpack_from("<Q", vbr, 56)[0]

    require(bytes_per_sector == SECTOR_SIZE, f"unsupported NTFS sector size {bytes_per_sector}")
    require(
        sectors_per_cluster in (1, 2, 4, 8, 16, 32, 64, 128),
        f"invalid NTFS sectors_per_cluster {sectors_per_cluster}",
    )
    cluster_size = bytes_per_sector * sectors_per_cluster
    require(cluster_size <= 65536, f"unsupported NTFS cluster size {cluster_size}")
    require(reserved_sectors == 0 and fats == 0 and root_entries == 0, "corrupt NTFS BPB fields")
    require(media_desc == 0xF8, f"unexpected NTFS media descriptor 0x{media_desc:02x}")
    require(
        hidden_sectors == part.lba_start,
        f"NTFS hidden_sectors ({hidden_sectors}) does not match MBR LBA start ({part.lba_start})",
    )
    require(
        total_sectors > 0 and total_sectors + 1 <= part.lba_count,
        "NTFS total_sectors exceeds active MBR partition bounds",
    )

    nr_clusters = total_sectors // sectors_per_cluster
    require(nr_clusters > 16, "NTFS volume too small")
    require(0 < mft_lcn < nr_clusters, "NTFS $MFT LCN out of volume bounds")
    require(0 < mftmirr_lcn < nr_clusters, "NTFS $MFTMirr LCN out of volume bounds")
    require(mft_lcn != mftmirr_lcn, "NTFS $MFT and $MFTMirr LCNs collide")

    backup_offset = (part.lba_start + total_sectors) * SECTOR_SIZE
    backup = os.pread(fd, SECTOR_SIZE, backup_offset)
    require(len(backup) == SECTOR_SIZE, "missing NTFS backup boot sector")
    require(backup[510:512] == b"\x55\xaa", "invalid NTFS backup boot sector signature")
    require(backup[3:11] == b"NTFS    ", "invalid NTFS backup boot sector OEM ID")
    require(
        backup[11:72] == vbr[11:72],
        "NTFS backup boot sector BPB does not match primary boot sector",
    )

    return NtfsGeometry(
        bytes_per_sector=bytes_per_sector,
        sectors_per_cluster=sectors_per_cluster,
        cluster_size=cluster_size,
        hidden_sectors=hidden_sectors,
        total_sectors=total_sectors,
        mft_lcn=mft_lcn,
        mftmirr_lcn=mftmirr_lcn,
    )


def scan_run_cmd(path: Path) -> StagedFile:
    fd, st, resolved = open_regular_readonly(path, "--run-cmd")
    try:
        require(0 < st.st_size <= MAX_RUN_CMD_BYTES, f"--run-cmd must be 1..{MAX_RUN_CMD_BYTES} bytes")
        h = hashlib.sha256()
        total = 0
        while True:
            chunk = os.read(fd, 65536)
            if not chunk:
                break
            require(b"\x00" not in chunk, "--run-cmd must not contain NUL bytes")
            h.update(chunk)
            total += len(chunk)
        require(total == st.st_size, "--run-cmd size changed while reading")
    finally:
        os.close(fd)
    return StagedFile(
        guest_rel=f"{TARGET_ROOT_DIR}/{RUN_CMD_NAME}",
        size=total,
        sha256=h.hexdigest(),
        host_path=resolved,
    )


def scan_drivers_dir(
    root: Path,
    drivers_subdir_parts: Sequence[str],
    max_files: int,
    max_bytes: int,
) -> Tuple[Path, List[str], List[StagedFile]]:
    validate_cli_path_string(str(root), "--drivers-dir")
    try:
        lst = os.lstat(root)
    except OSError as exc:
        raise StageError(f"cannot access --drivers-dir: {exc.strerror}") from exc
    require(not stat.S_ISLNK(lst.st_mode), "--drivers-dir must not be a symlink")
    require(stat.S_ISDIR(lst.st_mode), "--drivers-dir must be a directory")
    root_real = root.resolve(strict=True)
    reject_dev_path(root, root_real, "--drivers-dir")

    dirs_to_create: List[str] = [TARGET_ROOT_DIR]
    acc_parts = [TARGET_ROOT_DIR]
    for comp in drivers_subdir_parts:
        acc_parts.append(comp)
        dirs_to_create.append("/".join(acc_parts))

    staged_files: List[StagedFile] = []
    total_bytes = 0

    def walk_dir(dir_fd: int, host_dir: Path, guest_parts: List[str]) -> None:
        nonlocal total_bytes
        seen_ci: Dict[str, str] = {}
        try:
            names = sorted(os.listdir(dir_fd))
        except OSError as exc:
            raise StageError(f"failed to list driver directory: {exc.strerror}") from exc

        for name in names:
            validate_win32_component(name, "--drivers-dir")
            key = name.casefold()
            require(
                key not in seen_ci,
                f"case-insensitive filename collision in --drivers-dir: '{seen_ci.get(key)}' vs '{name}'",
            )
            seen_ci[key] = name

            try:
                est = os.lstat(name, dir_fd=dir_fd)
            except OSError as exc:
                raise StageError(f"cannot stat driver entry '{name}': {exc.strerror}") from exc

            require(
                not stat.S_ISLNK(est.st_mode),
                f"symlink forbidden inside --drivers-dir: '{name}'",
            )

            next_parts = [*guest_parts, name]
            guest_rel = validate_guest_rel_components(next_parts, "--drivers-dir")
            child_host = host_dir / name

            if stat.S_ISDIR(est.st_mode):
                dirs_to_create.append(guest_rel)
                try:
                    sub_fd = os.open(
                        name,
                        os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_NONBLOCK,
                        dir_fd=dir_fd,
                    )
                except OSError as exc:
                    raise StageError(
                        f"failed to open subdirectory '{name}' in --drivers-dir: {exc.strerror}"
                    ) from exc
                try:
                    sub_st = os.fstat(sub_fd)
                    require(stat.S_ISDIR(sub_st.st_mode), f"'{name}' is not a directory")
                    require(
                        sub_st.st_dev == est.st_dev and sub_st.st_ino == est.st_ino,
                        f"subdirectory '{name}' changed during traversal",
                    )
                    walk_dir(sub_fd, child_host, next_parts)
                finally:
                    os.close(sub_fd)
            elif stat.S_ISREG(est.st_mode):
                require(
                    len(staged_files) + 1 <= max_files,
                    f"--drivers-dir exceeds file count limit ({max_files})",
                )
                try:
                    ffd = os.open(
                        name,
                        os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK,
                        dir_fd=dir_fd,
                    )
                except OSError as exc:
                    raise StageError(
                        f"failed to open driver file '{name}': {exc.strerror}"
                    ) from exc
                try:
                    fst = os.fstat(ffd)
                    require(stat.S_ISREG(fst.st_mode), f"driver entry '{name}' is not a regular file")
                    require(
                        fst.st_dev == est.st_dev and fst.st_ino == est.st_ino,
                        f"driver file '{name}' changed during traversal",
                    )
                    require(
                        total_bytes + fst.st_size <= max_bytes,
                        f"--drivers-dir exceeds total byte limit ({max_bytes})",
                    )
                    h = hashlib.sha256()
                    read_total = 0
                    while True:
                        chunk = os.read(ffd, 65536)
                        if not chunk:
                            break
                        h.update(chunk)
                        read_total += len(chunk)
                    require(read_total == fst.st_size, f"driver file '{name}' changed while reading")
                    total_bytes += read_total
                    staged_files.append(
                        StagedFile(
                            guest_rel=guest_rel,
                            size=read_total,
                            sha256=h.hexdigest(),
                            host_path=child_host,
                        )
                    )
                finally:
                    os.close(ffd)
            else:
                raise StageError(f"unsupported special file inside --drivers-dir: '{name}'")

    try:
        root_fd = os.open(root, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_NONBLOCK)
    except OSError as exc:
        raise StageError(f"failed to open --drivers-dir: {exc.strerror}") from exc
    try:
        fst = os.fstat(root_fd)
        require(stat.S_ISDIR(fst.st_mode), "--drivers-dir must be a directory")
        require(
            fst.st_dev == lst.st_dev and fst.st_ino == lst.st_ino,
            "--drivers-dir changed during open",
        )
        walk_dir(root_fd, root_real, [TARGET_ROOT_DIR, *drivers_subdir_parts])
    finally:
        os.close(root_fd)

    require(len(staged_files) > 0, "--drivers-dir must contain at least one regular file")
    return root_real, dirs_to_create, staged_files


def resolve_backend(explicit: Optional[str]) -> Path:
    candidate: Optional[str] = explicit or os.environ.get("G7NTFS_BIN")
    if not candidate:
        which_path = shutil.which("g7ntfs")
        if which_path:
            candidate = which_path
    require(
        bool(candidate),
        "g7ntfs backend not found; pass --backend PATH or set G7NTFS_BIN "
        "(build with build_backend.sh into a private directory outside Git)",
    )
    path = validate_cli_path_string(candidate, "--backend")
    try:
        st = os.stat(path)
    except OSError as exc:
        raise StageError(f"cannot access g7ntfs backend: {exc.strerror}") from exc
    require(stat.S_ISREG(st.st_mode) and os.access(path, os.X_OK), "g7ntfs backend must be an executable regular file")
    return path.resolve(strict=True)


def run_backend(backend: Path, args: Sequence[str]) -> dict:
    proc = subprocess.run(
        [str(backend), *args],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=False,
    )
    if proc.returncode != 0:
        detail = proc.stderr.decode("utf-8", errors="replace").strip()
        raise StageError(detail or f"g7ntfs exited with code {proc.returncode}")
    try:
        return json.loads(proc.stdout.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise StageError(f"g7ntfs produced invalid JSON output: {exc}") from exc


def hash_fd_full_and_outside(
    fd: int, image_size: int, part_offset: int, part_len: int
) -> Tuple[str, str]:
    full = hashlib.sha256()
    outside = hashlib.sha256()
    part_end = part_offset + part_len
    pos = 0
    while pos < image_size:
        want = min(COPY_CHUNK_BYTES, image_size - pos)
        buf = os.pread(fd, want, pos)
        require(len(buf) == want, "unexpected short read while hashing image")
        full.update(buf)
        chunk_end = pos + len(buf)
        if pos < part_offset:
            outside.update(buf[: min(len(buf), part_offset - pos)])
        if chunk_end > part_end:
            start_in_buf = max(0, part_end - pos)
            outside.update(buf[start_in_buf:])
        pos = chunk_end
    return full.hexdigest(), outside.hexdigest()


def copy_and_hash_source(
    src_fd: int, dst_path: Path, image_size: int, part_offset: int, part_len: int
) -> Tuple[str, str]:
    full = hashlib.sha256()
    outside = hashlib.sha256()
    part_end = part_offset + part_len

    dst_fd = os.open(dst_path, os.O_RDWR | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
    try:
        # The target is new and empty. Preserve all-zero extents without
        # allocating the entire guest disk on the host, including its tail.
        os.ftruncate(dst_fd, image_size)
        zeros = bytes(COPY_CHUNK_BYTES)
        pos = 0
        while pos < image_size:
            want = min(COPY_CHUNK_BYTES, image_size - pos)
            buf = os.pread(src_fd, want, pos)
            require(len(buf) == want, "source truncated while copying")
            if buf != zeros[:want]:
                view = memoryview(buf)
                written = 0
                while written < len(buf):
                    n = os.pwrite(dst_fd, view[written:], pos + written)
                    require(n > 0, "short write while copying source")
                    written += n
            full.update(buf)
            chunk_end = pos + len(buf)
            if pos < part_offset:
                outside.update(buf[: min(len(buf), part_offset - pos)])
            if chunk_end > part_end:
                start_in_buf = max(0, part_end - pos)
                outside.update(buf[start_in_buf:])
            pos = chunk_end
        # Verify no extra trailing bytes appeared on source.
        require(len(os.pread(src_fd, 1, image_size)) == 0, "source grew while copying")
        os.fsync(dst_fd)
        verify_full, verify_outside = hash_fd_full_and_outside(
            dst_fd, image_size, part_offset, part_len
        )
        src_full = full.hexdigest()
        src_outside = outside.hexdigest()
        require(verify_full == src_full and verify_outside == src_outside, "copy verification mismatch")
        return src_full, src_outside
    finally:
        os.close(dst_fd)


def write_manifest(path: Path, dirs: Sequence[str], files: Sequence[StagedFile]) -> None:
    chunks: List[bytes] = []
    for d in dirs:
        chunks.append(b"D\x00" + d.encode("utf-8") + b"\x00")
    for f in files:
        chunks.append(
            b"F\x00"
            + f.guest_rel.encode("utf-8")
            + b"\x00"
            + str(f.size).encode("ascii")
            + b"\x00"
            + f.sha256.encode("ascii")
            + b"\x00"
            + str(f.host_path).encode("utf-8")
            + b"\x00"
        )
    data = b"".join(chunks)
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
    try:
        view = memoryview(data)
        written = 0
        while written < len(data):
            n = os.write(fd, view[written:])
            require(n > 0, "failed writing manifest")
            written += n
        os.fsync(fd)
    finally:
        os.close(fd)


def publish_json_file(target: Path, payload: dict) -> None:
    text = (json.dumps(payload, indent=2, sort_keys=True) + "\n").encode("utf-8")
    with tempfile.TemporaryDirectory(prefix=".g7rcpt-", dir=target.parent) as tmp:
        stage = Path(tmp) / "receipt.json"
        fd = os.open(stage, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
        try:
            os.write(fd, text)
            os.fsync(fd)
        finally:
            os.close(fd)
        os.chmod(stage, 0o400)
        os.link(stage, target)


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="stage.py",
        description=(
            "Inject C:\\Glass7\\RUN.CMD and a driver folder into a fresh private copy "
            "of a powered-off MBR active NTFS system.raw without mounting or sudo."
        ),
    )
    parser.add_argument(
        "--source",
        required=True,
        help="Path to powered-off MBR active NTFS system.raw (read-only, never modified)",
    )
    parser.add_argument(
        "--output",
        help="New private output image path outside Git (required unless --inspect-only)",
    )
    parser.add_argument(
        "--run-cmd",
        help="Path to host batch file to inject as C:\\Glass7\\RUN.CMD",
    )
    parser.add_argument(
        "--drivers-dir",
        help="Path to host directory of driver files to inject under C:\\Glass7\\<drivers-subdir>",
    )
    parser.add_argument(
        "--drivers-subdir",
        default="drivers",
        help="Relative destination folder under C:\\Glass7 (default: drivers)",
    )
    parser.add_argument(
        "--receipt",
        help="Optional new private JSON receipt output path outside Git (contains no private host paths)",
    )
    parser.add_argument(
        "--backend",
        help="Path to compiled g7ntfs binary (defaults to $G7NTFS_BIN or PATH lookup)",
    )
    parser.add_argument(
        "--require-windows",
        action="store_true",
        help="Require \\Windows directory on the active NTFS partition",
    )
    parser.add_argument(
        "--require-readonly-source",
        action="store_true",
        help="Fail closed if --source has any write permission bits set",
    )
    parser.add_argument(
        "--writable-output",
        action="store_true",
        help="Publish staged output with mode 0600 instead of default read-only 0400",
    )
    parser.add_argument(
        "--max-driver-files",
        type=int,
        default=DEFAULT_MAX_DRIVER_FILES,
        help=f"Safety cap on regular files in --drivers-dir (default: {DEFAULT_MAX_DRIVER_FILES})",
    )
    parser.add_argument(
        "--max-driver-bytes",
        type=int,
        default=DEFAULT_MAX_DRIVER_BYTES,
        help=f"Safety cap on total bytes in --drivers-dir (default: {DEFAULT_MAX_DRIVER_BYTES})",
    )
    parser.add_argument(
        "--inspect-only",
        action="store_true",
        help="Validate MBR, NTFS geometry, and clean state on --source without copying or writing",
    )
    return parser


def main(argv: Optional[Sequence[str]] = None) -> int:
    os.umask(0o077)
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    try:
        require(args.max_driver_files >= 1, "--max-driver-files must be >= 1")
        require(args.max_driver_bytes >= 1, "--max-driver-bytes must be >= 1")

        backend = resolve_backend(args.backend)
        source_path = validate_cli_path_string(args.source, "--source")
        src_fd, src_stat, src_real = open_regular_readonly(source_path, "--source")
        try:
            if args.require_readonly_source:
                require(
                    not (src_stat.st_mode & 0o222),
                    "--source must be read-only when --require-readonly-source is set",
                )
            check_no_posix_write_lock(src_fd, "--source")
            part = parse_and_validate_mbr(src_fd, src_stat.st_size)
            geom = parse_and_validate_ntfs_vbr(src_fd, part)

            if args.inspect_only:
                inspect_args = [
                    "inspect",
                    "--image",
                    str(src_real),
                    "--offset",
                    str(part.offset_bytes),
                    "--length",
                    str(part.length_bytes),
                    "--target-dir",
                    TARGET_ROOT_DIR,
                ]
                if args.require_windows:
                    inspect_args.append("--require-windows")
                ntfs_info = run_backend(backend, inspect_args)
                report = {
                    "schema": "glass7.stage.inspect.v1",
                    "image_bytes": src_stat.st_size,
                    "active_partition": {
                        "index": part.index,
                        "type": f"0x{part.part_type:02x}",
                        "lba_start": part.lba_start,
                        "lba_count": part.lba_count,
                        "offset_bytes": part.offset_bytes,
                        "length_bytes": part.length_bytes,
                    },
                    "ntfs_vbr": {
                        "bytes_per_sector": geom.bytes_per_sector,
                        "sectors_per_cluster": geom.sectors_per_cluster,
                        "cluster_size": geom.cluster_size,
                        "total_sectors": geom.total_sectors,
                    },
                    "ntfs": ntfs_info,
                }
                print(json.dumps(report, indent=2, sort_keys=True))
                return 0

            require(bool(args.output), "--output is required unless --inspect-only is set")
            require(bool(args.run_cmd), "--run-cmd is required unless --inspect-only is set")
            require(bool(args.drivers_dir), "--drivers-dir is required unless --inspect-only is set")

            drivers_subdir_parts = validate_drivers_subdir(args.drivers_subdir)
            out_real = validate_new_private_output(Path(args.output), "--output")
            receipt_real: Optional[Path] = None
            if args.receipt:
                receipt_real = validate_new_private_output(Path(args.receipt), "--receipt")
                require(receipt_real != out_real, "--receipt must not alias --output")

            run_cmd_file = scan_run_cmd(Path(args.run_cmd))
            drivers_root_real, dirs_to_create, driver_files = scan_drivers_dir(
                Path(args.drivers_dir),
                drivers_subdir_parts,
                args.max_driver_files,
                args.max_driver_bytes,
            )

            # Reject output/receipt aliasing any input file or descending into drivers dir.
            for label, target in (("--output", out_real), ("--receipt", receipt_real)):
                if target is None:
                    continue
                require(target != src_real, f"{label} must not alias --source")
                require(target != run_cmd_file.host_path, f"{label} must not alias --run-cmd")
                require(
                    target != drivers_root_real and drivers_root_real not in target.parents,
                    f"{label} must not be inside --drivers-dir",
                )

            all_files = [run_cmd_file, *driver_files]

            with tempfile.TemporaryDirectory(prefix=".g7stage-", dir=out_real.parent) as tmp_str:
                tmp_dir = Path(tmp_str)
                os.chmod(tmp_dir, 0o700)
                work_img = tmp_dir / "work.raw"
                manifest_path = tmp_dir / "manifest.bin"
                snapshot_path = tmp_dir / "snapshot.bin"

                write_manifest(manifest_path, dirs_to_create, all_files)

                # Fail fast on clean NTFS state, file collisions (no overwrite),
                # reparse/EFS dir safety, and free space BEFORE copying source image.
                preflight_args = [
                    "preflight",
                    "--image",
                    str(src_real),
                    "--offset",
                    str(part.offset_bytes),
                    "--length",
                    str(part.length_bytes),
                    "--manifest",
                    str(manifest_path),
                    "--snapshot",
                    str(snapshot_path),
                ]
                if args.require_windows:
                    preflight_args.append("--require-windows")
                ntfs_info = run_backend(backend, preflight_args)

                source_sha256, outside_before_sha256 = copy_and_hash_source(
                    src_fd, work_img, src_stat.st_size, part.offset_bytes, part.length_bytes
                )

                inject_args = [
                    "inject",
                    "--image",
                    str(work_img),
                    "--offset",
                    str(part.offset_bytes),
                    "--length",
                    str(part.length_bytes),
                    "--manifest",
                    str(manifest_path),
                ]
                if args.require_windows:
                    inject_args.append("--require-windows")
                inject_summary = run_backend(backend, inject_args)

                # Verify post-injection geometry, exact size, and out-of-partition immutability.
                work_fd = os.open(work_img, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
                try:
                    wst = os.fstat(work_fd)
                    require(wst.st_size == src_stat.st_size, "staged image size changed unexpectedly")
                    part_after = parse_and_validate_mbr(work_fd, wst.st_size)
                    require(part_after == part, "MBR partition layout changed during staging")
                    geom_after = parse_and_validate_ntfs_vbr(work_fd, part_after)
                    require(geom_after == geom, "NTFS VBR geometry changed during staging")
                    output_sha256, outside_after_sha256 = hash_fd_full_and_outside(
                        work_fd, wst.st_size, part.offset_bytes, part.length_bytes
                    )
                    require(
                        outside_after_sha256 == outside_before_sha256,
                        "bytes outside active NTFS partition were modified",
                    )
                finally:
                    os.close(work_fd)

                # Independent read-only NTFS mount, SHA-256 readback, and pre-existing preservation check.
                verify_args = [
                    "verify",
                    "--image",
                    str(work_img),
                    "--offset",
                    str(part.offset_bytes),
                    "--length",
                    str(part.length_bytes),
                    "--manifest",
                    str(manifest_path),
                    "--snapshot",
                    str(snapshot_path),
                ]
                if args.require_windows:
                    verify_args.append("--require-windows")
                verify_summary = run_backend(backend, verify_args)
                require(verify_summary.get("verified") is True, "NTFS readback verification failed")
                require(
                    verify_summary.get("preexisting_entries_verified")
                    == ntfs_info.get("preexisting_entries"),
                    "pre-existing entry preservation count mismatch",
                )

                # Re-verify original source was never modified or concurrently changed.
                src_lstat_after = os.lstat(source_path)
                src_fstat_after = os.fstat(src_fd)
                require(
                    src_lstat_after.st_dev == src_stat.st_dev
                    and src_lstat_after.st_ino == src_stat.st_ino
                    and src_lstat_after.st_size == src_stat.st_size
                    and src_lstat_after.st_mtime_ns == src_stat.st_mtime_ns
                    and src_fstat_after.st_size == src_stat.st_size
                    and src_fstat_after.st_mtime_ns == src_stat.st_mtime_ns,
                    "source image metadata changed during staging; aborting publish",
                )
                src_sha_after, _ = hash_fd_full_and_outside(
                    src_fd, src_stat.st_size, part.offset_bytes, part.length_bytes
                )
                require(
                    src_sha_after == source_sha256,
                    "source image contents changed during staging; aborting publish",
                )

                # Publish atomically with private permissions; os.link never overwrites.
                out_mode = 0o600 if args.writable_output else 0o400
                os.chmod(work_img, out_mode)
                try:
                    os.link(work_img, out_real)
                except FileExistsError as exc:
                    raise StageError("--output appeared concurrently; refusing to overwrite") from exc

            receipt = {
                "schema": "glass7.stage.receipt.v1",
                "image_bytes": src_stat.st_size,
                "source_sha256": source_sha256,
                "output_sha256": output_sha256,
                "output_mode": oct(out_mode),
                "active_partition": {
                    "index": part.index,
                    "type": f"0x{part.part_type:02x}",
                    "lba_start": part.lba_start,
                    "lba_count": part.lba_count,
                    "offset_bytes": part.offset_bytes,
                    "length_bytes": part.length_bytes,
                },
                "ntfs": {
                    "major": ntfs_info["ntfs_major"],
                    "minor": ntfs_info["ntfs_minor"],
                    "cluster_size": geom.cluster_size,
                    "has_windows": ntfs_info["has_windows"],
                    "clean": True,
                },
                "checks": {
                    "original_preserved": True,
                    "outside_partition_preserved": True,
                    "readback_verified": True,
                    "dirs_created": inject_summary["dirs_created"],
                    "dirs_reused": inject_summary["dirs_reused"],
                    "preexisting_entries_preserved": verify_summary[
                        "preexisting_entries_verified"
                    ],
                    "files_written": inject_summary["files_written"],
                    "bytes_written": inject_summary["bytes_written"],
                },
                "staged_dirs": ["C:\\" + d.replace("/", "\\") for d in dirs_to_create],
                "staged_files": {
                    f.guest_win_path: {"size": f.size, "sha256": f.sha256}
                    for f in all_files
                },
            }

            if receipt_real is not None:
                publish_json_file(receipt_real, receipt)

            print(json.dumps(receipt, indent=2, sort_keys=True))
            return 0
        finally:
            os.close(src_fd)
    except StageError as exc:
        print(f"stage.py: error: {exc}", file=sys.stderr)
        return 1
    except OSError as exc:
        print(f"stage.py: os error: {exc.strerror or exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
