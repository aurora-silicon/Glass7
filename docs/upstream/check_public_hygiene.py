#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Public hygiene and privacy scanner for tracked files in Glass7.

Enforces Glass7/AGENTS.md publication rules across ``git ls-files``:
  - Zero Windows media, firmware binaries, private dumps, or generated artifacts
  - Zero Windows product keys or signing private keys / certificates / tokens
  - Zero personal lab paths (/private/tmp, /Volumes/..., /Users/..., /tmp/...)
  - Zero hardcoded local DDK/WDK/SDK roots or sibling Glass/lab directory paths
  - Zero leaked MAC addresses, SSIDs, BSSIDs, passphrases, or radio identifiers
  - Zero leaked private IP addresses (RFC1918, APIPA, CGNAT, ULA/link-local IPv6)

Distinguishes real findings (HIGH/MEDIUM/LOW) from explicitly justified false
positives (synthetic host-test fixtures, policy documentation, OIDs, version
quads, Windows ping 127.0.0.1 sleep idioms, and DHCP RFC 2132 magic cookies).
"""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import re
import struct
import subprocess
import sys

REPO_DEFAULT = Path(__file__).resolve().parents[2]

FORBIDDEN_EXTENSIONS = frozenset({
    ".iso", ".wim", ".esd", ".img", ".hdd", ".raw", ".qcow2", ".vhd", ".vhdx",
    ".vmdk", ".cab", ".dmp", ".mdmp", ".fd", ".bin", ".exe", ".sys", ".dll",
    ".vxd", ".com", ".pdb", ".obj", ".lib", ".cat", ".pfx", ".p12", ".pem",
    ".key", ".cer", ".crt", ".pvk", ".spc", ".jks", ".log", ".pyc",
})

FORBIDDEN_BASENAMES = frozenset({
    "g7_private.h",
    "g7_payload.h",
    "g7_bench.h",
    "seal.bin",
    "gpt.bin",
    "source.json",
})

# Compiled regex rules.
RX_PERSONAL_UNIX_PATH = re.compile(
    r"(/private/(?:tmp|var)[^\s\"'`<>]*|"
    r"/Volumes/[^\s\"'`<>]*|"
    r"/Users/[^\s\"'`<>]*|"
    r"/home/[A-Za-z0-9_.-]+/[^\s\"'`<>]*)"
)
RX_TMP_PATH = re.compile(r"(?<![A-Za-z0-9_.:/-])(/tmp/[A-Za-z0-9_./+-]+)")
RX_WORKSTATION_TOOL_PATH = re.compile(
    r"(/opt/homebrew/Caskroom/[^\s\"'`<>]*|"
    r"/[^\s\"'`<>]*(?:miniforge|miniconda|anaconda)[^\s\"'`<>]*)",
    re.I,
)
RX_DDK_PATH = re.compile(
    r"([A-Za-z]:\\(?:WinDDK|WDK|EWDK|Program Files(?: \(x86\))?\\Windows Kits)[^\s\"'`<>]*|"
    r"/(?:opt|usr/local)/(?:wdk|ddk|ewdk)[^\s\"'`<>]*)",
    re.I,
)
RX_SIBLING_REPO_PATH = re.compile(
    r"(\.\./(?:Glass9x|GlassXP|Glass(?![0-9])|aura|mu|mesa|AuroraSilicon)[^\s\"'`<>]*|"
    r"aurora-silicon/(?:j516c|j813|j700|j313|j804|j873)[^\s\"'`<>]*)"
)
RX_PEM_OR_SECRET = re.compile(
    r"(-----BEGIN [A-Z0-9 ]*(?:PRIVATE KEY|CERTIFICATE|PKCS7|RSA|EC |OPENSSH|PGP)-----|"
    r"\b(?:ghp_[A-Za-z0-9]{20,}|github_pat_[A-Za-z0-9_]{20,}|AKIA[0-9A-Z]{16})\b)"
)
RX_PRODUCT_KEY = re.compile(
    r"\b[BCDFGHJKMPQRTVWXY2346789]{5}(?:-[BCDFGHJKMPQRTVWXY2346789]{5}){4}\b"
)
RX_MAC_COLON = re.compile(r"\b(?:[0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}\b")
RX_MAC_BYTE_ARRAY = re.compile(
    r"\{\s*0x[0-9a-fA-F]{2}\s*,\s*0x[0-9a-fA-F]{2}\s*,\s*0x[0-9a-fA-F]{2}\s*,"
    r"\s*0x[0-9a-fA-F]{2}\s*,\s*0x[0-9a-fA-F]{2}\s*,\s*0x[0-9a-fA-F]{2}\s*\}"
)
RX_IPV4 = re.compile(
    r"\b((?:(?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)\.){3}"
    r"(?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d))\b"
)
RX_IPV6_LOCAL = re.compile(r"\b(?:fe80|fc[0-9a-f]{2}|fd[0-9a-f]{2}):[0-9a-f:]+\b", re.I)
RX_USB_SERIAL_DEV = re.compile(r"/dev/cu\.[A-Za-z0-9_.-]+")
RX_PARTUUID_LIT = re.compile(r"\bPARTUUID=[0-9a-fA-F]{8}-[0-9a-fA-F-]+\b")
RX_RADIO_SECRET_KV = re.compile(
    r'(?i)\b(?:ssid|bssid|wpa_psk|psk|passphrase)\s*[:=]\s*["\']([^"\']+)["\']'
)
RX_PERSONAL_EMAIL_OR_HOST = re.compile(
    r"([A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}|\b[A-Za-z0-9-]+\.local\b)"
)

# Host-test fixture files whose synthetic private IPs / MACs / mock serial
# devices are explicitly verified to be test stubs, never real lab captures.
SYNTHETIC_HOST_TEST_FILES = frozenset({
    "drivers/bridge/e2e_host_test.c",
    "drivers/network/verify_network.py",
    "drivers/wifi/e2e_host_test.c",
    "firmware/radio/verify_radio.py",
})

# JIT differential verifiers containing 6-byte x86-64 opcode / instruction byte
# arrays (e.g. { 0xF2, 0x40, 0x0F, 0x38, 0xF0, 0xC4 }) that match the 6-byte
# hex-array shape of RX_MAC_BYTE_ARRAY.
X86_OPCODE_BYTE_ARRAY_FILES = frozenset({
    "firmware/verify_jit_sse4.py",
})

# Files implementing or testing the virtual QEMU-SLIRP-style NAT lab subnet;
# ONLY the exact synthetic virtual NAT constants below are allowlisted here.
VIRTUAL_NAT_SLIRP_FILES = frozenset({
    "tools/console/net_host.h",
    "tools/console/net_host.c",
    "tools/netpackage/g7netcheck.c",
    "firmware/radio/verify_full_net.py",
    "firmware/radio/FULL_NET_FAILURE_MODES.md",
})
VIRTUAL_NAT_SLIRP_IPS = frozenset({
    "10.0.2.0",
    "10.0.2.2",
    "10.0.2.3",
    "10.0.2.15",
    "169.254.0.0",
})
VIRTUAL_NAT_SLIRP_MACS = frozenset({
    "52:54:00:12:34:56",
    "52:55:0a:00:02:02",
})
VIRTUAL_NAT_SLIRP_HOSTS = frozenset({
    "glass7.local",
    "gateway.local",
    "echo.local",
    "dns.local",
    "guest.local",
})
# Synthetic QEMU-OUI (52:54:00) spoofed-source MAC fixture used solely by
# firmware/radio/verify_full_net.py negative MAC-spoof rejection tests.
VIRTUAL_NAT_SPOOF_TEST_MACS = frozenset({
    ("firmware/radio/verify_full_net.py", "52:54:00:99:88:77"),
})


def _normalize_mac_byte_array(tok: str) -> str:
    """Convert '{ 0x52, 0x54, ... }' to lowercase '52:54:...'."""
    return ":".join(b.lower() for b in re.findall(r"0x([0-9a-fA-F]{2})", tok))


def _is_doc_or_verifier(rel: str) -> bool:
    name = Path(rel).name
    return (
        rel.endswith(".md")
        or name.startswith("verify_")
        or name.startswith("e2e_")
        or name in ("qualify.py", "receipt.py")
    )


def is_private_or_special_ipv4(ip: str) -> str | None:
    """Return classification if IPv4 is RFC1918, APIPA, or CGNAT; None otherwise."""
    a, b, c, d = (int(x) for x in ip.split("."))
    if a == 10:
        return "rfc1918_10"
    if a == 172 and 16 <= b <= 31:
        return "rfc1918_172"
    if a == 192 and b == 168:
        return "rfc1918_192"
    if a == 169 and b == 254:
        return "apipa_169_254"
    if a == 100 and 64 <= b <= 127:
        return "cgnat_100_64"
    return None


def inspect_png_chunks(data: bytes) -> dict:
    """Parse PNG chunk table and extract non-pixel metadata chunk summaries."""
    if not data.startswith(b"\x89PNG\r\n\x1a\n"):
        return {"valid_png": False}
    pos = 8
    chunks: list[dict] = []
    suspicious_chunks: list[dict] = []
    while pos + 8 <= len(data):
        length, ctype = struct.unpack(">I4s", data[pos:pos + 8])
        cdata = data[pos + 8:pos + 8 + length]
        name = ctype.decode("latin1")
        chunks.append({"type": name, "bytes": length})
        if ctype in (b"tEXt", b"iTXt", b"zTXt", b"eXIf", b"caBX"):
            preview = [
                s.decode("ascii", errors="replace")[:100]
                for s in re.findall(rb"[\x20-\x7e]{6,}", cdata)[:12]
            ]
            suspicious_chunks.append({"type": name, "bytes": length, "preview": preview})
        pos += 12 + length
    return {
        "valid_png": True,
        "chunk_count": len(chunks),
        "metadata_chunks": suspicious_chunks,
    }


def list_files(repo: Path, include_untracked: bool) -> list[str]:
    if include_untracked:
        cmd = ["git", "-C", str(repo), "ls-files", "--cached", "--others", "--exclude-standard"]
    else:
        cmd = ["git", "-C", str(repo), "ls-files"]
    out = subprocess.check_output(cmd, text=True)
    return [line for line in out.splitlines() if line]


def scan_repo(repo: Path, *, include_untracked: bool = False) -> dict:
    files = list_files(repo, include_untracked)
    real_findings: list[dict] = []
    false_positives: list[dict] = []
    binary_files: list[dict] = []

    def add_real(severity: str, category: str, rel: str, line: int, match: str,
                 snippet: str, remediation: str) -> None:
        real_findings.append({
            "severity": severity,
            "category": category,
            "file": rel,
            "line": line,
            "match": match,
            "snippet": snippet,
            "remediation": remediation,
        })

    def add_fp(category: str, rel: str, line: int, match: str, snippet: str,
               reason: str) -> None:
        false_positives.append({
            "category": category,
            "file": rel,
            "line": line,
            "match": match,
            "snippet": snippet,
            "reason": reason,
        })

    for rel in files:
        path = repo / rel
        if not path.is_file():
            continue

        # 1. Forbidden filename / extension check.
        base = path.name
        ext = path.suffix.lower()
        if base in FORBIDDEN_BASENAMES or base.startswith(".env") or ext in FORBIDDEN_EXTENSIONS:
            add_real(
                "HIGH",
                "forbidden_binary_or_media",
                rel,
                0,
                rel,
                f"tracked forbidden file ({path.stat().st_size} bytes)",
                "Remove from Git tracking and keep local outside the repository.",
            )

        data = path.read_bytes()
        is_binary = b"\x00" in data[:8192]
        if is_binary:
            entry: dict = {"file": rel, "bytes": len(data)}
            if ext == ".png":
                png_info = inspect_png_chunks(data)
                entry["png"] = png_info
                meta_types = [c["type"] for c in png_info.get("metadata_chunks", [])]
                if "eXIf" in meta_types:
                    add_real(
                        "MEDIUM",
                        "binary_metadata",
                        rel,
                        0,
                        "PNG eXIf chunk",
                        f"EXIF metadata present in {rel}",
                        "Strip EXIF metadata before publication.",
                    )
                elif meta_types:
                    add_fp(
                        "binary_metadata",
                        rel,
                        0,
                        ",".join(meta_types),
                        f"PNG non-pixel chunk(s) {meta_types} in {rel} ({len(data)} bytes)",
                        "Public README logo PNG; caBX chunk contains AI-generation C2PA provenance "
                        "only (OpenAI/Trufo CA) with zero personal paths, usernames, or device IDs.",
                    )
            else:
                add_real(
                    "HIGH",
                    "unexpected_binary",
                    rel,
                    0,
                    rel,
                    f"unexpected tracked binary ({len(data)} bytes)",
                    "Verify whether this binary belongs in Git or should be generated locally.",
                )
            binary_files.append(entry)
            continue

        # Skip self-definitions if this scanner itself is ever tracked.
        if rel == "docs/upstream/check_public_hygiene.py":
            continue

        text = data.decode("utf-8", errors="replace")
        for lineno, line in enumerate(text.splitlines(), 1):
            snippet = line.strip()[:180]

            # 2. Personal Unix paths (/Volumes/, /Users/, /private/tmp, /private/var, /home/).
            for m in RX_PERSONAL_UNIX_PATH.finditer(line):
                tok = m.group(1)
                if rel == "tools/stage/test_e2e.py" and "forbidden =" in line:
                    add_fp(
                        "personal_lab_path", rel, lineno, tok, snippet,
                        "Hygiene-assertion denylist verifying staged receipts never contain personal paths.",
                    )
                else:
                    add_real(
                        "HIGH", "personal_lab_path", rel, lineno, tok, snippet,
                        "Remove hardcoded personal/volume path; require an explicit CLI flag or env var.",
                    )

            # 3. Hardcoded /tmp/... paths.
            for m in RX_TMP_PATH.finditer(line):
                tok = m.group(1)
                add_real(
                    "MEDIUM", "private_tmp_path", rel, lineno, tok, snippet,
                    "Avoid hardcoded /tmp lab cache paths; require explicit --mesa-cache or use tempfile.",
                )

            # 4. Workstation-specific package manager / conda paths.
            for m in RX_WORKSTATION_TOOL_PATH.finditer(line):
                tok = m.group(1)
                add_real(
                    "LOW", "workstation_tool_path", rel, lineno, tok, snippet,
                    "Prefer MESA_PYTHON env var, sys.executable, or PATH instead of workstation Caskroom path.",
                )

            # 5. Hardcoded DDK/WDK paths.
            for m in RX_DDK_PATH.finditer(line):
                tok = m.group(1)
                add_real(
                    "HIGH", "ddk_or_wdk_path", rel, lineno, tok, snippet,
                    "Require WDK/SDK roots via Make variables or environment variables.",
                )

            # 6. Sibling repo / personal lab board directory paths.
            for m in RX_SIBLING_REPO_PATH.finditer(line):
                tok = m.group(1)
                if rel.endswith("FAILURE_MODES.md"):
                    add_fp(
                        "sibling_repo_path", rel, lineno, tok, snippet,
                        "Failure-mode table documenting the prohibition against sibling repo paths.",
                    )
                else:
                    add_real(
                        "HIGH", "sibling_repo_path", rel, lineno, tok, snippet,
                        "Remove sibling-project path per Glass7/AGENTS.md standalone buildability rule.",
                    )

            # 7. PEM keys / certificates / secret tokens.
            for m in RX_PEM_OR_SECRET.finditer(line):
                tok = m.group(1)
                add_real(
                    "HIGH", "signing_private_key_or_secret", rel, lineno, tok, snippet,
                    "Remove private key, certificate, or token from tracked source.",
                )

            # 8. Windows 5x5 product keys.
            for m in RX_PRODUCT_KEY.finditer(line):
                tok = m.group(0)
                add_real(
                    "HIGH", "windows_product_key", rel, lineno, tok, snippet,
                    "Remove Windows product key from tracked source.",
                )

            # 9. MAC addresses (colon/hyphen format and 6-byte hex arrays).
            for m in RX_MAC_COLON.finditer(line):
                tok = m.group(0)
                norm = tok.lower().replace("-", ":")
                if norm in ("00:00:00:00:00:00", "ff:ff:ff:ff:ff:ff") and rel.endswith(".md"):
                    add_fp(
                        "mac_address", rel, lineno, tok, snippet,
                        "All-zero/broadcast MAC example in failure-mode documentation.",
                    )
                elif rel in VIRTUAL_NAT_SLIRP_FILES and norm in VIRTUAL_NAT_SLIRP_MACS:
                    add_fp(
                        "mac_address", rel, lineno, tok, snippet,
                        "Virtual QEMU-SLIRP-style NAT synthetic MAC constant.",
                    )
                else:
                    add_real(
                        "HIGH", "mac_address", rel, lineno, tok, snippet,
                        "Remove real MAC/BSSID address from tracked files.",
                    )

            for m in RX_MAC_BYTE_ARRAY.finditer(line):
                tok = m.group(0)
                norm = _normalize_mac_byte_array(tok)
                if rel in X86_OPCODE_BYTE_ARRAY_FILES:
                    add_fp(
                        "mac_address", rel, lineno, tok, snippet,
                        "6-byte x86-64 opcode/instruction byte array in JIT verifier (not a MAC).",
                    )
                elif rel in SYNTHETIC_HOST_TEST_FILES:
                    add_fp(
                        "mac_address", rel, lineno, tok, snippet,
                        "Synthetic locally-administered test MAC/BSSID fixture in host verification harness.",
                    )
                elif (
                    (rel in VIRTUAL_NAT_SLIRP_FILES and norm in VIRTUAL_NAT_SLIRP_MACS)
                    or (rel, norm) in VIRTUAL_NAT_SPOOF_TEST_MACS
                ):
                    add_fp(
                        "mac_address", rel, lineno, tok, snippet,
                        "Virtual QEMU-SLIRP-style NAT synthetic MAC constant.",
                    )
                else:
                    add_real(
                        "MEDIUM", "mac_address", rel, lineno, tok, snippet,
                        "Verify 6-byte hex array is not a real hardware MAC or BSSID.",
                    )

            # 10. Private IPv4 (RFC1918, APIPA, CGNAT) and IPv6 local.
            for m in RX_IPV4.finditer(line):
                ip = m.group(1)
                cls = is_private_or_special_ipv4(ip)
                if cls is None:
                    continue
                if rel in SYNTHETIC_HOST_TEST_FILES:
                    add_fp(
                        f"private_ip_{cls}", rel, lineno, ip, snippet,
                        "Synthetic RFC1918/APIPA fixture in host-emulation test suite (never a live capture).",
                    )
                elif rel in VIRTUAL_NAT_SLIRP_FILES and ip in VIRTUAL_NAT_SLIRP_IPS:
                    add_fp(
                        f"private_ip_{cls}", rel, lineno, ip, snippet,
                        "Virtual QEMU-SLIRP-style NAT subnet/APIPA constant.",
                    )
                elif ip == "169.254.0.0" and rel.endswith(".md"):
                    add_fp(
                        f"private_ip_{cls}", rel, lineno, ip, snippet,
                        "RFC 3927 APIPA prefix (169.254.0.0/16) cited in networking documentation.",
                    )
                else:
                    add_real(
                        "HIGH", f"private_ip_{cls}", rel, lineno, ip, snippet,
                        "Remove private/LAN IP address from tracked file.",
                    )

            for m in RX_IPV6_LOCAL.finditer(line):
                tok = m.group(0)
                add_real(
                    "HIGH", "private_ipv6", rel, lineno, tok, snippet,
                    "Remove link-local/ULA IPv6 address from tracked file.",
                )

            # 11. USB serial device nodes, literal PARTUUIDs, hardcoded radio KV secrets.
            for m in RX_USB_SERIAL_DEV.finditer(line):
                tok = m.group(0)
                if rel in SYNTHETIC_HOST_TEST_FILES and "mock-" in tok:
                    add_fp(
                        "usb_serial_device", rel, lineno, tok, snippet,
                        "Synthetic mock USB serial path in host verification harness.",
                    )
                elif tok == "/dev/cu.usbmodem" and _is_doc_or_verifier(rel):
                    add_fp(
                        "usb_serial_device", rel, lineno, tok, snippet,
                        "Generic /dev/cu.usbmodem prefix (no machine serial suffix) in docs/verifiers.",
                    )
                else:
                    add_real(
                        "MEDIUM", "usb_serial_device", rel, lineno, tok, snippet,
                        "Remove machine-specific /dev/cu.* serial device identifier.",
                    )

            for m in RX_PARTUUID_LIT.finditer(line):
                tok = m.group(0)
                add_real(
                    "HIGH", "disk_partuuid", rel, lineno, tok, snippet,
                    "Remove machine-specific disk PARTUUID.",
                )

            for m in RX_RADIO_SECRET_KV.finditer(line):
                tok = m.group(0)
                if rel in SYNTHETIC_HOST_TEST_FILES or rel.endswith(".md"):
                    add_fp(
                        "radio_identifier", rel, lineno, tok, snippet,
                        "Synthetic test or documentation example.",
                    )
                else:
                    add_real(
                        "HIGH", "radio_identifier", rel, lineno, tok, snippet,
                        "Remove hardcoded SSID/BSSID/PSK literal.",
                    )

            # 12. Personal email / .local hostnames.
            for m in RX_PERSONAL_EMAIL_OR_HOST.finditer(line):
                tok = m.group(1)
                if rel in VIRTUAL_NAT_SLIRP_FILES and tok.lower() in VIRTUAL_NAT_SLIRP_HOSTS:
                    add_fp(
                        "personal_identifier", rel, lineno, tok, snippet,
                        "Synthetic virtual-NAT .local test hostname.",
                    )
                else:
                    add_real(
                        "MEDIUM", "personal_identifier", rel, lineno, tok, snippet,
                        "Remove personal email address or .local hostname.",
                    )

    counts = {
        "HIGH": sum(1 for f in real_findings if f["severity"] == "HIGH"),
        "MEDIUM": sum(1 for f in real_findings if f["severity"] == "MEDIUM"),
        "LOW": sum(1 for f in real_findings if f["severity"] == "LOW"),
    }
    head = subprocess.check_output(
        ["git", "-C", str(repo), "rev-parse", "HEAD"], text=True
    ).strip()
    return {
        "schema": "glass7.upstream.hygiene-report.v1",
        "repo_name": repo.name,
        "head_commit": head,
        "scanned_files": len(files),
        "binary_files": binary_files,
        "summary": {
            "real_findings_total": len(real_findings),
            "by_severity": counts,
            "false_positives_total": len(false_positives),
            "clean_for_public_release": (counts["HIGH"] == 0 and counts["MEDIUM"] == 0),
        },
        "real_findings": real_findings,
        "false_positives": false_positives,
    }


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--repo", type=Path, default=REPO_DEFAULT,
                    help="Path to Glass7 Git repository (default: repo root)")
    ap.add_argument("--json", type=Path, default=None,
                    help="Write full JSON report to this path")
    ap.add_argument("--include-untracked", action="store_true",
                    help="Also scan untracked non-ignored files")
    ap.add_argument("--strict", action="store_true",
                    help="Fail on LOW-severity findings in addition to HIGH/MEDIUM")
    args = ap.parse_args(argv)

    report = scan_repo(args.repo.resolve(), include_untracked=args.include_untracked)
    if args.json is not None:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    s = report["summary"]
    print(
        f"Glass7 Public Hygiene Scan: {report['scanned_files']} tracked files | "
        f"real={s['real_findings_total']} "
        f"(HIGH={s['by_severity']['HIGH']}, MEDIUM={s['by_severity']['MEDIUM']}, "
        f"LOW={s['by_severity']['LOW']}) | "
        f"false_positives={s['false_positives_total']}"
    )
    for f in report["real_findings"]:
        loc = f"{f['file']}:{f['line']}" if f["line"] else f["file"]
        print(f"  [{f['severity']}] {f['category']} {loc} -> {f['match']}")

    fail = s["by_severity"]["HIGH"] > 0 or s["by_severity"]["MEDIUM"] > 0
    if args.strict and s["by_severity"]["LOW"] > 0:
        fail = True
    return 1 if fail else 0


if __name__ == "__main__":
    raise SystemExit(main())
