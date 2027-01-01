"""Stage a disposable Apple Silicon session. Does not access the device."""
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
from prepare import (CSM, DEFAULT_TARGET, PHYSICAL_CPUS, PIN, compose,
                     load_target, resolve_firmware_fd, verify)

TRACKPAD = "tpmtfw-j516c.bin"
TRACKPAD_SHA256 = "28bddb247d09e69134b733b8e54d77e079904f1d03c841e06f76d4d36339d60f"


def digest(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def _load_boot_profile(board):
    target_profile = ROOT / "targets" / f"{board['slug']}.json"
    if target_profile.is_file() and not target_profile.is_symlink():
        profile = json.loads(target_profile.read_bytes())
    else:
        profile = json.loads((ROOT / "targets/j516c.json").read_bytes())
        profile["name"] = f"Glass7-{board['slug']}-offline"
        profile["target"] = {
            "chip_id": board["chip_id"],
            "model": board["model"],
        }
        ov = board.get("boot_overrides") or {}
        if isinstance(ov.get("boot"), dict):
            profile.update(ov["boot"])
        elif board.get("trackpad_transport") != "dockchannel-mtp":
            profile["mtp"] = board.get("trackpad_transport") or "disabled"
        if isinstance(ov.get("xfer"), dict):
            for k in ("doorbell", "window_bytes"):
                if k in ov["xfer"]:
                    profile["xfer"][k] = ov["xfer"][k]
        if isinstance(ov.get("reserved_memory"), list):
            profile["reserved_memory"] = ov["reserved_memory"]
    return profile


def agx_profile(folder, source, overlay, base, board):
    """Regenerate the trusted host integration, keeping the private GPU library local."""
    from agx.compose import MODE_IDS, patch_inf, patch_uefi_host_c

    info = json.loads((folder / "manifest.json").read_bytes())
    mode = info["host"]["mode"]
    if (info["schema"] != "glass7.firmware.agx.v1" or info["mu_pin"] != board["mu_pin"]
            or info["target"]["slug"] != board["slug"] or mode not in MODE_IDS
            or info["offline_overlay_input_sha256"] != base):
        raise ValueError(f"expected the matching offline {board['display_name']} GPU self-test")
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
    target_slug = getattr(args, "target", DEFAULT_TARGET)
    wddm_irq = bool(getattr(args, "wddm_irq", False))
    sse4_jit = bool(getattr(args, "sse4_jit", False))
    board = load_target(target_slug)
    allowed_cpus = board["physical_cpus"]
    max_cpus = board["default_physical_cpus"]

    if args.cpus is not None and args.cpus not in allowed_cpus:
        raise ValueError(f"--cpus must be one of {allowed_cpus} for target {board['slug']!r}")
    hw_mmu_effective = (args.smp_jit and args.cpus == max_cpus and args.hw_mmu is not False
                        and not args.smp and not args.interpreter)
    if sse4_jit and not args.smp_jit:
        raise ValueError("--sse4-jit requires --smp-jit")
    if sse4_jit and not hw_mmu_effective:
        raise ValueError(f"--sse4-jit requires --smp-jit --cpus {max_cpus} with hardware paging")

    profile = _load_boot_profile(board)
    manifest = json.loads(args.manifest.read_bytes())
    defines = manifest["defines"]
    if (manifest["device"] != board["mu_device"] or manifest["source"]["commit"] != board["mu_pin"]
            or defines.get("BLD_*_AURORA_CSM_ENABLE") != "TRUE"
            or [v for k, v in defines.items() if "_ANS_" in k or k.endswith("_ANS")]
            != ["FALSE"] * 5 or profile["xfer"]["inbox"] is not None):
        raise ValueError(
            f"require the pinned {board['display_name']} CSM build with all five ANS options off"
        )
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
    if args.nvme and (not args.smp_jit or args.cpus != max_cpus or args.hw_mmu is False
                      or args.image.stat().st_size != 24 << 30):
        raise ValueError(
            f"NVMe requires an offline 24 GiB image and the {max_cpus}-core hardware MMU profile"
        )
    out = args.out.resolve()
    if (out.exists() or args.out.is_symlink() or
            any(out.is_relative_to(p.resolve()) for p in (ROOT, args.source, args.build_tree))):
        raise ValueError("choose a fresh, private output path outside all source trees")
    firmware = resolve_firmware_fd(args.manifest, manifest, board)
    tp_name = board.get("trackpad_firmware")
    if tp_name is not None and args.trackpad is None:
        raise ValueError(f"--trackpad is required for target {board['slug']!r}")
    required_files = [firmware, args.image, args.manifest]
    if args.trackpad is not None:
        required_files.append(args.trackpad)
    for src in required_files:
        if not src.is_file() or src.is_symlink():
            raise ValueError("regular files required")
    verify(args.source, "nt5", target=target_slug)
    with tempfile.TemporaryDirectory(dir=out.parent) as work:
        tmp = Path(work)
        overlay = tmp / "overlay"
        compose(args.source.resolve(), overlay, interpreter=args.interpreter,
                smp=args.smp, smp_jit=args.smp_jit, cpus=args.cpus, hw_mmu=args.hw_mmu,
                wddm_irq=wddm_irq, sse4_jit=sse4_jit, target=target_slug)
        changes = {f.name: digest(f) for f in overlay.iterdir()}
        evidence = changes
        if args.agx is not None:
            evidence, changes = agx_profile(args.agx, args.source.resolve(), overlay, changes, board)
        if args.radio is not None:
            radio = args.radio
            evidence = json.loads((radio / "manifest.json").read_bytes())
            host = evidence["host"]
            if (evidence["schema"] != "glass7.firmware.radio.v1" or evidence["mu_pin"] != board["mu_pin"]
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
        staged_items = []
        if tp_name is not None:
            tp_expected = (board.get("trackpad_sha256")
                           or (TRACKPAD_SHA256 if board["slug"] == DEFAULT_TARGET else None))
            staged_items.append((tp_name, args.trackpad, tp_expected))
        staged_items.append((media, args.image, args.image_sha256))
        for name, src, expected in staged_items:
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
            if expected is not None and inputs[name] != expected:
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
        session_meta = {
            "schema": "glass7.lab.session.v1",
            "target": {
                "slug": board["slug"],
                "mu_device": board["mu_device"],
                "model": board["model"],
                "display_name": board["display_name"],
                "chip_id": board["chip_id"],
                "board_id": board["board_id"],
                "physical_cpus": list(board["physical_cpus"]),
                "default_physical_cpus": board["default_physical_cpus"],
                "p_cores": board["p_cores"],
                "e_cores": board["e_cores"],
                "trackpad_transport": board["trackpad_transport"],
                "trackpad_firmware": board["trackpad_firmware"],
                "mmio_guard_0x400000000": board["mmio_guard_0x400000000"],
                "expected_fan_mask": f"0x{board['expected_fan_mask']:x}",
                "fan_count": board["fan_count"],
            },
            "features": {
                "wddm_irq": wddm_irq,
                "sse4_jit": sse4_jit,
                "interpreter": bool(args.interpreter),
                "smp": bool(args.smp),
                "smp_jit": bool(args.smp_jit),
                "cpus": args.cpus,
                "hw_mmu": bool("AuroraCsmHwMmu.c" in changes),
                "nvme": bool(args.nvme),
                "radio": args.radio is not None,
                "agx": args.agx is not None,
            },
        }
        for name, data in [("profile", profile), ("inputs", inputs), ("manifest", manifest),
                           ("overlay", evidence), ("session", session_meta)]:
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
    for key in ("manifest", "source", "build-tree", "image", "out"):
        parser.add_argument("--" + key, type=Path, required=True)
    parser.add_argument("--trackpad", type=Path,
                        help="target dockchannel-mtp trackpad firmware (required for J516c and dockchannel-mtp targets)")
    parser.add_argument("--target", default=DEFAULT_TARGET,
                        help="target Apple Silicon board slug (loads targets/boards/<slug>.json when present; default j516c)")
    parser.add_argument("--image-sha256", required=True)
    parser.add_argument("--nvme", action="store_true",
                        help="use a bound read-only Aura disk and serve only the trackpad firmware")
    variant = parser.add_mutually_exclusive_group()
    variant.add_argument("--radio", type=Path, help="restricted radio composition from firmware/radio/compose.py")
    variant.add_argument("--agx", type=Path, help="offline pre-guest GPU self-test from firmware/agx/compose.py")
    variant.add_argument("--interpreter", action="store_true", help="match the offline single-CPU interpreter build")
    variant.add_argument("--smp", action="store_true", help="match the offline dual-CPU interpreter")
    variant.add_argument("--smp-jit", action="store_true", help="match the offline SMP translator")
    parser.add_argument("--cpus", type=int,
                        help="match the physical core count passed to prepare.py with --smp-jit")
    parser.add_argument("--hw-mmu", action=argparse.BooleanOptionalAction,
                        help="match preparation (enabled by default with --smp-jit and full physical cores)")
    parser.add_argument("--wddm-irq", action="store_true",
                        help="forward --wddm-irq to prepare.py for VGA BAR2 WDDM VSync/fence interrupts on IRQ 10")
    parser.add_argument("--sse4-jit", action="store_true",
                        help="forward --sse4-jit to prepare.py for SSE4.1/4.2/POPCNT/LSE2 JIT optimizations")
    args = parser.parse_args()
    try:
        board = load_target(args.target)
    except ValueError as exc:
        parser.error(str(exc))
    if board.get("trackpad_firmware") is not None and args.trackpad is None:
        parser.error(f"--trackpad is required for target {board['slug']!r}")
    if args.cpus is not None and args.cpus not in board["physical_cpus"]:
        parser.error(f"invalid --cpus {args.cpus} for target {board['slug']!r} (choose from {board['physical_cpus']})")
    max_cpus = board["default_physical_cpus"]
    hw_mmu_effective = (args.smp_jit and args.cpus == max_cpus and args.hw_mmu is not False
                        and not args.smp and not args.interpreter)
    if args.sse4_jit and not args.smp_jit:
        parser.error("--sse4-jit requires --smp-jit")
    if args.sse4_jit and not hw_mmu_effective:
        parser.error(f"--sse4-jit requires --smp-jit --cpus {max_cpus} with hardware paging")
    stage(args)
