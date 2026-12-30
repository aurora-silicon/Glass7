"""Re-check private hardware runs and emit an identifier-free bring-up matrix."""
import argparse
import json
from pathlib import Path

from receipt import BUILDS, inspect, require


def matrix(sessions):
    rows = {target: dict(winpe=False, pe_driver=False, desktop=False, desktop_driver=False,
                         pe_dhcp=False, desktop_dhcp=False, pe_g7net=False,
                         desktop_offline=False, work=False, display=False,
                         two_cpus=False, guest_dhcp=False) for target in BUILDS}
    runs = []
    disk = False
    seen = set()
    for target, folder in sessions:
        require(target in {*BUILDS, "bootcheck"}, "invalid edition")
        result = inspect(Path(folder), target)
        require(result["serial_sha256"] not in seen, "duplicate serial evidence")
        seen.add(result["serial_sha256"])
        runs.append(result)
        if not result["passed"]:
            continue
        if target == "bootcheck":
            disk |= result["volatile_disk_check"]
            continue
        row = rows[target]
        row["winpe"] |= result["winpe"]
        row["desktop"] |= result["desktop"]
        network = result["network"]
        if result["desktop"] and network is None and result["guest_bridge"]:
            row["desktop_offline"] = True
        if result["desktop"] and result.get("work", {}).get("passed"):
            row["work"] = True
            row["display"] |= result.get("display", {}).get("passed", False)
            row["two_cpus"] |= bool(result.get("smp") and result["work"]["expected_cpus"] == 2)
            row["guest_dhcp"] |= bool(network and network.get("guest_confirmed"))
        if result["winpe"] and result["guest_bridge"] and network and network.get("miniport_bound"):
            row["pe_g7net"] = True
        for stage, actual in (("pe", result["winpe"]), ("desktop", result["desktop"])):
            if actual:
                row[stage + "_driver"] |= result["guest_bridge"]
                row[stage + "_dhcp"] |= bool(result["network"] and result["network"]["used_lease"])
    return dict(schema="glass7.lab.v1", model="J516c", disk=disk, editions=rows, runs=runs)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--run", action="append", nargs=2, metavar=("EDITION", "FOLDER"), required=True)
    parser.add_argument("--require", choices=("pe", "desktop", "offline", "g7net", "bringup",
                                               "display", "smp", "guest-dhcp"), default="pe")
    args = parser.parse_args()
    report = matrix(args.run)
    stage = args.require
    fields = {
        "pe": ("pe_driver", "pe_dhcp"),
        "desktop": ("desktop_driver", "desktop_dhcp"),
        "offline": ("desktop_offline",),
        "g7net": ("pe_g7net",),
        "bringup": ("pe_g7net", "desktop_offline"),
        "display": ("display",),
        "smp": ("two_cpus",),
        "guest-dhcp": ("guest_dhcp",),
    }[stage]
    complete = (report["disk"] and all(row[key] for row in report["editions"].values() for key in fields)
                and all(run["passed"] for run in report["runs"]))
    report.update(required=stage, complete=complete)
    print(json.dumps(report, indent=2))
    raise SystemExit(0 if complete else 1)
