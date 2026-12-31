"""Bind the private, persistent Mu build and the J516c trackpad firmware to Aura."""
import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

import profiles

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/lab"))
from session import CSM, PIN, TRACKPAD_SHA256, digest


def header(args):
    fd = args.manifest.with_name("MACBOOKPRO16M3MAX_EFI.fd")
    if any(p.is_symlink() or not p.is_file() for p in (args.manifest, args.trackpad, fd)):
        raise ValueError("regular files required")
    meta = json.loads(args.manifest.read_bytes())
    flags = meta["defines"]
    if (meta["device"] != "j516c" or meta["source"]["commit"] != PIN or
            flags.get("BLD_*_AURORA_CSM_ENABLE") != "TRUE" or
            flags.get("BLD_*_NTASI_ENABLE_WIRELESS_DART_HANDOFF") not in ("0", "FALSE") or
            [v for k, v in flags.items() if "_ANS_" in k or k.endswith("_ANS")] != ["FALSE"] * 5):
        raise ValueError("require the pinned offline J516c CSM build with wireless and all five ANS options off")
    if args.out.resolve().is_relative_to(ROOT):
        raise ValueError("use a private build outside the source tree")
    with tempfile.TemporaryDirectory(dir=args.out.parent) as temp:
        base = Path(temp) / "composed"
        prepare = [sys.executable, "-B", ROOT / "firmware/prepare.py", "--source",
                   args.source, "--out", base, "--smp-jit", "--cpus", "16", "--persistent"]
        prepare.extend(profiles.flags(args))
        if args.wddm_irq:
            prepare.append("--wddm-irq")
        subprocess.run(prepare, check=True)
        for source in (base / "overlay").iterdir():
            if digest(source) != digest(args.build_tree / CSM / source.name):
                raise ValueError(f"Mu build differs in {source.name}")
    image, touch = fd.read_bytes(), args.trackpad.read_bytes()
    if sha256(image).hexdigest() != meta["firmware"]["sha256"] or sha256(touch).hexdigest() != TRACKPAD_SHA256:
        raise ValueError("firmware digest mismatch")
    with args.out.open("x") as dst:
        if args.agx_present or args.agx_triangle:
            dst.write("#define G7_AGX_PRESENT\n")
        if args.live_status:
            dst.write("#define G7_LIVE_STATUS\n")
        if args.live_control:
            dst.write("#define G7_LIVE_CONTROL\n")
        if args.trial_capture:
            dst.write("#define G7_TRIAL_CAPTURE\n")
        if args.trial_console:
            dst.write("#define G7_TRIAL_CONSOLE\n")
        dst.write(f"#define G7_MU_BYTES {len(image)}\n")
        dst.write("static const u8 g7_mu_sha[] = {" + ",".join(map(str, sha256(image).digest())) + "};\n")
        dst.write("static const u8 g7_touch[] = {\n")
        for pos in range(0, len(touch), 32):
            dst.write(",".join(map(str, touch[pos:pos + 32])) + ",\n")
        dst.write("};\n")


if __name__ == "__main__":
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("manifest", "source", "build-tree", "trackpad", "out"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--trial-capture", action="store_true",
                        help="private development boot only, retain the last 64 KiB of guest UART")
    parser.add_argument("--wddm-irq", action="store_true",
                        help="verify the experimental VGA IRQ profile for a RAM-only driver trial")
    profiles.add_options(parser)
    args = parser.parse_args()
    profiles.validate_options(parser, args)
    if args.wddm_irq and not (args.trial_console and args.trial_capture):
        parser.error("--wddm-irq requires --trial-console and --trial-capture")
    if args.live_status and args.trial_capture:
        parser.error("--live-status excludes --trial-capture")
    if args.trial_timing and not (args.trial_capture or args.live_status):
        parser.error("--trial-timing requires --trial-capture")
    header(args)
