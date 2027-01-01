#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Prepare a private x64 D3D lab directory without opening a Windows disk."""
import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
RELEASE = "bf61d2c298690a6c0982f28e582fa4912144deb7ba61b497b77f0780aece30da"
DLL = "77fb907f838b6035b0904620e525a2f5d1a7ca27b5ee1b08ab2e67f941f585b4"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--swiftshader", required=True, type=Path, help="SwiftShader-Release-x64.zip")
    parser.add_argument("--out", required=True, type=Path, help="new private lab directory")
    args = parser.parse_args()
    os.umask(0o077)
    if args.out.resolve().is_relative_to(ROOT):
        parser.error("keep guest binaries outside the repository")
    with args.swiftshader.open("rb") as source:
        if sha256(source.read()).hexdigest() != RELEASE:
            parser.error("unexpected x64 release archive")
        with ZipFile(source) as archive:
            (name,) = [n for n in archive.namelist() if n.endswith("/d3d9.dll")]
            dll = archive.read(name)
    if sha256(dll).hexdigest() != DLL:
        parser.error("unexpected D3D9 DLL")

    # Keep the inbox measurement in a separate directory from the software DLL.
    files = {"D3D/" + name: (ROOT / "build/x64" / name).read_bytes()
             for name in ("G7D3D.EXE", "G7D11.EXE", "G7GLASS.EXE")}
    files["D3D/SW/G7D3D.EXE"] = files["D3D/G7D3D.EXE"]
    files["D3D/SW/d3d9.dll"] = dll
    files["trial.cmd"] = (HERE / "trial.cmd").read_bytes()
    args.out.mkdir(mode=0o700)
    (args.out / "D3D/SW").mkdir(parents=True)
    manifest = {}
    for name, data in files.items():
        with (args.out / name).open("xb") as file:
            file.write(data)
        manifest[name] = sha256(data).hexdigest()
    with (args.out / "manifest.json").open("x") as file:
        json.dump(manifest, file, indent=2)
        file.write("\n")


if __name__ == "__main__":
    main()
