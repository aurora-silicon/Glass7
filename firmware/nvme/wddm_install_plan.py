#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline pre-flight planner and 3-tier rollback verifier for installed J516c WDDM+Aero+Accel2D.

Never accesses live block devices or USB ports. Reads regular files only,
enforces every gate documented in INSTALLED_WDDM_FAILURE_MODES.md, and emits
atomic ESP staging and 1-command fail-closed rollback scripts plus manifests.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import sys

HERE = Path(__file__).resolve().parent
GLASS7_ROOT = HERE.parents[1]
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

from bind import require
from overlay import ENTRIES, IMAGE, LINE, PAGES, SECTOR, SLOTS
from overlay_update import MAP_BYTES, active_pages

SHA = hashlib.sha256

AGX_RESERVE_STATIC_CAP_MIB = 1720
AGX_RESERVE_HOST_CAP_MIB = 2048
MIN_POST_UPDATE_FREE_SLOTS = 2048  # 128 MiB free write headroom + 1 relocation slot
ESP_SAFETY_MARGIN_BYTES = 16 << 20  # 16 MiB FAT32 free-space margin

REQUIRED_ACCEL2D_SYMBOLS = (
    "g7_present_open",
    "g7_present_submit",
    "g7_present_close",
    "g7_agx_idle",
    "g7_agx_alloc_accel2d_pool",
    "g7_agx_2d_open",
    "g7_agx_2d_submit_batch",
    "g7_agx_2d_sync",
    "g7_agx_2d_is_faulted",
    "g7_agx_2d_get_telemetry",
    "g7_2d_open",
    "g7_2d_submit_batch",
    "g7_2d_sync",
    "g7_2d_close",
)


def _check_regular_file(path: Path, label: str, exact_size: int | None = None) -> Path:
    require(not path.is_symlink() and path.is_file(), f"{label} must be a regular file: {path}")
    resolved = path.resolve()
    require(not str(resolved).startswith("/dev/"), f"refusing device path for {label}: {resolved}")
    if exact_size is not None:
        require(resolved.stat().st_size == exact_size,
                f"{label} expected {exact_size} bytes, got {resolved.stat().st_size}")
    return resolved


def sha256_file(path: Path) -> str:
    h = SHA()
    with path.open("rb") as fh:
        while True:
            chunk = fh.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def verify_qualification_receipt(receipt_path: Path) -> dict:
    """Enforce FM-IW-13: require a passing bare-metal J516c RAM-only qualification receipt."""
    p = _check_regular_file(receipt_path, "qualification receipt")
    raw = p.read_bytes()
    data = json.loads(raw)

    # Support either full accel2d-final/evidence/verified.json or single board70/j516c.json.
    if isinstance(data, dict) and isinstance(data.get("results"), list):
        candidates = [r for r in data["results"] if isinstance(r, dict) and r.get("backend") == "j516c-ram"]
        require(len(candidates) == 1, "verified.json must contain exactly one j516c-ram result")
        hw = candidates[0]
        restored = data.get("restored")
        require(isinstance(restored, dict), "verified.json missing restored section")
        unchanged = set(restored.get("unchanged") or [])
        for req_item in ("live map", "published data", "base image, GPT and startup files"):
            require(req_item in unchanged, f"verified.json restored.unchanged missing {req_item!r}")
        usb = restored.get("usb") or {}
        st = usb.get("status") or {}
        disp = usb.get("display") or {}
        require(st.get("width") == 1728 and st.get("height") == 1117 and st.get("shell") == 1,
                "verified.json restored desktop must confirm 1728x1117 shell=1")
        require(disp.get("ok") == 1 and disp.get("w") == 1728 and disp.get("h") == 1117,
                "verified.json restored display check must confirm 1728x1117 ok=1")
        neg = data.get("negative_controls")
        if isinstance(neg, dict):
            require(all(v is True for v in neg.values()),
                    "verified.json contains a failing negative control")
        commit = data.get("commit")
    elif isinstance(data, dict) and data.get("backend") == "j516c-ram":
        hw = data
        restored = None
        commit = None
    else:
        raise ValueError("qualification receipt must be a J516c RAM-only verified.json or j516c.json")

    require(hw.get("backend") == "j516c-ram", "qualification must run on physical j516c-ram")
    for flag in ("passed", "aero_verified", "glass_verified", "fl91_caps_verified", "fl91_fmts_verified"):
        require(hw.get(flag) is True, f"qualification receipt failed gate: {flag} != True")
    if "os_build" in hw:
        require(hw["os_build"] == 7601, f"unexpected Windows build: {hw['os_build']}")
    if "wddm_version" in hw:
        require(isinstance(hw["wddm_version"], int) and hw["wddm_version"] >= 1105,
                f"unexpected WDDM version: {hw['wddm_version']}")
    if "winsat_mbs" in hw:
        require(isinstance(hw["winsat_mbs"], (int, float)) and hw["winsat_mbs"] > 0,
                "winsat_mbs must be positive")

    frames = hw.get("desktop_frames", hw.get("frames"))
    verified_frames = hw.get("verified_frame_samples", hw.get("verified"))
    require(isinstance(frames, int) and frames > 0, "no GPU desktop frames recorded")
    require(isinstance(verified_frames, int) and verified_frames > 0,
            "no verified GPU frame samples recorded")

    a2d = hw.get("accel2d")
    require(isinstance(a2d, dict), "qualification receipt missing accel2d telemetry")
    require(isinstance(a2d.get("batches"), int) and a2d["batches"] > 0,
            "accel2d.batches must be > 0")
    require(isinstance(a2d.get("ops"), int) and a2d["ops"] > 0,
            "accel2d.ops must be > 0")
    require(a2d.get("faults") == 0, f"accel2d recorded hardware faults: {a2d.get('faults')}")

    return {
        "receipt_path": str(p),
        "receipt_sha256": SHA(raw).hexdigest(),
        "commit": commit,
        "backend": hw["backend"],
        "profile": hw.get("profile", "j516c-ram"),
        "winsat_mbs": hw.get("winsat_mbs"),
        "d3dcheck_ms": hw.get("d3dcheck_ms"),
        "desktop_frames": frames,
        "verified_frame_samples": verified_frames,
        "accel2d": dict(a2d),
        "restored_verified": restored is not None,
    }


def verify_composed_desktop(desktop_json_path: Path) -> dict:
    """Enforce FM-IW-01..05: verify installed live-status + accel2d desktop.json audit."""
    p = _check_regular_file(desktop_json_path, "desktop.json")
    raw = p.read_bytes()
    audit = json.loads(raw)

    require(audit.get("target") == "j516c", "desktop.json target must be j516c")
    require(audit.get("profile") == "live-status",
            f"installed profile must be live-status, got {audit.get('profile')!r}")
    require(audit.get("guest_writes") == "persistent",
            f"installed guest_writes must be persistent, got {audit.get('guest_writes')!r}")
    require(audit.get("guest_gpu_caps") == 0, "guest_gpu_caps must remain 0")
    require(audit.get("accel2d") is True, "desktop.json missing accel2d=true")
    require(audit.get("wddm_irq") is True, "desktop.json missing wddm_irq=true")
    require(audit.get("installed_accel2d") is True, "desktop.json missing installed_accel2d=true")
    require(not audit.get("native_triangles") and not audit.get("combined"),
            "FM-IW-02: --agx-triangle / combined Mode 6 is forbidden in installed NVMe builds")

    reserve_mib = audit.get("agx_reserve_mib")
    limit_mib = audit.get("agx_reserve_limit_mib")
    require(isinstance(reserve_mib, int) and 0 < reserve_mib <= AGX_RESERVE_STATIC_CAP_MIB,
            f"FM-IW-01: agx_reserve_mib={reserve_mib} exceeds {AGX_RESERVE_STATIC_CAP_MIB} MiB static cap")
    require(limit_mib == AGX_RESERVE_HOST_CAP_MIB and reserve_mib <= limit_mib,
            f"FM-IW-01: agx_reserve_mib={reserve_mib} exceeds {AGX_RESERVE_HOST_CAP_MIB} MiB host cap")

    lib = audit.get("library") or {}
    cg = lib.get("codegen_audit") or {}
    require(cg.get("machine") == "IMAGE_FILE_MACHINE_ARM64", "G7Agx.lib must be ARM64")
    for k in ("duplicate_symbols", "strict_align_violations", "fltused_references", "chkstk_references"):
        require(cg.get(k) == 0, f"G7Agx.lib codegen violation: {k}={cg.get(k)}")

    link = audit.get("link") or {}
    require(link.get("machine") == "IMAGE_FILE_MACHINE_ARM64" and
            link.get("subsystem") == "IMAGE_SUBSYSTEM_EFI_APPLICATION" and
            link.get("imports") == 0,
            "EFI closed-link probe failed requirements")
    live_syms = set(link.get("verified_live_symbols") or [])
    missing = [s for s in REQUIRED_ACCEL2D_SYMBOLS if s not in live_syms]
    require(not missing, f"EFI closed-link probe missing required symbols: {missing}")

    return {
        "desktop_json_sha256": SHA(raw).hexdigest(),
        "firmware_pin": audit.get("firmware"),
        "profile": audit["profile"],
        "guest_writes": audit["guest_writes"],
        "agx_reserve_mib": reserve_mib,
        "agx_reserve_limit_mib": limit_mib,
        "agx_headroom_static_mib": AGX_RESERVE_STATIC_CAP_MIB - reserve_mib,
        "agx_headroom_host_mib": AGX_RESERVE_HOST_CAP_MIB - reserve_mib,
        "library_sha256": lib.get("sha256"),
        "library_size": lib.get("size"),
        "efi_probe_sha256": link.get("efi_sha256"),
        "max_stack_frame_bytes": cg.get("max_stack_frame_bytes"),
    }


def verify_wddm_driver(driver_dir: Path, inf_path: Path | None = None) -> dict:
    """Enforce FM-IW-11/12: verify wddm-panel-ps20 binaries and optional 1728x1117 INF."""
    require(not driver_dir.is_symlink() and driver_dir.is_dir(),
            f"driver directory must exist: {driver_dir}")
    files = {}
    for name in ("g7w11.sys", "g7umd.dll"):
        p = _check_regular_file(driver_dir / name, f"WDDM driver {name}")
        data = p.read_bytes()
        require(len(data) >= 4096 and data[:2] == b"MZ", f"{name} is not a valid PE image")
        files[name] = {"bytes": len(data), "sha256": SHA(data).hexdigest()}

    inf_info = None
    if inf_path is not None:
        ip = _check_regular_file(inf_path, "WDDM INF")
        text = ip.read_text(encoding="ascii", errors="strict")
        require("DefaultSettings.XResolution,0x00010001,1728" in text and
                "DefaultSettings.YResolution,0x00010001,1117" in text,
                "FM-IW-11: installed WDDM INF must configure 1728x1117 panel default")
        require("g7w11.sys" in text and "g7umd.dll" in text and "PCI\\VEN_1234&DEV_1111" in text,
                "WDDM INF missing required driver entries")
        inf_info = {"path": str(ip), "sha256": sha256_file(ip), "default_mode": [1728, 1117, 32]}

    return {
        "driver_dir": str(driver_dir.resolve()),
        "profile": "wddm-panel-ps20",
        "files": files,
        "inf": inf_info,
        "signing_requirements": {
            "bcd_testsigning": "Yes",
            "authenticode_digest": "sha1",
            "cert_stores": ["LocalMachine\\Root", "LocalMachine\\TrustedPublisher"],
            "install_method": "offline_clone_plus_overlay_update",
            "live_usb_maintenance_required": True,
        },
    }


def verify_esp_staging(
    *,
    xddm_aura: Path,
    xddm_mu: Path,
    wddm_aura: Path,
    wddm_mu: Path,
    esp_free_bytes: int,
    check_aura_binding: bool = True,
) -> dict:
    """Enforce FM-IW-05/15: verify ESP firmware pairs, trial-marker absence, and free space."""
    xa = _check_regular_file(xddm_aura, "XDDM backup aura.bin")
    xm = _check_regular_file(xddm_mu, "XDDM backup mu.fd")
    wa = _check_regular_file(wddm_aura, "WDDM new aura.bin")
    wm = _check_regular_file(wddm_mu, "WDDM new mu.fd")

    xa_bytes, xm_bytes = xa.read_bytes(), xm.read_bytes()
    wa_bytes, wm_bytes = wa.read_bytes(), wm.read_bytes()
    require(len(xa_bytes) > 0 and len(xm_bytes) > 0 and len(wa_bytes) > 0 and len(wm_bytes) > 0,
            "firmware binaries must be non-empty")

    # Installed WDDM aura.bin must never contain RAM-only trial markers or wintrial deadline.
    require(b"G7RAM1 final=" not in wa_bytes,
            "FM-IW-05: new aura.bin contains RAM-only G7RAM1 marker")
    require(b"wintrial=" not in wa_bytes,
            "FM-IW-05: new aura.bin contains bounded wintrial= deadline")

    xm_sha = SHA(xm_bytes)
    wm_sha = SHA(wm_bytes)
    xa_sha = SHA(xa_bytes)
    wa_sha = SHA(wa_bytes)
    if check_aura_binding:
        require(xm_sha.digest() in xa_bytes,
                "XDDM aura.bin does not contain paired SHA-256 digest of XDDM mu.fd")
        require(wm_sha.digest() in wa_bytes,
                "WDDM aura.bin does not contain paired SHA-256 digest of WDDM mu.fd")
        require(b";Glass7/mu.fd" in wa_bytes,
                "WDDM aura.bin missing winmu Glass7/mu.fd trailer")

    need_bytes = (
        len(xa_bytes) + len(xm_bytes) + len(wa_bytes) + len(wm_bytes) +
        MAP_BYTES + ESP_SAFETY_MARGIN_BYTES
    )
    require(esp_free_bytes >= need_bytes,
            f"FM-IW-15: insufficient ESP free space ({esp_free_bytes} < {need_bytes} bytes)")

    return {
        "esp_partition": "/dev/nvme0n1p6",
        "esp_mount": "/boot/efi",
        "esp_free_bytes": esp_free_bytes,
        "esp_required_bytes": need_bytes,
        "active_dir": "Glass7",
        "backup_dir": "Glass7/backup-xddm",
        "xddm_backup": {
            "aura.bin": {"bytes": len(xa_bytes), "sha256": xa_sha.hexdigest()},
            "mu.fd": {"bytes": len(xm_bytes), "sha256": xm_sha.hexdigest()},
            "glass7_sha256_lines": [
                f"{xa_sha.hexdigest()}  Glass7/aura.bin",
                f"{xm_sha.hexdigest()}  Glass7/mu.fd",
            ],
        },
        "wddm_new": {
            "aura.bin": {"bytes": len(wa_bytes), "sha256": wa_sha.hexdigest()},
            "mu.fd": {"bytes": len(wm_bytes), "sha256": wm_sha.hexdigest()},
            "glass7_sha256_lines": [
                f"{wa_sha.hexdigest()}  Glass7/aura.bin",
                f"{wm_sha.hexdigest()}  Glass7/mu.fd",
            ],
        },
    }


def verify_cow_update_plan(
    *,
    seal_path: Path,
    orig_maps_path: Path,
    overlay_plan_dir: Path,
    min_free_slots: int = MIN_POST_UPDATE_FREE_SLOTS,
) -> dict:
    """Enforce FM-IW-14: verify overlay_update.py plan never overwrites active bank or live slots."""
    seal_p = _check_regular_file(seal_path, "seal.bin", exact_size=SECTOR)
    orig_p = _check_regular_file(orig_maps_path, "orig maps.bin", exact_size=MAP_BYTES)
    require(not overlay_plan_dir.is_symlink() and overlay_plan_dir.is_dir(),
            f"overlay plan directory required: {overlay_plan_dir}")
    plan_p = _check_regular_file(overlay_plan_dir / "plan.json", "plan.json")
    new_maps_p = _check_regular_file(overlay_plan_dir / "maps.bin", "plan maps.bin", exact_size=MAP_BYTES)
    lines_p = _check_regular_file(overlay_plan_dir / "lines.bin", "plan lines.bin")

    seal = seal_p.read_bytes()
    require(struct.unpack_from("<8sII", seal) == (b"G7NVME01", SECTOR, 256) and
            struct.unpack_from("<Q", seal, 24)[0] == IMAGE,
            "invalid Glass7 24 GiB NVMe seal")
    orig_maps = orig_p.read_bytes()
    new_maps = new_maps_p.read_bytes()
    receipt = json.loads(plan_p.read_bytes())

    require(SHA(seal).hexdigest() == receipt.get("seal_sha256"), "seal_sha256 mismatch")
    require(SHA(orig_maps).hexdigest() == receipt.get("original_map_sha256"),
            "original_map_sha256 mismatch")
    require(SHA(new_maps).hexdigest() == receipt.get("map_sha256"), "map_sha256 mismatch")
    require(sha256_file(lines_p) == receipt.get("lines_sha256"), "lines_sha256 mismatch")

    line_count = receipt["line_count"]
    first_slot = receipt["first_slot"]
    require(isinstance(line_count, int) and line_count > 0, "empty overlay update")
    require(lines_p.stat().st_size == line_count * LINE, "lines.bin size mismatch")

    orig_pages, orig_slots = active_pages(orig_maps, seal)
    new_pages, new_slots = active_pages(new_maps, seal)

    require(first_slot == max(orig_slots, default=0) + 1,
            f"FM-IW-14: first_slot {first_slot} must be strictly above max live slot {max(orig_slots, default=0)}")
    require(first_slot + line_count < SLOTS, "FM-IW-14: tail slot range overflows partition")
    free_after = SLOTS - 1 - len(new_slots)
    require(free_after >= min_free_slots,
            f"FM-IW-14: post-update free slots {free_after} < required {min_free_slots}")

    # Check line 0 (boot MBR 64 KiB) was not modified.
    orig_by_line = {line: (slot, check) for slot, (line, check) in orig_slots.items()}
    new_by_line = {line: (slot, check) for slot, (line, check) in new_slots.items()}
    require(orig_by_line.get(0) == new_by_line.get(0), "FM-IW-14: boot line 0 must not change")

    # Verify strict inactive-bank-only update: original active bank page NEVER overwritten!
    changed_pages = []
    for i in range(PAGES):
        orig_gen, orig_pos = orig_pages[i]
        new_gen, new_pos = new_pages[i]
        other_pos = orig_pos ^ (PAGES * SECTOR)
        orig_active_bytes = orig_maps[orig_pos:orig_pos + SECTOR]
        new_same_bytes = new_maps[orig_pos:orig_pos + SECTOR]
        require(orig_active_bytes == new_same_bytes,
                f"FM-IW-14: active XDDM map page {i} at offset {orig_pos} was overwritten!")
        if new_pos == orig_pos:
            require(new_gen == orig_gen, f"unexpected generation change on unchanged page {i}")
            require(orig_maps[other_pos:other_pos + SECTOR] == new_maps[other_pos:other_pos + SECTOR],
                    f"unexpected inactive bank mutation on unchanged page {i}")
        else:
            require(new_pos == other_pos and new_gen == orig_gen + 1,
                    f"FM-IW-14: changed page {i} must advance exactly +1 in inactive bank")
            changed_pages.append({
                "page_index": i,
                "xddm_bank_sector": orig_pos // SECTOR,
                "xddm_generation": orig_gen,
                "wddm_bank_sector": other_pos // SECTOR,
                "wddm_generation": new_gen,
            })

    require(len(changed_pages) == receipt.get("changed_pages"),
            "changed_pages count mismatch with plan.json")

    return {
        "partition": "/dev/nvme0n1p14",
        "seal_sha256": receipt["seal_sha256"],
        "original_map_sha256": receipt["original_map_sha256"],
        "wddm_map_sha256": receipt["map_sha256"],
        "xddm_live_sha256": receipt["live_sha256"],
        "lines_sha256": receipt["lines_sha256"],
        "first_slot": first_slot,
        "line_count": line_count,
        "data_lba_offset_4k": (24 << 18) + (10 << 8) + (first_slot - 1) * 16,
        "map_lba_offset_4k": (24 << 18) + (2 << 8),
        "orig_live_slots": len(orig_slots),
        "final_live_slots": len(new_slots),
        "free_slots_after": free_after,
        "free_mib_after": round(free_after / 16.0, 2),
        "changed_page_count": len(changed_pages),
        "changed_pages": changed_pages,
        "active_xddm_bank_untouched": True,
    }


def plan_cow_rollback(
    *,
    seal: bytes,
    orig_xddm_maps: bytes,
    expected_wddm_maps: bytes,
    current_maps: bytes,
    expected_xddm_live_sha256: str,
    read_slot,
) -> dict:
    """Compute a 3-tier fail-closed COW map rollback plan (FM-IW-16).

    - Always audits every (line, slot, check) referenced by orig_xddm_maps against
      read_slot(slot) and verifies the full expected_xddm_live_sha256 first.
    - Tier 3 (FAIL CLOSED): any clobbered XDDM slot refuses map-only rollback.
    - Tier 1 (Zero-write instant revert): current_maps == expected_wddm_maps ->
      overwrites ONLY the WDDM-written inactive bank pages with exact pre-update
      bytes; NEVER touches the active XDDM bank! Output is bit-identical to orig_xddm_maps.
    - Tier 2 (Post-write non-destructive generation-bump rollback): live WDDM writes
      occurred but zero XDDM slots were overwritten -> writes each differing page's
      XDDM entries at generation = current_active_gen + 1 into the CURRENTLY INACTIVE
      bank (never overwriting the currently active bank!).
    """
    orig_pages, orig_slots = active_pages(orig_xddm_maps, seal)
    cur_pages, cur_slots = active_pages(current_maps, seal)
    orig_by_line = {line: (slot, check) for slot, (line, check) in orig_slots.items()}

    # Mandatory pre-rollback data integrity check across all XDDM live slots.
    live = SHA()
    clobbered = []
    for line in sorted(orig_by_line):
        slot, check4 = orig_by_line[line]
        block = read_slot(slot)
        require(len(block) == LINE, f"short slot read for slot {slot}")
        actual4 = SHA(block).digest()[:4]
        if actual4 != check4:
            clobbered.append({
                "line": line,
                "slot": slot,
                "expected_check4": check4.hex(),
                "actual_check4": actual4.hex(),
            })
        live.update(struct.pack("<II", line, slot))
        live.update(block)

    live_hex = live.hexdigest()
    if clobbered or live_hex != expected_xddm_live_sha256:
        return {
            "ok": False,
            "tier": 3,
            "strategy": "fail_closed_slot_clobbered",
            "reason": "One or more XDDM data slots were overwritten during live WDDM writes; "
                      "refusing map-only rollback. Restore from off-partition XDDM backup.",
            "expected_xddm_live_sha256": expected_xddm_live_sha256,
            "observed_xddm_live_sha256": live_hex,
            "clobbered_count": len(clobbered),
            "clobbered_slots": clobbered[:32],
            "writes": [],
            "rolled_maps": None,
        }

    # Tier 1: zero guest writes occurred after staging (exact inactive-bank revert).
    if current_maps == expected_wddm_maps:
        rolled = bytearray(current_maps)
        writes = []
        for i in range(PAGES):
            orig_gen, orig_pos = orig_pages[i]
            other_pos = orig_pos ^ (PAGES * SECTOR)
            require(current_maps[orig_pos:orig_pos + SECTOR] == orig_xddm_maps[orig_pos:orig_pos + SECTOR],
                    f"Tier 1 invariant violated: XDDM active page {i} drifted")
            if current_maps[other_pos:other_pos + SECTOR] != orig_xddm_maps[other_pos:other_pos + SECTOR]:
                restore_bytes = orig_xddm_maps[other_pos:other_pos + SECTOR]
                rolled[other_pos:other_pos + SECTOR] = restore_bytes
                writes.append((other_pos, restore_bytes))
        rolled_bytes = bytes(rolled)
        require(rolled_bytes == orig_xddm_maps, "Tier 1 revert did not reproduce exact original maps")
        _, verify_slots = active_pages(rolled_bytes, seal)
        require(verify_slots == orig_slots, "Tier 1 slot verification failed")
        return {
            "ok": True,
            "tier": 1,
            "strategy": "zero_write_inactive_bank_revert",
            "active_bank_untouched": True,
            "bit_identical_to_original": True,
            "page_writes": len(writes),
            "rolled_map_sha256": SHA(rolled_bytes).hexdigest(),
            "observed_xddm_live_sha256": live_hex,
            "writes": writes,
            "rolled_maps": rolled_bytes,
        }

    # Tier 2: live WDDM writes occurred, but all XDDM slots survived intact.
    # Publish XDDM entries at current_active_gen + 1 strictly into the INACTIVE bank!
    rolled = bytearray(current_maps)
    writes = []
    for i in range(PAGES):
        orig_gen, orig_pos = orig_pages[i]
        cur_gen, cur_pos = cur_pages[i]
        orig_entries = orig_xddm_maps[orig_pos + 48:orig_pos + 48 + ENTRIES * 8]
        cur_entries = current_maps[cur_pos + 48:cur_pos + 48 + ENTRIES * 8]
        if orig_entries == cur_entries:
            continue
        require(cur_gen < (1 << 64) - 1, f"generation overflow on page {i}")
        target_pos = cur_pos ^ (PAGES * SECTOR)
        new_page = bytearray(orig_xddm_maps[orig_pos:orig_pos + SECTOR])
        struct.pack_into("<Q", new_page, 0, cur_gen + 1)
        new_page[-32:] = SHA(new_page[:-32]).digest()
        page_bytes = bytes(new_page)
        rolled[target_pos:target_pos + SECTOR] = page_bytes
        writes.append((target_pos, page_bytes))

    rolled_bytes = bytes(rolled)
    _, verify_slots = active_pages(rolled_bytes, seal)
    require(verify_slots == orig_slots, "Tier 2 rolled-back slots do not match XDDM snapshot")
    # Confirm no active bank page from current_maps was overwritten.
    for i in range(PAGES):
        _, cur_pos = cur_pages[i]
        require(rolled_bytes[cur_pos:cur_pos + SECTOR] == current_maps[cur_pos:cur_pos + SECTOR],
                f"Tier 2 invariant violated: overwrote active page {i}")

    return {
        "ok": True,
        "tier": 2,
        "strategy": "generation_bumped_inactive_bank_rollback",
        "active_bank_untouched": True,
        "bit_identical_to_original": False,
        "page_writes": len(writes),
        "rolled_map_sha256": SHA(rolled_bytes).hexdigest(),
        "observed_xddm_live_sha256": live_hex,
        "writes": writes,
        "rolled_maps": rolled_bytes,
    }


def _render_stage_script(plan_doc: dict) -> str:
    esp = plan_doc["esp"]
    cow = plan_doc["cow_update"]
    wddm_aura_sha = esp["wddm_new"]["aura.bin"]["sha256"]
    wddm_mu_sha = esp["wddm_new"]["mu.fd"]["sha256"]
    xddm_aura_sha = esp["xddm_backup"]["aura.bin"]["sha256"]
    xddm_mu_sha = esp["xddm_backup"]["mu.fd"]["sha256"]
    xddm_manifest_text = "\n".join(esp["xddm_backup"]["glass7_sha256_lines"]) + "\n"
    xddm_manifest_sha = SHA(xddm_manifest_text.encode("ascii")).hexdigest()
    return f"""#!/bin/bash
# SPDX-License-Identifier: MIT
# Generated by wddm_install_plan.py — Atomic J516c Installed WDDM+Aero+Accel2D Stager.
# Run as root from Arch Linux ARM ONLY after verifying all offline receipts.
# Never auto-reboots; leaves Aurora Arch Linux ARM as the permanent default.
set -euo pipefail
export PATH=/usr/bin:/usr/sbin
umask 077

STAGING_DIR="${{1:?Usage: $0 <STAGING_DIR_WITH_PLAN_AND_BINARIES>}}"
BACKUP_ESP="/boot/efi/Glass7/backup-xddm"
PART="/dev/nvme0n1p14"
MAP_OFF_4K="{cow['map_lba_offset_4k']}"
DATA_OFF_4K="{cow['data_lba_offset_4k']}"
LINE_COUNT="{cow['line_count']}"

fail() {{ printf 'WDDM stage aborted: %s\\n' "$*" >&2; exit 1; }}
[[ $EUID == 0 ]] || fail 'Must run as root from Arch.'
grep -aq '^apple,j516c' /proc/device-tree/compatible || fail 'Expected J516c.'
[[ $(findmnt -no SOURCE,FSTYPE /boot/efi) == '/dev/nvme0n1p6 vfat' ]] || fail 'Unexpected ESP.'
[[ $(aurora-bless --get-boot) == 'Aurora Arch Linux ARM' &&
   $(aurora-bless --get-boot --next) == 'Aurora Arch Linux ARM' ]] || fail 'Arch must stay default.'

exec 9>/run/glass7.lock
flock -n 9 || fail 'Another Glass7 operation is in progress.'
[[ ! -e /boot/efi/aura-proxy ]] || fail 'Proxy boot pending.'
if [[ -e /boot/efi/aura-try ]]; then
    printf 'spent\\nGlass7/aura.bin\\n' | cmp -s - /boot/efi/aura-try || fail 'Trial boot pending.'
fi

# 1. Verify current XDDM ESP binaries and on-disk NVMe map match the exact snapshot.
glass7 --check || fail 'Pre-flight glass7 --check failed.'
(cd /boot/efi && sha256sum -c /etc/glass7.sha256) || fail 'Current ESP pair mismatch.'
printf '%s  /boot/efi/Glass7/aura.bin\\n%s  /boot/efi/Glass7/mu.fd\\n' \\
    '{xddm_aura_sha}' '{xddm_mu_sha}' | sha256sum -c - || fail 'Current ESP is not expected XDDM baseline.'

CUR_MAP_SHA=$(dd if="$PART" bs=4096 skip="$MAP_OFF_4K" count=2048 iflag=direct status=none | sha256sum | awk '{{print $1}}')
[[ "$CUR_MAP_SHA" == '{cow['original_map_sha256']}' ]] || fail 'On-disk NVMe map changed since snapshot.'

# 2. Verify staged inputs before mutating anything.
printf '%s  %s/aura.bin\\n%s  %s/mu.fd\\n%s  %s/lines.bin\\n%s  %s/maps.bin\\n' \\
    '{wddm_aura_sha}' "$STAGING_DIR" '{wddm_mu_sha}' "$STAGING_DIR" \\
    '{cow['lines_sha256']}' "$STAGING_DIR" '{cow['wddm_map_sha256']}' "$STAGING_DIR" | sha256sum -c - \\
    || fail 'Staged WDDM artifact digest mismatch.'

FREE_ESP=$(df -PB1 /boot/efi | awk 'NR==2{{print $4}}')
(( FREE_ESP >= {esp['esp_required_bytes']} )) || fail 'Insufficient ESP free space.'

# 3. Create verified XDDM backup snapshot on ESP BEFORE touching active files or NVMe.
mkdir -p "$BACKUP_ESP"
cp -f /boot/efi/Glass7/aura.bin "$BACKUP_ESP/aura.bin.tmp"
cp -f /boot/efi/Glass7/mu.fd "$BACKUP_ESP/mu.fd.tmp"
cp -f /etc/glass7.sha256 "$BACKUP_ESP/glass7.sha256.tmp"
dd if="$PART" bs=4096 skip="$MAP_OFF_4K" count=2048 iflag=direct status=none >"$BACKUP_ESP/maps.bin.tmp"
sync -f /boot/efi
mv -T "$BACKUP_ESP/aura.bin.tmp" "$BACKUP_ESP/aura.bin"
mv -T "$BACKUP_ESP/mu.fd.tmp" "$BACKUP_ESP/mu.fd"
mv -T "$BACKUP_ESP/glass7.sha256.tmp" "$BACKUP_ESP/glass7.sha256"
mv -T "$BACKUP_ESP/maps.bin.tmp" "$BACKUP_ESP/maps.bin"
sync -f /boot/efi
printf '%s  %s/aura.bin\\n%s  %s/mu.fd\\n%s  %s/maps.bin\\n%s  %s/glass7.sha256\\n' \\
    '{xddm_aura_sha}' "$BACKUP_ESP" '{xddm_mu_sha}' "$BACKUP_ESP" \\
    '{cow['original_map_sha256']}' "$BACKUP_ESP" '{xddm_manifest_sha}' "$BACKUP_ESP" | sha256sum -c - \\
    || fail 'Backup verification failed.'

# 4. Write new COW data slots strictly into unused tail, flush, and read-back verify.
dd if="$STAGING_DIR/lines.bin" of="$PART" bs=4096 seek="$DATA_OFF_4K" count=$((LINE_COUNT * 16)) \\
    oflag=direct conv=notrunc,fsync status=none
RB_LINES_SHA=$(dd if="$PART" bs=4096 skip="$DATA_OFF_4K" count=$((LINE_COUNT * 16)) iflag=direct status=none | sha256sum | awk '{{print $1}}')
[[ "$RB_LINES_SHA" == '{cow['lines_sha256']}' ]] || fail 'NVMe lines.bin read-back mismatch; map untouched!'

# 5. Publish ONLY the inactive COW bank pages (never overwriting the active XDDM bank).
python3 -I - "$STAGING_DIR/maps.bin" "$BACKUP_ESP/maps.bin" "$PART" "$MAP_OFF_4K" <<'PY'
import hashlib, os, sys
new_maps = open(sys.argv[1], "rb").read()
old_maps = open(sys.argv[2], "rb").read()
part_path = sys.argv[3]
map_off = int(sys.argv[4]) * 4096
assert len(new_maps) == len(old_maps) == 8 << 20
fd = os.open(part_path, os.O_RDWR | os.O_SYNC)
try:
    for sec in range(2048):
        pos = sec * 4096
        if new_maps[pos:pos + 4096] != old_maps[pos:pos + 4096]:
            os.pwrite(fd, new_maps[pos:pos + 4096], map_off + pos)
    os.fsync(fd)
finally:
    os.close(fd)
PY

FINAL_MAP_SHA=$(dd if="$PART" bs=4096 skip="$MAP_OFF_4K" count=2048 iflag=direct status=none | sha256sum | awk '{{print $1}}')
[[ "$FINAL_MAP_SHA" == '{cow['wddm_map_sha256']}' ]] || fail 'Published map verification failed.'

# 6. Atomically stage new WDDM+Accel2D ESP pair and /etc/glass7.sha256.
cp -f "$STAGING_DIR/aura.bin" /boot/efi/Glass7/aura.bin.new
cp -f "$STAGING_DIR/mu.fd" /boot/efi/Glass7/mu.fd.new
sync -f /boot/efi
mv -T /boot/efi/Glass7/aura.bin.new /boot/efi/Glass7/aura.bin
mv -T /boot/efi/Glass7/mu.fd.new /boot/efi/Glass7/mu.fd
sync -f /boot/efi

cat <<'EOF' >/etc/glass7.sha256.new
{esp['wddm_new']['glass7_sha256_lines'][0]}
{esp['wddm_new']['glass7_sha256_lines'][1]}
EOF
sync -f /etc
mv -T /etc/glass7.sha256.new /etc/glass7.sha256
sync -f /etc

# 7. Final fail-closed launcher check. Arch stays default; operator invokes sudo glass7.
glass7 --check
echo 'WDDM+Aero+Accel2D staged cleanly. Run sudo glass7 for a one-shot boot; rollback_xddm.sh restores XDDM.'
"""


def _render_rollback_script(plan_doc: dict) -> str:
    esp = plan_doc["esp"]
    cow = plan_doc["cow_update"]
    xddm_aura_sha = esp["xddm_backup"]["aura.bin"]["sha256"]
    xddm_mu_sha = esp["xddm_backup"]["mu.fd"]["sha256"]
    xddm_manifest_text = "\n".join(esp["xddm_backup"]["glass7_sha256_lines"]) + "\n"
    xddm_manifest_sha = SHA(xddm_manifest_text.encode("ascii")).hexdigest()
    return f"""#!/bin/bash
# SPDX-License-Identifier: MIT
# Generated by wddm_install_plan.py — 1-Command Instantaneous XDDM 1728x1117 Rollback.
# Enforces FM-IW-16 3-tier COW rollback: NEVER overwrites the active map bank and
# FAILS CLOSED if any XDDM data slot was reused and overwritten during WDDM writes.
set -euo pipefail
export PATH=/usr/bin:/usr/sbin
umask 077

BACKUP_ESP="/boot/efi/Glass7/backup-xddm"
PART="/dev/nvme0n1p14"
MAP_OFF_4K="{cow['map_lba_offset_4k']}"
DATA_BASE_4K="$(( (24 << 18) + (10 << 8) ))"
EXPECTED_ORIG_MAP_SHA="{cow['original_map_sha256']}"
EXPECTED_WDDM_MAP_SHA="{cow['wddm_map_sha256']}"
EXPECTED_XDDM_LIVE_SHA="{cow['xddm_live_sha256']}"

fail() {{ printf 'XDDM rollback aborted: %s\\n' "$*" >&2; exit 1; }}
[[ $EUID == 0 ]] || fail 'Must run as root from Arch.'
grep -aq '^apple,j516c' /proc/device-tree/compatible || fail 'Expected J516c.'
[[ $(findmnt -no SOURCE,FSTYPE /boot/efi) == '/dev/nvme0n1p6 vfat' ]] || fail 'Unexpected ESP.'
[[ $(aurora-bless --get-boot) == 'Aurora Arch Linux ARM' &&
   $(aurora-bless --get-boot --next) == 'Aurora Arch Linux ARM' ]] || fail 'Arch must stay default.'

exec 9>/run/glass7.lock
flock -n 9 || fail 'Another Glass7 operation is in progress.'
[[ ! -e /boot/efi/aura-proxy ]] || fail 'Proxy boot pending.'

# 1. Verify backup-xddm artifacts on ESP before touching anything.
printf '%s  %s/aura.bin\\n%s  %s/mu.fd\\n%s  %s/maps.bin\\n%s  %s/glass7.sha256\\n' \\
    '{xddm_aura_sha}' "$BACKUP_ESP" '{xddm_mu_sha}' "$BACKUP_ESP" \\
    "$EXPECTED_ORIG_MAP_SHA" "$BACKUP_ESP" '{xddm_manifest_sha}' "$BACKUP_ESP" | sha256sum -c - \\
    || fail 'backup-xddm integrity check failed.'

# 2. Execute 3-tier COW map rollback (Tier 1 inactive revert / Tier 2 gen-bump / Tier 3 fail-closed).
python3 -I - "$BACKUP_ESP/maps.bin" "$PART" "$MAP_OFF_4K" "$DATA_BASE_4K" \\
    "$EXPECTED_WDDM_MAP_SHA" "$EXPECTED_XDDM_LIVE_SHA" <<'PY'
import hashlib, os, struct, sys

SECTOR = 4096
PAGES = 1024
ENTRIES = 384
LINE = 65536
MAP_BYTES = 2 * PAGES * SECTOR
SLOTS = ((8 << 30) - (10 << 20)) // LINE
SHA = hashlib.sha256

def parse_active(maps, seal):
    pages, slots = [], {{}}
    binding = SHA(seal).digest()
    for i in range(PAGES):
        vers = []
        for bank in (0, PAGES):
            pos = (bank + i) * SECTOR
            pg = maps[pos:pos + SECTOR]
            if not any(pg):
                continue
            gen, idx, magic, key = struct.unpack_from("<QI4s32s", pg)
            if not (gen and (idx, magic, key) == (i, b"G7C1", binding) and SHA(pg[:-32]).digest() == pg[-32:]):
                raise SystemExit(f"Invalid COW map page {{i}}")
            vers.append((gen, pos))
        if not vers or (len(vers) == 2 and abs(vers[0][0] - vers[1][0]) != 1):
            raise SystemExit(f"Ambiguous COW map page {{i}}")
        gen, pos = max(vers)
        pages.append((gen, pos))
        for j in range(ENTRIES):
            slot, check = struct.unpack_from("<I4s", maps, pos + 48 + j * 8)
            if slot:
                if slot > SLOTS or slot in slots:
                    raise SystemExit(f"Duplicate/invalid slot {{slot}}")
                slots[slot] = (i * ENTRIES + j, check)
            elif check != bytes(4):
                raise SystemExit("Nonzero checksum on empty slot")
    return pages, slots

orig_maps = open(sys.argv[1], "rb").read()
part_path = sys.argv[2]
map_off = int(sys.argv[3]) * SECTOR
data_base = int(sys.argv[4]) * SECTOR
exp_wddm_sha = sys.argv[5]
exp_live_sha = sys.argv[6]

fd = os.open(part_path, os.O_RDWR | os.O_SYNC)
try:
    seal = os.pread(fd, SECTOR, 0)
    cur_maps = os.pread(fd, MAP_BYTES, map_off)
    orig_pages, orig_slots = parse_active(orig_maps, seal)
    cur_pages, _ = parse_active(cur_maps, seal)

    # Mandatory pre-rollback XDDM live slot integrity audit.
    orig_by_line = {{line: (slot, chk) for slot, (line, chk) in orig_slots.items()}}
    live = SHA()
    for line in sorted(orig_by_line):
        slot, chk = orig_by_line[line]
        blk = os.pread(fd, LINE, data_base + (slot - 1) * LINE)
        if len(blk) != LINE or SHA(blk).digest()[:4] != chk:
            raise SystemExit(f"TIER 3 FAIL-CLOSED: XDDM slot {{slot}} (line {{line}}) clobbered! Restore full backup.")
        live.update(struct.pack("<II", line, slot))
        live.update(blk)
    if live.hexdigest() != exp_live_sha:
        raise SystemExit("TIER 3 FAIL-CLOSED: XDDM live_sha256 mismatch! Restore full backup.")

    if SHA(cur_maps).hexdigest() == exp_wddm_sha:
        tier = 1
        for i in range(PAGES):
            _, orig_pos = orig_pages[i]
            other_pos = orig_pos ^ (PAGES * SECTOR)
            if cur_maps[other_pos:other_pos + SECTOR] != orig_maps[other_pos:other_pos + SECTOR]:
                os.pwrite(fd, orig_maps[other_pos:other_pos + SECTOR], map_off + other_pos)
    else:
        tier = 2
        for i in range(PAGES):
            _, orig_pos = orig_pages[i]
            cur_gen, cur_pos = cur_pages[i]
            if orig_maps[orig_pos + 48:orig_pos + 48 + ENTRIES * 8] == cur_maps[cur_pos + 48:cur_pos + 48 + ENTRIES * 8]:
                continue
            if cur_gen >= (1 << 64) - 1:
                raise SystemExit(f"Generation overflow on page {{i}}")
            target_pos = cur_pos ^ (PAGES * SECTOR)
            pg = bytearray(orig_maps[orig_pos:orig_pos + SECTOR])
            struct.pack_into("<Q", pg, 0, cur_gen + 1)
            pg[-32:] = SHA(pg[:-32]).digest()
            os.pwrite(fd, bytes(pg), map_off + target_pos)
    os.fsync(fd)
    final_maps = os.pread(fd, MAP_BYTES, map_off)
    _, final_slots = parse_active(final_maps, seal)
    if final_slots != orig_slots:
        raise SystemExit("Post-rollback slot verification failed!")
    print(f"COW rollback succeeded via Tier {{tier}} ({{len(final_slots)}} XDDM slots intact).")
finally:
    os.close(fd)
PY

# 3. Atomically restore verified XDDM ESP firmware pair and /etc/glass7.sha256.
cp -f "$BACKUP_ESP/aura.bin" /boot/efi/Glass7/aura.bin.rb
cp -f "$BACKUP_ESP/mu.fd" /boot/efi/Glass7/mu.fd.rb
sync -f /boot/efi
mv -T /boot/efi/Glass7/aura.bin.rb /boot/efi/Glass7/aura.bin
mv -T /boot/efi/Glass7/mu.fd.rb /boot/efi/Glass7/mu.fd
sync -f /boot/efi

cp -f "$BACKUP_ESP/glass7.sha256" /etc/glass7.sha256.rb
sync -f /etc
mv -T /etc/glass7.sha256.rb /etc/glass7.sha256
sync -f /etc

(cd /boot/efi && sha256sum -c /etc/glass7.sha256) || fail 'Restored ESP hash verification failed.'
glass7 --check
echo 'Rollback to verified XDDM 1728x1117 desktop COMPLETE. Arch remains default.'
"""


def build_install_plan(
    *,
    receipt_path: Path,
    desktop_json_path: Path,
    driver_dir: Path,
    driver_inf: Path | None,
    xddm_aura: Path,
    xddm_mu: Path,
    wddm_aura: Path,
    wddm_mu: Path,
    seal_path: Path,
    orig_maps_path: Path,
    overlay_plan_dir: Path,
    esp_free_bytes: int,
    out_dir: Path,
    min_free_slots: int = MIN_POST_UPDATE_FREE_SLOTS,
    check_aura_binding: bool = True,
) -> dict:
    """Run every pre-flight gate and emit the complete staging + rollback bundle."""
    require(not out_dir.is_symlink() and not out_dir.exists(),
            f"choose a new private output directory: {out_dir}")
    resolved_out = out_dir.resolve()
    require(not resolved_out.is_relative_to(GLASS7_ROOT),
            "keep deployment plan output outside the Glass7 repository")

    qual = verify_qualification_receipt(receipt_path)
    desktop = verify_composed_desktop(desktop_json_path)
    driver = verify_wddm_driver(driver_dir, driver_inf)
    esp = verify_esp_staging(
        xddm_aura=xddm_aura,
        xddm_mu=xddm_mu,
        wddm_aura=wddm_aura,
        wddm_mu=wddm_mu,
        esp_free_bytes=esp_free_bytes,
        check_aura_binding=check_aura_binding,
    )
    cow = verify_cow_update_plan(
        seal_path=seal_path,
        orig_maps_path=orig_maps_path,
        overlay_plan_dir=overlay_plan_dir,
        min_free_slots=min_free_slots,
    )

    plan_doc = {
        "schema": "glass7.installed-wddm-plan.v1",
        "target": "j516c",
        "offline_only": True,
        "qualification": qual,
        "composed_firmware": desktop,
        "wddm_driver": driver,
        "esp": esp,
        "cow_update": cow,
        "memory_budget": {
            "g7_agx_reserve_mib": desktop["agx_reserve_mib"],
            "static_cap_mib": AGX_RESERVE_STATIC_CAP_MIB,
            "host_cap_mib": AGX_RESERVE_HOST_CAP_MIB,
            "breakdown_mib": {
                "retain_nc_dma": 1564,
                "present_readback_cached": 36,
                "accel2d_surface_pool_cached": 64,
                "accel2d_scratch_cached": 16,
                "agx_host_structs_cached": 32,
            },
            "within_budget": desktop["agx_reserve_mib"] <= AGX_RESERVE_HOST_CAP_MIB,
        },
        "rollback": {
            "guaranteed_1_command": "sudo bash rollback_xddm.sh",
            "tiers": [
                "Tier 1: Zero-write inactive-bank revert (bit-identical original map, active XDDM bank untouched)",
                "Tier 2: Post-write generation-bumped inactive-bank rollback (requires full XDDM live_sha256 match)",
                "Tier 3: Clobbered-slot fail-closed refusal (requires off-partition XDDM backup restore)",
            ],
            "backup_esp_dir": "/boot/efi/Glass7/backup-xddm",
            "arch_default_preserved": True,
        },
    }

    resolved_out.mkdir(mode=0o700, parents=True)
    (resolved_out / "install_plan.json").write_text(json.dumps(plan_doc, indent=2) + "\n")
    (resolved_out / "glass7.sha256.wddm").write_text(
        "\n".join(esp["wddm_new"]["glass7_sha256_lines"]) + "\n"
    )
    (resolved_out / "glass7.sha256.xddm").write_text(
        "\n".join(esp["xddm_backup"]["glass7_sha256_lines"]) + "\n"
    )
    stage_sh = resolved_out / "stage_wddm.sh"
    rollback_sh = resolved_out / "rollback_xddm.sh"
    stage_sh.write_text(_render_stage_script(plan_doc))
    rollback_sh.write_text(_render_rollback_script(plan_doc))
    stage_sh.chmod(0o700)
    rollback_sh.chmod(0o700)
    return plan_doc


def main(argv: list[str] | None = None) -> int:
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_rec = sub.add_parser("verify-receipt", help="verify a J516c RAM-only qualification receipt")
    p_rec.add_argument("receipt", type=Path)

    p_plan = sub.add_parser("plan", help="verify all gates and emit atomic staging + rollback bundle")
    for opt in (
        "--receipt", "--desktop-json", "--driver-dir",
        "--xddm-aura", "--xddm-mu", "--wddm-aura", "--wddm-mu",
        "--seal", "--orig-maps", "--overlay-plan", "--out",
    ):
        p_plan.add_argument(opt, type=Path, required=True)
    p_plan.add_argument("--driver-inf", type=Path, default=None)
    p_plan.add_argument("--esp-free-bytes", type=int, required=True)
    p_plan.add_argument("--min-free-slots", type=int, default=MIN_POST_UPDATE_FREE_SLOTS)

    args = parser.parse_args(argv)
    if args.cmd == "verify-receipt":
        print(json.dumps(verify_qualification_receipt(args.receipt), indent=2))
        return 0
    if args.cmd == "plan":
        doc = build_install_plan(
            receipt_path=args.receipt,
            desktop_json_path=args.desktop_json,
            driver_dir=args.driver_dir,
            driver_inf=args.driver_inf,
            xddm_aura=args.xddm_aura,
            xddm_mu=args.xddm_mu,
            wddm_aura=args.wddm_aura,
            wddm_mu=args.wddm_mu,
            seal_path=args.seal,
            orig_maps_path=args.orig_maps,
            overlay_plan_dir=args.overlay_plan,
            esp_free_bytes=args.esp_free_bytes,
            out_dir=args.out,
            min_free_slots=args.min_free_slots,
        )
        print(json.dumps(doc, indent=2))
        return 0
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
