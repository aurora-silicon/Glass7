"""Bind an offline Windows 7 image to one existing J516c Glass7 GPT slice.

Read ordinary files only. The GPT input concatenates the first six and last
five 4 KiB sectors. Never provision a disk or copy the generated binding into
the source tree.
"""
import argparse
from binascii import crc32
from hashlib import file_digest, sha256
import os
from pathlib import Path
import struct
from uuid import UUID

SECTOR = 4096
IMAGE = 24 << 30
TYPE = UUID("aec21787-c39f-4275-87cc-94c8d14eb9f6").bytes_le


def require(ok, message):
    if not ok:
        raise ValueError(message)


def locate(data):
    require(len(data) == 11 * SECTOR and data[510:512] == b"\x55\xaa" and data[450] == 238,
            "expected 4Kn GPT metadata with a protective MBR")
    last = struct.unpack_from("<Q", data, SECTOR + 32)[0]
    require(11 < last < 1 << 52, "bad disk size")
    table = data[2 * SECTOR:6 * SECTOR]
    require(table == data[6 * SECTOR:10 * SECTOR], "partition tables disagree")
    for slot, current, backup, entries in ((1, 1, last, 2), (10, last, 1, last - 4)):
        header = data[slot * SECTOR:slot * SECTOR + 92]
        magic, rev, size, check, reserved, here, other, low, high, guid, base, n, width, crc = (
            struct.unpack("<8s4I4Q16sQ3I", header))
        require((magic, rev, size, reserved, here, other, low, high, base, n, width) ==
                (b"EFI PART", 65536, 92, 0, current, backup, 6, last - 5, entries, 128, 128),
                "unsupported GPT geometry")
        require(guid != bytes(16) and guid == data[SECTOR + 56:SECTOR + 72] and
                check == crc32(header[:16] + bytes(4) + header[20:]) and crc == crc32(table),
                "bad GPT identity or checksum")
    spans, ids, candidates = [], set(), []
    for kind, uid, start, end, attrs, label in struct.iter_unpack("<16s16sQQQ72s", table):
        if kind == bytes(16):
            continue
        require(6 <= start <= end <= last - 5 and uid != bytes(16) and uid not in ids,
                "invalid or duplicate partition")
        spans.append((start, end))
        ids.add(uid)
        if kind == TYPE:
            require(label == "Glass7".encode("utf-16le").ljust(72, b"\0") and not attrs and
                    start % 256 == 0 and (end - start + 1) * SECTOR == 32 << 30,
                    "expected a 32 GiB aligned Glass7 partition")
            candidates.append((start, end, uid))
    spans.sort()
    require(all(x[1] < y[0] for x, y in zip(spans, spans[1:])), "overlapping partitions")
    require(len(candidates) == 1, "expected exactly one Glass7 partition")
    return *candidates[0], last - 4


def bind(gpt, image, expected, out):
    for path, length in ((gpt, 11 * SECTOR), (image, IMAGE)):
        require(not path.is_symlink() and path.is_file() and path.stat().st_size == length,
                "expected a regular file of the correct size")
    require(not out.resolve().is_relative_to(Path(__file__).resolve().parents[2]),
            "use a private directory outside the repository")
    data = gpt.read_bytes()
    start, end, uid, backup = locate(data)
    with image.open("rb") as src:
        boot = src.read(65536)
        require(boot[510:512] == b"\x55\xaa", "missing guest MBR")
        src.seek(0)
        sha = file_digest(src, "sha256")
    require(sha.hexdigest() == expected, "image digest mismatch")
    seal = struct.pack("<8sIIQQ16s32s32s", b"G7NVME01", SECTOR, 256, start, IMAGE, uid,
                       sha.digest(), sha256(boot).digest()).ljust(SECTOR, b"\0")
    header = (f"#define G7_START {start}ULL\n#define G7_END {end}ULL\n"
              f"#define G7_SIZE {IMAGE}ULL\n#define G7_BACKUP {backup}ULL\n")
    for label, blob in (("primary", data[SECTOR:6 * SECTOR]), ("backup", data[6 * SECTOR:]),
                        ("seal", seal), ("boot", boot)):
        values = ",".join(str(x) for x in sha256(blob).digest())
        header += f"static const u8 g7_{label}[32] = {{{values}}};\n"
    out.mkdir(mode=0o700)
    (out / "g7_private.h").write_text(header)
    (out / "seal.bin").write_bytes(seal)


if __name__ == "__main__":
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("gpt", "image", "out"):
        parser.add_argument("--" + key, type=Path, required=True)
    parser.add_argument("--image-sha256", required=True)
    args = parser.parse_args()
    bind(args.gpt, args.image, args.image_sha256, args.out)
