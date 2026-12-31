#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Plan a Glass7 update from a saved overlay and two offline images.

No device access. Emit new data in a free slot range and only the inactive
map pages to publish after the data has been flushed and verified. The
original map hash must still match before either stage. Keep a full backup.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import struct

from bind import require
from overlay import ENTRIES, IMAGE, LINE, PAGES, SECTOR, SLOTS

SHA = hashlib.sha256
MAP_BYTES = 2 * PAGES * SECTOR


def read_file(path, length):
    require(path.is_file() and not path.is_symlink() and path.stat().st_size == length,
            f"expected regular {length}-byte input")
    return path.open("rb")


def active_pages(maps, seal):
    pages, slots = [], {}
    require(len(maps) == MAP_BYTES, "map size")
    for i in range(PAGES):
        versions = []
        for bank in (0, PAGES):
            pos = (bank + i) * SECTOR
            page = maps[pos:pos+SECTOR]
            if not any(page):
                continue
            gen, idx, magic, key = struct.unpack_from("<QI4s32s", page)
            require(gen and (idx, magic, key) == (i, b"G7C1", SHA(seal).digest()) and
                    SHA(page[:-32]).digest() == page[-32:], "invalid page or seal")
            versions.append((gen, pos))
        require(versions and (len(versions) == 1 or
                abs(versions[0][0] - versions[1][0]) == 1), "missing or ambiguous page")
        gen, pos = max(versions)
        pages.append((gen, pos))
        for j in range(ENTRIES):
            slot, check = struct.unpack_from("<I4s", maps, pos + 48 + j * 8)
            if slot:
                require(slot <= SLOTS and slot not in slots, "invalid or duplicate slot")
                slots[slot] = (i * ENTRIES + j, check)
            else:
                require(check == bytes(4), "checksum on empty slot")
    require(len(slots) < SLOTS, "no relocation slot")
    return pages, slots


def plan(base, before, after, seal, maps, live_digest, out):
    require(struct.unpack_from("<8sII", seal) == (b"G7NVME01", SECTOR, 256) and
            struct.unpack_from("<Q", seal, 24)[0] == IMAGE, "wrong binding")
    require(not out.resolve().is_relative_to(Path(__file__).resolve().parents[2]),
            "keep the output private")
    pages, slots = active_pages(maps, seal)
    occupied = {line: (slot, check) for slot, (line, check) in slots.items()}
    # A single run above all live slots simplifies both validation and rollback.
    first = max(slots, default=0) + 1
    count = 0
    revised = {}
    baseline, old, new, live, payload = (SHA() for _ in range(5))
    out.mkdir(mode=0o700)
    with (read_file(base, IMAGE) as source, read_file(before, IMAGE) as current,
          read_file(after, IMAGE) as updated, (out / "lines.bin").open("xb") as data):
        for line in range(IMAGE // LINE):
            a, b, c = source.read(LINE), current.read(LINE), updated.read(LINE)
            require(len(a) == len(b) == len(c) == LINE, "short image")
            baseline.update(a)
            old.update(b)
            new.update(c)
            if line in occupied:
                slot, check = occupied[line]
                require(SHA(b).digest()[:4] == check, "bad live line checksum")
                live.update(struct.pack("<II", line, slot))
                live.update(b)
            else:
                require(a == b, "before image differs outside the live map")
            if b == c:
                continue
            require(line > 0 and first + count < SLOTS, "boot change or no free tail")
            index, j = divmod(line, ENTRIES)
            gen, pos = pages[index]
            if index not in revised:
                require(gen < 2**64 - 1, "generation overflow")
                revised[index] = bytearray(maps[pos:pos+SECTOR])
                struct.pack_into("<Q", revised[index], 0, gen + 1)
            struct.pack_into("<I4s", revised[index], 48 + 8*j, first + count, SHA(c).digest()[:4])
            data.write(c)
            payload.update(c)
            count += 1
    require(count and baseline.digest() == seal[48:80] and live.hexdigest() == live_digest,
            "empty update, base mismatch or wrong snapshot")
    result = bytearray(maps)
    for i, page in revised.items():
        pos = pages[i][1] ^ (PAGES * SECTOR)
        page[-32:] = SHA(page[:-32]).digest()
        result[pos:pos+SECTOR] = page
    _, final_slots = active_pages(result, seal)
    require(all(slot in slots or first <= slot < first + count for slot in final_slots) and
            all(slot in final_slots for slot in range(first, first + count)), "unreachable update")
    (out / "maps.bin").write_bytes(result)
    receipt = dict(base_sha256=baseline.hexdigest(), before_sha256=old.hexdigest(),
                   after_sha256=new.hexdigest(), seal_sha256=SHA(seal).hexdigest(),
                   original_map_sha256=SHA(maps).hexdigest(), map_sha256=SHA(result).hexdigest(),
                   live_sha256=live.hexdigest(), lines_sha256=payload.hexdigest(),
                   first_slot=first, line_count=count, changed_pages=len(revised),
                   final_slots=len(final_slots))
    (out / "plan.json").write_text(json.dumps(receipt, indent=2) + "\n")
    return receipt


if __name__ == "__main__":
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("base", "before", "after", "seal", "maps", "out"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--live-sha256", required=True,
                        help="SHA-256 of active <line,slot> LE32 pairs and data in line order")
    args = parser.parse_args()
    with read_file(args.seal, SECTOR) as f, read_file(args.maps, MAP_BYTES) as m:
        print(json.dumps(plan(args.base, args.before, args.after, f.read(), m.read(),
                              args.live_sha256, args.out), indent=2))
