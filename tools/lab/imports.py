"""Audit direct named imports against the three supported x64 installation images."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

from receipt import digest, require

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/winpe"))
from build_winpe_iso import TARGETS

INDEX = {"vista": 1, "win7": 3, "win81": 1}
DRIVERS = ("G7.SYS", "G7CTL.EXE", "G7SMC.EXE", "G7REPORT.EXE", "G7WORK.EXE",
           "G7INPUT.EXE", "G7WIFI.EXE", "G7GFX.EXE", "g7net.sys", "g7netbind.exe")


def read(tool, image, option):
    data = subprocess.check_output([tool, "--file-header", option, image], text=True)
    require("IMAGE_FILE_MACHINE_AMD64" in data, "unexpected machine in " + image.name)
    return data


def symbols(tool, file):
    data = read(tool, file, "--coff-imports")
    require("DelayImport {" not in data, "delay imports require separate review")
    result = {}
    for item in re.findall(r"^Import [{]([^}]+)[}]", data, re.M):
        name = re.search(r"Name: (\S+)", item)[1].lower()
        require(re.fullmatch(r"[a-z0-9_.-]+", name), "unexpected library name")
        names = re.findall(r"Symbol: (\S+)", item)
        require(names and not re.search(r"^ +Symbol:\s+\(\d+\)", item, re.M),
                "expected named imports")
        result.setdefault(name, set()).update(names)
    require(result, "no imports found for " + file.name)
    return result


def audit(tool, media, work):
    files = [ROOT / "build/x64" / name for name in DRIVERS] + [ROOT / "build/g7pnp-x64.exe"]
    imports = {p.name: symbols(tool, p) for p in files}
    needed = sorted({dll for table in imports.values() for dll in table})
    report = {"probes": {p.name: digest(p) for p in files}, "versions": {}}
    for target, index in INDEX.items():
        cfg = TARGETS[target]
        iso = media / cfg["iso_name"]
        require(digest(iso) == cfg["expected_sha256"], "media mismatch for " + target)
        with tempfile.TemporaryDirectory(dir=work) as folder:
            subprocess.run(["7z", "e", "-y", "-bd", "-ssc-", "-o" + folder, iso,
                            "sources/install.wim"], stdout=subprocess.DEVNULL, check=True)
            wim, = (p for p in Path(folder).iterdir() if p.name.lower() == "install.wim")
            paths = ["Windows/System32/" + ("drivers/" if n.endswith(".sys") else "") + n
                     for n in needed]
            subprocess.run(["wimlib-imagex", "extract", wim, str(index), *paths,
                            "--dest-dir=" + folder, "--no-acls", "--no-attributes", "--no-globs"],
                           stdout=subprocess.DEVNULL, check=True,
                           env=dict(os.environ, WIMLIB_IMAGEX_IGNORE_CASE="1"))
            extracted = {p.name.lower(): p for p in Path(folder).iterdir()}
            exports = {n: set(re.findall(r"^  Name: (\S+)",
                       read(tool, extracted[n], "--coff-exports"), re.M)) for n in needed}
            missing = sorted((f, dll, sym) for f, imp in imports.items()
                             for dll, names in imp.items() for sym in names - exports[dll])
            report["versions"][target] = dict(index=index, source=iso.name,
                source_sha256=cfg["expected_sha256"], missing=missing, libraries=len(needed),
                symbol_count=sum(len(names) for imp in imports.values() for names in imp.values()))
    return report


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--media-dir", required=True, type=Path)
    parser.add_argument("--llvm", default="llvm-readobj")
    parser.add_argument("--scratch", type=Path)
    args = parser.parse_args()
    result = audit(args.llvm, args.media_dir.resolve(), args.scratch)
    print(json.dumps(result, indent=2))
    raise SystemExit(int(any(v["missing"] for v in result["versions"].values())))
