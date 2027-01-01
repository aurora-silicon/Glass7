"""Build an offline disposable desktop payload from a verified Glass7 test signature."""
import argparse
import hashlib
from pathlib import Path
import os
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[2]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--legacy-testsign", choices=("vista", "win7"),
                        help="use the original service pack's signing format on a disposable guest")
    parser.add_argument("--network-check", action="store_true",
                        help="opt into guest DHCP checks on a restricted radio boot")
    parser.add_argument("--display-check", action="store_true",
                        help="temporarily switch modes and verify restoration on the disposable desktop")
    parser.add_argument("--input-check", action="store_true",
                        help="run the interactive built-in keyboard and trackpad check before the desktop report")
    args = parser.parse_args()
    if args.network_check and (args.display_check or args.input_check):
        parser.error("run display and input checks on an offline desktop")
    out = args.out.resolve()
    if out.exists() or args.out.is_symlink() or out.is_relative_to(ROOT):
        parser.error("use a new directory outside the repository")
    os.umask(0o077)
    out.mkdir(mode=0o700)
    src = ROOT / "build/x64"
    bundle = out / "signed"
    # On original NT 6.0/6.1 media, changing the file digest alone still
    # leaves the driver rejected with ERROR_INVALID_IMAGE_HASH (577).
    signing = ["--sign-mode", "sha1", "--cert-digest", "sha1"] if args.legacy_testsign else []
    subprocess.run([ROOT / "tools/sign/testsign-nt6-x64.sh", "--input", src / "G7.SYS",
                    "--out-dir", bundle, *signing], check=True)
    drivers = out / "G7LAB"
    drivers.mkdir()
    for file in ("G7REPORT.EXE", "G7WORK.EXE", "G7GFX.EXE", "G7SMC.EXE", "G7CTL.EXE", "G7WIFI.EXE"):
        shutil.copyfile(src / file, drivers / file)
    shutil.copyfile(bundle / "drivers/G7.SYS", drivers / "G7.SYS")
    for file in ("cert/thumbprints.txt", "cert/glass7-testsign.cer",
                 "guest/install-guest-testsign.cmd"):
        (drivers / file).parent.mkdir(exist_ok=True)
        shutil.copyfile(bundle / file, drivers / file)
    (drivers / "disposable.nt6").write_text("Glass7 disposable test image only\n")
    if args.network_check:
        shutil.copyfile(ROOT / "tools/lab/network.cmd", drivers / "NETWORK.CMD")
    if args.display_check:
        (drivers / "display.flag").write_text("temporary mode exercise\n")
    if args.input_check:
        shutil.copyfile(src / "G7INPUT.EXE", drivers / "G7INPUT.EXE")
    shutil.copyfile(ROOT / "tools/lab/offline.cmd", out / "RUN.CMD")
    with (out / "payload.sha256").open("x") as hashes:
        for file in [out / "RUN.CMD", *sorted(drivers.rglob("*"))]:
            if file.is_file():
                print(hashlib.sha256(file.read_bytes()).hexdigest(),
                      file.relative_to(out), sep="  ", file=hashes)


if __name__ == "__main__":
    main()
