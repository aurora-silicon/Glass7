"""Bind the private, persistent Mu build and target trackpad firmware to Aura."""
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
sys.path.insert(0, str(ROOT / "firmware"))
from prepare import CSM, DEFAULT_TARGET, PIN, load_target, resolve_firmware_fd
from session import TRACKPAD_SHA256, digest


def header(args):
    board = load_target(getattr(args, "target", DEFAULT_TARGET))
    if args.manifest.is_symlink() or not args.manifest.is_file():
        raise ValueError("regular files required")
    meta = json.loads(args.manifest.read_bytes())
    fd = resolve_firmware_fd(args.manifest, meta, board)
    need_trackpad = board.get("trackpad_firmware") is not None
    if need_trackpad and args.trackpad is None:
        raise ValueError(f"--trackpad is required for target {board['slug']!r}")
    check_paths = [args.manifest, fd]
    if args.trackpad is not None:
        check_paths.append(args.trackpad)
    if any(p.is_symlink() or not p.is_file() for p in check_paths):
        raise ValueError("regular files required")
    flags = meta["defines"]
    if (meta["device"] != board["mu_device"] or meta["source"]["commit"] != board["mu_pin"] or
            flags.get("BLD_*_AURORA_CSM_ENABLE") != "TRUE" or
            flags.get("BLD_*_NTASI_ENABLE_WIRELESS_DART_HANDOFF") not in ("0", "FALSE") or
            [v for k, v in flags.items() if "_ANS_" in k or k.endswith("_ANS")] != ["FALSE"] * 5):
        raise ValueError(
            f"require the pinned offline {board['display_name']} CSM build with wireless and all five ANS options off"
        )
    if args.out.resolve().is_relative_to(ROOT):
        raise ValueError("use a private build outside the source tree")
    with tempfile.TemporaryDirectory(dir=args.out.parent) as temp:
        base = Path(temp) / "composed"
        prepare = [sys.executable, "-B", ROOT / "firmware/prepare.py", "--source",
                   args.source, "--out", base, "--smp-jit", "--cpus",
                   str(board["default_physical_cpus"]), "--persistent"]
        prepare.extend(profiles.flags(args))
        if args.wddm_irq:
            prepare.append("--wddm-irq")
        subprocess.run(prepare, check=True)
        for source in (base / "overlay").iterdir():
            if digest(source) != digest(args.build_tree / CSM / source.name):
                raise ValueError(f"Mu build differs in {source.name}")
    image = fd.read_bytes()
    if sha256(image).hexdigest() != meta["firmware"]["sha256"]:
        raise ValueError("firmware digest mismatch")
    touch = args.trackpad.read_bytes() if args.trackpad is not None else b""
    expected_tp_sha = (board.get("trackpad_sha256")
                       or (TRACKPAD_SHA256 if board["slug"] == DEFAULT_TARGET else None))
    if args.trackpad is not None and expected_tp_sha is not None:
        if sha256(touch).hexdigest() != expected_tp_sha:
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
        if touch:
            dst.write("static const u8 g7_touch[] = {\n")
            for pos in range(0, len(touch), 32):
                dst.write(",".join(map(str, touch[pos:pos + 32])) + ",\n")
            dst.write("};\n")
        else:
            dst.write("#define G7_NO_TRACKPAD_FW 1\n")
            dst.write("static const u8 g7_touch[] = {0};\n")


if __name__ == "__main__":
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("manifest", "source", "build-tree", "out"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--trackpad", type=Path,
                        help="target dockchannel-mtp trackpad firmware (required for J516c and dockchannel-mtp targets)")
    parser.add_argument("--target", default=DEFAULT_TARGET,
                        help="target Apple Silicon board slug (loads targets/boards/<slug>.json when present; default j516c)")
    parser.add_argument("--trial-capture", action="store_true",
                        help="private development boot only, retain the last 64 KiB of guest UART")
    parser.add_argument("--wddm-irq", action="store_true",
                        help="verify the experimental VGA IRQ profile for a RAM-only trial or installed --live-status desktop")
    profiles.add_options(parser)
    args = parser.parse_args()
    try:
        board = load_target(args.target)
    except ValueError as exc:
        parser.error(str(exc))
    if board.get("trackpad_firmware") is not None and args.trackpad is None:
        parser.error(f"--trackpad is required for target {board['slug']!r}")
    profiles.validate_options(parser, args)
    if args.wddm_irq and not ((args.trial_console and args.trial_capture) or args.live_status):
        parser.error("--wddm-irq requires --trial-console --trial-capture or --live-status")
    if args.live_status and args.trial_capture:
        parser.error("--live-status excludes --trial-capture")
    if args.trial_timing and not (args.trial_capture or args.live_status):
        parser.error("--trial-timing requires --trial-capture")
    header(args)
