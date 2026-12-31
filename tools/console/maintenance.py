#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Authenticated local maintenance over the secondary CDC endpoint of a paired Glass7 guest."""
import argparse
import hashlib
import hmac
import json
import os
from pathlib import Path
import re
import secrets
import select
import stat
import struct
import time

from g7console import connect

COMMANDS = ("ping", "status", "load", "system", "application", "storage", "folder", "display", "restart")
FILES = ("g7vbe.inf", "g7vbe.cat", "g7vbe.sys", "g7disp.dll")


def read_key(path):
    with os.fdopen(os.open(path, os.O_RDONLY | os.O_NOFOLLOW), "rb") as f:
        info = os.fstat(f.fileno())
        if not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o077:
            raise ValueError("pairing key must be an owner-only regular file")
        key = f.read(33)
    if len(key) != 32:
        raise ValueError("expected a binary 32-byte pairing key")
    return key


def tag(key, data):
    return hmac.digest(key, data, "sha256").hex().encode("ascii")


class Maintenance:
    def __init__(self, fd, key):
        self.fd, self.key = fd, key
        self.challenge = None

    def exchange(self, command=None, timeout=10):
        request_id = secrets.token_hex(16).encode("ascii")
        if command is None:
            body = b"G7H " + request_id
        else:
            if not self.challenge:
                raise ValueError("unpaired session")
            body = b" ".join([b"G7C", request_id, self.challenge, command])
            body += b" " + tag(self.key, body)
        raw = b"\n" + body + b"\n"
        pending = bytearray()
        for attempt in range(3):
            stop = time.monotonic() + timeout
            data = raw
            while data:
                if not select.select([], [self.fd], [], max(0, stop - time.monotonic()))[1]:
                    raise TimeoutError("maintenance write stalled")
                sent = os.write(self.fd, data)
                if not sent:
                    raise ConnectionError("maintenance disconnected")
                data = data[sent:]
            while time.monotonic() < stop:
                if not select.select([self.fd], [], [], max(0, stop - time.monotonic()))[0]:
                    break
                chunk = os.read(self.fd, 4096)
                if not chunk:
                    raise ConnectionError("maintenance disconnected")
                pending.extend(chunk)
                while b"\n" in pending:
                    line, _, pending = pending.partition(b"\n")
                    if len(line) > 383 or not line.startswith(b"G7R " + request_id + b" "):
                        continue
                    payload, _, signature = bytes(line).rpartition(b" ")
                    if not hmac.compare_digest(signature, tag(self.key, payload)):
                        continue
                    _, _, nonce, result = payload.split(b" ", 3)
                    if not re.fullmatch(rb"[0-9a-f]{32}", nonce):
                        raise ValueError("bad challenge")
                    fields = {}
                    for pair in result.split(b" "):
                        name, _, v = pair.partition(b"=")
                        k = name.decode("ascii")
                        if k in fields or not re.fullmatch(rb"[a-z0-9_]+", name) or not v.isdigit():
                            raise ValueError("unexpected diagnostic response")
                        fields[k] = int(v)
                    self.challenge = nonce
                    return fields
                if len(pending) > 384:
                    pending.clear()
        raise TimeoutError("no authenticated reply, check the paired endpoint and guest")

    def hello(self):
        if self.exchange() != {"protocol": 2}:
            raise ValueError("unexpected maintenance protocol")

    def update(self, package):
        manifest = json.loads((package / "manifest.json").read_text())["sha256"]
        files = []
        for name in FILES:
            path = package / name
            if path.is_symlink() or not path.is_file() or not 0 < path.stat().st_size <= 1048576:
                raise ValueError(f"invalid package file {name}")
            data = path.read_bytes()
            if hashlib.sha256(data).hexdigest() != manifest[name]:
                raise ValueError(f"package digest mismatch for {name}")
            files.append(data)
        data = b"".join(files)
        if len(data) > 1048576:
            raise ValueError("display package too large")
        sizes = struct.pack("<4I", *map(len, files)).hex().encode()
        if self.exchange(b"begin " + sizes) != {"size": len(data)}:
            raise ValueError("package not accepted")
        for offset in range(0, len(data), 448):
            part = data[offset:offset + 448]
            block = (struct.pack("<I", offset) + part).hex().encode()
            if self.exchange(b"part " + block) != {"received": offset + len(part)}:
                raise ValueError("transfer interrupted")
        result = self.exchange(b"install", timeout=100)
        return {"sha256": hashlib.sha256(data).hexdigest(), "bytes": len(data), "result": result}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    link = parser.add_mutually_exclusive_group(required=True)
    link.add_argument("--device")
    link.add_argument("--unix")
    parser.add_argument("--key-file", required=True, type=Path)
    parser.add_argument("--update-display", type=Path, metavar="PACKAGE")
    parser.add_argument("commands", nargs="*", metavar="COMMAND", help=", ".join(COMMANDS))
    args = parser.parse_args()
    if bool(args.update_display) == bool(args.commands) or any(c not in COMMANDS for c in args.commands):
        parser.error("choose known commands or one signed display package")
    if "restart" in args.commands[:-1]:
        parser.error("restart must be last")
    key = read_key(args.key_file)
    with connect(args.device, args.unix) as fd:
        client = Maintenance(fd, key)
        client.hello()
        if args.update_display:
            receipt = client.update(args.update_display)
            print(json.dumps(receipt), flush=True)
            if receipt["result"].get("ok") != 1:
                raise SystemExit(1)
        for cmd in args.commands:
            fields = client.exchange(cmd.encode(), timeout=60 if cmd == "folder" else 10)
            print(json.dumps({"command": cmd, "fields": fields}), flush=True)
            if "rejected" in fields or (cmd == "restart" and fields.get("restart") != 1):
                raise SystemExit(1)


if __name__ == "__main__":
    main()
