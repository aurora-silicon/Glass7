"""Stage a disposable J516c session. Does not access the device."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "firmware"))
from prepare import CSM, PHYSICAL_CPUS, PIN, compose, verify

TRACKPAD = "tpmtfw-j516c.bin"
TRACKPAD_SHA256 = "28bddb247d09e69134b733b8e54d77e079904f1d03c841e06f76d4d36339d60f"


def digest(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def agx_profile(folder, source, overlay, base):
    """Regenerate the trusted host integration, keeping the private GPU library local."""
    from agx.compose import MODE_IDS, patch_inf, patch_uefi_host_c

    info = json.loads((folder / "manifest.json").read_bytes())
    mode = info["host"]["mode"]
    if (info["schema"] != "glass7.firmware.agx.v1" or info["mu_pin"] != PIN
            or info["target"]["slug"] != "j516c" or mode not in MODE_IDS
            or info["offline_overlay_input_sha256"] != base):
        raise ValueError("expected the matching offline J516c GPU self-test")
    patch_inf(source / CSM / "AuroraCsm.inf", overlay / "AuroraCsm.inf")
    host = patch_uefi_host_c(overlay / "AuroraCsmUefiHost.c", mode)
    if host != info["host"]:
        raise ValueError("unexpected GPU host policy")
    shutil.copyfile(ROOT / "firmware/agx/host/G7AgxHost.inc", overlay / "G7AgxHost.inc")
    expected = {f.name: digest(f) for f in overlay.iterdir()}
    expected["G7Agx.lib"] = info["agx_library"]["sha256"]
    actual = {}
    for f in (folder / "overlay").iterdir():
        if f.is_symlink() or not f.is_file():
            raise ValueError("unexpected entry in GPU overlay")
        actual[f.name] = digest(f)
    if actual != expected or actual != {k: v["sha256"] for k, v in info["overlay_files"].items()}:
        raise ValueError("GPU overlay mismatch")
    return info, expected


def stage(args):
    profile = json.loads((ROOT / "targets/j516c.json").read_bytes())
    manifest = json.loads(args.manifest.read_bytes())
    defines = manifest["defines"]
    if (manifest["device"] != "j516c" or manifest["source"]["commit"] != PIN
            or defines.get("BLD_*_AURORA_CSM_ENABLE") != "TRUE"
            or [v for k, v in defines.items() if "_ANS_" in k or k.endswith("_ANS")]
            != ["FALSE"] * 5 or profile["xfer"]["inbox"] is not None):
        raise ValueError("require the pinned J516c CSM build with all five ANS options off")
    if args.agx is not None and defines.get("BLD_*_NTASI_ENABLE_WIRELESS_DART_HANDOFF", "0") not in ("0", "FALSE"):
        raise ValueError("build the offline GPU profile with --without wireless")
    if args.image.suffix.lower() == ".iso":
        media = "glass7.iso"
    elif args.image.suffix.lower() == ".raw":
        media = "glass7.hdd"
        size = args.image.stat().st_size
        if not 0 < size <= 32 << 30 or size % 65536:
            raise ValueError("disk must be a multiple of 64 KiB and at most 32 GiB")
    else:
        raise ValueError("only .raw and .iso inputs are supported")
    if (args.smp or args.smp_jit) and (args.radio is not None or media != "glass7.hdd"):
        raise ValueError("SMP requires an offline disk with no radio")
    if args.nvme and (not args.smp_jit or args.cpus != 16 or args.hw_mmu is False
                      or args.image.stat().st_size != 24 << 30):
        raise ValueError("NVMe requires an offline 24 GiB image and the 16-core hardware MMU profile")
    out = args.out.resolve()
    if (out.exists() or args.out.is_symlink() or
            any(out.is_relative_to(p.resolve()) for p in (ROOT, args.source, args.build_tree))):
        raise ValueError("choose a fresh, private output path outside all source trees")
    firmware = args.manifest.with_name("MACBOOKPRO16M3MAX_EFI.fd")
    for src in (firmware, args.image, args.trackpad, args.manifest):
        if not src.is_file() or src.is_symlink():
            raise ValueError("regular files required")
    verify(args.source, "nt5")
    with tempfile.TemporaryDirectory(dir=out.parent) as work:
        tmp = Path(work)
        overlay = tmp / "overlay"
        compose(args.source.resolve(), overlay, interpreter=args.interpreter,
                smp=args.smp, smp_jit=args.smp_jit, cpus=args.cpus, hw_mmu=args.hw_mmu)
        changes = {f.name: digest(f) for f in overlay.iterdir()}
        evidence = changes
        if args.agx is not None:
            evidence, changes = agx_profile(args.agx, args.source.resolve(), overlay, changes)
        if args.radio is not None:
            radio = args.radio
            evidence = json.loads((radio / "manifest.json").read_bytes())
            host = evidence["host"]
            if (evidence["schema"] != "glass7.firmware.radio.v1" or evidence["mu_pin"] != PIN
                    or evidence["offline_overlay_input_sha256"] != changes
                    or defines.get("BLD_*_NTASI_ENABLE_WIRELESS_DART_HANDOFF") != "1"
                    or host.get("boot_join") is not True or host.get("readonly_control") is not True
                    or host.get("captures_enabled") is not False or host.get("uploads_enabled") is not False
                    or host.get("dhcp_only_datapath") is not True or host.get("nic") not in ("e1000", "pcnet")):
                raise ValueError("expected matching, restricted DHCP boot-join composition")
            changes = {name: meta["sha256"] for name, meta in evidence["overlay_files"].items()}
            actual = {f.name: digest(f) for f in (radio / "overlay").iterdir()
                      if f.is_file() and not f.is_symlink()}
            if (changes != actual or not set(evidence["offline_overlay_input_sha256"]) <= changes.keys()
                    or not {"G9Wifi.lib", "G9BootJoin.inc", "G9Lease.inc"} <= changes.keys()):
                raise ValueError("incomplete radio overlay")
        for name, sha in changes.items():
            if digest(args.build_tree / CSM / name) != sha:
                raise ValueError(f"unexpected overlay file {name}")
        shutil.rmtree(overlay)
        shutil.copyfile(firmware, tmp / "mu.fd")
        sha = digest(tmp / "mu.fd")
        if sha != manifest["firmware"]["sha256"]:
            raise ValueError("firmware digest mismatch")
        served = tmp / "serve"
        served.mkdir()
        inputs = {}
        for name, src, expected in [(TRACKPAD, args.trackpad, TRACKPAD_SHA256),
                                    (media, args.image, args.image_sha256)]:
            if args.nvme and name == media:
                # Retain the expected digest without making the source
                # available to the host transfer service, even as a fallback.
                if digest(src) != expected:
                    raise ValueError("NVMe reference digest mismatch")
                (tmp / "disk.json").write_text(json.dumps({media: expected}) + "\n")
                continue
            dst = served / name
            if sys.platform == "darwin":
                subprocess.run(["cp", "-c", src.resolve(), dst], check=True)
            else:
                shutil.copyfile(src, dst)
            dst.chmod(0o400)
            inputs[name] = digest(dst)
            if inputs[name] != expected:
                raise ValueError(f"input digest mismatch for {name}")
        if args.radio is not None:
            package = radio / "j516wifi.bin"
            if package.is_symlink() or not package.is_file():
                raise ValueError("expected a local firmware package")
            shutil.copyfile(package, served / package.name)
            # The host substitutes a single in-memory response before Windows starts.
            (served / "g9join.buf").write_bytes(bytes(80))
            for name in (package.name, "g9join.buf"):
                (served / name).chmod(0o400)
                inputs[name] = digest(served / name)
            if inputs[package.name] != evidence["firmware_package"]["package_sha256"]:
                raise ValueError("radio package mismatch")
        profile["mu"].update(path=str(out / "mu.fd"), sha256=sha)
        profile["xfer"]["serve_dir"] = str(out / "serve")
        for name, data in [("profile", profile), ("inputs", inputs), ("manifest", manifest),
                           ("overlay", evidence)]:
            (tmp / f"{name}.json").write_text(json.dumps(data, indent=2) + "\n")
        if args.cpus:
            smp = {"physical_cpus": args.cpus}
            if "AuroraCsmHwMmu.c" in changes:
                smp.update(hw_mmu=True, serial_exit=True)
            (tmp / "smp.json").write_text(json.dumps(smp) + "\n")
        tmp.rename(out)


if __name__ == "__main__":
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("manifest", "source", "build-tree", "image", "trackpad", "out"):
        parser.add_argument("--" + key, type=Path, required=True)
    parser.add_argument("--image-sha256", required=True)
    parser.add_argument("--nvme", action="store_true",
                        help="use a bound read-only Aura disk and serve only the trackpad firmware")
    variant = parser.add_mutually_exclusive_group()
    variant.add_argument("--radio", type=Path, help="restricted radio composition from firmware/radio/compose.py")
    variant.add_argument("--agx", type=Path, help="offline pre-guest GPU self-test from firmware/agx/compose.py")
    variant.add_argument("--interpreter", action="store_true", help="match the offline single-CPU interpreter build")
    variant.add_argument("--smp", action="store_true", help="match the offline dual-CPU interpreter")
    variant.add_argument("--smp-jit", action="store_true", help="match the offline SMP translator")
    parser.add_argument("--cpus", type=int, choices=PHYSICAL_CPUS,
                        help="match the physical core count passed to prepare.py with --smp-jit")
    parser.add_argument("--hw-mmu", action=argparse.BooleanOptionalAction,
                        help="match preparation (enabled by default with --smp-jit --cpus 16)")
    stage(parser.parse_args())
