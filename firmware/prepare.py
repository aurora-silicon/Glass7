"""Export and authenticate Mu's opt-in x86 PC profile before loading any tools."""
import argparse
from hashlib import sha256
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile

HERE = Path(__file__).resolve().parent
PIN = "f7f88f02b73211e4451894990981be99b3d84dab"
RECEIPTS = {
    "nt5": "4d28da826944a15b6714d19ab1695a77e162c2e44882215bb8471540cc5fcd48"
}
PKG = Path("Silicon/Apple/AppleSiliconPkg")
CSM = PKG / "Application/AuroraCsm"
TOOLS = Path("Tools/LegacyCsm")
INPUTS = (CSM, PKG / "Application/AuroraBios/AuroraMtpInput.c",
          PKG / "Library/DeviceBootManagerLib/DeviceBootManagerLib.c", TOOLS)
PHYSICAL_CPUS = (4, 8, 12, 16)
DEFAULT_TARGET = "j516c"

# Chips where 0x400000000 is live disp0 MMIO and MUST NEVER be guarded by j516c-mmio.patch.
_LIVE_DISP0_AT_0X400000000_CHIPS = frozenset({"0x6040", "0x6041"})

BUILTIN_TARGETS = {
    "j516c": {
        "slug": "j516c",
        "mu_device": "j516c",
        "model": "Mac15,9",
        "display_name": "J516c",
        "chip_id": "0x6031",
        "board_id": "0x46",
        "physical_cpus": PHYSICAL_CPUS,
        "default_physical_cpus": 16,
        "p_cores": 12,
        "e_cores": 4,
        "firmware_fd": "MACBOOKPRO16M3MAX_EFI.fd",
        "trackpad_transport": "dockchannel-mtp",
        "trackpad_firmware": "tpmtfw-j516c.bin",
        "trackpad_sha256": "28bddb247d09e69134b733b8e54d77e079904f1d03c841e06f76d4d36339d60f",
        "mmio_guard_0x400000000": True,
        "expected_fan_mask": 0xC0,
        "fan_count": 2,
        "mu_pin": PIN,
        "receipts": dict(RECEIPTS),
    },
}


def _norm_hex(value, default=None):
    if value is None:
        return default
    if isinstance(value, bool):
        raise ValueError(f"invalid hex identifier: {value!r}")
    if isinstance(value, int):
        return f"0x{value:x}"
    text = str(value).strip()
    if not text:
        return default
    return f"0x{int(text, 0):x}"


def _parse_int(value, default=None):
    if value is None:
        return default
    if isinstance(value, bool):
        raise ValueError(f"expected integer, got bool: {value!r}")
    if isinstance(value, int):
        return value
    text = str(value).strip()
    return int(text, 0) if text else default


def _derive_physical_cpus(total_cpus):
    if total_cpus <= 4:
        return (total_cpus,)
    counts = [n for n in range(4, total_cpus + 1, 4)]
    if total_cpus not in counts:
        counts.append(total_cpus)
    return tuple(sorted(set(counts)))


def _first_present(mapping, *keys):
    if not isinstance(mapping, dict):
        return None
    for key in keys:
        if key in mapping and mapping[key] is not None:
            return mapping[key]
    return None


def _extract_addr(value):
    """Unwrap either a raw hex/int address or a glass7.target.v2 MMIO window dict ({base, size})."""
    if isinstance(value, dict):
        return _norm_hex(value.get("base"))
    return _norm_hex(value)


def _window_contains(win, addr):
    if not isinstance(win, dict) or win.get("base") is None:
        return False
    base = _parse_int(win.get("base"))
    size = _parse_int(win.get("size"), 0x4000)
    return base is not None and size is not None and base <= addr < base + size


def load_target(slug=DEFAULT_TARGET):
    """Lazily load target descriptor from targets/boards/<slug>.json with built-in J516c fallback."""
    if not isinstance(slug, str) or not re.fullmatch(r"[a-z0-9][a-z0-9_-]*", slug):
        raise ValueError(f"invalid target board slug: {slug!r}")

    board_path = HERE.parent / "targets" / "boards" / f"{slug}.json"
    if board_path.is_symlink():
        raise ValueError(f"refusing symlink board descriptor: {board_path}")

    if slug in BUILTIN_TARGETS:
        base = dict(BUILTIN_TARGETS[slug])
        base["receipts"] = dict(BUILTIN_TARGETS[slug]["receipts"])
    elif board_path.is_file():
        base = {
            "slug": slug,
            "mu_device": slug,
            "model": slug,
            "display_name": slug.upper(),
            "chip_id": None,
            "board_id": None,
            "physical_cpus": PHYSICAL_CPUS,
            "default_physical_cpus": 16,
            "p_cores": None,
            "e_cores": None,
            "firmware_fd": None,
            "trackpad_transport": None,
            "trackpad_firmware": None,
            "trackpad_sha256": None,
            "mmio_guard_0x400000000": False,
            "expected_fan_mask": 0xC0,
            "fan_count": None,
            "mu_pin": PIN,
            "receipts": {},
            "boot_overrides": None,
        }
    else:
        raise ValueError(f"unknown target board {slug!r}: {board_path} not found")

    if not board_path.is_file():
        return base

    raw = json.loads(board_path.read_bytes())
    if not isinstance(raw, dict):
        raise ValueError(f"board descriptor must be a JSON object: {board_path}")

    target_sec = raw.get("target") if isinstance(raw.get("target"), dict) else {}
    identity_sec = raw.get("identity") if isinstance(raw.get("identity"), dict) else {}
    soc_sec = raw.get("soc") if isinstance(raw.get("soc"), dict) else {}
    mu_sec = raw.get("mu") if isinstance(raw.get("mu"), dict) else {}
    cpu_sec = (raw.get("cpu") if isinstance(raw.get("cpu"), dict)
               else (raw.get("cpus") if isinstance(raw.get("cpus"), dict)
                     else (raw.get("smp") if isinstance(raw.get("smp"), dict) else {})))
    smp_sec = raw.get("smp") if isinstance(raw.get("smp"), dict) else {}
    tp_raw = raw.get("trackpad")
    tp_sec = tp_raw if isinstance(tp_raw, dict) else {}
    input_sec = raw.get("input") if isinstance(raw.get("input"), dict) else {}
    quirks_raw = raw.get("quirks")
    quirks_dict = quirks_raw if isinstance(quirks_raw, dict) else {}
    quirks_list = quirks_raw if isinstance(quirks_raw, list) else []
    mmio_guard_quirks = raw.get("mmio_guard_quirks") if isinstance(raw.get("mmio_guard_quirks"), list) else []
    mmio_sec = raw.get("mmio") if isinstance(raw.get("mmio"), dict) else {}
    thermal_sec = (raw.get("thermal") if isinstance(raw.get("thermal"), dict)
                   else (raw.get("fans") if isinstance(raw.get("fans"), dict)
                         else (raw.get("smc") if isinstance(raw.get("smc"), dict) else {})))

    base["slug"] = str(_first_present(raw, "slug", "board") or slug)
    mu_dev = (_first_present(raw, "mu_device", "mu_slug", "device")
              or _first_present(mu_sec, "device", "target", "slug"))
    if mu_dev:
        base["mu_device"] = str(mu_dev)

    model = (_first_present(raw, "model")
             or _first_present(target_sec, "model")
             or _first_present(identity_sec, "model"))
    if model:
        base["model"] = str(model)

    disp = _first_present(raw, "display_name", "name")
    if disp and slug != "j516c":
        base["display_name"] = str(disp)
    elif _first_present(raw, "display_name"):
        base["display_name"] = str(raw["display_name"])

    chip_raw = (_first_present(raw, "chip_id", "chip")
                or _first_present(identity_sec, "chip_id", "chip")
                or _first_present(target_sec, "chip_id", "chip")
                or _first_present(soc_sec, "chip_id", "chip"))
    if chip_raw is not None:
        base["chip_id"] = _norm_hex(chip_raw, base["chip_id"])

    board_raw = (_first_present(raw, "board_id")
                 or _first_present(identity_sec, "board_id")
                 or _first_present(target_sec, "board_id")
                 or _first_present(soc_sec, "board_id"))
    if board_raw is not None:
        base["board_id"] = _norm_hex(board_raw, base["board_id"])

    fd_name = (_first_present(raw, "firmware_fd", "efi_fd", "fd")
               or _first_present(mu_sec, "firmware_fd", "efi_fd", "fd"))
    if fd_name:
        base["firmware_fd"] = str(fd_name)

    mu_pin = _first_present(raw, "mu_pin") or _first_present(mu_sec, "pin", "commit")
    if mu_pin:
        base["mu_pin"] = str(mu_pin)

    receipts = _first_present(raw, "receipts") or _first_present(mu_sec, "receipts")
    if isinstance(receipts, dict):
        base["receipts"] = {str(k): str(v) for k, v in receipts.items()}

    # CPU topology & allowed physical worker counts (supports glass7.target.v2 cpu.count/clusters)
    p_cores = _parse_int(
        _first_present(raw, "p_cores", "performance_cores")
        or _first_present(cpu_sec, "p_cores", "performance_cores")
        or _first_present(smp_sec, "p_cores", "performance_cores")
    )
    e_cores = _parse_int(
        _first_present(raw, "e_cores", "efficiency_cores")
        or _first_present(cpu_sec, "e_cores", "efficiency_cores")
        or _first_present(smp_sec, "e_cores", "efficiency_cores")
    )
    clusters = cpu_sec.get("clusters") if isinstance(cpu_sec.get("clusters"), dict) else None
    if clusters and p_cores is None and e_cores is None:
        ordered = sorted((_parse_int(k, 0), _parse_int(v, 0)) for k, v in clusters.items())
        if len(ordered) >= 2:
            e_cores = ordered[0][1]
            p_cores = sum(cnt for _, cnt in ordered[1:])
        elif len(ordered) == 1:
            p_cores = ordered[0][1]
            e_cores = 0
    if p_cores is not None:
        base["p_cores"] = p_cores
    if e_cores is not None:
        base["e_cores"] = e_cores

    phys_list = (
        _first_present(raw, "physical_cpus", "allowed_cpus", "allowed_physical_cpus")
        or _first_present(cpu_sec, "physical_cpus", "allowed_cpus", "allowed_physical_cpus")
        or _first_present(smp_sec, "physical_cpus", "allowed_cpus", "allowed_physical_cpus")
    )
    default_cpus = _parse_int(
        _first_present(raw, "default_physical_cpus", "default_cpus", "max_cpus", "total_cpus", "cpu_count")
        or _first_present(cpu_sec, "default_physical_cpus", "default_cpus", "default",
                          "expected_vcpus", "count", "max_cpus", "max", "total")
        or _first_present(smp_sec, "default_physical_cpus", "default_cpus", "default", "max_cpus")
        or (raw["cpus"] if isinstance(raw.get("cpus"), int) else None)
    )
    if default_cpus is None and p_cores is not None and e_cores is not None:
        default_cpus = p_cores + e_cores

    if isinstance(phys_list, (list, tuple)) and phys_list:
        parsed = tuple(sorted({_parse_int(x) for x in phys_list}))
        if not parsed or any(x is None or x < 1 for x in parsed):
            raise ValueError(f"invalid physical_cpus in {board_path}: {phys_list!r}")
        base["physical_cpus"] = parsed
        if default_cpus is None:
            default_cpus = max(parsed)
    elif default_cpus is not None:
        base["physical_cpus"] = _derive_physical_cpus(default_cpus)

    if default_cpus is not None:
        if default_cpus not in base["physical_cpus"]:
            base["physical_cpus"] = tuple(sorted((*base["physical_cpus"], default_cpus)))
        base["default_physical_cpus"] = default_cpus
    if base["p_cores"] is None:
        base["p_cores"] = min(12, base["default_physical_cpus"])
    if base["e_cores"] is None:
        base["e_cores"] = max(0, base["default_physical_cpus"] - base["p_cores"])

    # Trackpad transport & firmware filename (supports glass7.target.v2 input.mtp_transport)
    tp_transport = (
        _first_present(raw, "trackpad_transport")
        or (tp_raw if isinstance(tp_raw, str) else None)
        or _first_present(tp_sec, "transport", "type", "interface")
        or _first_present(input_sec, "mtp_transport", "trackpad_transport", "trackpad", "transport")
        or _first_present(quirks_dict, "trackpad_transport")
    )
    if tp_transport is not None:
        tp_norm = str(tp_transport).strip().lower()
        base["trackpad_transport"] = None if tp_norm in ("", "none", "null", "headless") else tp_norm
    elif "has_dockchannel_mtp" in input_sec:
        base["trackpad_transport"] = "dockchannel-mtp" if input_sec["has_dockchannel_mtp"] else None
    elif "trackpad" in raw and raw["trackpad"] is None:
        base["trackpad_transport"] = None
    elif _first_present(tp_sec, "dockchannel_mtp", "j516c_trackpad_patch") is True:
        base["trackpad_transport"] = "dockchannel-mtp"

    if "trackpad_firmware" in raw:
        base["trackpad_firmware"] = raw["trackpad_firmware"]
    else:
        tp_fw = (_first_present(tp_sec, "firmware", "file", "filename")
                 or _first_present(input_sec, "trackpad_firmware"))
        if tp_fw is not None:
            base["trackpad_firmware"] = str(tp_fw)
        elif base["trackpad_transport"] == "dockchannel-mtp" and base["trackpad_firmware"] is None:
            base["trackpad_firmware"] = f"tpmtfw-{base['slug']}.bin"
        elif base["trackpad_transport"] != "dockchannel-mtp" and slug != "j516c":
            base["trackpad_firmware"] = None

    tp_sha = (_first_present(raw, "trackpad_sha256")
              or _first_present(tp_sec, "sha256")
              or _first_present(input_sec, "trackpad_sha256"))
    if tp_sha is not None:
        base["trackpad_sha256"] = str(tp_sha).lower()

    # 0x400000000 MMIO guard quirk (NEVER enabled blindly on non-J516c or M4 Pro/Max!)
    mmio_explicit = None
    if "mmio_guard_quirks" in raw and isinstance(raw["mmio_guard_quirks"], list):
        mmio_explicit = any(
            isinstance(q, dict) and _extract_addr(q.get("base")) == "0x400000000"
            for q in mmio_guard_quirks
        )
    if mmio_explicit is None:
        for src in (raw, quirks_dict, mmio_sec):
            for key in ("mmio_guard_0x400000000", "guard_0x400000000",
                        "j516c_mmio_guard", "j516c_mmio_patch", "mmio_0x400000000_guard"):
                if key in src and src[key] is not None:
                    mmio_explicit = bool(src[key])
                    break
            if mmio_explicit is not None:
                break
    if mmio_explicit is None:
        quirk_val = _first_present(raw, "mmio_guard_quirk") or _first_present(quirks_dict, "mmio_guard_quirk")
        if isinstance(quirk_val, bool):
            mmio_explicit = quirk_val
        elif isinstance(quirk_val, str):
            q_low = quirk_val.strip().lower()
            mmio_explicit = ("0x400000000" in q_low and "disp0" not in q_low and "no-" not in q_low)
    if mmio_explicit is None and quirks_list:
        norm_quirks = {str(q).strip().lower() for q in quirks_list}
        if norm_quirks & {
            "j516c-mmio", "j516c-mmio-guard", "mmio-guard-0x400000000",
            "0x400000000-mmio-guard", "guard-0x400000000", "mmio_guard_0x400000000",
        }:
            mmio_explicit = True

    disp0_raw = _first_present(mmio_sec, "disp0_base", "disp0") or _first_present(raw, "disp0_base")
    disp0_base = _extract_addr(disp0_raw)
    live_mmio_at_4g = (
        disp0_base == "0x400000000"
        or _window_contains(mmio_sec.get("disp0"), 0x400000000)
        or any(_window_contains(mmio_sec.get(k), 0x400000000) for k in ("sgx", "asc", "asc1", "dcp", "ans", "smc"))
        or any(_window_contains(w, 0x400000000) for w in (mmio_sec.get("extra_display_windows") or []))
        or bool(_first_present(raw, "disp0_at_0x400000000"))
        or bool(_first_present(mmio_sec, "disp0_at_0x400000000"))
        or (base["chip_id"] in _LIVE_DISP0_AT_0X400000000_CHIPS)
    )
    if mmio_explicit is True and live_mmio_at_4g:
        raise ValueError(
            f"unsafe target {slug!r}: 0x400000000 MMIO guard conflicts with live MMIO/disp0 on {base['chip_id']}"
        )
    if live_mmio_at_4g:
        base["mmio_guard_0x400000000"] = False
    elif mmio_explicit is not None:
        base["mmio_guard_0x400000000"] = mmio_explicit

    # Thermal / expected SMC fan mask
    fan_count = _parse_int(
        _first_present(raw, "fan_count")
        or (raw["fans"] if isinstance(raw.get("fans"), int) else None)
        or _first_present(thermal_sec, "fan_count", "count")
    )
    fan_mask = _parse_int(
        _first_present(raw, "expected_fan_mask", "fan_mask")
        or _first_present(thermal_sec, "expected_fan_mask", "expected_mask", "fan_mask", "mask")
    )
    if fan_count is not None:
        base["fan_count"] = fan_count
    if fan_mask is not None:
        base["expected_fan_mask"] = fan_mask
    elif fan_count is not None:
        base["expected_fan_mask"] = 0x00 if fan_count <= 0 else (0x40 if fan_count == 1 else 0xC0)
    if base["fan_count"] is None:
        mask = base["expected_fan_mask"]
        base["fan_count"] = (1 if (mask & 0x40) else 0) + (1 if (mask & 0x80) else 0)

    # Carry optional glass7.target.v2 boot/xfer/reserved_memory overrides for session staging
    boot_ov = {}
    if isinstance(raw.get("boot"), dict):
        boot_ov["boot"] = dict(raw["boot"])
    if isinstance(raw.get("xfer"), dict):
        boot_ov["xfer"] = dict(raw["xfer"])
    if isinstance(raw.get("reserved_memory"), list):
        boot_ov["reserved_memory"] = list(raw["reserved_memory"])
    base["boot_overrides"] = boot_ov or None

    return base


def resolve_firmware_fd(manifest_path, meta, board):
    """Resolve the built Mu EFI .fd file alongside manifest.json for the selected target."""
    if board.get("firmware_fd"):
        cand = manifest_path.with_name(board["firmware_fd"])
        if cand.is_file() or board["slug"] == DEFAULT_TARGET:
            return cand
    fw_meta = meta.get("firmware") if isinstance(meta, dict) else None
    if isinstance(fw_meta, dict):
        for key in ("filename", "file", "name", "path"):
            val = fw_meta.get(key)
            if val:
                cand = manifest_path.with_name(Path(str(val)).name)
                if cand.is_file():
                    return cand
    matches = sorted(p for p in manifest_path.parent.glob("*_EFI.fd") if p.is_file() and not p.is_symlink())
    if len(matches) == 1:
        return matches[0]
    fallback = board.get("firmware_fd") or "MACBOOKPRO16M3MAX_EFI.fd"
    return manifest_path.with_name(fallback)


def verify(source, guest, target=DEFAULT_TARGET):
    board = load_target(target)
    # An editable source.json by itself cannot authenticate executable helpers.
    raw = (source / "source.json").read_bytes()
    digest_hex = sha256(raw).hexdigest()
    info = json.loads(raw)

    target_receipts = board.get("receipts") or {}
    if guest in target_receipts:
        expected_receipt = target_receipts[guest]
        expected_pin = board["mu_pin"]
        expected_device = board["mu_device"]
    else:
        # Multi-target boards sharing the pinned baseline AuroraCsm export
        # still authenticate strictly against the pinned baseline receipt.
        expected_receipt = RECEIPTS[guest]
        expected_pin = PIN
        expected_device = "j516c"

    if digest_hex != expected_receipt:
        raise ValueError("unexpected Mu export, guest or revision")
    if (info["schema"], info["mu"], info["target"], info["guest"]) != (1, expected_pin, expected_device, guest):
        raise ValueError("wrong firmware profile")
    files = {}
    for entry in sorted(source.rglob("*")):
        if entry.is_symlink() or not (entry.is_file() or entry.is_dir()):
            raise ValueError("unexpected link or special file in Mu export")
        if entry.is_file() and entry != source / "source.json":
            files[str(entry.relative_to(source))] = sha256(entry.read_bytes()).hexdigest()
    if files != info["files"]:
        raise ValueError("modified Mu export")
    return info


def export(mu, out, guest, target=DEFAULT_TARGET):
    board = load_target(target)
    if out.exists() or out.is_symlink() or any(out.is_relative_to(d)
                                               for d in (mu, HERE.parent)):
        raise ValueError("select a new private directory outside both repositories")
    with tempfile.TemporaryDirectory(dir=out.parent) as tmp:
        tree = Path(tmp) / "mu"
        tree.mkdir(mode=0o700)
        data = subprocess.check_output(["git", "--no-replace-objects", "-C", mu, "archive",
                                        "--format=tar", board["mu_pin"], *INPUTS])
        with tarfile.open(fileobj=io.BytesIO(data)) as archive:
            if any(not (item.isfile() or item.isdir()) for item in archive):
                raise ValueError("unexpected link or special file in Mu sources")
            archive.extractall(tree, filter="data")
        subprocess.run([sys.executable, "-B", tree / TOOLS / "export.py",
                        board["mu_pin"], board["mu_device"], guest],
                       cwd=tree, check=True)
        verify(tree, guest, target=target)
        tree.rename(out)


def _require_patch(path, flag):
    if path.is_symlink() or not path.is_file():
        raise ValueError(f"missing {path.name} required for {flag}")
    return path


def _adapt_nt_smp_for_target(adapter, board, cpus):
    """Adjust scratch nt_smp copy when target topology differs from J516c."""
    if not cpus:
        return
    allowed = tuple(sorted(set(board["physical_cpus"]) | {cpus}))
    if cpus not in PHYSICAL_CPUS:
        nt_smp_path = adapter / "nt_smp.py"
        text = nt_smp_path.read_text(encoding="utf-8")
        supported = tuple(sorted(set((2, 4, 8, 12, 16, 32, 64)) | set(allowed)))
        text = text.replace(
            "SUPPORTED_COUNTS = (2, 4, 8, 12, 16, 32, 64)",
            f"SUPPORTED_COUNTS = {supported!r}",
            1,
        )
        text = text.replace(
            "PHYSICAL_COUNTS = (4, 8, 12, 16)",
            f"PHYSICAL_COUNTS = {allowed!r}",
            1,
        )
        nt_smp_path.write_text(text, encoding="utf-8")


def _adapt_host_pcores_for_target(host_path, board):
    """Rewrite J516c's 12 P-core admission constant after patches referencing it apply."""
    p_cores = board.get("p_cores")
    if p_cores is None or p_cores == 12:
        return
    text = host_path.read_text(encoding="utf-8")
    marker = "MIN (12u, GXP_NCPU)"
    if text.count(marker) != 1:
        raise ValueError(f"unexpected {marker!r} count ({text.count(marker)}) in {host_path.name}")
    host_path.write_text(text.replace(marker, f"MIN ({p_cores}u, GXP_NCPU)", 1), encoding="utf-8")


def compose(source, out, interpreter=False, *, smp=False, smp_jit=False, cpus=None, hw_mmu=None,
            wddm_irq=False, audio=False, usb=False, power_acpi=False, highmem=False, sse4_jit=False,
            target=DEFAULT_TARGET):
    """Apply NT6 changes to a private copy with Mu's own restart and cooling policy."""
    board = load_target(target)
    allowed_cpus = board["physical_cpus"]
    max_cpus = board["default_physical_cpus"]
    if hw_mmu is None:
        hw_mmu = smp_jit and cpus == max_cpus
    if hw_mmu and (not smp_jit or cpus != max_cpus or smp or interpreter):
        raise ValueError(f"--hw-mmu requires --smp-jit --cpus {max_cpus}")
    if cpus is not None and (not smp_jit or cpus not in allowed_cpus):
        raise ValueError(f"--cpus requires --smp-jit and a physical {board['display_name']} worker count")
    if audio and not hw_mmu:
        raise ValueError(f"--audio requires --smp-jit --cpus {max_cpus} with hardware paging")
    if highmem and not hw_mmu:
        raise ValueError(f"--highmem requires --smp-jit --cpus {max_cpus} with hardware paging")
    if sse4_jit and not smp_jit:
        raise ValueError("--sse4-jit requires --smp-jit")
    if sse4_jit and not hw_mmu:
        raise ValueError(f"--sse4-jit requires --smp-jit --cpus {max_cpus} with hardware paging")
    if audio and usb:
        raise ValueError("--audio excludes --usb")
    if audio and power_acpi:
        raise ValueError("--audio excludes --power-acpi")
    if power_acpi and highmem:
        raise ValueError("--power-acpi excludes --highmem")
    for enabled, patch_path, flag in (
        (sse4_jit, HERE / "jit-sse4-opt.patch", "--sse4-jit"),
        (highmem, HERE / "highmem-4g.patch", "--highmem"),
        (audio, HERE / "audio/audio-hda.patch", "--audio"),
        (usb, HERE / "usb-xhci-uhci.patch", "--usb"),
        (power_acpi, HERE / "acpi-brightness-sleep.patch", "--power-acpi"),
    ):
        if enabled:
            _require_patch(patch_path, flag)
    verify(source, "nt5", target=target)
    out.mkdir(mode=0o700)
    for name in ("AuroraCsmCpu.c", "AuroraCsmUefiHost.c", "AuroraCsmBios.c", "AuroraCsmMachine.h",
                 "AuroraCsmDevices.c", "AuroraCsmMmu.c"):
        shutil.copyfile(source / CSM / name, out / name)
    tools = source / TOOLS
    def patch(path, *options):
        subprocess.run(["git", "apply", "--whitespace=nowarn", *options, path], cwd=out, check=True)
    patch(HERE / "cooling-hooks.patch")
    patch(tools / "restart-power.patch")
    subprocess.run([sys.executable, "-B", tools / "patch_cooling.py",
                    out / "AuroraCsmUefiHost.c"], check=True)
    patch(HERE / "nt6.patch")
    patch(HERE / "diagnostics.patch")
    if board["mmio_guard_0x400000000"]:
        patch(HERE / "j516c-mmio.patch")
    shutil.copyfile(HERE / "Glass7Disk.inc", out / "Glass7Disk.inc")
    if smp or smp_jit:
        patch(HERE / "dual-disk.patch")
        # Use Mu's authenticated APIC, topology, locking, PSCI and AP park
        # implementations. Only the guest-specific host adapters differ.
        shutil.copyfile(source / CSM / "AuroraCsmCore.c", out / "AuroraCsmCore.c")
        with tempfile.TemporaryDirectory(dir=out.parent) as scratch:
            adapter = Path(scratch) / "nt"
            shutil.copytree(tools / "nt", adapter)
            subprocess.run(["git", "apply", HERE / "nt6-smp.patch"], cwd=adapter, check=True)
            if cpus:
                subprocess.run(["git", "apply", HERE / "nt6-physical.patch"], cwd=adapter, check=True)
                _adapt_nt_smp_for_target(adapter, board, cpus)
            subprocess.run([sys.executable, "-I", "-B", "-c",
                            "import sys; from pathlib import Path; sys.path.insert(0, sys.argv[1]); "
                            "import nt_smp; n=int(sys.argv[4]); "
                            "nt_smp.apply(Path(sys.argv[2]), n, Path(sys.argv[3]), amd64=True, physical=n>2)",
                            adapter, out.resolve(), source.resolve(), str(cpus or 2)], check=True)
        if not cpus:
            patch(HERE / "dual-host.patch")
        patch(HERE / "smp-fetch.patch")
        if cpus:
            # Keep Mu's physical worker scheduling and thermal admission.
            patch(HERE / "dual-jit.patch", "--exclude=AuroraCsmCore.c")
            patch(HERE / "physical-jit.patch")
            if hw_mmu:
                shutil.copyfile(source / CSM / "AuroraCsmHwMmu.c", out / "AuroraCsmHwMmu.c")
                patch(HERE / "physical-hwmmu.patch")
                patch(HERE / "nvme/mu-pool-integrity.patch")
            _adapt_host_pcores_for_target(out / "AuroraCsmUefiHost.c", board)
        elif smp_jit:
            patch(HERE / "dual-jit.patch")
        if smp_jit:
            patch(HERE / "jit-sse-neon.patch")
            if sse4_jit:
                patch(HERE / "jit-sse4-opt.patch")
    elif not interpreter:
        host = out / "AuroraCsmUefiHost.c"
        text = host.read_text()
        flag = "ScratchBytes, BootMode, WantTso, FALSE))"
        if text.count(flag) != 1:
            raise ValueError("ambiguous JIT setting")
        host.write_text(text.replace(flag, flag.replace("FALSE", "TRUE")))

    if board["trackpad_transport"] == "dockchannel-mtp":
        # Only AuroraCsm gets the PM2 sequence. The same MTP source also
        # builds firmware setup, which must keep the original implementation.
        shutil.copyfile(source / CSM / "AuroraCsmBridgeDeps.c", out / "AuroraCsmBridgeDeps.c")
        shutil.copyfile(source / PKG / "Application/AuroraBios/AuroraMtpInput.c", out / "Glass7Mtp.inc")
        patch(HERE / "j516c-trackpad.patch")
    patch(HERE / "ps2-wheel.patch")
    patch(HERE / "vbe.patch")
    patch(HERE / "vbe-bar.patch")
    def ensure_csm(*names):
        for name in names:
            dst = out / name
            if not dst.exists():
                shutil.copyfile(source / CSM / name, dst)

    if wddm_irq:
        ensure_csm("AuroraCsmCore.c")
        patch(HERE / "wddm-irq.patch")

    if highmem:
        ensure_csm("AuroraCsmAcpi.c", "AuroraCsmCore.c", "AuroraCsmHwMmu.c")
        patch(HERE / "highmem-4g.patch")
    if audio:
        ensure_csm("AuroraCsmAudioUsb.h", "AuroraCsmAudioUsb.c")
        patch(HERE / "audio/audio-hda.patch")
    if usb:
        ensure_csm("AuroraCsmAudioUsb.h", "AuroraCsmAudioUsb.c")
        patch(HERE / "usb-xhci-uhci.patch")
    if power_acpi:
        ensure_csm("AuroraCsmAcpi.c", "AuroraCsmDsdt.asl", "AuroraCsmDsdtAml.h", "AuroraCsmCore.c")
        patch(HERE / "acpi-brightness-sleep.patch")


if __name__ == "__main__":
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    inputs = parser.add_mutually_exclusive_group(required=True)
    inputs.add_argument("--mu", type=Path, help="Mu repository containing the pinned revision")
    inputs.add_argument("--source", type=Path, help="already exported Mu PC profile")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--target", default=DEFAULT_TARGET,
                        help="target Apple Silicon board slug (loads targets/boards/<slug>.json when present; default j516c)")
    variant = parser.add_mutually_exclusive_group()
    variant.add_argument("--interpreter", action="store_true",
                         help="diagnose a translation issue with the slower interpreter")
    variant.add_argument("--smp", action="store_true",
                         help="experimental offline two-CPU interpreter for installed x64 disks")
    variant.add_argument("--smp-jit", action="store_true",
                         help="experimental offline SMP translator for installed x64 disks (default 2 CPUs)")
    parser.add_argument("--cpus", type=int,
                        help="use one physical target core per vCPU with --smp-jit (target-dependent allowed counts)")
    parser.add_argument("--hw-mmu", action=argparse.BooleanOptionalAction,
                        help="EL1 shadow paging (default with --smp-jit and full physical cores only)")
    parser.add_argument("--persistent", action="store_true",
                        help="standalone NVMe profile with a local power guard")
    parser.add_argument("--wddm-irq", action="store_true",
                        help="experimental VGA BAR2 WDDM interrupt and fence registers on IRQ 10")
    from nvme.profiles import add_options, validate_options
    add_options(parser)
    args = parser.parse_args()
    try:
        board = load_target(args.target)
    except ValueError as exc:
        parser.error(str(exc))
    allowed_cpus = board["physical_cpus"]
    max_cpus = board["default_physical_cpus"]
    if args.cpus is not None and args.cpus not in allowed_cpus:
        parser.error(f"invalid --cpus {args.cpus} for target {board['slug']!r} (choose from {allowed_cpus})")
    validate_options(parser, args)
    if args.trial_timing and not args.persistent:
        parser.error("--trial-timing requires --persistent")
    if args.persistent and not (args.smp_jit and args.cpus == max_cpus and args.hw_mmu is not False):
        parser.error(f"--persistent requires --smp-jit --cpus {max_cpus} with hardware paging")
    hw_mmu_effective = (args.smp_jit and args.cpus == max_cpus and args.hw_mmu is not False
                        and not args.smp and not args.interpreter)
    if args.audio and not hw_mmu_effective:
        parser.error(f"--audio requires --smp-jit --cpus {max_cpus} with hardware paging")
    if args.highmem and not hw_mmu_effective:
        parser.error(f"--highmem requires --smp-jit --cpus {max_cpus} with hardware paging")
    if args.sse4_jit and not args.smp_jit:
        parser.error("--sse4-jit requires --smp-jit")
    if args.sse4_jit and not hw_mmu_effective:
        parser.error(f"--sse4-jit requires --smp-jit --cpus {max_cpus} with hardware paging")
    if args.ahci_only and not args.persistent:
        parser.error("--ahci-only requires --persistent")
    for enabled, patch_path, flag in (
        (args.audio, HERE / "audio/audio-hda.patch", "--audio"),
        (args.usb, HERE / "usb-xhci-uhci.patch", "--usb"),
        (args.power_acpi, HERE / "acpi-brightness-sleep.patch", "--power-acpi"),
        (args.highmem, HERE / "highmem-4g.patch", "--highmem"),
        (args.ahci_only, HERE / "ahci-fast-io.patch", "--ahci-only"),
        (args.sse4_jit, HERE / "jit-sse4-opt.patch", "--sse4-jit"),
    ):
        if enabled:
            try:
                _require_patch(patch_path, flag)
            except ValueError as exc:
                parser.error(str(exc))
    output = args.out.resolve()
    if output.exists() or args.out.is_symlink() or output.is_relative_to(HERE.parent):
        parser.error("choose a new private directory outside the repository")
    if args.mu and output.is_relative_to(args.mu.resolve()):
        parser.error("output must be outside Mu")
    output.mkdir(mode=0o700)
    source = args.source.resolve() if args.source else output / "mu"
    if args.mu:
        export(args.mu.resolve(), source, "nt5", target=args.target)
    compose(source, output / "overlay", args.interpreter, smp=args.smp, smp_jit=args.smp_jit,
            cpus=args.cpus, hw_mmu=args.hw_mmu, wddm_irq=args.wddm_irq,
            audio=args.audio, usb=args.usb, power_acpi=args.power_acpi,
            highmem=args.highmem, sse4_jit=args.sse4_jit, target=args.target)
    if args.persistent:
        shutil.copyfile(source / CSM / "AuroraCsmStorage.c", output / "overlay/AuroraCsmStorage.c")
        subprocess.run(["git", "apply", "--whitespace=nowarn", HERE / "nvme/mu-storage.patch"],
                       cwd=output / "overlay", check=True)
        subprocess.run(["git", "apply", "--whitespace=nowarn", HERE / "nvme/mu-persistent.patch"],
                       cwd=output / "overlay", check=True)
        subprocess.run(["git", "apply", HERE / "nvme/mu-disk-io.patch"],
                       cwd=output / "overlay", check=True)
        if args.trial_console:
            shutil.copyfile(HERE / "nvme/Glass7Console.inc", output / "overlay/Glass7Console.inc")
        for enabled, patch in ((args.trial_timing, "mu-trial-timing"),
                               (args.trial_console, "mu-console"),
                               (args.fine_timer, "mu-fine-timer"),
                               (args.adaptive_cooling, "mu-thermal-trial"),
                               (args.live_status, "mu-live-status"),
                               (args.fast_display, "mu-fast-display"),
                               (args.ide_only, "mu-ide-only"),
                               (args.worker_wake, "mu-worker-wake")):
            if enabled:
                subprocess.run(["git", "apply", HERE / "nvme" / (patch + ".patch")],
                               cwd=output / "overlay", check=True)
        if args.ahci_only:
            for name in ("AuroraCsmStorage.c", "AuroraCsmCore.c"):
                dst = output / "overlay" / name
                if not dst.exists():
                    shutil.copyfile(source / CSM / name, dst)
            subprocess.run(["git", "apply", "--whitespace=nowarn", HERE / "ahci-fast-io.patch"],
                           cwd=output / "overlay", check=True)
        if args.agx_present or args.agx_triangle:
            from agx.present.desktop import compose_desktop
            try:
                compose_desktop(source, output, *(args.agx_present or args.agx_triangle),
                                triangle=bool(args.agx_triangle), accel2d=args.accel2d,
                                render3d=args.render3d)
                if args.live_status:
                    subprocess.run(["git", "apply", HERE / "nvme/mu-agx-live.patch"],
                                   cwd=output / "overlay", check=True)
            except (OSError, ValueError) as exc:
                parser.error(str(exc))
        if args.live_control:
            shutil.copyfile(HERE / "nvme/Glass7Console.inc", output / "overlay/Glass7Console.inc")
            subprocess.run(["git", "apply", HERE / "nvme/mu-live-control.patch"],
                           cwd=output / "overlay", check=True)
        if args.live_status and args.accel2d:
            subprocess.run(["git", "apply", "--whitespace=nowarn", HERE / "nvme/mu-installed-accel2d.patch"],
                           cwd=output / "overlay", check=True)
    print(output / "overlay")
