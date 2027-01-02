"""Validate a complete disposable Win7 driver trial and emit a compact receipt."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import sys


def require(condition, detail):
    if not condition:
        raise ValueError(detail)


def triangle_evidence(lines, log, physical, require_queue=False, require_sm2=False):
    """Match each D3DCHECK result to independently recorded host completions."""
    if physical:
        # Firmware writes the three g7_agx_log arguments in hex. The
        # reference draws retire as 1 and 2, before Windows can submit.
        require(b"[G7AGX] render-pass 2 8000 10A" in log and
                re.search(rb"\[G7AGX\] triangle-ready 80 80 (?:40|1000)\r*\n", log) and
                b"[G7AGX] power-off 0 0 0" in log and
                not any(x in log for x in (b"tri-fault", b"tri-color", b"idle-fault")),
                "native setup, submission or teardown failed")
        records = re.findall(rb"\[G7AGX\] tri-(retired|result) ([0-9A-F]+) ([0-9A-F]+) ([0-9A-F]+)\r?\n", log)
        require(len(records) % 2 == 0, "unpaired GPU event")
        events = []
        for retire, pixels in zip(records[::2], records[1::2]):
            seq = int(retire[1], 16)
            require(retire[0] == b"retired" and pixels[0] == b"result" and
                    int(retire[2], 16) == seq + 2, "bad GPU retirement")
            events.append((seq, *(int(x, 16) for x in pixels[1:])))
    else:
        records = re.findall(rb"\[G7METAL\] seq=(\d+) color=(\w+) pixels=(\d+) mask=(\w+)\n", log)
        events = [(int(s), int(c, 16), int(n), int(h, 16)) for s, c, n, h in records]
    require([e[0] for e in events] == list(range(1, len(events) + 1)), "nonconsecutive host draws")
    # Independently reconstruct D3DCHECK's complementary pair, followed by
    # G7D3D's two quads, offset triangle, shader quad and 9Ex triangle.
    # D3D9 includes the diagonal in the upper-right half of each square.
    def triangle(color, left, top, size, lower=False):
        count, digest = 0, 2166136261
        for y in range(128):
            for x in range(0, 128, 32):
                word = sum(1 << b for b in range(32)
                           if 0 <= x + b - left < size and 0 <= y - top < size
                           and (lower is None or (y - top > x + b - left) == lower))
                count += word.bit_count()
                digest = ((digest ^ word) * 16777619) & 0xffffffff
        return color, count, digest

    red, green, blue, pink, amber = 0xffe03020, 0xff20e040, 0xff3050f0, 0xffdf8080, 0xffe0a020
    expected = [
        triangle(red, 24, 24, 80), triangle(amber, 24, 24, 80, True),
        triangle(red, 16, 16, 40), triangle(red, 16, 16, 40, True),
        triangle(green, 72, 72, 40), triangle(green, 72, 72, 40, True),
        triangle(blue, 76, 16, 40),
        triangle(pink, 32, 32, 64), triangle(pink, 32, 32, 64, True),
        triangle(amber, 24, 24, 80),
    ]
    # V2 combines contiguous runs of identical opaque color. A quad
    # produces a single solid mask, not two independent retirements.
    marker = b"[G7AGX] tri-batch " if physical else b"[G7QUEUE] "
    extended = any(row.startswith("d3d9_shader_translated=") for row in lines)
    variants = [(64, 192, 0x204040, 0xFF4080BF), (192, 64, 0x800020, 0xFF9F409F)] if extended else []
    queue = None
    if marker in log:
        pattern = (rb"\[G7AGX\] tri-batch ([0-9A-F]+) ([0-9A-F]+) ([0-9A-F]+)\r*\n"
                   if physical else rb"\[G7QUEUE\] fence=(\d+) primitives=(\d+) peak=(\d+)\n")
        batches = [tuple(int(x, 16 if physical else 10) for x in row)
                   for row in re.findall(pattern, log)]
        stress = any(x.startswith("D3DCHECK grid ") for x in lines)
        # The UMD drains its queue at every DrawPrimitiveUP boundary.
        # Each grid call submits eight runs of sixteen triangles.
        groups = [[1], [1]] + ([[16] * 8] * 16 if stress else []) + [[2, 2, 1], [2]] + [[2] for _ in variants] + [[1]]
        counts = [count for group in groups for count in group]
        require(len(batches) == log.count(marker) == len(counts),
                "missing, malformed or duplicated queue records")
        peak = 0
        seq = 0
        for group in groups:
            for index, expected_count in enumerate(group):
                fence, count, depth = batches[seq]
                seq += 1
                # The service logs the high-water mark after the GPU
                # returns. Later fences can be posted during this job.
                limit = max(peak, min(4, len(group) - index))
                require(fence == seq and count == expected_count and
                        max(1, peak) <= depth <= limit, f"unexpected queue progression at fence {seq}")
                peak = depth
        queue = dict(primitives=sum(counts), submissions=len(batches),
                     primitives_per_submission=counts, peak_outstanding=peak)
        expected = [expected[0], expected[1], triangle(red, 16, 16, 40, None),
                    triangle(green, 72, 72, 40, None), expected[6],
                    triangle(pink, 32, 32, 64, None), expected[9]]
        for sx, sy, _, color in variants:
            # Rebuild the full centered rectangle from the expected c3.
            digest = 2166136261
            for y in range(128):
                for x in range(0, 128, 32):
                    word = sum(1 << b for b in range(32)
                               if 64 - sx//4 <= x+b < 64 + sx//4 and
                               64 - sy//4 <= y < 64 + sy//4)
                    digest = ((digest ^ word) * 16777619) & 0xffffffff
            expected.insert(-1, (color, sx * sy // 4, digest))
        if stress:
            # Each run paints one aligned 32x4 rectangle with a distinct
            # color. Compute its raw mask independently of Windows.
            grid = []
            for i in range(128):
                digest = 2166136261
                for word in range(512):
                    full = word % 4 == i % 4 and word // 16 == i // 4
                    digest = ((digest ^ (0xffffffff if full else 0)) * 16777619) & 0xffffffff
                grid.append((0xff000000 | ((i + 1) * 0x010103), 128, digest))
            expected[2:2] = grid
    require(not require_queue or queue, "missing fenced queue submissions")
    require(len(events) == len(expected), f"expected {len(expected)} native submissions, received {len(events)}")
    for seq, (actual, ref) in enumerate(zip(events, expected), 1):
        require(actual == (seq, *ref), f"GPU coverage mismatch on draw {seq}")

    # Shader batches take unscaled vertices and unshaded colors.
    # Check the input record as well as the independent full-mask
    # and color comparison above. The Metal stand-in cannot certify AGX.
    sm2 = {}
    if require_sm2:
        seq = len(events) - 1 - len(variants)
        # The two triangles must span *all* of clip space on input.
        # Screen-space vertices sent after an earlier CPU multiply fail here.
        xy_hash = 2166136261
        for x, y in ((-1, 1), (1, 1), (1, -1), (-1, 1), (1, -1), (-1, -1)):
            packed = (x + 1) * 1024 | ((y + 1) * 1024 << 16)
            xy_hash = ((xy_hash ^ packed) * 16777619) & 0xffffffff
        require(queue and events[seq-1][1:] == triangle(pink, 32, 32, 64, None),
                "missing SM2 output batch")
        if physical:
            ready = b"[G7AGX] sm2-ready 45A7C745 82959365 47845F2E"
            inputs = b"[G7AGX] sm2-input "
            input_record = inputs + f"{seq:X} 6 {xy_hash:X}".encode()
            marker = b"[G7AGX] sm2-draw "
            record = marker + f"{seq:X} 204080 C04000".encode()
            require(log.count(b"[G7AGX] sm2-ready ") == 1 and ready in log
                    and log.index(ready) < log.index(b"[G7AGX] render-pass "),
                    "missing pinned shader initialization")
            require(re.search(rb"\[G7AGX\] tri-result FFDF8080 1000 [0-9A-F]+\r?\n" +
                              re.escape(record) + rb"\r?\n", log), "SM2 readback mismatch")
        else:
            inputs = b"[G7INPUT] "
            input_record = inputs + f"fence={seq} vertices=6 xy={xy_hash:08x}".encode()
            marker = b"[G7SM2] "
            record = marker + f"fence={seq} diffuse=00204080 add=00c04000".encode()
        require(log.count(inputs) == 1 + len(variants) and input_record in log.splitlines(),
                "unexpected pre-transform vertex data")
        require(log.count(marker) == 1 + len(variants) and record in log.splitlines(),
                "missing or duplicated native SM2 draw")
        for key, expected_value in (("fence", str(seq)), ("mask", f"0x{events[seq-1][3]:08X}")):
            prefix = f"d3d9_shader_{key}="
            require([line for line in lines if line.startswith(prefix)] == [prefix + expected_value],
                    f"shader {key} differs between Windows and host")
        sm2["sm2"] = dict(sequence=seq, input_xy=f"{xy_hash:08X}", pixels=events[seq-1][2], mask=f"{events[seq-1][3]:08X}",
                          color="FFDF8080", native_agx=physical)

        scale_marker = b"[G7AGX] sm2-scale " if physical else b"[G7SCALE] "
        require(log.count(scale_marker) == len(variants), "unexpected shader scale events")
        if variants:
            lowered = []
            for index, (sx, sy, bias, color) in enumerate(variants):
                fence = seq + index + 1
                suffix = "ab"[index]
                _, _, pixels, mask = events[fence-1]
                if physical:
                    draw = f"[G7AGX] sm2-draw {fence:X} 204080 {bias:X}"
                    scale = f"[G7AGX] sm2-scale {fence:X} {sx:X} {sy:X}"
                    raw = f"[G7AGX] sm2-input {fence:X} 6 {xy_hash:X}"
                else:
                    draw = f"[G7SM2] fence={fence} diffuse=00204080 add={bias:08x}"
                    scale = f"[G7SCALE] fence={fence} x={sx} y={sy}"
                    raw = f"[G7INPUT] fence={fence} vertices=6 xy={xy_hash:08x}"
                require(all(row.encode() in log.splitlines() for row in (draw, scale, raw)),
                        "wrong translated coefficients or pre-transformed geometry")
                for key, value in (("fence", str(fence)), ("mask", f"0x{mask:08X}")):
                    prefix = f"d3d9_shader_{key}_{suffix}="
                    require([row for row in lines if row.startswith(prefix)] == [prefix + value],
                            "translated result differs between Windows and host")
                lowered.append(dict(sequence=fence, scale=[sx, sy], bias=f"{bias:06X}",
                                    pixels=pixels, color=f"{color:08X}", mask=f"{mask:08X}"))
            sm2["translated"] = lowered

    results = {}
    for api, seq in (("d3d9", 1), ("d3d9ex", 2)):
        prefix = f"D3DCHECK {api}_native "
        rows = [line for line in lines if line.startswith(prefix)]
        require(len(rows) == 1, f"missing or duplicated {api} draw")
        match = re.fullmatch(prefix + r"hr=0x00000000 seq=(\d+) color=0x([A-F0-9]{8}) "
                             r"pixels=(\d+) mask=0x([A-F0-9]{8})", rows[0])
        require(match, f"{api} native submission did not succeed")
        s, c, n, h = match.groups()
        event = (int(s), int(c, 16), int(n), int(h, 16))
        require(event == events[seq - 1],
                f"{api} coverage or host completion mismatch")
        results[api] = dict(sequence=int(s), color=c, pixels=int(n), mask=h)
    return dict(renderer="g15c-ta-fs" if physical else "host-metal",
                verified_draws=len(events), draws=results, **sm2, **({"queue": queue} if queue else {}))


def render3d_evidence(lines, log):
    """Verify native G15C Render3D v2 firmware setup, submission counters, and teardown."""
    ready = re.search(rb"\[G7AGX\] render3d-ready ([0-9A-F]+) ([0-9A-F]+) ([0-9A-F]+)\r?\n", log)
    require(ready and int(ready[3], 16) == 0, "missing clean [G7AGX] render3d-ready")
    stats = re.findall(
        rb"\[G73D\] batches=(\d+) draws=(\d+) faults=(\d+) err=(\d+) gpu_us=(\d+)\r?\n", log
    )
    require(stats, "missing [G73D] summary record")
    require(all(int(f) == 0 and int(e) == 0 for _, _, f, e, _ in stats),
            "render3d reported non-zero faults or errors")
    batches, draws, faults, err, gpu_us = (int(x) for x in stats[-1])
    require(batches > 0 and draws > 0 and faults == 0 and err == 0,
            f"render3d counters failed: batches={batches} draws={draws} faults={faults} err={err}")
    require(b"[G7AGX] power-off 0 0 0" in log, "missing clean [G7AGX] power-off 0 0 0")
    info = dict(
        renderer="g15c-render3d-v2",
        caps=f"0x{int(ready[1], 16):X}",
        version=f"0x{int(ready[2], 16):X}",
        batches=batches,
        draws=draws,
        faults=faults,
        err=err,
        gpu_us=gpu_us,
    )
    bench_end = [row for row in lines if row.startswith("G73DBENCH end ")]
    if bench_end:
        info["g73dbench_ok"] = ("ok=1" in bench_end[-1].split() and "rc=0" in bench_end[-1].split())
    ogl_res = [row for row in lines if row.startswith("[G7OGL] result=")]
    if ogl_res:
        info["g7ogl_pass"] = (ogl_res[-1] == "[G7OGL] result=PASS")
    return info


def check(guest, bench=None, board=None, previous=None, *, native=False, require_queue=False,
          combined=False, require_sm2=False, require_render3d=False):
    if not require_render3d:
        require_queue = require_queue or require_sm2
    native = native or require_queue or combined
    raw = guest.read_bytes()
    lines = [line.strip() for line in raw.decode("ascii").splitlines()]
    def number(key):
        fields = [x.split("=", 1)[1] for x in lines if x.startswith(key + "=")]
        require(len(fields) == 1 and fields[0].isdecimal(), f"invalid {key}")
        return int(fields[0])

    width, height = number("disp_w"), number("disp_h")
    require((width, height) in ((800, 600), (1728, 1117), (3456, 2160), (3456, 2234)), "unexpected mode")
    vram_mb = number("vram_mb")
    require(vram_mb in (16, 32, 64, 128, 256), f"unexpected vram_mb={vram_mb}")
    mode = f"{width}x{height}".encode()
    points, code = number("READBACK_POINTS_PASSED"), number("READBACK_EXIT")
    require(points <= 5, "invalid readback count")
    drawing = points == 5 and code == 0
    outcome = "RESULT=PASS" if drawing else "RESULT=FAIL"
    require(sum(x.startswith("RESULT=") for x in lines) == 1, "ambiguous surface result")
    expected = [
        "GLASS7_RUN_BEGIN", "G7W11 begin", "os_maj=6", "os_min=1", "os_bld=7601",
        "rdp=0", "safe=0", "disp_ok=1", f"disp_w={width}", f"disp_h={height}", "disp_bpp=32",
        "open_ok=1", "ver_nt=0x00000000", "wddm_11=1", "pci_bdf=0x00000200",
        f"vram_mb={vram_mb}", "wddm_done=1", "G7W11 shell=1", f"LIVE_W={width}", f"LIVE_H={height}",
        "LIVE_BPP=32", f"READBACK_POINTS_PASSED={points}", "READBACK_POINTS_TOTAL=5",
        f"READBACK_EXIT={code}", outcome, "wddm_detected=1", "probe_complete=1",
        "G7W11 end kmt_exit=0", "GLASS7_RUN_END RC=0",
    ]
    cursor = -1
    for entry in expected:
        require(lines.count(entry) == 1 and lines.index(entry) > cursor,
                f"missing, duplicated or misplaced {entry}")
        cursor = lines.index(entry)
    require(sum(bool(re.fullmatch(r"STATE\s+: 4\s+RUNNING", x)) for x in lines) == 1,
            "G7W11 service did not start")
    versions = [i for i, x in enumerate(lines) if x.startswith("wddm_ver=")]
    require(len(versions) == 2 and all(lines[i] == "wddm_ver=1105" for i in versions)
            and versions[0] < lines.index("wddm_11=1") < lines.index(outcome) < versions[1],
            "both the active KMT adapter and D3D probe must identify WDDM 1.1")

    def flag(name):
        values = [x.split("=", 1)[1] for x in lines if x.startswith(name + "=")]
        require(values in (["0"], ["1"]), f"incomplete {name} result")
        return values == ["1"]

    glass = [x for x in lines if x.startswith("G7GLASS ")]
    require(len(glass) == 1 and re.search(r" verified=[01]$", glass[0]), "missing glass probe")
    result = dict(schema="glass7.wddm11.v1", backend="guest-only", os_build=7601,
                  wddm_version=1105, mode=[width, height, 32], vram_mb=vram_mb,
                  shell=True, readback_points=points,
                  readback_exit=code, passed=drawing,
                  d3d9_hal=flag("d3d9_hal_ok"), d3d9ex=flag("d3d9ex_ok"),
                  glass_verified=glass[0].endswith("verified=1"),
                  guest_sha256=hashlib.sha256(raw).hexdigest())
    for tag in ("multi_ff", "multi_ps", "eight_ff", "eight_ps", "packed", "stretch", "grid"):
        rows = [line for line in lines if line.startswith(f"D3DCHECK {tag} ")]
        if rows:
            require(len(rows) == 1, f"duplicate {tag} probe")
            step = "" if tag in ("grid", "packed", "stretch") else " step=8"
            result[tag + "_verified"] = (
                lines.index(outcome) < lines.index(rows[0]) < versions[1] and
                rows[0] == f"D3DCHECK {tag} hr=0x00000000{step} matched=16384")
    for tag, want in (
        ("fl91_caps", "hr=0x00000000 spec=2/2 mip=3/3 cube=6/6 vol=4/4 sm1=16384 gamma=1"),
        ("fl91_fmts", "hr=0x00000000 l8=1 a8=1 v8u8=1 q8=1 v16=1 dxt1=1 dxt2=1 dxt4=1 srgb=2/2"),
    ):
        rows = [line for line in lines if line.startswith(f"D3DCHECK {tag} ")]
        if rows:
            require(len(rows) == 1, f"duplicate {tag} probe")
            result[tag + "_verified"] = (
                lines.index(outcome) < lines.index(rows[0]) < versions[1] and
                rows[0] == f"D3DCHECK {tag} {want}")
    # Older trial media reported just two summary flags. Keep those receipts
    # readable, but require independent device, pixel and present evidence
    # before allowing a Direct3D or Aero qualification.
    if any(line.startswith("d3d9_system=") for line in lines):
        def hr(name):
            values = [x.split("=", 1)[1] for x in lines if x.startswith(name + "=")]
            require(len(values) == 1 and re.fullmatch(r"0x[0-9A-F]{8}", values[0]),
                    f"invalid {name}")
            return values[0]

        require(lines.index("probe_complete=1") < lines.index(glass[0]) <
                lines.index("G7W11 end kmt_exit=0"), "expected glass test after rendering")
        details = dict(system=flag("d3d9_system"), registered=flag("d3dkmt_umd_dx9"),
                       valid_luid=flag("d3d9ex_luid_ok"), same_adapter=flag("d3d9ex_luid_match_kmt"),
                       software_fallback=flag("d3d9_sw_fallback"),
                       caps_hr=hr("d3d9_caps_hr"), composed=flag("dwm_composed"),
                       aero=flag("aero_glass_ok"))
        for prefix in ("d3d9", "d3d9ex"):
            for vp in ("hw", "sw"):
                key = f"{prefix}_dev_{vp}_hr"
                details[key] = hr(key)
            created = flag("d3d9_hal_dev_ok" if prefix == "d3d9" else "d3d9ex_dev_ok")
            details[prefix + "_created"] = created and any(
                details[f"{prefix}_dev_{vp}_hr"] == "0x00000000" for vp in ("hw", "sw"))
        for prefix, expected_points in (("d3d9_ff", 5), ("d3d9_shader", 2), ("d3d9ex", 2)):
            pixels = number(prefix + "_px_match")
            require(pixels <= expected_points, f"invalid {prefix} pixel count")
            path = dict(pixels=pixels, draw=hr(prefix + "_draw_hr"),
                        readback=hr(prefix + "_readback_hr"), present=hr(prefix + "_present_hr"))
            path["passed"] = (pixels == expected_points and
                              path["draw"] == path["readback"] == path["present"] == "0x00000000")
            details[prefix] = path
        # A watchdog abort in the streaming probe must not be hidden by a
        # later success in G7D3D. Its default exit code also checks hardware
        # acceleration, so qualify the API path using the detailed results.
        def streamed(stage, *expected):
            prefix = "D3DCHECK " + stage + " "
            rows = [line for line in lines if line.startswith(prefix)]
            return (len(rows) == 1 and
                    lines.index(outcome) < lines.index(rows[0]) < versions[1] and
                    all(value in rows[0].split() for value in expected))

        details["streamed"] = (
            streamed("kmt", "umd9=g7umd.dll", "wddm=1105", f"vram_mb={vram_mb}") and
            (not any(line.startswith("D3DCHECK dxgi ") for line in lines) or
             streamed("dxgi", f"vram_mb={vram_mb}")) and
            streamed("d3d9_dll", "origin=system") and
            streamed("d3d9_drv", "drv=g7umd.dll") and
            streamed("d3d9ex_id", "luid_nz=1", "luid_match=1") and
            all(streamed(api + "_px", "match=4/4", "pres_hr=0x00000000", "ok=1")
                for api in ("d3d9", "d3d9ex")) and
            streamed("summary", "wddm=1", "d3d9=1", "d3d9ex=1") and
            streamed("end", "complete=1") and
            not any(line.startswith(("D3DCHECK timeout ", "D3DCHECK exception "))
                    for line in lines))
        details["passed"] = (details["streamed"] and details["system"] and details["registered"] and
                             details["caps_hr"] == "0x00000000" and details["valid_luid"] and
                             details["d3d9_created"] and details["d3d9ex_created"] and
                             details["same_adapter"] and result["d3d9_hal"] and result["d3d9ex"]
                             and details["d3d9_ff"]["passed"] and details["d3d9ex"]["passed"])
        if any(line.startswith("D3DCHECK d3d10_1 ") for line in lines):
            matches = [re.fullmatch(r"D3DCHECK d3d10_1 fl91_hr=(0x[0-9A-F]{8}) level=(0x[0-9A-F]{8})", row)
                       for row in lines if row.startswith("D3DCHECK d3d10_1 ")]
            require(len(matches) == 1 and matches[0], "invalid feature level probe")
            details["d3d10_1_fl91_hr"], details["d3d10_1_level"] = matches[0].groups()

        display = [row for row in lines if row.startswith("D3DCHECK dwm_display ")]
        if display:
            match = re.fullmatch(r"D3DCHECK dwm_display matched=(?:0|1 flags=(0x[0-9A-F]{8}))", display[0])
            require(len(display) == 1 and match, "invalid compositor display probe")
            details["dwm_display_flags"] = match[1]
        devices = [row for row in lines if row.startswith("D3DCHECK dwm_device ")]
        if devices:
            keys = ("flags", "fl101", "fl100", "fl93", "fl92", "fl91", "level")
            pattern = "D3DCHECK dwm_device" + "".join(f" {k}=(0x[0-9A-F]{{8}})" for k in keys)
            match = re.fullmatch(pattern, devices[0])
            require(len(devices) == 1 and match and match[1] == "0x00000099",
                    "invalid compositor device probe")
            details["dwm_device"] = dict(zip(keys, match.groups()))

        # Diagnostic subset of the SP1 10Level9 admission checks. Each
        # shortfall is disqualifying. An empty list cannot qualify Aero.
        limits = [row for row in lines if row.startswith("D3DCHECK d3d9_limits ")]
        if limits:
            keys = ("stages", "textures", "volume", "aniso")
            pattern = ("D3DCHECK d3d9_limits" + "".join(f" {k}=([0-9]+)" for k in keys) +
                       r" zcmp=0x[0-9A-F]{8} stencil=0x[0-9A-F]{8}")
            match = re.fullmatch(pattern, limits[0])
            require(len(limits) == 1 and match, "invalid D3D9 texture limits")
            observed = dict(zip(keys, map(int, match.groups())))
            details["texture_limits"] = observed
            details["fl91_texture_shortfalls"] = {
                name: minimum for name, minimum in zip(keys, (8, 8, 256, 2))
                if observed[name] < minimum
            }
        if any(line.startswith("d3d9_linear_aniso_match=") for line in lines):
            details["aniso_verified"] = (number("d3d9_linear_aniso_match") == 3 and
                                         details.get("texture_limits", {}).get("aniso", 0) >= 2 and
                                         hr("d3d9_linear_hr") == "0x00000000")

        details["shader_verified"] = False
        if any(line.startswith("d3d9_vs_hr=") for line in lines):
            created = [hr("d3d9_" + stage + "_hr") for stage in ("vdecl", "vs", "ps")]
            details["shader_verified"] = (details["passed"] and details["d3d9_shader"]["passed"]
                                          and created == ["0x00000000"] * 3 and flag("d3d9_shader_ok"))
        caps = [line for line in lines if line.startswith("D3DCHECK d3d9_caps ")]
        vp = [row for row in lines if row.startswith(("D3DCHECK d3d9_dev ", "D3DCHECK d3d9ex_dev "))]
        # G7D3D also flags the g7umd.dll name as a software renderer,
        # even when both probes explicitly obtain HWVP. Keep that separate
        # heuristic intact. Require no software VP retries in either probe.
        if any(line.startswith("d3d9_shader_branches=") for line in lines):
            details["static_branches"] = number("d3d9_shader_branches")
        if any(line.startswith("d3d9_shader_translated=") for line in lines):
            details["translated"] = (number("d3d9_shader_translated") == 2 and
                                     hr("d3d9_shader_translated_hr") == "0x00000000")
        details["hwvp_verified"] = (
            len(vp) == 2 and all(row.startswith(f"D3DCHECK {api}_dev hw_hr=0x00000000 ")
                                 and " sw_hr=0xFFFFFFFF ok=1 vp=hw" in row
                                 for row, api in zip(vp, ("d3d9", "d3d9ex"))) and
            details["shader_verified"]
            and details.get("static_branches") == 2
            and details["d3d9_dev_sw_hr"] == details["d3d9ex_dev_sw_hr"] == "0xFFFFFFFF"
            and details["d3d9_dev_hw_hr"] == details["d3d9ex_dev_hw_hr"] == "0x00000000"
            and len(caps) == 1 and " hwrast=1 hwtnl=1 vs=2.0 ps=2.0 " in caps[0])
        if any(line.startswith("d3d9_linear_") for line in lines):
            details["linear_verified"] = (details["passed"] and hr("d3d9_linear_hr") == "0x00000000"
                                          and number("d3d9_linear_px_match") == 7)
        if any(line.startswith("d3d9_depth_") for line in lines):
            details["depth_samples"] = number("d3d9_depth_px_match")
            details["depth_verified"] = (details["passed"] and details["depth_samples"] == 9
                                         and all(hr("d3d9_depth_" + suffix) == "0x00000000"
                                                 for suffix in ("d24s8_hr", "d16_hr", "hr"))
                                         and flag("d3d9_depth_ok"))
        result["direct3d"] = details
        result["aero_verified"] = (details["shader_verified"]
                                   and details["composed"] and details["aero"]
                                   and streamed("summary", "dwm=1", "glass_live=1")
                                   and result["glass_verified"])
    if bench:
        data = bench.read_bytes()
        result["scanout_pattern"] = b"[G7GPU] verified GDI pattern " + mode + b"\n" in data
        result["passed"] = drawing and result["scanout_pattern"]
        require(re.search(rb"ExitReason=2 .*vCPUs=16\)", data), "expected 16-vCPU guest restart")
        result.update(backend="aurora-csm", bench_sha256=hashlib.sha256(data).hexdigest())
    if board:
        data = board.read_bytes()
        require(previous and data != previous.read_bytes(), "missing or stale board receipt")
        require(len(data) == 131072 and data.startswith(b"G7RAM1 final=1 failed=0 opened=0 "),
                "incomplete RAM trial")
        require(all(x in data for x in (b"[GXPSMP] parked=15", b"[CSM-POWER] close ack=1",
                                       b"[CSM] Guest exited: Reason=2")), "missing clean board exit")
        result.update(backend="j516c-ram", board_sha256=hashlib.sha256(data).hexdigest())
        if combined:
            # Also replay startup isolation, context changes, live timings,
            # retirement order, clean poweroff and full AP park.
            sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "firmware/agx/render"))
            from verify_trial_receipt import verify_receipt
            report = verify_receipt(board, previous, profile="combined", require_d3d_pair=True)
            result["combined"] = report["combined"]
        if require_render3d:
            result["render3d"] = render3d_evidence(lines, data)
        if not native or combined or require_render3d:
            frames = re.findall(rb"\[G7GPU\] \w+ frames=(\d+) .*?verified=(\d+) src=" + mode + rb"\(", data)
            direct = re.findall(
                rb"\[G7DISP\] direct commits=(\d+) arena1=(\d+) cur=(\d+) coal=(\d+) src=" + mode + rb"\(",
                data,
            )
            has_gpu_frames = bool(frames and int(frames[-1][1]) > 0)
            has_direct = bool(direct and int(direct[-1][0]) > 0 and int(direct[-1][1]) > 0)
            require(has_gpu_frames or has_direct, "no checked presentation in the guest mode")
            if has_gpu_frames:
                result.update(frames=int(frames[-1][0]), verified=int(frames[-1][1]))
            else:
                commits, arena1, cur, coal = (int(x) for x in direct[-1])
                result.update(frames=commits, verified=arena1, direct_dcp=True,
                              direct_arena1=arena1, hw_cursor=cur > 0, coalesced=coal)
            if has_direct and has_gpu_frames:
                commits, arena1, cur, coal = (int(x) for x in direct[-1])
                result.update(direct_dcp=True, direct_commits=commits,
                              direct_arena1=arena1, hw_cursor=cur > 0, coalesced=coal)
    if combined:
        require(board, "combined mode requires a physical RAM receipt")
    if require_render3d:
        require(board, "render3d mode requires a physical RAM receipt")
    if native:
        require(board or bench, "native results require a board or Metal log")
        result["triangles"] = triangle_evidence(lines, data, bool(board), require_queue or combined, require_sm2)
        result["passed"] &= result.get("direct3d", {}).get("shader_verified", False)
        if require_sm2:
            result["passed"] &= result.get("direct3d", {}).get("hwvp_verified", False)
    elif require_sm2 and require_render3d:
        result["passed"] &= (result.get("direct3d", {}).get("shader_verified", False) and
                             result.get("direct3d", {}).get("hwvp_verified", False))
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("guest", type=Path, help="the cold boot COM1 capture")
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--bench", type=Path, help="Aurora Metal bench log")
    group.add_argument("--board", type=Path, help="paired J516c RAM receipt including UART")
    parser.add_argument("--previous", type=Path, help="prior firmware record for freshness check")
    parser.add_argument("--require-linear", action="store_true",
                        help="require all seven 2D texture filtering samples and Present")
    parser.add_argument("--require-native", action="store_true",
                        help="require all ten native masks and both Windows draw receipts")
    parser.add_argument("--require-d3d", action="store_true",
                        help="also require system D3D9 and 9Ex drawing on the WDDM adapter")
    parser.add_argument("--require-hwvp", action="store_true",
                        help="require HWVP on both HAL devices, SM2 readback and both static branch results")
    parser.add_argument("--require-aniso", action="store_true",
                        help="require both minification axes and the single-tap control")
    parser.add_argument("--require-translation", action="store_true",
                        help="require both shader rebindings and host verification when supplied")
    parser.add_argument("--require-sm2", action="store_true",
                        help="also require matching Metal or physical G15C shader job and coverage")
    parser.add_argument("--require-shader", action="store_true",
                        help="also require shader creation, rendering, readback and presentation")
    parser.add_argument("--require-aero", action="store_true",
                        help="also require D3D, shader pixels, composition and visible glass")
    parser.add_argument("--require-queue", action="store_true",
                        help="require verified batched native queue submissions")
    parser.add_argument("--require-combined", action="store_true",
                        help="require physical GPU queue and verified desktop conversion in the same boot")
    parser.add_argument("--require-render3d", action="store_true",
                        help="require physical G15C Render3D v2 init, zero-fault draw counters, and verified desktop conversion")
    parser.add_argument("--require-packed", action="store_true", help="require packed input and bilinear stretch readbacks")
    parser.add_argument("--require-eight", action="store_true", help="require all eight texture stages and samplers")
    parser.add_argument("--require-stress", action="store_true",
                        help="require complete Windows readback of both two-texture paths and the grid")
    parser.add_argument("--require-depth", action="store_true", help="require all nine depth/stencil samples")
    parser.add_argument("--require-fl91", action="store_true",
                        help="require all FL 9_1 capability, format, sRGB, SM1 and gamma readbacks")
    args = parser.parse_args()
    if bool(args.previous) != bool(args.board):
        parser.error("--board and --previous must be supplied together")
    try:
        result = check(args.guest, args.bench, args.board, args.previous, native=args.require_native,
                       require_queue=args.require_queue, combined=args.require_combined,
                       require_sm2=args.require_sm2 or (args.require_translation and not args.require_render3d and bool(args.bench or args.board)),
                       require_render3d=args.require_render3d)
        if args.require_aniso:
            result["passed"] &= result.get("direct3d", {}).get("aniso_verified", False)
        if args.require_translation:
            direct = result.get("direct3d", {})
            result["passed"] &= direct.get("hwvp_verified", False) and direct.get("translated", False)
            if (args.bench or args.board) and not args.require_render3d:
                result["passed"] &= len(result.get("triangles", {}).get("translated", [])) == 2
        if args.require_hwvp:
            result["passed"] &= result.get("direct3d", {}).get("hwvp_verified", False)
        if args.require_d3d or args.require_shader or args.require_aero:
            result["passed"] &= result.get("direct3d", {}).get("passed", False)
        if args.require_depth:
            result["passed"] &= result.get("direct3d", {}).get("depth_verified", False)
        if args.require_packed:
            result["passed"] &= (result.get("direct3d", {}).get("passed", False) and
                                 all(result.get(tag + "_verified") for tag in ("packed", "stretch")))
        if args.require_eight:
            direct = result.get("direct3d", {})
            limits = direct.get("texture_limits", {})
            result["passed"] &= (direct.get("passed", False) and
                                 all(limits.get(k, 0) >= 8 for k in ("stages", "textures")) and
                                 all(result.get(tag + "_verified") for tag in ("eight_ff", "eight_ps")))
        if args.require_stress:
            result["passed"] &= all(result.get(tag + "_verified") for tag in ("multi_ff", "multi_ps", "grid"))
        if args.require_fl91:
            result["passed"] &= (result.get("direct3d", {}).get("passed", False) and
                                 bool(result.get("fl91_caps_verified")) and
                                 bool(result.get("fl91_fmts_verified")))
        if args.require_linear:
            result["passed"] &= result.get("direct3d", {}).get("linear_verified", False)
        if args.require_shader:
            result["passed"] &= result.get("direct3d", {}).get("shader_verified", False)
        if args.require_aero:
            result["passed"] &= result.get("aero_verified", False)
        print(json.dumps(result, indent=2))
        if not result["passed"]:
            raise SystemExit(1)
    except (OSError, ValueError) as error:
        parser.error(str(error))
