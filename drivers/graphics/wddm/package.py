"""Create signed media locally for a disposable, test-mode NT 6.0-6.3 x64 guest."""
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
EXTRA_D3D10_OGL_FILES = ("g7umd10.dll", "g7ogl.dll")
OS_STR = cat.NT6_X64_OS_STR
OS_ATTR = cat.NT6_X64_OSATTR


def catalog(folder, files=FILES):
    members = []
    identifier = hashlib.sha256(b"Glass7-WDDM-Lab")
    for name in (*files, "g7w11.inf"):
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
        cat.OID_CATALOG_LIST_MEMBER_V1, [r"pci\ven_1234&dev_1111"], "g7w11.inf", OS_STR, OS_ATTR,
    )


def _apply_optional_inf(text, *, with_d3d10=False, with_ogl=False):
    extra_src = []
    extra_copy = []
    if with_d3d10:
        extra_src.append("g7umd10.dll=1\n")
        extra_copy.append("g7umd10.dll,,,0x100\n")
    if with_ogl:
        extra_src.append("g7ogl.dll=1\n")
        extra_copy.append("g7ogl.dll,,,0x100\n")
    if extra_src:
        text = text.replace(
            "g7umd.dll=1\n",
            "g7umd.dll=1\n" + "".join(extra_src),
            1,
        )
        text = text.replace(
            "g7umd.dll,,,0x100\n",
            "g7umd.dll,,,0x100\n" + "".join(extra_copy),
            1,
        )
    if with_d3d10:
        text = text.replace(
            "HKR,,InstalledDisplayDrivers,0x00010000,g7umd\n",
            "HKR,,InstalledDisplayDrivers,0x00010000,g7umd,g7umd10,g7umd10\n",
            1,
        )
    if with_d3d10 or with_ogl:
        umd_line = (
            "HKR,,UserModeDriverName,0x00010000,g7umd.dll,g7umd10.dll,g7umd10.dll\n"
            if with_d3d10
            else "HKR,,UserModeDriverName,0x00010000,g7umd.dll\n"
        )
        ogl_lines = (
            "HKR,,OpenGLDriverName,0x00010000,g7ogl.dll\n"
            "HKR,,OpenGLVersion,0x00010001,0x00000001\n"
            "HKR,,OpenGLFlags,0x00010001,0x00000003\n"
            if with_ogl
            else ""
        )
        text = text.replace(
            "HKR,,UserModeDriverName,0x00010000,g7umd.dll\n",
            umd_line + ogl_lines,
            1,
        )
    return text


def _apply_d3d10_ogl_inf(text):
    return _apply_optional_inf(text, with_d3d10=True, with_ogl=True)


def _parse_default_mode(spec):
    if spec is None:
        return None
    val = spec.strip().lower()
    if val == "auto":
        return "auto"
    if "x" not in val:
        raise ValueError(f"invalid --default-mode {spec!r}; expected WxH or 'auto'")
    w_s, h_s = val.split("x", 1)
    w, h = int(w_s), int(h_s)
    if not (640 <= w <= 6144 and 480 <= h <= 4096):
        raise ValueError(f"--default-mode {spec!r} out of range (640..6144 x 480..4096)")
    return (w, h)


def sign_media(out, work, panel, ps20, stress=False, aero=False, with_d3d10_ogl=False,
               with_d3d10=False, with_ogl=False, default_mode=None,
               driver_dir=None, d3dcheck_path=None, d3d10_dir=None, opengl_dir=None):
    # Shared NT 6.0-6.3 signing: SHA-1 cert + dual SHA-1/SHA-256 PE signatures
    # work on unpatched Vista/Win7 SP1 as well as Windows 8.1 Update. Only
    # public material goes on the CD. Do not retain a reusable signing key.
    use_d3d10 = bool(with_d3d10 or with_d3d10_ogl)
    use_ogl = bool(with_ogl or with_d3d10_ogl)
    pem, key, cert = work / "lab.pem", work / "lab.key", out / "lab.cer"
    subprocess.run([
        "openssl", "req", "-new", "-x509", "-newkey", "rsa:2048", "-nodes",
        "-keyout", key, "-out", pem, "-subj", "/CN=Glass7 disposable WDDM lab",
        "-days", "3", "-sha1", "-addext", "basicConstraints=critical,CA:FALSE",
        "-addext", "keyUsage=critical,digitalSignature", "-addext", "extendedKeyUsage=codeSigning",
    ], check=True)
    subprocess.run(["openssl", "x509", "-in", pem, "-outform", "DER", "-out", cert], check=True)
    sign_sha1 = ["osslsigncode", "sign", "-certs", pem, "-key", key, "-h", "sha1"]
    sign_sha2 = ["osslsigncode", "sign", "-certs", pem, "-key", key, "-h", "sha256"]
    binaries = ROOT / "build/x64"
    driver = Path(driver_dir) if driver_dir else binaries / (
        "wddm" + ("-panel" if panel else "") + ("-ps20" if ps20 else "")
    )
    pkg_sources = [(name, driver / name) for name in FILES]
    if use_d3d10:
        d10_path = (Path(d3d10_dir) if d3d10_dir else binaries / "d3d10") / "g7umd10.dll"
        if not d10_path.is_file() and (driver / "g7umd10.dll").is_file():
            d10_path = driver / "g7umd10.dll"
        if not d10_path.is_file():
            raise FileNotFoundError(
                f"--with-d3d10 requires g7umd10.dll (not found at {d10_path})"
            )
        pkg_sources.append(("g7umd10.dll", d10_path))
    if use_ogl:
        ogl_path = (Path(opengl_dir) if opengl_dir else binaries / "opengl") / "g7ogl.dll"
        if not ogl_path.is_file() and (driver / "g7ogl.dll").is_file():
            ogl_path = driver / "g7ogl.dll"
        if not ogl_path.is_file():
            raise FileNotFoundError(
                f"--with-ogl requires g7ogl.dll (not found at {ogl_path})"
            )
        pkg_sources.append(("g7ogl.dll", ogl_path))
    pkg_files = tuple(name for name, _ in pkg_sources)
    for name, src_path in pkg_sources:
        step1 = work / f"sha1-{name}"
        subprocess.run([*sign_sha1, "-ph", "-in", src_path, "-out", step1], check=True)
        subprocess.run([*sign_sha2, "-ph", "-nest", "-in", step1, "-out", out / name], check=True)
    parsed_mode = _parse_default_mode(default_mode)
    if parsed_mode is None and panel:
        parsed_mode = (3456, 2160)
    for name in ("g7w11.inf", "run.cmd"):
        text = (HERE / name).read_text(encoding="ascii")
        if name == "g7w11.inf":
            if parsed_mode == "auto":
                text = text.replace("HKR,,DefaultSettings.XResolution,0x00010001,800\n", "")
                text = text.replace("HKR,,DefaultSettings.YResolution,0x00010001,600\n", "")
            elif parsed_mode is not None:
                def_w, def_h = parsed_mode
                text = text.replace("XResolution,0x00010001,800", f"XResolution,0x00010001,{def_w}")
                text = text.replace("YResolution,0x00010001,600", f"YResolution,0x00010001,{def_h}")
            if use_d3d10 or use_ogl:
                text = _apply_optional_inf(text, with_d3d10=use_d3d10, with_ogl=use_ogl)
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
                    "sc.exe query uxsms >nul 2>&1 && (\n"
                    "  net stop uxsms >nul 2>&1\n"
                    "  net start uxsms >nul 2>&1\n"
                    "  ping -n 15 127.0.0.1 >nul\n"
                    ")\n",
                )
            text = text.replace("--require-wddm >graphics.txt", "--require-wddm --require-linear --require-depth >graphics.txt")
        text = text.replace("@CERT@", hashlib.sha1(cert.read_bytes()).hexdigest().upper())
        (out / name).write_bytes(text.replace("\n", "\r\n").encode("ascii"))
    unsigned, signed = work / "unsigned.cat", out / "g7w11.cat"
    unsigned.write_bytes(catalog(out, pkg_files))
    subprocess.run([*sign_sha1, "-in", unsigned, "-out", signed], check=True)
    leaf = hashlib.sha256(cert.read_bytes()).hexdigest()
    cat.run_osslsigncode_verify("osslsigncode", signed, pem, leaf)
    for name in pkg_files:
        cat.run_osslsigncode_verify("osslsigncode", out / name, pem, leaf, sig_index=0)
        cat.run_osslsigncode_verify("osslsigncode", out / name, pem, leaf, sig_index=1)
        cat.run_osslsigncode_verify("osslsigncode", out / name, pem, leaf, signed)
    for name in ("G7WDDM.EXE", "D3DCHECK.EXE", "G7D3D.EXE", "G7GLASS.EXE", "G7GFX.EXE"):
        src_probe = Path(d3dcheck_path) if (name == "D3DCHECK.EXE" and d3dcheck_path) else (binaries / name)
        shutil.copyfile(src_probe, out / name)
    if (binaries / "G7D11.EXE").is_file():
        shutil.copyfile(binaries / "G7D11.EXE", out / "G7D11.EXE")
    if use_ogl:
        for extra_exe in ("G7DIAG.EXE", "G7OGLCHECK.EXE"):
            if (binaries / extra_exe).is_file():
                shutil.copyfile(binaries / extra_exe, out / extra_exe)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--panel", action="store_true",
                        help="package the PANEL=1 multi-M-series native Retina build (default 3456x2160)")
    parser.add_argument("--default-mode", type=str, default=None,
                        help="override INF DefaultSettings resolution (WxH, e.g. 3456x2160, or 'auto' to use modes.inc preferred mode)")
    parser.add_argument("--ps20", action="store_true", help="package the PS20=1 experimental shader build")
    parser.add_argument("--queue-stress", action="store_true", help="add large grid and two-texture probes")
    parser.add_argument("--aero", action="store_true", help="run genuine WinSAT DWM assessment and restart uxsms before probing")
    parser.add_argument("--with-ogl", action="store_true",
                        help="opt-in: bundle g7ogl.dll + OpenGL registry keys only (safe on Win7; keeps single-entry UserModeDriverName)")
    parser.add_argument("--with-d3d10", action="store_true",
                        help="opt-in: bundle g7umd10.dll + 3-entry UserModeDriverName")
    parser.add_argument("--with-d3d10-ogl", action="store_true",
                        help="opt-in alias enabling both --with-d3d10 and --with-ogl")
    parser.add_argument("--driver-dir", type=Path, default=None,
                        help="override directory containing built g7w11.sys and g7umd.dll")
    parser.add_argument("--d3dcheck", type=Path, default=None,
                        help="override path to built D3DCHECK.EXE")
    parser.add_argument("--d3d10-dir", type=Path, default=None,
                        help="override directory containing built g7umd10.dll (for --with-d3d10 / --with-d3d10-ogl)")
    parser.add_argument("--opengl-dir", type=Path, default=None,
                        help="override directory containing built g7ogl.dll (for --with-ogl / --with-d3d10-ogl)")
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
        sign_media(cd, Path(temp), args.panel, args.ps20, args.queue_stress, args.aero,
                   with_d3d10_ogl=args.with_d3d10_ogl,
                   with_d3d10=args.with_d3d10,
                   with_ogl=args.with_ogl,
                   default_mode=args.default_mode,
                   driver_dir=args.driver_dir,
                   d3dcheck_path=args.d3dcheck,
                   d3d10_dir=args.d3d10_dir,
                   opengl_dir=args.opengl_dir)
    image = dest / "wddm.iso"
    subprocess.run(["xorriso", "-as", "mkisofs", "-quiet", "-iso-level", "3", "-J",
                    "-o", image, cd], check=True)
    manifest = {str(p.relative_to(dest)): hashlib.sha256(p.read_bytes()).hexdigest()
                for p in sorted([*cd.iterdir(), image])}
    (dest / "sha256.json").write_text(json.dumps(manifest, indent=2) + "\n")


if __name__ == "__main__":
    main()
