#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Operator-directed Glass7 J516c one-boot radio join launcher wrapper.

Standalone Glass7 port of MIT boot_join.py using firmware/radio/join_transfer.py.
Validates the private Glass7 run directory, firmware digest, 5-ANS-OFF storage
policy, wireless DART handoff define, DHCP-only / readonly / no-upload overlay
receipt, serve inventory (including 80-byte zero placeholder g9join.buf), and
operator-supplied Keychain helper permissions before delegating to the launcher
with the pinned one-shot Aura HvXfer transfer subclass.

Never reads Keychain or credentials directly, disables core dumps, and fails
closed on any policy mismatch.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import runpy
import sys

# Pin firmware/radio/join_transfer.py, never any user network credentials.
TRANSFER_SHA256 = "5a31a61c5dfbda821579c86c47d6b63ba8d14f3d1e7972de4de9ac653be947db"

STORAGE_DEFINES = {
    "BLD_*_NTASI_ENABLE_ANS",
    "BLD_*_NTASI_ANS_DXE_BRINGUP",
    "BLD_*_NTASI_ANS_PRESERVE_FOR_OS",
    "BLD_*_NTASI_ANS_PUBLISH_ACPI",
    "BLD_*_NTASI_ANS_PUBLISH_BLOCK_IO",
}


def digest(path: Path) -> str:
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def preflight(args: argparse.Namespace) -> Path:
    cfg = json.loads(args.profile.read_bytes())
    folder = args.profile.parent
    overlay = json.loads((folder / "overlay.json").read_bytes())
    host = overlay["host"]
    build = json.loads((folder / "manifest.json").read_bytes())
    serves = Path(cfg["xfer"]["serve_dir"])
    identity_log = args.identity_log if args.identity_log else (folder / "identity-after.log")

    inputs = json.loads((folder / "inputs.json").read_bytes())
    ans_false = {k for k, v in build["defines"].items() if v == "FALSE"}
    if (
        overlay.get("schema") != "glass7.firmware.radio.v1"
        or not folder.is_absolute() or folder.stat().st_mode & 0o077
        or folder.stat().st_uid != os.getuid() or folder.is_symlink()
        or args.out != folder / "boot" or args.out.exists() or args.out.is_symlink()
        or (folder / "join-attempted").exists()
        or Path(cfg["mu"]["path"]) != folder / "mu.fd"
        or build["defines"].get("BLD_*_AURORA_CSM_ENABLE") != "TRUE"
        or cfg.get("target") != {"model": "Mac15,9", "chip_id": "0x6031"}
        or build.get("device") != "j516c"
        or not STORAGE_DEFINES <= ans_false
        or build["defines"].get("BLD_*_NTASI_ENABLE_WIRELESS_DART_HANDOFF") != "1"
        or cfg["xfer"].get("inbox")
        or host.get("uploads_enabled") is not False
        or host.get("captures_enabled") is not False
        or host.get("dhcp_only_datapath") is not True
        or host.get("boot_join") is not True
        or host.get("readonly_control") is not True
        or host.get("nic") not in ("e1000", "pcnet")
        or args.device != os.environ["AURADEVICE"]
        or args.guest_serial_device != args.device[:-1] + "3"
        or not identity_log.is_file()
        or "Live target: Mac15,9 0x6031 0x46" not in identity_log.read_text().splitlines()
        or args.sha256 != cfg["mu"]["sha256"]
        or args.sha256 != build["firmware"]["sha256"]
        or args.sha256 != digest(Path(cfg["mu"]["path"]))
        or args.sha256 != json.loads((folder / "validate.json").read_bytes())["combined_sha256"]
    ):
        raise ValueError("boot policy")

    if serves != folder / "serve" or serves.is_symlink() or not serves.is_dir():
        raise ValueError("transfer policy")

    present = {p.name for p in serves.iterdir()}
    required = {"tpmtfw-j516c.bin", "j516wifi.bin", "g9join.buf"}
    allowed_media = {"glass7.hdd", "glass7.iso"}
    if (
        not required <= present
        or not (present - required) <= allowed_media
        or len(present & allowed_media) != 1
        or set(inputs) != present
        or any(p.is_symlink() or not p.is_file() for p in serves.iterdir())
        or any(p.stat().st_mode & 0o222 or digest(p) != inputs[p.name] for p in serves.iterdir())
        or (serves / "g9join.buf").stat().st_size != 80
        or (serves / "g9join.buf").read_bytes() != bytes(80)
        or digest(serves / "j516wifi.bin") != overlay["firmware_package"]["package_sha256"]
        or not args.helper.is_absolute()
        or args.helper.is_symlink()
        or not args.helper.is_file()
        or not os.access(args.helper, os.X_OK)
        or args.helper.stat().st_uid != os.getuid()
        or args.helper.stat().st_mode & 0o077
    ):
        raise ValueError("transfer policy")
    return serves


def parse_args(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("helper", type=Path, help="owner-only executable providing boot-pipe")
    parser.add_argument("sha256", help="expected sealed Mu firmware .fd SHA-256")
    parser.add_argument("launcher", type=Path, help="host Aura boot launcher script")
    parser.add_argument("--profile", type=Path, required=True, help="run profile.json")
    parser.add_argument("--device", required=True, help="Aura proxy serial device ($AURADEVICE)")
    parser.add_argument("--guest-serial-device", required=True, help="guest COM1 serial device")
    parser.add_argument("--out", type=Path, required=True, help="boot output directory")
    parser.add_argument("--identity-log", type=Path, help="optional identity log path (default: <run>/identity-after.log)")
    parser.add_argument("action", choices=["boot"])
    return parser.parse_args(argv)


def main(argv=None):
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    args = parse_args(argv)
    source = Path(__file__).resolve().with_name("join_transfer.py")
    try:
        serves = preflight(args)
        if digest(source) != TRANSFER_SHA256:
            raise ValueError("transfer source")
    except (ValueError, OSError, KeyError, TypeError):
        raise SystemExit("Glass7 J516c one-boot join preflight refused") from None

    (args.profile.parent / "join-attempted").touch(mode=0o600, exist_ok=False)
    from aura.hv import xfer

    transfer = runpy.run_path(str(source))
    xfer.XferHostDevice = transfer["pinned_transfer"](serves, args.helper)
    sys.argv = [
        str(args.launcher),
        "--profile",
        str(args.profile),
        "--device",
        args.device,
        "--guest-serial-device",
        args.guest_serial_device,
        "--out",
        str(args.out),
        "boot",
    ]
    runpy.run_path(str(args.launcher), run_name="__main__")


if __name__ == "__main__":
    main()
