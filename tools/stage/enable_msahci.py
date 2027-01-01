#!/usr/bin/env python3
"""Offline Windows SYSTEM registry hive modifier to enable boot-start AHCI
(Services\\msahci\\Start = 0, or storahci on Win8.1+) without root/mount/FUSE.

Matches Glass7 tools/stage fail-closed conventions:
- Pure Python 3 stdlib (zero external tools required; optional hivexsh cross-check).
- Never touches /dev/*, refuses symlinks, refuses POSIX write-locked files,
  refuses dirty hives (Sequence1 != Sequence2) or invalid regf checksums,
  and refuses output/backup/receipt paths inside Git repositories.
- Exact in-place 4-byte REG_DWORD mutation (never resizes or relocates hbin cells),
  synchronized Sequence1/Sequence2 bump, exact Microsoft regf header checksum
  recomputation, full backup + rollback support, and independent read-back
  verification of Start == 0.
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

REGF_MAGIC = b"regf"
HBIN_MAGIC = b"hbin"
REGF_HEADER_SIZE = 0x1000
REGF_CHECKSUM_OFF = 0x1FC
REGF_MIN_HIVE_SIZE = 0x2000
REGF_MAX_HIVE_SIZE = 256 * 1024 * 1024  # 256 MiB safety cap
REG_DWORD = 4
REG_DWORD_BIG_ENDIAN = 5
INVALID_OFFSET = 0xFFFFFFFF


class HiveError(RuntimeError):
    """Fail-closed registry hive staging error."""


def require(condition: bool, message: str) -> None:
    if not condition:
        raise HiveError(message)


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
    if platform.system() != "Darwin":
        return
    req = struct.pack("qqihh", 0, 0, 0, fcntl.F_RDLCK, os.SEEK_SET)
    try:
        res = fcntl.fcntl(fd, fcntl.F_GETLK, req)
    except OSError as exc:
        raise HiveError(f"failed to probe lock state on {label}: {exc.strerror}") from exc
    _start, _len, pid, l_type, _whence = struct.unpack("qqihh", res)
    require(
        l_type == fcntl.F_UNLCK,
        f"{label} appears locked by another process (pid {pid}); refuse to modify active hive",
    )


def open_regular_readonly(path: Path, label: str) -> Tuple[int, os.stat_result, Path]:
    validate_cli_path_string(str(path), label)
    try:
        lst = os.lstat(path)
    except OSError as exc:
        raise HiveError(f"cannot access {label}: {exc.strerror}") from exc
    require(not stat.S_ISLNK(lst.st_mode), f"{label} must not be a symlink")
    require(stat.S_ISREG(lst.st_mode), f"{label} must be a regular file")

    parent_real = path.parent.resolve(strict=True)
    resolved = parent_real / path.name
    reject_dev_path(path, resolved, label)

    try:
        fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    except OSError as exc:
        raise HiveError(f"cannot open {label}: {exc.strerror}") from exc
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


def validate_parent_private_dir(path: Path, label: str) -> Path:
    parent = path.parent if str(path.parent) else Path(".")
    try:
        pst_l = os.lstat(parent)
    except OSError as exc:
        raise HiveError(f"{label} parent directory does not exist: {exc.strerror}") from exc
    require(not stat.S_ISLNK(pst_l.st_mode), f"{label} parent directory must not be a symlink")
    require(stat.S_ISDIR(pst_l.st_mode), f"{label} parent must be a directory")

    parent_real = parent.resolve(strict=True)
    pst = os.stat(parent_real)
    require(stat.S_ISDIR(pst.st_mode), f"{label} parent must be a directory")
    require(not (pst.st_mode & 0o002), f"{label} parent directory must not be world-writable")
    require(pst.st_uid == os.getuid(), f"{label} parent directory must be owned by current user")
    require(
        not is_inside_git_repo(parent_real),
        f"{label} must be outside any Git repository",
    )
    resolved = parent_real / path.name
    reject_dev_path(path, resolved, label)
    return resolved


def validate_new_private_output(path: Path, label: str) -> Path:
    validate_cli_path_string(str(path), label)
    require(path.name not in ("", ".", ".."), f"{label} must name a file")
    require(not os.path.lexists(path), f"{label} already exists; refusing to overwrite")
    resolved = validate_parent_private_dir(path, label)
    require(not os.path.lexists(resolved), f"{label} already exists; refusing to overwrite")
    return resolved


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def read_all_fd(fd: int, expected_size: int, label: str) -> bytes:
    require(
        REGF_MIN_HIVE_SIZE <= expected_size <= REGF_MAX_HIVE_SIZE,
        f"{label} size ({expected_size} B) outside safe hive bounds "
        f"[{REGF_MIN_HIVE_SIZE}, {REGF_MAX_HIVE_SIZE}]",
    )
    chunks: List[bytes] = []
    remaining = expected_size
    os.lseek(fd, 0, os.SEEK_SET)
    while remaining > 0:
        buf = os.read(fd, min(remaining, 1 << 20))
        if not buf:
            break
        chunks.append(buf)
        remaining -= len(buf)
    data = b"".join(chunks)
    require(len(data) == expected_size, f"short read on {label}")
    return data


def compute_regf_checksum(header_512: bytes) -> int:
    """Compute exact Windows regf base-block XOR checksum over bytes [0x000..0x1FC)."""
    require(len(header_512) >= 0x200, "regf header shorter than 512 bytes")
    xor_val = 0
    for word in struct.unpack_from("<127I", header_512, 0):
        xor_val ^= word
    if xor_val == 0xFFFFFFFF:
        return 0xFFFFFFFE
    if xor_val == 0:
        return 1
    return xor_val


@dataclasses.dataclass(frozen=True)
class RegfHeader:
    seq1: int
    seq2: int
    major: int
    minor: int
    file_type: int
    file_format: int
    root_cell_off: int
    hbins_size: int
    checksum: int


@dataclasses.dataclass(frozen=True)
class DwordValueLoc:
    name: str
    value: int
    file_offset: int
    inline: bool


class RegfHive:
    """Strict read/in-place-DWORD parser for Windows NT regf registry hives."""

    def __init__(self, data: bytes) -> None:
        self.buf = bytearray(data)
        self.header = self._parse_and_validate_header()
        self._validate_hbins()

    def _parse_and_validate_header(self) -> RegfHeader:
        require(len(self.buf) >= REGF_MIN_HIVE_SIZE, "hive too small (< 8 KiB)")
        require(self.buf[0:4] == REGF_MAGIC, "invalid regf magic signature")
        seq1, seq2 = struct.unpack_from("<II", self.buf, 0x04)
        major, minor, ftype, ffmt = struct.unpack_from("<IIII", self.buf, 0x14)
        root_off, hbins_size = struct.unpack_from("<II", self.buf, 0x24)
        stored_csum = struct.unpack_from("<I", self.buf, REGF_CHECKSUM_OFF)[0]
        calc_csum = compute_regf_checksum(bytes(self.buf[:0x200]))

        require(
            stored_csum == calc_csum,
            f"regf header checksum mismatch (stored=0x{stored_csum:08x}, expected=0x{calc_csum:08x})",
        )
        require(
            seq1 == seq2,
            f"hive is dirty/unclean (Sequence1={seq1} != Sequence2={seq2}); "
            "refusing to modify hive with uncommitted transaction logs",
        )
        require(major == 1 and 3 <= minor <= 6, f"unsupported regf version {major}.{minor}")
        require(ftype == 0 and ffmt == 1, f"unsupported regf type/format ({ftype}/{ffmt})")
        require(
            hbins_size >= REGF_HEADER_SIZE
            and (hbins_size % REGF_HEADER_SIZE) == 0
            and REGF_HEADER_SIZE + hbins_size <= len(self.buf),
            f"invalid HiveBinsDataSize (0x{hbins_size:x}) for file length 0x{len(self.buf):x}",
        )
        require(root_off < hbins_size, f"RootCellOffset 0x{root_off:x} out of hbin bounds")
        return RegfHeader(
            seq1=seq1,
            seq2=seq2,
            major=major,
            minor=minor,
            file_type=ftype,
            file_format=ffmt,
            root_cell_off=root_off,
            hbins_size=hbins_size,
            checksum=stored_csum,
        )

    def _validate_hbins(self) -> None:
        pos = 0
        limit = self.header.hbins_size
        while pos < limit:
            file_off = REGF_HEADER_SIZE + pos
            require(
                self.buf[file_off : file_off + 4] == HBIN_MAGIC,
                f"missing hbin signature at hbin offset 0x{pos:x}",
            )
            bin_off, bin_size = struct.unpack_from("<II", self.buf, file_off + 4)
            require(
                bin_off == pos,
                f"hbin offset mismatch at 0x{pos:x} (header says 0x{bin_off:x})",
            )
            require(
                bin_size >= REGF_HEADER_SIZE
                and (bin_size % REGF_HEADER_SIZE) == 0
                and pos + bin_size <= limit,
                f"invalid hbin size 0x{bin_size:x} at 0x{pos:x}",
            )
            pos += bin_size

    def _get_cell(self, cell_off: int) -> Tuple[int, int]:
        """Return (file_offset_of_payload, payload_size) for an allocated hbin cell."""
        require(
            cell_off != INVALID_OFFSET and (cell_off & 7) == 0 and cell_off + 8 <= self.header.hbins_size,
            f"cell offset 0x{cell_off:x} out of bounds or unaligned",
        )
        file_off = REGF_HEADER_SIZE + cell_off
        raw_size = struct.unpack_from("<i", self.buf, file_off)[0]
        require(raw_size < 0, f"cell at 0x{cell_off:x} is unallocated (size={raw_size})")
        cell_size = -raw_size
        require(
            cell_size >= 8 and cell_off + cell_size <= self.header.hbins_size,
            f"cell size {cell_size} at 0x{cell_off:x} exceeds hbin bounds",
        )
        return file_off + 4, cell_size - 4

    def _decode_name(self, raw: bytes, compressed_ascii: bool) -> str:
        if compressed_ascii:
            return raw.decode("latin-1")
        require((len(raw) % 2) == 0, "odd-length UTF-16LE registry name")
        return raw.decode("utf-16-le")

    def _parse_nk(self, cell_off: int) -> Tuple[str, int, int, int, int]:
        """Return (name, subkey_count, subkeys_list_off, value_count, values_list_off)."""
        off, size = self._get_cell(cell_off)
        require(size >= 0x4C, f"nk cell at 0x{cell_off:x} too small ({size})")
        require(self.buf[off : off + 2] == b"nk", f"expected 'nk' cell at 0x{cell_off:x}")
        flags = struct.unpack_from("<H", self.buf, off + 0x02)[0]
        subkey_count = struct.unpack_from("<I", self.buf, off + 0x14)[0]
        subkeys_off = struct.unpack_from("<I", self.buf, off + 0x1C)[0]
        value_count = struct.unpack_from("<I", self.buf, off + 0x24)[0]
        values_off = struct.unpack_from("<I", self.buf, off + 0x28)[0]
        name_len = struct.unpack_from("<H", self.buf, off + 0x48)[0]
        require(0x4C + name_len <= size, f"nk name overflows cell at 0x{cell_off:x}")
        name = self._decode_name(bytes(self.buf[off + 0x4C : off + 0x4C + name_len]), bool(flags & 0x0020))
        return name, subkey_count, subkeys_off, value_count, values_off

    def _iter_subkey_offsets(self, list_off: int, depth: int = 0) -> List[int]:
        if list_off == INVALID_OFFSET:
            return []
        require(depth < 8, "subkey list recursion limit exceeded")
        off, size = self._get_cell(list_off)
        require(size >= 4, f"subkey list cell at 0x{list_off:x} too small")
        sig = bytes(self.buf[off : off + 2])
        count = struct.unpack_from("<H", self.buf, off + 2)[0]
        result: List[int] = []
        if sig in (b"lf", b"lh"):
            require(4 + count * 8 <= size, f"{sig!r} list overflows cell at 0x{list_off:x}")
            for i in range(count):
                sub_off = struct.unpack_from("<I", self.buf, off + 4 + i * 8)[0]
                result.append(sub_off)
        elif sig == b"li":
            require(4 + count * 4 <= size, f"'li' list overflows cell at 0x{list_off:x}")
            for i in range(count):
                sub_off = struct.unpack_from("<I", self.buf, off + 4 + i * 4)[0]
                result.append(sub_off)
        elif sig == b"ri":
            require(4 + count * 4 <= size, f"'ri' list overflows cell at 0x{list_off:x}")
            for i in range(count):
                sub_list = struct.unpack_from("<I", self.buf, off + 4 + i * 4)[0]
                result.extend(self._iter_subkey_offsets(sub_list, depth + 1))
        else:
            raise HiveError(f"unsupported subkey list signature {sig!r} at 0x{list_off:x}")
        return result

    def list_subkeys(self, key_cell_off: int) -> Dict[str, int]:
        _name, sub_cnt, sub_off, _vc, _vo = self._parse_nk(key_cell_off)
        if sub_cnt == 0 or sub_off == INVALID_OFFSET:
            return {}
        offsets = self._iter_subkey_offsets(sub_off)
        out: Dict[str, int] = {}
        for child_off in offsets:
            child_name, *_ = self._parse_nk(child_off)
            out[child_name] = child_off
        return out

    def find_key(self, components: Sequence[str]) -> Optional[int]:
        cur = self.header.root_cell_off
        for comp in components:
            target = comp.lower()
            children = self.list_subkeys(cur)
            found = None
            for child_name, child_off in children.items():
                if child_name.lower() == target:
                    found = child_off
                    break
            if found is None:
                return None
            cur = found
        return cur

    def find_dword_value(self, key_cell_off: int, value_name: str) -> Optional[DwordValueLoc]:
        _name, _sc, _so, val_cnt, val_list_off = self._parse_nk(key_cell_off)
        if val_cnt == 0 or val_list_off == INVALID_OFFSET:
            return None
        list_off, list_size = self._get_cell(val_list_off)
        require(val_cnt * 4 <= list_size, f"value list overflows cell at 0x{val_list_off:x}")
        target = value_name.lower()
        for i in range(val_cnt):
            vk_cell_off = struct.unpack_from("<I", self.buf, list_off + i * 4)[0]
            vk_off, vk_size = self._get_cell(vk_cell_off)
            require(vk_size >= 0x14, f"vk cell at 0x{vk_cell_off:x} too small")
            require(self.buf[vk_off : vk_off + 2] == b"vk", f"expected 'vk' cell at 0x{vk_cell_off:x}")
            name_len = struct.unpack_from("<H", self.buf, vk_off + 0x02)[0]
            data_len_raw = struct.unpack_from("<I", self.buf, vk_off + 0x04)[0]
            data_off_or_val = struct.unpack_from("<I", self.buf, vk_off + 0x08)[0]
            data_type = struct.unpack_from("<I", self.buf, vk_off + 0x0C)[0]
            flags = struct.unpack_from("<H", self.buf, vk_off + 0x10)[0]
            require(0x14 + name_len <= vk_size, f"vk name overflows cell at 0x{vk_cell_off:x}")
            vname = self._decode_name(bytes(self.buf[vk_off + 0x14 : vk_off + 0x14 + name_len]), bool(flags & 0x0001))
            if vname.lower() != target:
                continue
            require(
                data_type == REG_DWORD,
                f"value '{vname}' has type {data_type}, expected REG_DWORD ({REG_DWORD})",
            )
            inline = bool(data_len_raw & 0x80000000)
            actual_len = data_len_raw & 0x7FFFFFFF
            require(actual_len == 4, f"REG_DWORD '{vname}' has unexpected length {actual_len}")
            if inline:
                return DwordValueLoc(
                    name=vname,
                    value=data_off_or_val,
                    file_offset=vk_off + 0x08,
                    inline=True,
                )
            data_file_off, data_cell_size = self._get_cell(data_off_or_val)
            require(data_cell_size >= 4, f"REG_DWORD data cell at 0x{data_off_or_val:x} too small")
            val = struct.unpack_from("<I", self.buf, data_file_off)[0]
            return DwordValueLoc(
                name=vname,
                value=val,
                file_offset=data_file_off,
                inline=False,
            )
        return None

    def set_dword_in_place(self, loc: DwordValueLoc, new_value: int) -> None:
        require(0 <= new_value <= 0xFFFFFFFF, "DWORD value out of range")
        struct.pack_into("<I", self.buf, loc.file_offset, new_value)

    def finalize_header(self) -> Tuple[int, int]:
        """Synchronize Sequence1/Sequence2 (+1) and recompute exact regf checksum."""
        new_seq = (self.header.seq1 + 1) & 0xFFFFFFFF
        struct.pack_into("<II", self.buf, 0x04, new_seq, new_seq)
        new_csum = compute_regf_checksum(bytes(self.buf[:0x200]))
        struct.pack_into("<I", self.buf, REGF_CHECKSUM_OFF, new_csum)
        self.header = self._parse_and_validate_header()
        return new_seq, new_csum


def resolve_control_sets(hive: RegfHive, explicit_cs: Optional[int], all_sets: bool) -> Tuple[int, List[str]]:
    select_off = hive.find_key(["Select"])
    require(select_off is not None, "SYSTEM hive missing 'Select' key")
    cur_val = hive.find_dword_value(select_off, "Current")
    require(cur_val is not None, "SYSTEM hive missing 'Select\\Current' DWORD")
    current_idx = cur_val.value
    require(1 <= current_idx <= 999, f"unexpected Select\\Current value {current_idx}")

    if explicit_cs is not None:
        require(1 <= explicit_cs <= 999, f"invalid --control-set {explicit_cs}")
        name = f"ControlSet{explicit_cs:03d}"
        require(hive.find_key([name]) is not None, f"requested control set '{name}' not found")
        return current_idx, [name]

    if all_sets:
        root_kids = hive.list_subkeys(hive.header.root_cell_off)
        sets = sorted(
            k for k in root_kids if k.lower().startswith("controlset") and len(k) == 13 and k[10:].isdigit()
        )
        require(bool(sets), "no ControlSetNNN keys found in SYSTEM hive")
        return current_idx, sets

    active_name = f"ControlSet{current_idx:03d}"
    require(hive.find_key([active_name]) is not None, f"active control set '{active_name}' not found")
    return current_idx, [active_name]


def resolve_driver_name(hive: RegfHive, control_set: str, driver_opt: str) -> str:
    if driver_opt != "auto":
        require(
            hive.find_key([control_set, "Services", driver_opt]) is not None,
            f"service key '{control_set}\\Services\\{driver_opt}' not found in hive",
        )
        return driver_opt
    for cand in ("msahci", "storahci"):
        if hive.find_key([control_set, "Services", cand]) is not None:
            return cand
    raise HiveError(f"neither Services\\msahci nor Services\\storahci found under {control_set}")


def verify_with_hivexsh(hive_path: Path, control_set: str, driver: str, expected_start: int) -> bool:
    hivexsh = shutil.which("hivexsh")
    if not hivexsh:
        raise HiveError("--verify-hivex requested, but 'hivexsh' is not installed on PATH")
    script = f"cd {control_set}\\Services\\{driver}\nlsval\nlsval Start\n"
    proc = subprocess.run(
        [hivexsh, str(hive_path)],
        input=script,
        capture_output=True,
        text=True,
        check=False,
    )
    require(proc.returncode == 0, f"hivexsh failed (rc={proc.returncode}): {proc.stderr.strip()}")
    lines = [ln.strip() for ln in proc.stdout.splitlines() if ln.strip()]
    expected_typed = f'"start"=dword:{expected_start:08x}'
    has_typed = any(ln.lower() == expected_typed for ln in lines)
    has_scalar = bool(lines) and lines[-1] == str(expected_start)
    require(
        has_typed and has_scalar,
        f"hivexsh readback mismatch: expected {expected_typed!r} and {str(expected_start)!r} in {lines!r}",
    )
    return True


def write_private_file_atomic(target: Path, data: bytes, mode: int, overwrite: bool) -> None:
    tmp_dir = target.parent
    fd, tmp_name = tempfile.mkstemp(prefix=".g7hive-", dir=tmp_dir)
    tmp_path = Path(tmp_name)
    try:
        os.fchmod(fd, mode)
        view = memoryview(data)
        written = 0
        while written < len(data):
            n = os.write(fd, view[written : written + (1 << 20)])
            require(n > 0, "short write while staging hive")
            written += n
        if platform.system() == "Darwin":
            try:
                fcntl.fcntl(fd, fcntl.F_FULLFSYNC, 0)
            except OSError:
                os.fsync(fd)
        else:
            os.fsync(fd)
        os.close(fd)
        fd = -1
        if overwrite:
            os.replace(tmp_path, target)
        else:
            os.link(tmp_path, target)
            os.unlink(tmp_path)
    except Exception:
        if fd >= 0:
            os.close(fd)
        try:
            tmp_path.unlink(missing_ok=True)
        except OSError:
            pass
        raise


def publish_json_file(target: Path, payload: dict) -> None:
    raw = (json.dumps(payload, indent=2, sort_keys=True) + "\n").encode("utf-8")
    write_private_file_atomic(target, raw, 0o400, overwrite=False)


def do_rollback(hive_path: Path, backup_path: Path, receipt_path: Optional[Path]) -> dict:
    bak_fd, bak_stat, bak_real = open_regular_readonly(backup_path, "--backup")
    try:
        check_no_posix_write_lock(bak_fd, "--backup")
        bak_bytes = read_all_fd(bak_fd, bak_stat.st_size, "--backup")
    finally:
        os.close(bak_fd)

    # Validate backup itself is a clean, valid regf hive before restoring!
    bak_hive = RegfHive(bak_bytes)
    bak_sha = sha256_bytes(bak_bytes)

    target_real = validate_parent_private_dir(hive_path, "--hive")
    if os.path.lexists(hive_path):
        h_fd, _h_st, h_real = open_regular_readonly(hive_path, "--hive")
        try:
            check_no_posix_write_lock(h_fd, "--hive")
        finally:
            os.close(h_fd)
        require(h_real != bak_real, "--backup must not alias --hive")
        target_real = h_real

    write_private_file_atomic(target_real, bak_bytes, 0o600, overwrite=True)

    # Independent read-back verification after rollback.
    v_fd, v_st, _ = open_regular_readonly(target_real, "--hive (post-rollback)")
    try:
        restored_bytes = read_all_fd(v_fd, v_st.st_size, "--hive (post-rollback)")
    finally:
        os.close(v_fd)
    restored_sha = sha256_bytes(restored_bytes)
    require(restored_sha == bak_sha, "post-rollback SHA-256 mismatch")

    receipt = {
        "schema": "glass7.stage.enable_msahci.rollback.v1",
        "hive_bytes": len(restored_bytes),
        "backup_sha256": bak_sha,
        "restored_sha256": restored_sha,
        "sequence": bak_hive.header.seq1,
        "checksum": f"0x{bak_hive.header.checksum:08x}",
        "rollback_verified": True,
    }
    if receipt_path is not None:
        rec_real = validate_new_private_output(receipt_path, "--receipt")
        publish_json_file(rec_real, receipt)
    return receipt


def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        description=(
            "Offline Windows SYSTEM registry hive editor: set Services\\msahci\\Start = 0 "
            "(boot-start) with backup, rollback, and independent read-back verification."
        )
    )
    p.add_argument("--hive", required=True, help="Path to offline Windows SYSTEM registry hive")
    mode = p.add_mutually_exclusive_group()
    mode.add_argument("--inspect-only", action="store_true", help="Read-only inspection of hive & msahci Start value")
    mode.add_argument("--output", help="Write modified hive to a new private file (source left untouched)")
    mode.add_argument(
        "--in-place",
        action="store_true",
        help="Modify --hive atomically in place after writing a verified --backup copy",
    )
    mode.add_argument(
        "--rollback",
        action="store_true",
        help="Restore --hive bit-for-bit from --backup and verify SHA-256",
    )
    p.add_argument("--backup", help="Backup file path (required for --in-place and --rollback)")
    p.add_argument("--receipt", help="Write sanitized JSON receipt to a new private file outside Git")
    p.add_argument(
        "--driver",
        choices=("msahci", "storahci", "auto"),
        default="msahci",
        help="AHCI service key to set Start=0 (default: msahci; use auto or storahci for Win8.1+)",
    )
    p.add_argument("--control-set", type=int, help="Explicit ControlSet number (default: Select\\Current)")
    p.add_argument("--all-control-sets", action="store_true", help="Update all ControlSetNNN keys in hive")
    p.add_argument("--target-start", type=int, default=0, help="Target Start DWORD value (default: 0 = BOOT_START)")
    p.add_argument("--writable-output", action="store_true", help="Publish --output with mode 0600 instead of 0400")
    p.add_argument(
        "--verify-hivex",
        action="store_true",
        help="Cross-verify modified hive read-back using external hivexsh",
    )
    return p


def main(argv: Optional[Sequence[str]] = None) -> int:
    os.umask(0o077)
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    try:
        hive_arg = validate_cli_path_string(args.hive, "--hive")
        receipt_arg = validate_cli_path_string(args.receipt, "--receipt") if args.receipt else None

        if args.rollback:
            require(bool(args.backup), "--rollback requires --backup")
            backup_arg = validate_cli_path_string(args.backup, "--backup")
            receipt = do_rollback(hive_arg, backup_arg, receipt_arg)
            print(json.dumps(receipt, indent=2, sort_keys=True))
            return 0

        require(0 <= args.target_start <= 4, "--target-start must be in 0..4 (0 = SERVICE_BOOT_START)")

        src_fd, src_stat, src_real = open_regular_readonly(hive_arg, "--hive")
        try:
            check_no_posix_write_lock(src_fd, "--hive")
            src_bytes = read_all_fd(src_fd, src_stat.st_size, "--hive")
            src_sha = sha256_bytes(src_bytes)
            hive = RegfHive(src_bytes)
            current_cs, control_sets = resolve_control_sets(hive, args.control_set, args.all_control_sets)

            if args.inspect_only:
                services: Dict[str, dict] = {}
                for cs in control_sets:
                    drv = resolve_driver_name(hive, cs, args.driver)
                    svc_off = hive.find_key([cs, "Services", drv])
                    assert svc_off is not None
                    start_loc = hive.find_dword_value(svc_off, "Start")
                    require(start_loc is not None, f"{cs}\\Services\\{drv}\\Start DWORD not found")
                    entry: Dict[str, object] = {
                        "driver": drv,
                        "start": start_loc.value,
                        "inline": start_loc.inline,
                        "file_offset": f"0x{start_loc.file_offset:x}",
                    }
                    so_off = hive.find_key([cs, "Services", drv, "StartOverride"])
                    if so_off is not None:
                        so_loc = hive.find_dword_value(so_off, "0")
                        if so_loc is not None:
                            entry["start_override_0"] = so_loc.value
                    services[cs] = entry
                report = {
                    "schema": "glass7.stage.enable_msahci.inspect.v1",
                    "hive_bytes": len(src_bytes),
                    "hive_sha256": src_sha,
                    "regf_version": f"{hive.header.major}.{hive.header.minor}",
                    "sequence": hive.header.seq1,
                    "checksum": f"0x{hive.header.checksum:08x}",
                    "clean": True,
                    "select_current": current_cs,
                    "services": services,
                }
                print(json.dumps(report, indent=2, sort_keys=True))
                return 0

            require(
                bool(args.output) or args.in_place,
                "specify --output PATH, --in-place --backup PATH, --inspect-only, or --rollback",
            )

            out_real: Optional[Path] = None
            bak_real: Optional[Path] = None
            rec_real: Optional[Path] = None

            if args.output:
                out_real = validate_new_private_output(validate_cli_path_string(args.output, "--output"), "--output")
                require(out_real != src_real, "--output must not alias --hive")
            if args.in_place:
                require(bool(args.backup), "--in-place requires --backup PATH")
                # Also ensure --hive parent itself is safe (not inside Git repo, owned, non-world-writable).
                validate_parent_private_dir(hive_arg, "--hive")
                bak_real = validate_new_private_output(validate_cli_path_string(args.backup, "--backup"), "--backup")
                require(bak_real != src_real, "--backup must not alias --hive")
            elif args.backup:
                bak_real = validate_new_private_output(validate_cli_path_string(args.backup, "--backup"), "--backup")
                require(bak_real != src_real, "--backup must not alias --hive")
                if out_real is not None:
                    require(bak_real != out_real, "--backup must not alias --output")

            if receipt_arg is not None:
                rec_real = validate_new_private_output(receipt_arg, "--receipt")
                for forbidden in (src_real, out_real, bak_real):
                    if forbidden is not None:
                        require(rec_real != forbidden, "--receipt must not alias input/output/backup")

            seq_before = hive.header.seq1
            csum_before = hive.header.checksum
            changes: Dict[str, dict] = {}
            any_mutated = False

            for cs in control_sets:
                drv = resolve_driver_name(hive, cs, args.driver)
                svc_off = hive.find_key([cs, "Services", drv])
                assert svc_off is not None
                start_loc = hive.find_dword_value(svc_off, "Start")
                require(start_loc is not None, f"{cs}\\Services\\{drv}\\Start DWORD not found")
                prev_start = start_loc.value
                if prev_start != args.target_start:
                    hive.set_dword_in_place(start_loc, args.target_start)
                    any_mutated = True

                cs_rec: Dict[str, object] = {
                    "driver": drv,
                    "previous_start": prev_start,
                    "target_start": args.target_start,
                    "inline": start_loc.inline,
                }
                so_off = hive.find_key([cs, "Services", drv, "StartOverride"])
                if so_off is not None:
                    so_loc = hive.find_dword_value(so_off, "0")
                    if so_loc is not None:
                        cs_rec["previous_start_override_0"] = so_loc.value
                        if so_loc.value != args.target_start:
                            hive.set_dword_in_place(so_loc, args.target_start)
                            any_mutated = True
                        cs_rec["target_start_override_0"] = args.target_start
                changes[cs] = cs_rec

            if any_mutated:
                seq_after, csum_after = hive.finalize_header()
            else:
                seq_after, csum_after = seq_before, csum_before

            out_bytes = bytes(hive.buf)
            out_sha = sha256_bytes(out_bytes)
            require(len(out_bytes) == len(src_bytes), "in-place hive size changed unexpectedly")

            # Write backup first (and verify its SHA-256 matches source!) if requested.
            backup_sha: Optional[str] = None
            if bak_real is not None:
                write_private_file_atomic(bak_real, src_bytes, 0o400, overwrite=False)
                b_fd, b_st, _ = open_regular_readonly(bak_real, "--backup (verify)")
                try:
                    b_check = read_all_fd(b_fd, b_st.st_size, "--backup (verify)")
                finally:
                    os.close(b_fd)
                backup_sha = sha256_bytes(b_check)
                require(backup_sha == src_sha, "backup SHA-256 verification failed")

            # Publish target hive (either new --output or atomic --in-place with rollback guard).
            target_path = src_real if args.in_place else out_real
            assert target_path is not None
            out_mode = 0o600 if (args.in_place or args.writable_output) else 0o400

            try:
                write_private_file_atomic(target_path, out_bytes, out_mode, overwrite=args.in_place)

                # Independent read-back verification from disk!
                v_fd, v_st, _ = open_regular_readonly(target_path, "modified hive (readback)")
                try:
                    rb_bytes = read_all_fd(v_fd, v_st.st_size, "modified hive (readback)")
                finally:
                    os.close(v_fd)
                require(sha256_bytes(rb_bytes) == out_sha, "readback SHA-256 mismatch")

                rb_hive = RegfHive(rb_bytes)
                require(rb_hive.header.seq1 == seq_after, "readback sequence mismatch")
                require(rb_hive.header.checksum == csum_after, "readback checksum mismatch")

                hivex_ok = False
                for cs, rec in changes.items():
                    drv = str(rec["driver"])
                    svc_off = rb_hive.find_key([cs, "Services", drv])
                    require(svc_off is not None, f"readback lost key {cs}\\Services\\{drv}")
                    st_loc = rb_hive.find_dword_value(svc_off, "Start")
                    require(
                        st_loc is not None and st_loc.value == args.target_start,
                        f"readback failed: {cs}\\Services\\{drv}\\Start != {args.target_start}",
                    )
                    if "target_start_override_0" in rec:
                        so_off = rb_hive.find_key([cs, "Services", drv, "StartOverride"])
                        require(so_off is not None, f"readback lost StartOverride under {drv}")
                        so_loc = rb_hive.find_dword_value(so_off, "0")
                        require(
                            so_loc is not None and so_loc.value == args.target_start,
                            f"readback failed: StartOverride\\0 != {args.target_start}",
                        )
                    if args.verify_hivex:
                        hivex_ok = verify_with_hivexsh(target_path, cs, drv, args.target_start)
            except Exception:
                # Automatic rollback on any verification failure during --in-place!
                if args.in_place and bak_real is not None:
                    try:
                        write_private_file_atomic(target_path, src_bytes, 0o600, overwrite=True)
                    except Exception:
                        pass
                elif out_real is not None:
                    try:
                        out_real.unlink(missing_ok=True)
                    except OSError:
                        pass
                raise

            # If copy-on-write (--output), confirm source hive was untouched!
            source_preserved = True
            if not args.in_place:
                src_after = read_all_fd(src_fd, src_stat.st_size, "--hive (post-check)")
                require(sha256_bytes(src_after) == src_sha, "source hive changed during staging")

            receipt = {
                "schema": "glass7.stage.enable_msahci.v1",
                "mode": "in_place" if args.in_place else "copy",
                "hive_bytes": len(out_bytes),
                "source_sha256": src_sha,
                "output_sha256": out_sha,
                "backup_sha256": backup_sha,
                "output_mode": oct(out_mode),
                "regf_version": f"{rb_hive.header.major}.{rb_hive.header.minor}",
                "sequence_before": seq_before,
                "sequence_after": seq_after,
                "checksum_before": f"0x{csum_before:08x}",
                "checksum_after": f"0x{csum_after:08x}",
                "select_current": current_cs,
                "mutated": any_mutated,
                "changes": changes,
                "checks": {
                    "clean_hive_verified": True,
                    "checksum_verified": True,
                    "readback_verified": True,
                    "hivex_verified": hivex_ok,
                    "source_preserved": source_preserved if not args.in_place else False,
                    "backup_verified": backup_sha is not None,
                },
            }
            if rec_real is not None:
                publish_json_file(rec_real, receipt)

            print(json.dumps(receipt, indent=2, sort_keys=True))
            return 0
        finally:
            os.close(src_fd)
    except HiveError as exc:
        print(f"enable_msahci.py: error: {exc}", file=sys.stderr)
        return 1
    except OSError as exc:
        print(f"enable_msahci.py: os error: {exc.strerror or exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
