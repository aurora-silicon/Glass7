"""Validate a complete disposable Win7 driver trial and emit a compact receipt."""
import argparse
import hashlib
import json
from pathlib import Path
import re


def require(condition, detail):
    if not condition:
        raise ValueError(detail)


def check(guest, bench=None, board=None):
    raw = guest.read_bytes()
    lines = [line.strip() for line in raw.decode("ascii").splitlines()]
    expected = [
        "GLASS7_RUN_BEGIN", "G7W11 begin", "os_maj=6", "os_min=1", "os_bld=7601",
        "rdp=0", "safe=0", "disp_ok=1", "disp_w=800", "disp_h=600", "disp_bpp=32",
        "open_ok=1", "ver_nt=0x00000000", "wddm_11=1", "pci_bdf=0x00000200",
        "vram_mb=16", "wddm_done=1", "G7W11 shell=1", "LIVE_W=800", "LIVE_H=600",
        "LIVE_BPP=32", "READBACK_POINTS_PASSED=5", "READBACK_POINTS_TOTAL=5",
        "READBACK_EXIT=0", "RESULT=PASS", "wddm_detected=1", "probe_complete=1",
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
            and versions[0] < lines.index("wddm_11=1") < lines.index("RESULT=PASS") < versions[1],
            "both the active KMT adapter and D3D probe must identify WDDM 1.1")

    def flag(name):
        values = [x.split("=")[1] for x in lines if x.startswith(name + "=")]
        require(values in (["0"], ["1"]), f"incomplete {name} result")
        return values == ["1"]

    glass = [x for x in lines if x.startswith("G7GLASS ")]
    require(len(glass) == 1 and re.search(r" verified=[01]$", glass[0]), "missing glass probe")
    result = dict(schema="glass7.wddm11.v1", backend="guest-only", os_build=7601,
                  wddm_version=1105, mode=[800, 600, 32], shell=True, readback_points=5,
                  d3d9_hal=flag("d3d9_hal_ok"), d3d9ex=flag("d3d9ex_ok"),
                  glass_verified=glass[0].endswith("verified=1"),
                  guest_sha256=hashlib.sha256(raw).hexdigest())
    if bench:
        data = bench.read_bytes()
        require(b"[G7GPU] verified GDI pattern 800x600" in data, "missing host pattern")
        require(re.search(rb"ExitReason=2 .*vCPUs=16\)", data), "expected 16-vCPU guest restart")
        result.update(backend="aurora-csm", bench_sha256=hashlib.sha256(data).hexdigest())
    if board:
        data = board.read_bytes()
        require(data.startswith(b"G7RAM1 final=1 failed=0 "), "incomplete RAM trial")
        require(all(x in data for x in (b"[GXPSMP] parked=15", b"[CSM-POWER] close ack=1",
                                       b"[CSM] Guest exited: Reason=2")), "missing clean board exit")
        frames = re.findall(rb"\[G7GPU\] \w+ frames=(\d+) .*?verified=(\d+) src=800x600\(", data)
        require(frames and int(frames[-1][1]) > 0, "no checked 800x600 presentation")
        result.update(backend="j516c-ram", board_sha256=hashlib.sha256(data).hexdigest(),
                      frames=int(frames[-1][0]), verified=int(frames[-1][1]))
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("guest", type=Path, help="the cold boot COM1 capture")
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--bench", type=Path, help="Aurora Metal bench log")
    group.add_argument("--board", type=Path, help="paired J516c RAM receipt including UART")
    args = parser.parse_args()
    try:
        print(json.dumps(check(args.guest, args.bench, args.board), indent=2))
    except (OSError, ValueError) as error:
        parser.error(str(error))
