"""Create signed media locally for a disposable, test-mode Win7 SP1 x64 guest."""
import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(ROOT / "tools/netpackage"))
import mkcat_nt6 as cat

FILES = ("g7w11.sys", "g7umd.dll")
OS_ATTR = "2:6.1"


def catalog(folder):
    members = []
    identifier = hashlib.sha256(b"Glass7-WDDM-Lab")
    for name in (*FILES, "g7w11.inf"):
        data = (folder / name).read_bytes()
        if name.endswith(".inf"):
            digest = hashlib.sha1(data).digest()
            indirect = cat.build_spc_flat_indirect(digest, cat.OID_SHA1)
            guid = cat.GUID_SIP_FLAT
        else:
            digest = cat.compute_pe_authenticode_digest(data, "sha1")
            indirect = cat.build_spc_pe_indirect(digest, cat.OID_SHA1)
            guid = cat.GUID_SIP_PE
        identifier.update(digest)
        members.append(cat.build_ctl_member(digest, indirect, guid, name, 1, OS_ATTR))
    return cat.encode_catalog(
        members, identifier.digest()[:16], datetime.now(timezone.utc).strftime("%y%m%d%H%M%SZ"),
        cat.OID_CATALOG_LIST_MEMBER_V1, [r"pci\ven_1234&dev_1111"], "g7w11.inf", "7X64", OS_ATTR,
    )


def sign_media(out, work, panel, ps20, stress=False, aero=False):
    # The isolated SP1 image lacks the SHA-2 servicing update. Only public
    # material goes on the CD. Do not retain a reusable signing key.
    pem, key, cert = work / "lab.pem", work / "lab.key", out / "lab.cer"
    subprocess.run([
        "openssl", "req", "-new", "-x509", "-newkey", "rsa:2048", "-nodes",
        "-keyout", key, "-out", pem, "-subj", "/CN=Glass7 disposable WDDM lab",
        "-days", "3", "-sha1", "-addext", "basicConstraints=critical,CA:FALSE",
        "-addext", "keyUsage=critical,digitalSignature", "-addext", "extendedKeyUsage=codeSigning",
    ], check=True)
    subprocess.run(["openssl", "x509", "-in", pem, "-outform", "DER", "-out", cert], check=True)
    sign = ["osslsigncode", "sign", "-certs", pem, "-key", key, "-h", "sha1"]
    binaries = ROOT / "build/x64"
    driver = binaries / ("wddm" + ("-panel" if panel else "") + ("-ps20" if ps20 else ""))
    for name in FILES:
        subprocess.run([*sign, "-ph", "-in", driver / name, "-out", out / name], check=True)
    for name in ("g7w11.inf", "run.cmd"):
        text = (HERE / name).read_text(encoding="ascii")
        if panel and name == "g7w11.inf":
            text = text.replace("XResolution,0x00010001,800", "XResolution,0x00010001,1728")
            text = text.replace("YResolution,0x00010001,600", "YResolution,0x00010001,1117")
        if ps20 and name == "run.cmd":
            text = text.replace("D3DCHECK.EXE --timeout:", "D3DCHECK.EXE --request-composition --timeout:")
            if stress:
                text = text.replace("--request-composition --timeout:15000",
                                    "--request-composition --queue-stress --timeout:90000")
            if aero:
                text = text.replace(
                    "echo G7W11 shell=1 >\\\\.\\COM1\n",
                    "echo G7W11 shell=1 >\\\\.\\COM1\n"
                    "winsat dwm >winsat.txt 2>&1\n"
                    "echo G7W11 winsat_rc=%errorlevel% >\\\\.\\COM1\n"
                    "findstr /i \"Throughput\" winsat.txt >\\\\.\\COM1\n"
                    "ping -n 2 127.0.0.1 >nul\n"
                    "net stop uxsms >nul 2>&1\n"
                    "net start uxsms >nul 2>&1\n"
                    "ping -n 15 127.0.0.1 >nul\n",
                )
            text = text.replace("--require-wddm >graphics.txt", "--require-wddm --require-linear --require-depth >graphics.txt")
        text = text.replace("@CERT@", hashlib.sha1(cert.read_bytes()).hexdigest().upper())
        (out / name).write_bytes(text.replace("\n", "\r\n").encode("ascii"))
    unsigned, signed = work / "unsigned.cat", out / "g7w11.cat"
    unsigned.write_bytes(catalog(out))
    subprocess.run([*sign, "-in", unsigned, "-out", signed], check=True)
    leaf = hashlib.sha256(cert.read_bytes()).hexdigest()
    cat.run_osslsigncode_verify("osslsigncode", signed, pem, leaf)
    for name in FILES:
        cat.run_osslsigncode_verify("osslsigncode", out / name, pem, leaf)
        cat.run_osslsigncode_verify("osslsigncode", out / name, pem, leaf, signed)
    for name in ("G7WDDM.EXE", "D3DCHECK.EXE", "G7D3D.EXE", "G7GLASS.EXE", "G7GFX.EXE"):
        shutil.copyfile(binaries / name, out / name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--panel", action="store_true", help="package the PANEL=1 1728x1117 build")
    parser.add_argument("--ps20", action="store_true", help="package the PS20=1 experimental shader build")
    parser.add_argument("--queue-stress", action="store_true", help="add large grid and two-texture probes")
    parser.add_argument("--aero", action="store_true", help="run genuine WinSAT DWM assessment and restart uxsms before probing")
    args = parser.parse_args()
    if args.queue_stress and not args.ps20:
        parser.error("--queue-stress requires --ps20")
    if args.aero and not args.ps20:
        parser.error("--aero requires --ps20")
    dest = args.out.resolve()
    if dest.is_relative_to(ROOT):
        parser.error("use a new private directory outside the source tree")
    os.umask(0o077)
    dest.mkdir(mode=0o700)
    cd = dest / "media"
    cd.mkdir()
    with tempfile.TemporaryDirectory(dir=dest) as temp:
        sign_media(cd, Path(temp), args.panel, args.ps20, args.queue_stress, args.aero)
    image = dest / "wddm.iso"
    subprocess.run(["xorriso", "-as", "mkisofs", "-quiet", "-iso-level", "3", "-J",
                    "-o", image, cd], check=True)
    manifest = {str(p.relative_to(dest)): hashlib.sha256(p.read_bytes()).hexdigest()
                for p in sorted([*cd.iterdir(), image])}
    (dest / "sha256.json").write_text(json.dumps(manifest, indent=2) + "\n")


if __name__ == "__main__":
    main()
