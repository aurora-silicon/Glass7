"""Produce a new sparse disposable BIOS test image, never open an existing disk."""
from pathlib import Path
import argparse
import hashlib
import os
import subprocess
import tempfile

if __name__ == "__main__":
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        mbr = Path(tmp) / "check.mbr"
        subprocess.run(["nasm", "-f", "bin", Path(__file__).with_name("check.asm"),
                        "-o", mbr], check=True)
        with args.out.open("xb") as disk:
            disk.write(mbr.read_bytes())
            disk.truncate(24 << 30)
            for offset, tag in [(-2, b"G7L-"), (-1, b"G7LO"), (0, b"G7HI"), (1, b"G7H+")]:
                disk.seek((4 << 30) + offset * 512)
                disk.write(tag)
            disk.seek((24 << 30) - 512)
            disk.write(b"G7TL")
        print("MBR sha256", hashlib.sha256(mbr.read_bytes()).hexdigest())
