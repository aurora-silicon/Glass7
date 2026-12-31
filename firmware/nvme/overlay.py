"""Create a private initial map for a NEW Glass7 overlay, using only regular files."""
import argparse
from hashlib import sha256
import os
from pathlib import Path
import struct

LINE = 65536
PAGES = 1024
ENTRIES = 384
IMAGE = 24 << 30
SLOTS = ((8 << 30) - (10 << 20)) // LINE
SECTOR = 4096


def pages(seal):
    if len(seal) != SECTOR or struct.unpack_from("<8sII", seal) != (b"G7NVME01", SECTOR, 256) or (
            struct.unpack_from("<Q", seal, 24)[0] != IMAGE):
        raise ValueError("expected the bound 24 GiB Glass7 seal")
    binding = sha256(seal).digest()
    for i in range(PAGES):
        page = struct.pack("<QI4s32s", 1, i, b"G7C1", binding).ljust(SECTOR - 32, b"\0")
        yield page + sha256(page).digest()


def write_map(seal, output):
    if seal.is_symlink() or not seal.is_file() or seal.stat().st_size != SECTOR:
        raise ValueError("expected a regular seal file")
    if output.resolve().is_relative_to(Path(__file__).resolve().parents[2]):
        raise ValueError("use a private directory outside the repository")
    first = b"".join(pages(seal.read_bytes()))
    with output.open("xb") as dst:
        dst.write(first)
        dst.write(bytes(len(first)))


if __name__ == "__main__":
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--seal", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    write_map(args.seal, args.out)
