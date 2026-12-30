#!/usr/bin/env python3
"""Offline End-to-End Verification Suite for Glass7 NT6 AMD64 Signed Network Package.

Executes tools/netpackage/build-netpackage-nt6-x64.sh end-to-end into the
requested output bundle directory and validates positive flows plus adversarial
failure modes (FM-01 through FM-12) in isolated temporary sandboxes.

Produces verifiable, repeatable, identifier-sanitized E2E reports (.json & .md).
"""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import getpass
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
BUILD_SH = SCRIPT_DIR / "build-netpackage-nt6-x64.sh"
MKCAT_PY = SCRIPT_DIR / "mkcat_nt6.py"


def resolve_tool(candidates: list[str], require_openssl: bool = False) -> str:
    for c in candidates:
        if not c:
            continue
        p = Path(c) if "/" in c else (Path(shutil.which(c)) if shutil.which(c) else None)
        if p and p.is_file():
            if require_openssl:
                r = subprocess.run([str(p), "version"], capture_output=True, text=True)
                if not r.stdout.startswith("OpenSSL "):
                    continue
            return str(p)
    raise RuntimeError(f"missing required host tool from {candidates}")


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def snapshot_tree(root: Path) -> dict[str, tuple[int, str]]:
    snap: dict[str, tuple[int, str]] = {}
    if not root.exists():
        return snap
    for p in sorted(root.rglob("*")):
        if p.is_file():
            rel = p.relative_to(root).as_posix()
            snap[rel] = (p.stat().st_size, sha256_file(p))
    return snap


def run_cmd(cmd: list[str], env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, capture_output=True, text=True, env=env)


def main() -> int:
    parser = argparse.ArgumentParser(description="Glass7 NT6 AMD64 netpackage offline E2E verifier")
    parser.add_argument("--out-root", required=True, type=Path,
                        help="Output root for bundle/ and e2e-verification-report.{json,md}")
    args = parser.parse_args()

    out_root = args.out_root.resolve()
    bundle_dir = out_root / "bundle"
    out_root.mkdir(parents=True, exist_ok=True)

    openssl_bin = resolve_tool(
        ["/opt/homebrew/bin/openssl", "/opt/homebrew/opt/openssl@3/bin/openssl", "/usr/local/bin/openssl", "openssl"],
        require_openssl=True,
    )
    osslsigncode_bin = resolve_tool(["/opt/homebrew/bin/osslsigncode", "/usr/local/bin/osslsigncode", "osslsigncode"])
    python_bin = sys.executable

    checks: list[dict] = []

    def record(check_id: str, passed: bool, description: str, details: str) -> None:
        checks.append({
            "id": check_id,
            "result": "PASS" if passed else "FAIL",
            "description": description,
            "details": details,
        })
        status = "PASS" if passed else "FAIL"
        print(f"[{status}] {check_id}: {description} ({details})")

    # Snapshot untouched repo trees BEFORE E2E (FM-03)
    snap_net_before = snapshot_tree(REPO_ROOT / "drivers" / "network")
    snap_sign_before = snapshot_tree(REPO_ROOT / "tools" / "sign")
    snap_build_before = snapshot_tree(REPO_ROOT / "build" / "x64")

    # Track leftover temp directories (FM-02)
    tmp_root = Path(tempfile.gettempdir())
    before_tmps = {p.name for p in tmp_root.glob("glass7-netpackage-*")}

    # --- E2E-01: Primary isolated build + disposable local cert + signed SYS/INF/CAT ---
    r_primary = run_cmd([str(BUILD_SH), "--out-dir", str(bundle_dir), "--force"])
    record(
        "E2E-01-PRIMARY-BUILD-SIGN-VERIFY",
        r_primary.returncode == 0,
        "Build g7net.sys isolated, sign with project disposable test cert, generate & sign g7net.cat, verify offline",
        f"rc={r_primary.returncode}, stderr_len={len(r_primary.stderr)}",
    )
    if r_primary.returncode != 0:
        print(r_primary.stdout, file=sys.stderr)
        print(r_primary.stderr, file=sys.stderr)
        return 1

    # --- FM-02: Ephemeral key & staging directories cleaned up on exit ---
    after_tmps = {p.name for p in tmp_root.glob("glass7-netpackage-*")}
    leaked_tmps = sorted(after_tmps - before_tmps)
    record(
        "FM-02-EPHEMERAL-CLEANUP",
        len(leaked_tmps) == 0,
        "Ephemeral private key and staging temp directories removed on exit",
        f"remaining_temp_dirs={len(leaked_tmps)}",
    )

    # --- E2E-02: SHA256SUMS.txt matches every public file in bundle ---
    sums_path = bundle_dir / "SHA256SUMS.txt"
    sums_lines = [l for l in sums_path.read_text(encoding="utf-8").splitlines() if l.strip()]
    expected_files = sorted(
        p.relative_to(bundle_dir).as_posix()
        for p in bundle_dir.rglob("*")
        if p.is_file() and p.name != "SHA256SUMS.txt"
    )
    mismatches = []
    listed = []
    for line in sums_lines:
        digest, rel = line.split("  ", 1)
        listed.append(rel)
        fp = bundle_dir / rel
        if not fp.is_file() or sha256_file(fp) != digest:
            mismatches.append(rel)
    record(
        "E2E-02-SHA256SUMS",
        sorted(listed) == expected_files and not mismatches,
        "SHA256SUMS.txt covers and matches every file in published bundle",
        f"files={len(expected_files)}, mismatches={mismatches}",
    )

    # --- FM-02B: Zero private key files or PEM PRIVATE KEY blocks in bundle ---
    forbidden_ext = {".key", ".pfx", ".p12", ".pvk"}
    bad_files = []
    key_hits = []
    for p in sorted(bundle_dir.rglob("*")):
        if not p.is_file():
            continue
        if p.suffix.lower() in forbidden_ext or p.name.lower().endswith(".key.pem"):
            bad_files.append(p.relative_to(bundle_dir).as_posix())
        if b"PRIVATE KEY" in p.read_bytes():
            key_hits.append(p.relative_to(bundle_dir).as_posix())
    record(
        "FM-02B-NO-PRIVATE-KEY-LEAKS",
        not bad_files and not key_hits,
        "Published bundle contains zero private-key files or PEM key blocks",
        f"forbidden_files={bad_files}, key_block_hits={key_hits}",
    )

    # Load receipt and public cert
    receipt = json.loads((bundle_dir / "verification-receipt.json").read_text(encoding="utf-8"))
    pub_pem = bundle_dir / "cert" / "glass7-testsign.pem"
    pub_cer = bundle_dir / "cert" / "glass7-testsign.cer"
    cert_sha256_lower = receipt["certificate"]["sha256_thumbprint"].lower()
    cert_sha1_upper = receipt["certificate"]["sha1_thumbprint"].upper()

    # --- FM-01: Honest provenance & WDK authoritative recipe emitted ---
    wdk_cmd = bundle_dir / "wdk-recipe" / "build-authoritative-cat-wdk.cmd"
    wdk_cdf = bundle_dir / "wdk-recipe" / "g7net.cdf"
    wdk_cmd_raw = wdk_cmd.read_bytes() if wdk_cmd.is_file() else b""
    wdk_cdf_raw = wdk_cdf.read_bytes() if wdk_cdf.is_file() else b""
    wdk_ok = (
        wdk_cmd.is_file()
        and wdk_cdf.is_file()
        and b"inf2cat.exe" in wdk_cmd_raw.lower()
        and b"Vista_X64,7_X64,8_X64,6_3_X64" in wdk_cmd_raw
        and b"CatalogVersion=1" in wdk_cdf_raw
        and b"OSAttr:2:6.0,2:6.1,2:6.2,2:6.3" in wdk_cdf_raw
        and receipt.get("guest_pnp_boot_verified") is False
        and receipt["provenance"].get("catalog_generator") in ("microsoft-inf2cat", "host-asn1-ctl-fallback")
    )
    record(
        "FM-01-PROVENANCE-AND-WDK-RECIPE",
        wdk_ok,
        "Receipt records exact catalog provenance & guest_pnp_boot_verified=false; WDK Inf2Cat recipe & .cdf present",
        f"catalog_generator={receipt['provenance']['catalog_generator']}, authoritative_inf2cat={receipt['provenance']['authoritative_inf2cat_used']}",
    )

    # --- FM-04/FM-05/FM-06/FM-07/FM-09: Independent full package verify via mkcat_nt6.py ---
    r_ver = run_cmd([
        python_bin, str(MKCAT_PY), "verify",
        "--package-dir", str(bundle_dir / "package"),
        "--cat", str(bundle_dir / "package" / "g7net.cat"),
        "--ca-pem", str(pub_pem),
        "--leaf-sha256", cert_sha256_lower,
        "--osslsigncode", osslsigncode_bin,
        "--openssl", openssl_bin,
        "--sys-sign-mode", "dual",
    ])
    record(
        "FM-04-INDEPENDENT-PACKAGE-VERIFY",
        r_ver.returncode == 0,
        "Independent offline verification passes on g7net.sys (dual + PE-in-CAT), g7net.inf (flat SIP + CRLF + CatalogFile), and g7net.cat",
        f"rc={r_ver.returncode}",
    )

    # --- FM-04B: Explicit osslsigncode verify -in g7net.sys -c g7net.cat ---
    r_cat_sys = run_cmd([
        osslsigncode_bin, "verify",
        "-in", str(bundle_dir / "package" / "g7net.sys"),
        "-c", str(bundle_dir / "package" / "g7net.cat"),
        "-CAfile", str(pub_pem),
        "-require-leaf-hash", f"sha256:{cert_sha256_lower}",
        "-ignore-cdp", "-ignore-crl",
    ])
    record(
        "FM-05-OSSLSIGNCODE-SYS-IN-CAT",
        r_cat_sys.returncode == 0 and "File is signed in catalog:" in r_cat_sys.stdout and "Signature verification: ok" in r_cat_sys.stdout,
        "osslsigncode verify -c g7net.cat verifies signed g7net.sys directly against catalog",
        f"rc={r_cat_sys.returncode}",
    )

    # --- FM-10: Disposable guest scripts CRLF, NT6-guarded, thumbprint-pinned, zero bypasses ---
    guest_files = [
        bundle_dir / "guest" / "install-guest-testsign.cmd",
        bundle_dir / "guest" / "uninstall-guest-testsign.cmd",
        bundle_dir / "guest" / "install-netpackage-guest.cmd",
        bundle_dir / "guest" / "uninstall-netpackage-guest.cmd",
        bundle_dir / "guest" / "GUEST-INSTALL.txt",
        bundle_dir / "cert" / "thumbprints.txt",
        wdk_cmd,
        wdk_cdf,
    ]
    crlf_bad = []
    forbidden_hits = []
    forbidden_tokens = [b"nointegritychecks", b"/forceunsigned", b"installflag_force", b"dsefix"]
    for gf in guest_files:
        raw = gf.read_bytes()
        if not raw or re.search(rb"(?<!\r)\n|\r(?!\n)", raw):
            crlf_bad.append(gf.name)
        if gf.suffix.lower() == ".cmd":
            for line in raw.splitlines():
                s = line.strip().lower()
                if s.startswith(b"rem ") or s == b"rem" or s.startswith(b"::"):
                    continue
                for tok in forbidden_tokens:
                    if tok in s:
                        forbidden_hits.append(f"{gf.name}:{tok.decode()}")
    thumbs_text = (bundle_dir / "cert" / "thumbprints.txt").read_text(encoding="utf-8")
    pnp_cmd_text = (bundle_dir / "guest" / "install-netpackage-guest.cmd").read_text(encoding="utf-8")
    guest_ok = (
        not crlf_bad
        and not forbidden_hits
        and f"CERT_SHA1={cert_sha1_upper}" in thumbs_text
        and "--disposable-nt6-x64-guest" in pnp_cmd_text
        and "CurrentMajorVersionNumber" in pnp_cmd_text
        and "pnputil" in pnp_cmd_text.lower()
        and "-i -a" in pnp_cmd_text
    )
    record(
        "FM-10-GUEST-SCRIPTS-SAFE-CRLF",
        guest_ok,
        "Guest PnP & test-mode scripts are strict CRLF, NT6 x64 guarded, thumbprint-pinned, and bypass-free",
        f"crlf_bad={crlf_bad}, forbidden_hits={forbidden_hits}",
    )

    # --- Adversarial / Negative Tests inside isolated sandbox ---
    with tempfile.TemporaryDirectory(prefix="glass7-netpkg-e2e-sandbox.") as sbx_str:
        sbx = Path(sbx_str)

        # FM-05B: 1-byte tamper in g7net.sys .text -> catalog & embedded verify MUST FAIL
        tamper_sys_dir = sbx / "tamper-sys"
        shutil.copytree(bundle_dir / "package", tamper_sys_dir)
        sys_b = bytearray((tamper_sys_dir / "g7net.sys").read_bytes())
        sys_b[0x420] ^= 0xFF
        (tamper_sys_dir / "g7net.sys").write_bytes(bytes(sys_b))
        r_ts_ossl = run_cmd([
            osslsigncode_bin, "verify",
            "-in", str(tamper_sys_dir / "g7net.sys"),
            "-c", str(tamper_sys_dir / "g7net.cat"),
            "-CAfile", str(pub_pem), "-ignore-cdp", "-ignore-crl",
        ])
        r_ts_mk = run_cmd([
            python_bin, str(MKCAT_PY), "verify",
            "--package-dir", str(tamper_sys_dir),
            "--cat", str(tamper_sys_dir / "g7net.cat"),
            "--ca-pem", str(pub_pem), "--leaf-sha256", cert_sha256_lower,
            "--osslsigncode", osslsigncode_bin, "--openssl", openssl_bin,
        ])
        record(
            "FM-05B-DETECT-SYS-TAMPER",
            r_ts_ossl.returncode != 0 and r_ts_mk.returncode != 0,
            "1-byte tamper in packaged g7net.sys fails both osslsigncode catalog verify and mkcat_nt6 verify",
            f"osslsigncode_rc={r_ts_ossl.returncode}, mkcat_rc={r_ts_mk.returncode}",
        )

        # FM-06B: 1-byte tamper in g7net.inf -> mkcat_nt6 verify MUST FAIL
        tamper_inf_dir = sbx / "tamper-inf"
        shutil.copytree(bundle_dir / "package", tamper_inf_dir)
        inf_b = bytearray((tamper_inf_dir / "g7net.inf").read_bytes())
        inf_b[5] ^= 0x01
        (tamper_inf_dir / "g7net.inf").write_bytes(bytes(inf_b))
        r_ti = run_cmd([
            python_bin, str(MKCAT_PY), "verify",
            "--package-dir", str(tamper_inf_dir),
            "--cat", str(tamper_inf_dir / "g7net.cat"),
            "--ca-pem", str(pub_pem), "--leaf-sha256", cert_sha256_lower,
            "--osslsigncode", osslsigncode_bin, "--openssl", openssl_bin,
        ])
        record(
            "FM-06B-DETECT-INF-TAMPER",
            r_ti.returncode != 0,
            "1-byte tamper in packaged g7net.inf fails catalog flat-hash verification",
            f"mkcat_rc={r_ti.returncode}",
        )

        # FM-08A: 1-byte tamper in g7net.cat -> BOTH osslsigncode and mkcat_nt6 verify MUST FAIL
        tamper_cat_dir = sbx / "tamper-cat"
        shutil.copytree(bundle_dir / "package", tamper_cat_dir)
        cat_b = bytearray((tamper_cat_dir / "g7net.cat").read_bytes())
        cat_b[-32] ^= 0x55
        (tamper_cat_dir / "g7net.cat").write_bytes(bytes(cat_b))
        r_tc_ossl = run_cmd([
            osslsigncode_bin, "verify",
            "-in", str(tamper_cat_dir / "g7net.cat"),
            "-CAfile", str(pub_pem), "-ignore-cdp", "-ignore-crl",
        ])
        r_tc_mk = run_cmd([
            python_bin, str(MKCAT_PY), "verify",
            "--package-dir", str(tamper_cat_dir),
            "--cat", str(tamper_cat_dir / "g7net.cat"),
            "--ca-pem", str(pub_pem), "--leaf-sha256", cert_sha256_lower,
            "--osslsigncode", osslsigncode_bin, "--openssl", openssl_bin,
        ])
        record(
            "FM-08A-DETECT-CAT-TAMPER",
            r_tc_ossl.returncode != 0 and r_tc_mk.returncode != 0,
            "1-byte tamper in signed g7net.cat fails both osslsigncode verify and mkcat_nt6 verify",
            f"osslsigncode_rc={r_tc_ossl.returncode}, mkcat_rc={r_tc_mk.returncode}",
        )

        # FM-08B: Unrelated CA certificate MUST FAIL verification
        other_bundle = sbx / "other-bundle"
        r_other = run_cmd([str(BUILD_SH), "--out-dir", str(other_bundle)])
        other_pem = other_bundle / "cert" / "glass7-testsign.pem"
        r_wrong_ca_cat = run_cmd([
            osslsigncode_bin, "verify",
            "-in", str(bundle_dir / "package" / "g7net.cat"),
            "-CAfile", str(other_pem), "-ignore-cdp", "-ignore-crl",
        ])
        r_wrong_ca_sys = run_cmd([
            osslsigncode_bin, "verify",
            "-in", str(bundle_dir / "package" / "g7net.sys"),
            "-c", str(bundle_dir / "package" / "g7net.cat"),
            "-CAfile", str(other_pem), "-ignore-cdp", "-ignore-crl",
        ])
        record(
            "FM-08B-REJECT-WRONG-CA",
            r_other.returncode == 0 and r_wrong_ca_cat.returncode != 0 and r_wrong_ca_sys.returncode != 0,
            "Verifying package against an unrelated disposable test CA fails closed",
            f"other_build_rc={r_other.returncode}, wrong_ca_cat_rc={r_wrong_ca_cat.returncode}, wrong_ca_sys_rc={r_wrong_ca_sys.returncode}",
        )

        # FM-02C: Refuse --key-dir inside Git repository
        bad_git_key = SCRIPT_DIR / ".forbidden-e2e-keydir"
        r_git_key = run_cmd([str(BUILD_SH), "--out-dir", str(sbx / "out-gitkey"), "--key-dir", str(bad_git_key)])
        record(
            "FM-02C-REJECT-GIT-KEYDIR",
            r_git_key.returncode != 0 and not bad_git_key.exists(),
            "Refuse --key-dir located inside Glass7 Git repository",
            f"rc={r_git_key.returncode}",
        )

        # FM-02D: Refuse overlapping --key-dir and --out-dir
        overlap_dir = sbx / "overlap"
        r_ov = run_cmd([str(BUILD_SH), "--out-dir", str(overlap_dir), "--key-dir", str(overlap_dir / "keys")])
        record(
            "FM-02D-REJECT-OVERLAP-KEYDIR",
            r_ov.returncode != 0,
            "Refuse overlapping --key-dir and --out-dir",
            f"rc={r_ov.returncode}",
        )

        # FM-11: Refuse overwriting existing non-empty --out-dir without --force
        r_noforce = run_cmd([str(BUILD_SH), "--out-dir", str(bundle_dir)])
        record(
            "FM-11-REJECT-OVERWRITE-NO-FORCE",
            r_noforce.returncode != 0,
            "Refuse overwriting existing non-empty --out-dir without --force",
            f"rc={r_noforce.returncode}",
        )

        # FM-07B: Optional SHA-256 v2 catalog + SHA-256 signing mode succeeds cleanly
        v2_bundle = sbx / "v2-sha256-bundle"
        r_v2 = run_cmd([
            str(BUILD_SH),
            "--out-dir", str(v2_bundle),
            "--sign-mode", "sha256",
            "--cat-hash", "sha256",
            "--cat-version", "2",
        ])
        record(
            "FM-07B-CATV2-SHA256-MODE",
            r_v2.returncode == 0,
            "Optional CatalogVersion=2 + SHA-256 mode builds, signs, and verifies cleanly",
            f"rc={r_v2.returncode}",
        )

        # FM-02E: Isolated --key-dir + --reuse-key preserves identical cert thumbprint and 700/600 modes
        iso_key_dir = sbx / "iso-key"
        r_k1 = run_cmd([str(BUILD_SH), "--out-dir", str(sbx / "r1"), "--key-dir", str(iso_key_dir)])
        r_k2 = run_cmd([str(BUILD_SH), "--out-dir", str(sbx / "r2"), "--key-dir", str(iso_key_dir), "--reuse-key"])
        dir_mode = oct(iso_key_dir.stat().st_mode & 0o777) if iso_key_dir.exists() else "none"
        key_p = iso_key_dir / "glass7-testsign.key.pem"
        key_mode = oct(key_p.stat().st_mode & 0o777) if key_p.exists() else "none"
        tp1 = json.loads((sbx / "r1" / "verification-receipt.json").read_text())["certificate"]["sha256_thumbprint"] if r_k1.returncode == 0 else "a"
        tp2 = json.loads((sbx / "r2" / "verification-receipt.json").read_text())["certificate"]["sha256_thumbprint"] if r_k2.returncode == 0 else "b"
        record(
            "FM-02E-ISOLATED-KEY-REUSE",
            r_k1.returncode == 0 and r_k2.returncode == 0 and dir_mode == "0o700" and key_mode == "0o600" and tp1 == tp2,
            "Isolated --key-dir enforces 0o700/0o600 and --reuse-key preserves identical cert thumbprint",
            f"dir_mode={dir_mode}, key_mode={key_mode}, thumbprint_match={tp1 == tp2}",
        )

        # FM-09B: Reject non-PE file supplied via --sys
        fake_sys = sbx / "fake.sys"
        fake_sys.write_bytes(b"NOT_A_PE_DRIVER_BINARY" * 32)
        r_fake = run_cmd([str(BUILD_SH), "--sys", str(fake_sys), "--out-dir", str(sbx / "out-fake")])
        record(
            "FM-09B-REJECT-NON-PE-SYS",
            r_fake.returncode != 0,
            "Reject non-PE file passed via --sys before signing",
            f"rc={r_fake.returncode}",
        )

    # --- FM-03: Zero mutation of drivers/network, tools/sign, or build/x64 ---
    snap_net_after = snapshot_tree(REPO_ROOT / "drivers" / "network")
    snap_sign_after = snapshot_tree(REPO_ROOT / "tools" / "sign")
    snap_build_after = snapshot_tree(REPO_ROOT / "build" / "x64")
    record(
        "FM-03-NO-SHARED-MUTATION",
        snap_net_before == snap_net_after and snap_sign_before == snap_sign_after and snap_build_before == snap_build_after,
        "Zero modifications to drivers/network/, tools/sign/, or shared build/x64/",
        f"net_unchanged={snap_net_before == snap_net_after}, sign_unchanged={snap_sign_before == snap_sign_after}, build_unchanged={snap_build_before == snap_build_after}",
    )

    # --- FM-12: Receipt & bundle identifier hygiene (no host username or private key paths) ---
    host_user = getpass.getuser()
    rec_json_text = (bundle_dir / "verification-receipt.json").read_text(encoding="utf-8")
    rec_txt_text = (bundle_dir / "verification-receipt.txt").read_text(encoding="utf-8")
    leaked_user = (host_user in rec_json_text) or (host_user in rec_txt_text)
    leaked_key = ("PRIVATE KEY" in rec_json_text) or ("glass7-testsign.key.pem" in rec_json_text)
    record(
        "FM-12-RECEIPT-SANITIZED",
        not leaked_user and not leaked_key and receipt.get("execution_scope") == "host-offline-package-build-and-verify",
        "Verification receipts omit host username and private key paths while preserving audit metadata",
        f"leaked_user={leaked_user}, leaked_key={leaked_key}",
    )

    # Emit E2E reports
    passed_count = sum(1 for c in checks if c["result"] == "PASS")
    total_count = len(checks)
    all_passed = passed_count == total_count
    utc_now = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")

    report_json = {
        "schema_version": 1,
        "generated_utc": utc_now,
        "execution_scope": "host-offline-e2e-verification",
        "guest_pnp_boot_verified": False,
        "repo_commit": receipt["repo_commit"],
        "host_environment": receipt["host_environment"],
        "provenance": receipt["provenance"],
        "bundle_dir": str(bundle_dir),
        "certificate": receipt["certificate"],
        "package_digests": {
            "g7net.sys": receipt["verification"]["sys_audit"]["file_sha256"],
            "g7net.inf": receipt["verification"]["inf_audit"]["file_sha256"],
            "g7net.cat": receipt["verification"]["cat_file_sha256"],
            "glass7-testsign.cer": sha256_file(pub_cer),
        },
        "summary": {
            "passed": passed_count,
            "total": total_count,
            "all_passed": all_passed,
        },
        "limitations": receipt["limitations"],
        "checks": checks,
    }
    report_json_path = out_root / "e2e-verification-report.json"
    report_md_path = out_root / "e2e-verification-report.md"
    report_json_path.write_text(json.dumps(report_json, indent=2) + "\n", encoding="utf-8")

    md_lines = [
        "# Glass7 NT6 AMD64 Signed Network Package — Offline E2E Verification Report",
        "",
        f"- **Generated (UTC)**: `{utc_now}`",
        "- **Execution Scope**: `host-offline-e2e-verification` (macOS offline cross-build, test-signing, catalog generation/verification; live Windows guest PnP boot verification is separate)",
        f"- **Glass7 Commit**: `{receipt['repo_commit']}`",
        f"- **Host Environment**: `{receipt['host_environment']['os']}` (`{receipt['host_environment']['arch']}`)",
        f"- **OpenSSL**: `{receipt['host_environment']['openssl']}`",
        f"- **osslsigncode**: `{receipt['host_environment']['osslsigncode']}`",
        f"- **Target Guest Class**: `{receipt['target_guest_class']}`",
        f"- **Catalog Generator**: `{receipt['provenance']['catalog_generator']}` (`authoritative_inf2cat_used={receipt['provenance']['authoritative_inf2cat_used']}`)",
        f"- **Public Cert SHA-1**: `{cert_sha1_upper}`",
        f"- **Public Cert SHA-256**: `{cert_sha256_lower.upper()}`",
        f"- **Published Bundle**: `{bundle_dir}` (public artifacts only; zero private keys)",
        f"- **Overall Result**: `{'PASS' if all_passed else 'FAIL'} ({passed_count}/{total_count} checks)`",
        "",
        "## Repeatable Command",
        "",
        "```sh",
        f"{BUILD_SH} \\",
        f"  --out-dir {bundle_dir} \\",
        "  --force",
        "```",
        "",
        "## Package Artifact Digests (SHA-256)",
        "",
        "| File | SHA-256 |",
        "| --- | --- |",
        f"| `package/g7net.sys` | `{receipt['verification']['sys_audit']['file_sha256']}` |",
        f"| `package/g7net.inf` | `{receipt['verification']['inf_audit']['file_sha256']}` |",
        f"| `package/g7net.cat` | `{receipt['verification']['cat_file_sha256']}` |",
        f"| `cert/glass7-testsign.cer` | `{sha256_file(pub_cer)}` |",
        "",
        "## E2E Checks",
        "",
        "| Check ID | Result | Description | Details |",
        "| --- | --- | --- | --- |",
    ]
    for c in checks:
        md_lines.append(f"| `{c['id']}` | {c['result']} | {c['description']} | `{c['details']}` |")

    md_lines.extend([
        "",
        "## Documented Limitations",
        "",
    ])
    for lim in receipt["limitations"]:
        md_lines.append(f"- {lim}")

    report_md_path.write_text("\n".join(md_lines) + "\n", encoding="utf-8")

    # Sanity check: E2E reports themselves must not leak host username or private key headers
    for rp in (report_json_path, report_md_path):
        txt = rp.read_text(encoding="utf-8")
        if host_user in txt or "PRIVATE KEY" in txt:
            print(f"error: identifier or private key leak detected in {rp}", file=sys.stderr)
            return 1

    print(f"\nE2E Summary: {passed_count}/{total_count} checks passed.")
    print(f"Bundle : {bundle_dir}")
    print(f"Report : {report_md_path}")
    return 0 if all_passed else 1


if __name__ == "__main__":
    sys.exit(main())
