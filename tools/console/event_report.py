"""Read diagnostic event metadata from an offline Glass7 Windows 7 image."""
import argparse
from hashlib import sha256
import io
import json
import os
from pathlib import Path
import struct

from dissect.ntfs import NTFS
from dissect.util.stream import RangeStream
from evtx import PyEvtxParser

PERFORMANCE = "Microsoft-Windows-Diagnostics-Performance%4Operational"
CHANNELS = ("System", "Application", PERFORMANCE)


def channel_report(ntfs, name):
    if name not in CHANNELS:
        raise ValueError("unsupported channel")
    log = ntfs.mft.get(f"Windows/System32/winevt/Logs/{name}.evtx")
    with log.open() as fh:
        if not 4096 <= fh.size <= 32 << 20:
            raise ValueError(f"unexpected {name} log size")
        raw = fh.read(fh.size)
        if len(raw) != fh.size or raw[:8] != b"ElfFile\0":
            raise ValueError(f"bad {name} log")
    # Windows preallocates uninitialized space after the last used chunk.
    chunks = struct.unpack_from("<H", raw, 42)[0]
    end = 4096 + chunks * 65536
    if end > len(raw):
        raise ValueError(f"truncated {name} log")
    records = []
    parser = PyEvtxParser(io.BytesIO(raw[:end]))
    for record in parser.records_json():
        event = json.loads(record["data"])["Event"]
        system = event["System"]
        code = system["EventID"]
        code = int(code["#text"] if isinstance(code, dict) else code)
        row = dict(source=system["Provider"]["#attributes"]["Name"],
                   timestamp=system["TimeCreated"]["#attributes"]["SystemTime"],
                   level=system["Level"], record=system["EventRecordID"], event=code)
        if name == PERFORMANCE and isinstance(event.get("EventData"), dict):
            row["timing"] = {key: value for key, value in event["EventData"].items()
                             if key.endswith("Time") and type(value) is int}
        records.append(row)
    return dict(hash=sha256(raw).hexdigest(), chunks=chunks, records=records)


def report(disk):
    """Accept a consistent, seekable guest image, including a verified overlay view."""
    size = disk.seek(0, os.SEEK_END)
    disk.seek(0)
    mbr = disk.read(512)
    if len(mbr) != 512 or mbr[510:] != b"\x55\xaa" or mbr[450] != 7:
        raise ValueError("expected the Windows 7 lab image with NTFS in partition 1")
    start, sectors = struct.unpack_from("<II", mbr, 454)
    if not start or not sectors or (start + sectors) * 512 > size:
        raise ValueError("invalid partition bounds")
    ntfs = NTFS(RangeStream(disk, start * 512, sectors * 512))
    return {name: channel_report(ntfs, name) for name in CHANNELS}


if __name__ == "__main__":
    os.umask(0o077)
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--image", type=Path, required=True)
    p.add_argument("--out", type=Path, required=True)
    args = p.parse_args()
    if args.image.is_symlink() or not args.image.is_file() or args.image.stat().st_mode & 0o222:
        p.error("use a read-only regular image")
    if args.out.resolve().is_relative_to(Path(__file__).resolve().parents[2]):
        p.error("keep guest reports outside the repository")
    with args.image.open("rb") as disk:
        result = report(disk)
    with args.out.open("x") as dst:
        json.dump(result, dst, indent=2)
        dst.write("\n")
