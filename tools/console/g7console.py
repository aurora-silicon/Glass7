#!/usr/bin/env python3
"""Query the Glass7 bench console over an explicitly selected serial link."""
import argparse
import contextlib
import errno
import json
import os
import re
import secrets
import select
import socket
import termios
import time
import tty
import zlib

COMMANDS = ("ping", "status", "load", "storage", "system", "application", "folder", "done")


@contextlib.contextmanager
def connect(device, unix):
    if unix:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.connect(unix)
            sock.setblocking(False)
            yield sock.fileno()
        return
    fd = os.open(device, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    try:
        saved = termios.tcgetattr(fd)
        try:
            tty.setraw(fd, termios.TCSANOW)
            attrs = termios.tcgetattr(fd)
            attrs[4] = attrs[5] = termios.B115200
            termios.tcsetattr(fd, termios.TCSANOW, attrs)
            yield fd
        finally:
            try:
                termios.tcsetattr(fd, termios.TCSANOW, saved)
            except termios.error as error:
                # A target restart removes the CDC device. There is no port
                # left to restore. Preserve the original read result.
                if error.args[0] not in (errno.ENXIO, errno.ENODEV, errno.EIO):
                    raise
    finally:
        os.close(fd)


def frame(body):
    return b"\n%s %08X\n" % (body, zlib.crc32(body))


def request(fd, command, timeout, *, include_id=False):
    if command not in COMMANDS:
        raise ValueError("unknown command")
    tag = secrets.token_hex(4).upper().encode()
    data = frame(b"G7?" + tag + b" " + command.encode())
    start = time.monotonic()
    deadline = start + timeout
    while data:
        if not select.select([], [fd], [], max(0, deadline - time.monotonic()))[1]:
            raise TimeoutError("console write timeout")
        n = os.write(fd, data)
        if not n:
            raise ConnectionError("console closed")
        data = data[n:]
    buf = bytearray()
    while time.monotonic() < deadline:
        if not select.select([fd], [], [], max(0, deadline - time.monotonic()))[0]:
            break
        chunk = os.read(fd, 4096)
        if not chunk:
            raise ConnectionError("console closed")
        buf.extend(chunk)
        while b"\n" in buf:
            line, _, buf = buf.partition(b"\n")
            if len(line) > 255 or not line.startswith(b"G7!" + tag + b" "):
                continue
            body, _, check = line.rpartition(b" ")
            if check != b"%08X" % zlib.crc32(body):
                continue
            if not re.fullmatch(rb"(?: [a-z_][a-z0-9_]{0,19}=[0-9]{1,10})+", body[11:]):
                continue
            fields = {k: int(v) for k, v in (pair.split("=") for pair in body[12:].decode().split())}
            result = dict(command=command, host_ms=round(1000 * (time.monotonic() - start)), fields=fields)
            if include_id:
                result["request_id"] = tag.decode("ascii")
            return result
        if len(buf) > 255:
            buf = bytearray(b"?")
    raise TimeoutError(f"no valid {command} reply in {timeout:g}s")


def monitor(fd, samples):
    """Receive only the numeric status schema. Never send bytes on this path."""
    labels = "insns width height pause_us reads writes mask hot pack fan0 fan1 cores".split()
    schema = re.compile(b"G7MON1" + b"".join(b" " + key.encode() + rb"=(\d{1,20})" for key in labels))
    data = bytearray()
    previous = None
    last = time.monotonic()
    stop = last + 20
    while samples:
        timeout = stop - time.monotonic()
        if timeout <= 0 or not select.select([fd], [], [], timeout)[0]:
            raise TimeoutError("no monitor update for 20s")
        chunk = os.read(fd, 4096)
        if not chunk:
            raise ConnectionError("monitor closed")
        data.extend(chunk)
        while b"\n" in data:
            line, _, data = data.partition(b"\n")
            match = schema.fullmatch(line)
            if not match:
                continue
            now = time.monotonic()
            stop = now + 20
            fields = dict(zip(labels, map(int, match.groups())))
            record = dict(fields=fields)
            if previous and now - last >= 0.5 and fields["insns"] > previous["insns"]:
                record["mips"] = round((fields["insns"] - previous["insns"]) / (now - last) / 1e6, 1)
            print(json.dumps(record), flush=True)
            previous, last = fields, now
            samples -= 1
            if not samples:
                return
        if len(data) > 288:
            data.clear()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    target = p.add_mutually_exclusive_group(required=True)
    target.add_argument("--device", help="dedicated secondary CDC device")
    target.add_argument("--unix", help="private QEMU serial socket")
    p.add_argument("--monitor", type=int, metavar="SAMPLES", help="listen on the installed guest profile")
    p.add_argument("commands", nargs="*", metavar="COMMAND", help=", ".join(COMMANDS))
    args = p.parse_args()
    if args.monitor is not None:
        if args.monitor <= 0 or args.commands:
            p.error("use --monitor with a positive sample count and no commands")
    elif not args.commands or any(cmd not in COMMANDS for cmd in args.commands):
        p.error("provide diagnostic commands or --monitor")
    try:
        with connect(args.device, args.unix) as fd:
            if args.monitor:
                return monitor(fd, args.monitor)
            for command in args.commands:
                print(json.dumps(request(fd, command, 120 if command == "folder" else 10)), flush=True)
    except (OSError, termios.error) as error:
        p.exit(1, f"console: {error}\n")


if __name__ == "__main__":
    main()
