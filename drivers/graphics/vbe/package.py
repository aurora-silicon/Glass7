#!/usr/bin/env python3
"""Build a local test-signed XDDM package for an isolated Win7 SP1 x64 VM."""

import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
import shutil
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(ROOT / "tools/netpackage"))
import mkcat_nt6 as cat

OS_ATTR = "2:6.0,2:6.1"
HWID = r"pci\ven_1234&dev_1111"


def catalog(folder):
    members = []
    digests = []
    for name in ("g7vbe.sys", "g7disp.dll", "g7vbe.inf"):
        data = (folder / name).read_bytes()
        if name.endswith(".inf"):
            digest = hashlib.sha1(data).digest()
            indirect = cat.build_spc_flat_indirect(digest, cat.OID_SHA1)
            guid = cat.GUID_SIP_FLAT
        else:
            digest = cat.compute_pe_authenticode_digest(data, "sha1")
            indirect = cat.build_spc_pe_indirect(digest, cat.OID_SHA1)
            guid = cat.GUID_SIP_PE
        members.append(cat.build_ctl_member(digest, indirect, guid, name, 1, OS_ATTR))
        digests.append(digest)
    identifier = hashlib.sha256(b"Glass7-VBE\0" + b"".join(digests)).digest()[:16]
    return cat.encode_catalog(
        members, identifier, datetime.now(timezone.utc).strftime("%y%m%d%H%M%SZ"),
        cat.OID_CATALOG_LIST_MEMBER_V1, [HWID], "g7vbe.inf", "VistaX64,7X64", OS_ATTR,
    )


def stage(out, miniport, display, work, probe):
    # The private key stays in the temporary directory. Only its public DER
    # certificate is deployed. Stock 7601 predates the SHA-2 signing update.
    pem, key = work / "test.pem", work / "test.key"
    cert = out / "G7VBE.CER"
    subprocess.run(["openssl", "x509", "-in", pem, "-outform", "DER", "-out", cert], check=True)
    leaf = hashlib.sha256(cert.read_bytes()).hexdigest()
    signature = ["osslsigncode", "sign", "-certs", pem, "-key", key, "-h", "sha1"]
    for src, name in ((miniport, "g7vbe.sys"), (display, "g7disp.dll")):
        subprocess.run([*signature, "-ph", "-in", src, "-out", out / name], check=True)
    for name in ("g7vbe.inf", "qualify.cmd"):
        text = (HERE / name).read_text(encoding="ascii")
        text = text.replace("@THUMBPRINT@", hashlib.sha1(cert.read_bytes()).hexdigest().upper())
        (out / name).write_bytes(text.replace("\n", "\r\n").encode("ascii"))
    unsigned = work / "unsigned.cat"
    unsigned.write_bytes(catalog(out))
    signed = out / "g7vbe.cat"
    subprocess.run([*signature, "-in", unsigned, "-out", signed], check=True)
    for path in (signed, out / "g7vbe.sys", out / "g7disp.dll"):
        cat.run_osslsigncode_verify("osslsigncode", path, pem, leaf)
        if path != signed:
            cat.run_osslsigncode_verify("osslsigncode", path, pem, leaf, signed)
    shutil.copyfile(probe, out / "VBEGFX.EXE")
    shutil.copyfile(ROOT / "tools/sign/guest/install-guest-testsign.cmd", out / "install-guest-testsign.cmd")
    receipt = {
        "certificate_sha1": hashlib.sha1(cert.read_bytes()).hexdigest().upper(),
        "sha256": {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in sorted(out.iterdir())},
    }
    (out / "manifest.json").write_text(json.dumps(receipt, indent=2) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--miniport", type=Path, default=ROOT / "build/x64/G7VBE.SYS")
    parser.add_argument("--display", type=Path, default=ROOT / "build/x64/G7DISP.DLL")
    parser.add_argument("--probe", type=Path, default=ROOT / "build/x64/G7GFX.EXE")
    parser.add_argument("--guest-valid-days", type=int, default=10,
                        help="lifetime of the guest-only signing certificate (1 to 1095 days)")
    args = parser.parse_args()
    if not 1 <= args.guest_valid_days <= 1095:
        parser.error("guest certificate lifetime must be 1 to 1095 days")
    os.umask(0o077)
    out = args.out.resolve()
    if any((parent / ".git").exists() for parent in out.parents):
        parser.error("choose a fresh private output directory outside Git")
    with TemporaryDirectory(dir=out.parent) as tmp:
        work = Path(tmp)
        subprocess.run(["openssl", "req", "-new", "-x509", "-newkey", "rsa:2048", "-nodes",
                        "-keyout", work / "test.key", "-out", work / "test.pem",
                        "-subj", "/CN=Glass7 isolated guest display test",
                        "-days", str(args.guest_valid_days),
                        "-sha1", "-addext", "basicConstraints=critical,CA:FALSE",
                        "-addext", "keyUsage=critical,digitalSignature", "-addext",
                        "extendedKeyUsage=codeSigning"], check=True)
        package = work / "package"
        package.mkdir()
        stage(package, args.miniport, args.display, work, args.probe)
        out.mkdir()
        for path in package.iterdir():
            path.rename(out / path.name)


if __name__ == "__main__":
    main()
