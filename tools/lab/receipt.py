"""Produce a privacy-limited receipt from one volatile Aura hardware session.

A telemetry heartbeat alone never counts as a Windows desktop. This parser
emits only validated fields and digests. Raw logs must stay on the test host.
"""
import argparse
from hashlib import file_digest
import json
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[2]
if str(ROOT / "firmware") not in sys.path:
    sys.path.insert(0, str(ROOT / "firmware"))
from prepare import DEFAULT_TARGET, load_target

BUILDS = {"vista": (0, 6002), "win7": (1, 7601), "win81": (3, 9600)}


def _parse_int_opt(val, default):
    if val is None:
        return default
    if isinstance(val, int) and not isinstance(val, bool):
        return val
    return int(str(val), 0)


def _norm_hex_opt(val, default):
    if val is None:
        return default
    if isinstance(val, int) and not isinstance(val, bool):
        return f"0x{val:x}"
    return f"0x{int(str(val), 0):x}"


def _resolve_session_target(run, manifest, profile):
    """Resolve expected chip/board/model/CPU/fan metadata from session or target descriptors."""
    session_meta = None
    session_path = run / "session.json"
    if session_path.is_file() and not session_path.is_symlink():
        session_meta = json.loads(session_path.read_bytes())

    sess_target = (session_meta.get("target")
                   if isinstance(session_meta, dict) and isinstance(session_meta.get("target"), dict)
                   else {})
    prof_target = profile.get("target") if isinstance(profile.get("target"), dict) else {}

    slug = (sess_target.get("slug")
            or prof_target.get("slug")
            or manifest.get("device")
            or DEFAULT_TARGET)
    try:
        meta = dict(load_target(slug))
    except ValueError:
        meta = dict(load_target(DEFAULT_TARGET))
        meta["slug"] = slug
        meta["mu_device"] = manifest.get("device", slug)
        meta["display_name"] = str(slug).upper()

    # Merge profile.json target overrides (e.g. non-j516c runs without session.json)
    for src in (prof_target, sess_target):
        if src.get("model"):
            meta["model"] = str(src["model"])
        if src.get("display_name"):
            meta["display_name"] = str(src["display_name"])
        if src.get("mu_device"):
            meta["mu_device"] = str(src["mu_device"])
        if src.get("chip_id") is not None:
            meta["chip_id"] = _norm_hex_opt(src["chip_id"], meta["chip_id"])
        if src.get("board_id") is not None:
            meta["board_id"] = _norm_hex_opt(src["board_id"], meta["board_id"])
        if src.get("physical_cpus"):
            meta["physical_cpus"] = tuple(int(x) for x in src["physical_cpus"])
        if src.get("default_physical_cpus") is not None:
            meta["default_physical_cpus"] = int(src["default_physical_cpus"])
        if src.get("p_cores") is not None:
            meta["p_cores"] = int(src["p_cores"])
        if "trackpad_firmware" in src:
            meta["trackpad_firmware"] = src["trackpad_firmware"]
        if src.get("expected_fan_mask") is not None:
            meta["expected_fan_mask"] = _parse_int_opt(src["expected_fan_mask"], meta["expected_fan_mask"])
        elif src.get("fan_count") is not None:
            fc = int(src["fan_count"])
            meta["expected_fan_mask"] = 0x00 if fc <= 0 else (0x40 if fc == 1 else 0xC0)

    # Guarantee J516c defaults whenever fields are absent
    meta["model"] = meta.get("model") or "Mac15,9"
    meta["display_name"] = meta.get("display_name") or "J516c"
    meta["chip_id"] = _norm_hex_opt(meta.get("chip_id"), "0x6031")
    if meta["slug"] == DEFAULT_TARGET:
        meta["board_id"] = _norm_hex_opt(meta.get("board_id"), "0x46")
    elif meta.get("board_id") is not None:
        meta["board_id"] = _norm_hex_opt(meta.get("board_id"), None)
    meta["expected_fan_mask"] = _parse_int_opt(meta.get("expected_fan_mask"), 0xC0)
    features = (session_meta.get("features")
                if isinstance(session_meta, dict) and isinstance(session_meta.get("features"), dict)
                else None)
    return meta, features


def require(ok, msg):
    if not ok:
        raise ValueError(msg)


def digest(path):
    with path.open('rb') as f:
        return file_digest(f, "sha256").hexdigest()


def disk_signals(s):
    return (b"[G7] volatile IDE, 24576 MiB" in s and
            b"[G7LAB] GXP1 and 24 GiB COW PASS\n[G7LAB] END\n" in s)


def fans_released(s, c):
    # A release during cooldown can precede a new manual takeover. Do not
    # use the earlier event as evidence for the second boost.
    last_manual = c.rfind(b"HV: CSM wake manual ")
    release = c.rfind(b"HV: CSM fan release verified")
    return (b"HV: CSM fan release unconfirmed" not in c and
            ((last_manual < 0 and b"fan=2 " not in s) or release > last_manual))


def desktop_failure(serial):
    # The first login probes the shell before the driver is installed.
    # A bridge_error there is expected. Only the installer and the second
    # login's explicit service result can report these terminal failures.
    if b"[G7LAB] signing_failed" in serial:
        return "guest test signing failed"
    if re.search(rb"\[G7LAB\] controller=-?[1-9][0-9]*\s", serial):
        return "guest driver start failed"
    if b"[G7LAB] sensor_probe_failed" in serial:
        return "guest sensor probe failed"
    return None


def desktop_signals(s, target):
    # Firmware emits the CPUID markers on the boot CPU. On a secondary
    # processor Windows can report the same checks through the COM1 proxy.
    minor, build = BUILDS[target]
    s = s.replace(b'\r', b'')
    desktop = (b"[G7LAB] NT=6.%d build=%d arch=x64 shell=1 " % (minor, build) in s or
               b"[G7] Desktop x64 shell build=%d\n" % build in s)
    return desktop, bridge_signals(s, build)


def bridge_signals(s, build):
    return (b"[G7LAB] bridge=1 smc_live=1 trackpad_block=1\n[G7LAB] END\n" in s or
            (b"[G7] Live SMC x64 build=%d\n" % build in s and
             b"[G7] Trackpad block x64 build=%d\n" % build in s))


def work_result(s, target, count):
    # Only count work performed on the requested edition, with every
    # processor accessible to the process and every pixel checked.
    minor, build = BUILDS[target]
    mask = b"%016X" % ((1 << count) - 1)
    tags = [line for line in s.splitlines() if line.startswith(b"[G7WORK] ")]
    display = re.search(rb"\[G7WORK\] display=(\d+)x(\d+) bpp=(\d+) display_ok=1 "
                        rb"gdi_mem_ok=1 gdi_px=4096 gdi_bad=0 gdi_getpx=4\n", s)
    w, h, bpp = map(int, display.groups()) if display else (0, 0, 0)
    ok = (len(tags) == 6 and
          tags[0] == b"[G7WORK] NT=6.%d build=%d arch=x64 cpus=%d" % (minor, build, count) and
          re.fullmatch(rb"\[G7WORK\] cpu_ok=1 sys_cpus=%d proc_cpus=%d verified=%d "
                       rb"mismatch=0 timeout=0 err=0 ms=\d+" % (count, count, count), tags[1]) and
          tags[2] == b"[G7WORK] cpu_masks sys=%s proc=%s ok=%s" % (mask, mask, mask) and
          display and tags[3] == display[0].rstrip() and w >= 640 and h >= 480 and bpp >= 4 and
          tags[4:] == [b"[G7WORK] pass=1", b"[G7WORK] END"])
    return dict(passed=bool(ok), expected_cpus=count, width=w, height=h, bpp=bpp,
                pixels_verified=4096 if display else 0)


def input_result(s, target, *, require_scroll=False):
    # Pair a single foreground test with native reports in this boot. The
    # bridge's trackpad metadata alone says nothing about event delivery.
    minor, build = BUILDS[target]
    start = b"[G7LAB] step=input_start\n"
    # The lab wrapper can replay buffered stdout after the report. Only
    # accept the live COM1 sequence bracketed by the two batch markers.
    before, _, section = s.partition(start)
    window, _, tail = section.partition(b"[G7LAB] input_exit=")
    tags = [line for line in window.splitlines() if line.startswith(b"[G7INPUT] ")]
    key = b"[G7INPUT] KEY_OK key=SPACE"
    move = b"[G7INPUT] MOVE_OK"
    click = b"[G7INPUT] CLICK_OK button=LEFT"
    drag = b"[G7INPUT] DRAG_OK button=LEFT"
    ready = b"[G7INPUT] READY NT=6.%d build=%d arch=x64 timeout=150 move_px=32" % (minor, build)
    milestones = [key, move, click, drag]
    up, down = b"[G7INPUT] SCROLL_UP_OK", b"[G7INPUT] SCROLL_DOWN_OK"
    vertical = ready + b" scroll=vertical" in tags
    if vertical:
        ready += b" scroll=vertical"
        milestones.extend([up, down])
    # Old recordings accepted even a single horizontal wheel message.
    # Preserve their basic input verdict without granting a scroll pass.
    legacy = b"[G7INPUT] WHEEL_OK optional=1"
    if not vertical and legacy in tags:
        milestones.append(legacy)
    wheel = (up in tags and down in tags) if vertical else legacy in tags
    end = rb"\[G7INPUT\] END pass=1 result=ok key=1 move=1 click=1 drag=1 wheel=%d ms=\d+" % wheel
    messages = (s.count(start) == 1 and len(tags) == len(milestones) + 2
                and tags[0] == ready and sorted(tags[1:-1]) == sorted(milestones)
                and tags.index(click) < tags.index(drag)
                and re.fullmatch(end, tags[-1]) and tail.startswith(b"0\n")
                and b"[G7LAB] NT=6.%d build=%d arch=x64 shell=1 " % (minor, build) in tail)
    counters = rb"\[INPUT\] kb=(\d+) transitions=(\d+) tp=(\d+) moves=(\d+) ps2=1/1 mouse=1/1 "
    # Use the samples bracketing the actions. The next five-second sample
    # can land during the guard's six-second shutdown delay. Later clicks
    # on the desktop should not inflate a successful window's counts.
    initial = re.findall(counters, before + window.partition(ready)[0])
    post = section.partition(b"[CSM] Guest exited:")[0]
    if messages:
        post = post.partition(tags[-2])[2]  # last milestone before END
    final = re.findall(counters, post)
    sample = final[0 if messages else -1] if final else ()
    delta = [int(b) - int(a) for a, b in zip(initial[-1], sample)] if initial else []
    native = bool(delta and all(d >= minimum for d, minimum in zip(delta, (2, 2, 3, 3))))
    fw_ready = b"[AURORA MTP] TRACKPAD iface=1 bootstrap OK ready=1!" in before
    # Count only two-finger displacements in the negotiated wheel stream
    # during the foreground check. Status reports and taps are insufficient.
    active = window.partition(ready + b"\n")[2].partition(b"[G7INPUT] END ")[0]
    lines = [int(v) for v in re.findall(
        rb"^\[GESTURE\] tap=0 right=0 held=0 left=0 scroll=(-?[1-4]) mouse=3$", active, re.M)]
    positive = sum(v for v in lines if v > 0)
    negative = -sum(v for v in lines if v < 0)
    scroll = bool(vertical and wheel and positive >= 2 and negative >= 2 and messages and native)
    passed = scroll if vertical or require_scroll else bool(messages and native)
    return dict(passed=passed, keyboard=key in tags, movement=move in tags,
                click=click in tags, drag=drag in tags, wheel=wheel, native_reports=native,
                vertical_scroll=scroll, wheel_up=up in tags, wheel_down=down in tags,
                firmware_wheel_steps=dict(positive=positive, negative=negative),
                trackpad_ready=fw_ready,
                counter_deltas=dict(zip(("keyboard", "transitions", "trackpad", "moves"), delta)))


def display_result(s):
    # Restrict parsing to the bounded offline exercise. The serial log may
    # also contain unrelated firmware diagnostics and the final shell report.
    section = s.partition(b"[G7LAB] gfx_exit=0")[2].split(b"[G7LAB] NT=", 1)[0]
    # Firmware samples can land between individual COM1 lines even when
    # the application writes a single display report. Keep the field order.
    report = re.sub(rb"^\[(?:GXPCORE|INPUT|CSM-LIVE \d+s|CSM-POWER)\] [^\n]*\n",
                    b"", section, flags=re.M)
    size = re.search(rb"^LIVE_W=(\d+)\nLIVE_H=(\d+)\nLIVE_BPP=(\d+)\n", report, re.M)
    w, h, bpp = map(int, size.groups()) if size else (0, 0, 0)
    ok = (w >= 640 and h >= 480 and bpp >= 16 and
          all(tag in section.splitlines() for tag in (b"READBACK_POINTS_PASSED=5",
              b"REGISTRY_UNCHANGED=YES", b"PERSISTED=NO", b"RESTORED=YES", b"RESULT=PASS")))
    return dict(passed=ok, width=w, height=h, bpp=bpp)


def agx_result(s, info):
    """Require independent firmware evidence of submission, verification and shutdown."""
    mode = info["host"]["mode"]
    mode_id = {"boot-only": 1, "render": 2, "depth": 3}[mode]
    require(info["host"]["mode_id"] == mode_id and info["host"]["offline_only"] is True
            and info["host"]["gxp_gpu_cap_enabled"] is False, "unexpected GPU profile")
    # Keep raw register values and physical addresses out of the receipt.
    logs = re.findall(rb"\[G7AGX\] ([a-z0-9-]+) ([0-9a-fA-F]+) ([0-9a-fA-F]+) ([0-9a-fA-F]+)\n", s)

    def rows(phase):
        return [tuple(int(x, 16) for x in fields) for name, *fields in logs if name == phase]

    count = 0 if mode_id == 1 else mode_id
    phase = mode.encode()
    passed = rows(phase + b"-pass")
    off = rows(b"power-off")
    stopped = len(off) == 1 and off[0][0] == 0
    order = [b"mode", b"rtkit-running", b"admitted", phase + b"-pass", b"power-off", b"selftest-done"]
    ordered = [name for name, *_ in logs if name in order] == order
    success = (ordered and rows(b"mode") == [(mode_id, 0, 0)] and rows(b"admitted")[0][0] == 1
               and stopped and rows(b"selftest-done") == [(mode_id, 1, 0)]
               and 0 <= s.find(b"[G7AGX] selftest-done ") < s.find(b"[CSM] Starting x86"))
    if count:
        retired = [(rc, n) for rc, n, _ in rows(phase + b"-retire")]
        checks = rows(phase + b"-pixels")
        success = (success and retired == [(0, i + 1) for i in range(count)] and len(checks) == count
                   and all(bad == 0 and (mode != "depth" or z == 0) for bad, z, _ in checks)
                   and passed[0][:2] == (count, 128 * 128 * count))
    return dict(mode=mode, passed=success, powered_off=stopped, guest_acceleration=False,
                pixels_verified=128 * 128 * count if success else 0)


def worker_launch(count):
    return b"[GXPSMP] threads=%d workers=%d online=%d\n" % (count, count - 1, count - 1)


def engine_result(s, *, smp_jit=False, count=2, chip_id="0x6031", board_id="0x46"):
    # Match the requested offline engine against a single firmware launch.
    s = s.replace(b"\r", b"")
    lines = s.splitlines()
    inits = [line for line in lines if b"[CSM] Initialized:" in line]
    starts = [line for line in lines if b"[CSM] Starting " in line]
    init = (re.fullmatch(rb"\[CSM\] Initialized: RAM=(\d+)MiB \(Low=\d+MiB High=\d+MiB\) "
                         rb"vCPUs=(\d+) Mode=(\d+) TSO=(\d+) JIT=(\d+)", inits[0])
            if len(inits) == 1 else None)
    start = (re.fullmatch(rb"\[CSM\] Starting x86/x86_64 guest: Mode=(\d+) vCPUs=(\d+) "
                          rb"RAM=(\d+)MiB@0x[0-9A-Fa-f]+ VRAM=0x[0-9A-Fa-f]+ TSO=(\d+) JIT=(\d+) "
                          rb"Scale=(?:AspectFit|Centered)", starts[0])
             if len(starts) == 1 else None)
    agreed = False
    vcpus = jit = tso = ram_mib = None
    if init and start:
        i_ram, i_vcpus, i_mode, i_tso, i_jit = map(int, init.groups())
        s_mode, s_vcpus, s_ram, s_tso, s_jit = map(int, start.groups())
        agreed = (i_mode, i_vcpus, i_ram, i_tso, i_jit) == (s_mode, s_vcpus, s_ram, s_tso, s_jit)
        if agreed:
            vcpus, ram_mib, tso = s_vcpus, s_ram, s_tso
            jit = bool(s_jit) if s_jit in (0, 1) else s_jit
    boot = s.find(b"Volatile CSM boot")
    board_pat = re.escape(board_id.encode("ascii")) if board_id else rb"0x[0-9A-Fa-f]+"
    ident_re = re.compile(rb"chip=" + re.escape(chip_id.encode("ascii"))
                          + rb" board=" + board_pat + rb" caps=0x3 ", re.IGNORECASE)
    ident_matches = list(ident_re.finditer(s))
    ident = ident_matches[0].start() if ident_matches else -1
    close = s.find(b"[CSM-POWER] close ack=1")
    start_pos = s.find(starts[0]) if agreed else -1
    ordered = (agreed and s.count(b"Volatile CSM boot") == 1
               and len(ident_matches) == 1
               and s.count(b"[CSM-POWER] close ack=1") == 1
               and 0 <= boot < s.find(inits[0]) < ident < start_pos < close
               and all(s.find(tag) < 0 or (start_pos < s.find(tag) and s.rfind(tag) < close)
                       for tag in (b"[G7WORK] ", b"[G7LAB] ", b"[G7] Desktop x64 shell build=",
                                   b"[G7] Live SMC x64 build=", b"[G7] Trackpad block x64 build=")))
    consistent = ordered and b"[TEMP] Guest-only restart" not in s
    if smp_jit:
        launch = worker_launch(count)
        aps = [b"[GXPSMP] AP=%d JIT=1 TSO=1 shared_clock=1" % i for i in range(1, count)]
        consistent = (consistent and s.count(launch) == s.count(b"[GXPSMP] threads=") == 1
                      and [line for line in lines if line.startswith(b"[GXPSMP] AP=")] == aps
                      and start_pos < s.find(aps[0]) <= s.find(aps[-1]) < s.find(launch)
                      < s.find(b"[GXPSMP] parked=1\n") < close
                      and b"[G7] shared physical clock=1\n" in s)
        ok = consistent and vcpus == count and jit is True and tso == 1
    else:
        consistent = (consistent and b"[GXPSMP]" not in s and b"[CSM] SMP:" not in s
                      and re.search(rb"\[CSM-LIVE \d+s\][^\n]*CPUs=(?!1/1\b)", s) is None)
        ok = consistent and vcpus == 1 and jit is False
    exits = [line for line in lines if b"[CSM] Guest exited:" in line]
    exited = (re.fullmatch(rb"\[CSM\] Guest exited: Reason=(\d+) Insns=(\d+) \(Total=(\d+)\) "
                           rb"RIP=0x[0-9A-Fa-f]+", exits[0])
              if len(exits) == 1 else None)
    has_exit = bool(exited and ordered and start_pos < s.find(exits[0]))
    return dict(passed=bool(ok), launches=len(starts), initialized=len(inits),
                vcpus=vcpus, jit=jit, tso=tso, ram_mib=ram_mib, consistent=bool(consistent),
                exit_reason=int(exited[1]) if has_exit else None,
                instructions=int(exited[3]) if has_exit else None)


def hw_mmu_result(s, count):
    ready = b"[G7MMU] bsp=1 vector=1 arena=1\n"
    active = b"[CSM-HWMMU] EL1 4KiB Hardware Shadow MMU ACTIVE:"
    shutdown = b"[CSM-HWMMU] Shutdown stats (vCPU0):"
    stats = list(re.finditer(rb"^\[G7MMU\] cpu=(\d+) fills4K=(\d+) fills2M=(\d+) "
                             rb"bails=(\d+) restored=([01])\n", s, re.M))
    cores = [dict(cpu=int(m[1]), fills_4k=int(m[2]), fills_2m=int(m[3]),
                  bails=int(m[4]), restored=m[5] == b"1") for m in stats]
    ok = (s.count(active) == s.count(ready) == s.count(shutdown) == 1
          and s.count(b"[G7MMU]") == count + 1
          and [c["cpu"] for c in cores] == list(range(count))
          and all(c["restored"] and c["fills_4k"] + c["fills_2m"] > 0 for c in cores)
          and s.find(b"Volatile CSM boot") < s.find(active) < s.find(b"[CSM] Initialized:")
          < s.find(ready) < s.find(worker_launch(count))
          < s.find(b"[CSM-POWER] close ack=1") < s.find(b"[CSM] Guest exited:")
          < stats[0].start() <= stats[-1].start() < s.find(shutdown)
          and b"[HWMMU-" not in s)
    return dict(passed=ok, cores=cores)


def inspect(run, target, *, require_work=False, require_display=False,
            require_network=False, require_interpreter=False, require_smp_jit=False, cpus=None,
            require_hw_mmu=False, require_serial_exit=False, require_input=False, require_scroll=False,
            require_nvme=False):
    require_input = require_input or require_scroll

    def load(name):
        return json.loads((run / name).read_bytes())

    manifest = load("manifest.json")
    profile = load("profile.json")
    inputs = load("inputs.json")
    target_meta, session_features = _resolve_session_target(run, manifest, profile)
    expected_device = target_meta["mu_device"]
    expected_model = target_meta["model"]
    expected_chip = target_meta["chip_id"]
    expected_board = target_meta["board_id"]
    expected_fan_mask = target_meta["expected_fan_mask"]
    allowed_cpus = tuple(target_meta["physical_cpus"])
    max_cpus = target_meta["default_physical_cpus"]
    p_cores = target_meta.get("p_cores") or min(12, max_cpus)
    tp_fw = target_meta.get("trackpad_firmware")

    fw = digest(run / "mu.fd")
    require(fw == manifest["firmware"]["sha256"] == profile["mu"]["sha256"]
            == load("validate.json")["combined_sha256"], "firmware mismatch")
    require(manifest["device"] == expected_device
            and profile["target"]["model"] == expected_model
            and _norm_hex_opt(profile["target"]["chip_id"], "") == expected_chip, "wrong target")
    if expected_board is not None:
        expected_live_re = re.compile(
            r"^" + re.escape(f"Live target: {expected_model} {expected_chip} {expected_board}") + r"$",
            re.IGNORECASE,
        )
    else:
        expected_live_re = re.compile(
            r"^" + re.escape(f"Live target: {expected_model} {expected_chip} ") + r"0x[0-9a-fA-F]+$",
            re.IGNORECASE,
        )
    for stage in ("before", "after"):
        lines = (run / f"identity-{stage}.log").read_text().splitlines()
        require(any(expected_live_re.match(line) for line in lines), "identity mismatch")
    require([v for k, v in manifest["defines"].items() if "_ANS_" in k or k.endswith("_ANS")]
            == ["FALSE"] * 5 and not profile["xfer"]["inbox"], "storage policy")
    expected_nvme_inputs = {tp_fw} if tp_fw else set()
    if require_nvme:
        require(target == "win7" and require_smp_jit and cpus == max_cpus and require_hw_mmu
                and require_serial_exit and set(inputs) == expected_nvme_inputs,
                f"expected only trackpad firmware on USB for a {max_cpus}-core offline Windows 7 boot")
        disk_info = load("disk.json")
        require(set(disk_info) == {"glass7.hdd"} and
                re.fullmatch("[a-f0-9]{64}", disk_info["glass7.hdd"]), "missing NVMe reference digest")
    image = "glass7.hdd" if require_nvme or "glass7.hdd" in inputs else "glass7.iso"
    served = run / "serve"
    radio = "j516wifi.bin" in inputs
    inventory = {tp_fw} if tp_fw else set()
    if not require_nvme:
        inventory.add(image)
    if radio:
        inventory.update({"j516wifi.bin", "g9join.buf"})
        overlay = load("overlay.json")
        host = overlay["host"]
        require(overlay.get("schema") == "glass7.firmware.radio.v1" and
                host.get("dhcp_only_datapath") is True and host.get("readonly_control") is True and
                host.get("boot_join") is True and host.get("uploads_enabled") is False and
                host.get("captures_enabled") is False and host.get("nic") in ("pcnet", "e1000") and
                manifest["defines"].get("BLD_*_NTASI_ENABLE_WIRELESS_DART_HANDOFF") == "1" and
                inputs["j516wifi.bin"] == overlay["firmware_package"]["package_sha256"] and
                (run / "join-attempted").is_file() and
                (served / "g9join.buf").read_bytes() == bytes(80), "radio policy")
    require(set(inputs) == inventory == {p.name for p in served.iterdir()}
            and Path(profile["xfer"]["serve_dir"]).resolve() == served.resolve(), "input inventory")
    for name, expected in inputs.items():
        item = served / name
        require(not item.is_symlink() and item.is_file() and digest(item) == expected, "input changed")
    serial = run / "boot/guest-serial.bin"
    s = serial.read_bytes().replace(b'\r', b'')
    c = (run / "boot/console.log").read_bytes()
    board_pat = re.escape(expected_board.encode("ascii")) if expected_board else rb"0x[0-9A-Fa-f]+"
    ident_re = re.compile(
        rb"chip=" + re.escape(expected_chip.encode("ascii"))
        + rb" board=" + board_pat + (rb" caps=0x7 " if radio else rb" caps=0x3 "),
        re.IGNORECASE,
    )
    require(b"Volatile CSM boot" in s and ident_re.search(s) is not None,
            "missing firmware identity")
    power = re.findall(rb"\[CSM-POWER\] seq=(\d+) mask=([0-9A-Fa-f]+) .*?hot=(\d+) pack=(\d+) rpm=(\d+),(\d+)", s)
    valid = [p for p in power if int(p[1], 16) & 0x10]
    require(valid and b"[CSM-POWER] close ack=1" in s and fans_released(s, c),
            "unverified SMC release")
    modes = re.findall(rb"\[CSM-LIVE (\d+)s\].*? Mode=0x([0-9A-Fa-f]+).*? RIP=0x([0-9A-Fa-f]+)", s)
    long_mode = [int(t) for t, m, ip in modes if int(m, 16) & 0x17 == 0x17]
    kernel = any(int(ip, 16) >= 0xffff800000000000 and int(m, 16) & 0x17 == 0x17
                 for _, m, ip in modes)
    disk = image == "glass7.hdd" and disk_signals(s)
    pe = com1 = desktop = bridge = False
    if target in BUILDS:
        minor, build = BUILDS[target]
        com1 = (image == "glass7.iso" and
              re.search(rb"\[G7PE\] os=NT 6\.%d\.%d sp=\d+\.\d+ arch=x64 env=winpe\n" % (minor, build), s)
              is not None and b"[G7PE] screen=ok\n" in s and b"[G7PE] status=PASS\n" in s)
        pe = com1 or (image == "glass7.iso" and
                       b"[G7] WinPE x64 user mode build=%d\n" % build in s)
        if image == "glass7.hdd":
            desktop, signals = desktop_signals(s, target)
            bridge = desktop and signals
        else:
            bridge = pe and bridge_signals(s, build)
    faults = any(token in s for token in (b"[G7] source read failed", b"[G7] volatile write pool full",
                                         b"[G7LAB] FAIL", b"[G7PE] status=FAIL"))
    faults |= b"HV: fatal:" in c or b"HV: CSM fan boost disarmed" in c or b"[TD] status=" in s
    if image == "glass7.hdd":
        faults |= desktop_failure(s) is not None
    outcome = disk if target == "bootcheck" else (pe if image == "glass7.iso" else bridge)
    # A successful MiniNT probe alone must not pass a signed-device run.
    bridge_requested = (run / "image.json").is_file()
    if bridge_requested:
        image_info = load("image.json")
        require(image == "glass7.iso" and image_info["target"] == target + "-pebridge"
                and image_info["boot_iso_sha256"] == inputs[image]
                and image_info["bcd_testsigning"]["nointegritychecks_absent"] is True
                and image_info["bcd_testsigning"]["testsigning_element_16000049"] == '"Element"=hex(3):01',
                "invalid PE driver image")
        outcome = outcome and bridge
    network = None
    if radio:
        link = s.find(b"[G9BOOT] link=1 before guest")
        ack = s.find(b"[G9BOOT] DHCPACK for onboard adapter")
        source = s.find(b"[GXP] Guest used leased IPv4 source (blocked)")
        network = dict(nic=host["nic"], associated=link >= 0,
                       dhcp_ack=0 <= link < ack, used_lease=0 <= link < ack < source)
        faults |= any(tag in s for tag in (b"[G9WIFI] DART fault", b"[G9WIFI] quiesce",
                                           b"[G9WIFI] DMA drain", b"[G9BOOT] link=0"))
        outcome = outcome and network["used_lease"]
        if host["nic"] == "pcnet":
            require(target in BUILDS and bridge_requested and image_info.get("pcnet") is True,
                    "PCnet test needs a signed network package")
            network["miniport_bound"] = b"[G7] G7NET lease verified build=%d\n" % BUILDS[target][1] in s
            outcome = outcome and network["miniport_bound"]
    extra = {}
    if require_nvme:
        # The final controller report is emitted after all workers join.
        # A host disk read or fallback invalidates the local boot claim.
        bound = b"G7NVME: GPT pair, seal and boot verified, 24 GiB read-only fence active"
        opened = b"G7NVME: opened local image"
        closed = re.findall(rb"G7NVME: closed reads=(\d+) high=([a-fA-F0-9]+)", c)
        final = re.findall(rb"G7NVME: reads=(\d+) high=([a-fA-F0-9]+) writes=0 failed=0 shutdown=1", c)
        require(c.count(bound) == c.count(opened) == 1 and len(closed) == 1
                and closed == final and int(final[0][0]) > 0 and int(final[0][1], 16) < 24 << 30
                and c.index(bound) < c.index(opened) < c.index(b"G7NVME: closed")
                < c.index(b"G7NVME: reads=") < c.rfind(b"HV: All CPUs exited")
                and b"[G7] volatile IDE, 24576 MiB" in s, "missing verified NVMe open, reads or shutdown")
        calls = [json.loads(line) for line in (run / "boot/xfer-commands.jsonl").read_bytes().splitlines()]
        require((not tp_fw or any(row["cmd"] == "PREAD" and row["stream"] == tp_fw for row in calls))
                and all(row.get("tag") != 2 and row.get("stream") != "glass7.hdd"
                        and row["cmd"] != "PUT" for row in calls), "unexpected USB disk activity")
        extra["nvme"] = dict(reads=int(final[0][0]), highest_offset=int(final[0][1], 16),
                             read_only=True, usb_disk_commands=0, controller_closed=True)
    profile_info = load("overlay.json")
    if profile_info.get("schema") == "glass7.firmware.agx.v1":
        require(not radio and manifest["defines"].get(
            "BLD_*_NTASI_ENABLE_WIRELESS_DART_HANDOFF", "0") in ("0", "FALSE"),
            "GPU self-test requires an offline session with wireless handoff off")
        extra["agx"] = agx_result(s, profile_info)
        outcome = outcome and extra["agx"]["passed"]
    smp = not radio and "AuroraCsmCore.c" in profile_info
    count = 2 if smp else 1
    shadow = "AuroraCsmHwMmu.c" in profile_info
    require(not require_serial_exit or shadow, "expected the 16-core shadow paging profile")
    if (run / "smp.json").exists() or cpus is not None or shadow or require_hw_mmu:
        require(smp and (run / "smp.json").is_file(), "missing physical SMP profile")
        config = load("smp.json")
        count = config["physical_cpus"]
        require(type(count) is int and count in allowed_cpus and cpus in (None, count),
                "physical CPU count mismatch")
        require(config.get("hw_mmu", False) is shadow and (not require_hw_mmu or shadow)
                and (not shadow or count == max_cpus), "hardware MMU profile mismatch")
        if "serial_exit" in config:
            require(shadow and config["serial_exit"] is True, "serial exit profile mismatch")
            require_serial_exit = True
        require_smp_jit = True
    if shadow:
        extra["hw_mmu"] = hw_mmu_result(s, count)
        outcome = outcome and extra["hw_mmu"]["passed"]
    elif smp:
        require(b"[G7MMU]" not in s, "unexpected hardware MMU run")
    if require_interpreter or require_smp_jit:
        key = "smp_jit" if require_smp_jit else "interpreter"
        require(not (require_interpreter and require_smp_jit) and not require_network
                and not radio and smp == require_smp_jit and "schema" not in profile_info
                and target in BUILDS and image == "glass7.hdd" and b"[G7LAB] net_start " not in s,
                "expected an offline desktop with the selected CPU configuration")
        extra[key] = engine_result(s, smp_jit=require_smp_jit, count=count,
                                   chip_id=expected_chip, board_id=expected_board)
        outcome = outcome and extra[key]["passed"]
        require_work = True
    if smp:
        require(image == "glass7.hdd", "SMP requires an offline disk")
        launch = s.find(worker_launch(count))
        parked = list(re.finditer(rb"\[GXPSMP\] parked=(\d+)\n", s))
        counts = re.findall(rb"\[GXPSMP\] cpu=(\d+) insns=(\d+)\n", s)
        instructions = [int(n) for _, n in counts]
        workers_ok = ([int(p[1]) for p in parked] == list(range(1, count))
                      and 0 <= launch < parked[0].start()
                      and parked[-1].start() < s.find(b"[GXPSMP] cpu=")
                      and s.rfind(b"[GXPSMP] cpu=") < s.find(b"[CSM-POWER] close ack=1")
                      and [int(i) for i, _ in counts] == list(range(count)) and instructions[0] > 0
                      and b"[GXPSMP] park failure" not in s)
        if require_serial_exit:
            # The old COM1 completion timer produced the same user-exit code.
            # Require a live firmware timer and the actual ConIn handler.
            timer = b"[G7] EFI cooling timer ready\n"
            chord = b"[G7] ConIn exit chord\n"
            extra["serial_exit"] = (shadow and workers_ok and extra["smp_jit"]["exit_reason"] == 3
                                    and s.count(timer) == s.count(chord) == 1
                                    and launch < s.find(timer) < s.find(chord) < parked[0].start()
                                    and b"[G7] Lab complete, requesting firmware exit" not in s)
            outcome = outcome and extra["serial_exit"]
        if count > 2:
            bsp = re.findall(rb"\[GXPCORE\] bsp=0x([0-9A-Fa-f]+) p=1 secondary=\d+", s)
            online = re.findall(rb"\[CSM\] SMP: vCPU(\d+) online on MPIDR=0x([0-9A-Fa-f]+) \(NT worker\)", s)
            physical = {int(mpidr, 16) for mpidr in bsp + [m for _, m in online]}
            topology = b"[GXPCORE] physical=%d p=%d e=%d bsp_p=1\n" % (
                count, min(p_cores, count), max(0, count - p_cores))
            workers_ok = (workers_ok and s.count(topology) == 1 and len(bsp) == 1
                          and [int(i) for i, _ in online] == list(range(1, count))
                          and len(physical) == count)
            extra["physical_cores"] = len(physical)
        # The storage boot sector has no scheduler and never starts an AP.
        outcome = outcome and workers_ok and (target == "bootcheck" or all(instructions))
        extra["smp"] = dict(worker_started_and_parked=workers_ok, instructions=instructions,
                            physical_clock=b"[G7] shared physical clock=1" in s)
    if require_work or require_display or require_input or require_network or b"[G7WORK]" in s:
        require(target in BUILDS and image == "glass7.hdd", "expected a desktop workload")
        extra["work"] = work_result(s, target, count)
        outcome = outcome and extra["work"]["passed"]
        if smp:
            outcome = outcome and extra["smp"]["physical_clock"]
    if require_display or b"[G7LAB] gfx_exit=" in s:
        require(not radio and image == "glass7.hdd", "expected an offline display exercise")
        extra["display"] = display_result(s)
        outcome = outcome and extra["display"]["passed"]
    if require_input or b"[G7LAB] step=input_start" in s or b"[G7INPUT] " in s:
        require(not radio and target in BUILDS and image == "glass7.hdd", "expected an offline desktop")
        extra["input"] = input_result(s, target, require_scroll=require_scroll)
        outcome = outcome and extra["input"]["passed"]
    if require_network or b"[G7LAB] net_start " in s:
        require(radio and image == "glass7.hdd", "expected a radio desktop")
        done = re.search(rb"\[G7LAB\] net_done ready=1 code=0 reason=LEASED_(INITIAL|AFTER_WAIT|RECOVERED) "
                         rb"bridge=OK wifi=CONNECTED dhcp=LEASED probes=([1-9]\d*) renewals=(\d+) elapsed_s=\d+", s)
        start = s.find(b"[G7LAB] net_start mode=OPT_IN_DHCP ")
        network["guest_confirmed"] = bool(done and 0 <= start < done.start() and 0 <= ack < done.start())
        if done:
            network.update(probes=int(done[2]), renewals=int(done[3]))
        outcome = outcome and network["guest_confirmed"]
    if session_features:
        extra["session_features"] = {
            k: session_features[k]
            for k in ("wddm_irq", "sse4_jit")
            if k in session_features
        }
    if expected_fan_mask == 0:
        fans_observed = True
    else:
        fans_observed = any(
            (int(p[1], 16) & expected_fan_mask) == expected_fan_mask
            and (not (expected_fan_mask & 0x40) or int(p[4]) > 0)
            and (not (expected_fan_mask & 0x80) or int(p[5]) > 0)
            for p in valid
        )
    return dict(**extra, network=network, bridge_requested=bridge_requested or (image == "glass7.hdd" and target in BUILDS),
                target=target, model=target_meta["display_name"], mu=manifest["source"]["commit"],
                firmware_sha256=fw, image_sha256=(disk_info if require_nvme else inputs)[image],
                serial_sha256=digest(serial), observed_x64_s=long_mode[:1],
                aperture_guarded=b"[G7] J516c aperture guarded\n" in s,
                sampled_high_half=kernel, winpe=pe, winpe_com1=com1, desktop=desktop, guest_bridge=bridge,
                volatile_disk_check=disk, power_samples=len(valid),
                peak_tenths_c=max(int(p[2]) for p in valid),
                both_fans_observed=fans_observed,
                smc_closed=True, passed=outcome and not faults)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("target", choices=[*BUILDS, "bootcheck"])
    parser.add_argument("--require-nvme", action="store_true",
                        help="require a local, fenced read-only image and no USB disk commands")
    parser.add_argument("--require-work", action="store_true", help="require CPU affinity and GDI readback")
    parser.add_argument("--require-display", action="store_true", help="also require a temporary mode round trip")
    parser.add_argument("--require-input", action="store_true",
                        help="require native reports and Windows Space, pointer travel and left-button drag")
    parser.add_argument("--require-scroll", action="store_true",
                        help="also require vertical wheel travel both ways in firmware and Windows")
    parser.add_argument("--require-network", action="store_true", help="also require Windows DHCP confirmation")
    engine = parser.add_mutually_exclusive_group()
    engine.add_argument("--require-interpreter", action="store_true",
                        help="require an offline single-CPU interpreter desktop")
    engine.add_argument("--require-smp-jit", action="store_true",
                        help="require every JIT, CPU and an offline desktop")
    parser.add_argument("--cpus", type=int,
                        help="require this many distinct physical cores and verified guest CPUs")
    parser.add_argument("--require-hw-mmu", action="store_true",
                        help="require shadow page fills and restored EL1 state on every physical CPU")
    parser.add_argument("--require-serial-exit", action="store_true",
                        help="require firmware timer and Ctrl-] exit evidence on a shadow paging run")
    args = parser.parse_args()
    result = inspect(args.run, args.target, require_work=args.require_work,
                     require_display=args.require_display, require_network=args.require_network,
                     require_interpreter=args.require_interpreter, require_smp_jit=args.require_smp_jit,
                     cpus=args.cpus, require_hw_mmu=args.require_hw_mmu,
                     require_serial_exit=args.require_serial_exit, require_input=args.require_input,
                     require_scroll=args.require_scroll,
                     require_nvme=args.require_nvme)
    print(json.dumps(result, indent=2))
    raise SystemExit(0 if result["passed"] else 1)
