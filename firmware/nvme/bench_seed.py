"""Encode a small disposable guest delta, bound to an existing Glass7 seal."""
import argparse
from hashlib import sha256
import os
from pathlib import Path
import struct

from bind import IMAGE, SECTOR, require

LINE = 65536
UNIT = 512


def array(name, data):
    rows = [",".join(map(str, data[i:i+32])) for i in range(0, len(data), 32)]
    return "static const u8 " + name + "[] = {\n" + ",\n".join(rows) + "\n};\n"


def generate(base, bench, seal_file, output, chunks=None, sparse=False):
    require(not sparse or chunks is not None, "sparse pages require external chunks")
    pages = []
    for path, size in ((base, IMAGE), (bench, IMAGE), (seal_file, SECTOR)):
        require(not path.is_symlink() and path.is_file() and path.stat().st_size == size,
                "expected regular inputs with exact sizes")
    require(not ((base.stat().st_mode | bench.stat().st_mode) & 0o222), "read-only images required")
    require(not output.resolve().is_relative_to(Path(__file__).resolve().parents[2]),
            "keep the seed outside the repository")
    seal = seal_file.read_bytes()
    require(struct.unpack_from("<8sII", seal) == (b"G7NVME01", SECTOR, 256) and
            struct.unpack_from("<Q", seal, 24)[0] == IMAGE, "invalid seal")
    if chunks is not None:
        require(not chunks.exists() and not chunks.resolve().is_relative_to(
            Path(__file__).resolve().parents[2]), "choose a fresh private seed directory")
    original, seeded, changed = sha256(), sha256(), sha256()
    data, indices = bytearray(), []
    with base.open("rb") as a, bench.open("rb") as b:
        for offset in range(0, IMAGE, LINE):
            old, new = a.read(LINE), b.read(LINE)
            require(len(old) == len(new) == LINE, "short disk read")
            original.update(old)
            seeded.update(new)
            if old == new:
                continue
            require(offset > 0, "changed boot line")
            if sparse:
                mask = 0
                start = len(data) // 4096
                for i in range(0, LINE, 4096):
                    if old[i:i+4096] != new[i:i+4096]:
                        require(len(data) < 128 << 20, "reserve half the RAM for guest writes")
                        mask |= 1 << (i // 4096)
                        data.extend(new[i:i+4096])
                indices.append(offset // LINE)
                pages.append((start, mask))
                continue
            changed.update(new)
            if chunks is not None:
                require(len(indices) < 2048, "leave at least 128 MiB for RAM writes")
                indices.append(offset // LINE)
                data.extend(new)
                continue
            for i in range(0, LINE, UNIT):
                if old[i:i+UNIT] != new[i:i+UNIT]:
                    indices.append((offset + i) // UNIT)
                    require(len(indices) <= 512, "image delta exceeds 256 KiB")
                    data.extend(new[i:i+UNIT])
    require(indices and original.digest() == seal[48:80], "empty delta or wrong base image")
    if sparse:
        require(len(indices) < 32768, "too many sparse lines")
        data.extend(bytes(-len(data) % LINE))
        changed.update(data)
    os.umask(0o077)
    with output.open("x") as dst:
        dst.write(array("g7_seed_seal", sha256(seal).digest()))
        dst.write(array("g7_seed_hash", changed.digest()))
        if chunks is not None:
            # Read only the paired disposable image. Never export the user's overlay.
            chunks.mkdir(mode=0o700)
            stride = 8 << 20
            for i in range(0, len(data), stride):
                with (chunks / f"G7S{i // stride:02d}.BIN").open("xb") as chunk:
                    chunk.write(data[i:i+stride])
            if sparse:
                dst.write(f"#define G7_SPARSE_SLOTS {len(data) // LINE}U\n")
                dst.write("static const struct { u16 first, mask; } g7_pages[] = {\n")
                for start, mask in pages:
                    dst.write(f"{{{start},0x{mask:04x}}},\n")
                dst.write("};\n")
            dst.write("#define G7_CHUNK_SEED\n")
            dst.write("static const u32 g7_line[] = {\n")
            for i in range(0, len(indices), 16):
                dst.write(",".join(map(str, indices[i:i+16])) + ",\n")
            dst.write("};\n")
            print(f"lines={len(indices)} image_sha256={seeded.hexdigest()}")
            return
        dst.write("static const u32 g7_sector[] = {" + ",".join(map(str, indices)) + "};\n")
        dst.write(array("g7_seed", data))
    print(f"sectors={len(indices)} image_sha256={seeded.hexdigest()}")


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    for key in ("base", "bench", "seal", "out"):
        p.add_argument("--" + key, type=Path, required=True)
    p.add_argument("--chunks", type=Path, help="external RAM seed for a preinstalled lab driver")
    p.add_argument("--sparse", action="store_true", help="pack changed 4 KiB pages in the RAM seed")
    args = p.parse_args()
    generate(args.base, args.bench, args.seal, args.out, args.chunks, args.sparse)
