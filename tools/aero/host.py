#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline Glass7 host for Windows 7 SP1 x64 and the SVGA3D vGPU9 adapter."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import stat
import subprocess
import tarfile
import tempfile
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
RUNTIME = "3f515ba34c224f7f939c13d90eb5495f3e15089859a150637643c56b7df5d737"
TOOLS = "edb889e6cce11aeb568dbf471cee1b3dc26ca72bc671b660ad4872911edbf6da"
ICD = Path("/opt/homebrew/etc/vulkan/icd.d/MoltenVK_icd.json")


def require(ok, message):
    if not ok:
        raise SystemExit(message)


def regular(path):
    info = path.lstat()
    require(stat.S_ISREG(info.st_mode) and info.st_nlink == 1, f"need a private regular file: {path}")
    return info


def digest(path):
    regular(path)
    with path.open("rb") as file:
        return hashlib.file_digest(file, "sha256").hexdigest()


def save(path, record):
    with path.open("x") as file:
        json.dump(record, file, indent=2)
        file.write("\n")


def extract(driver_iso, directory):
    # The ISO holds both x86 and x64 installers. Only extract the previously
    # verified 10.3.10 x64 display cabinet. Never execute the tools installer.
    directory.mkdir()
    with tempfile.TemporaryDirectory(dir=directory.parent) as tmp:
        for source, member in [(driver_iso, "setup64.exe"), ("setup64.exe", "VmVideo.cab"),
                               ("VmVideo.cab", "_vm3d*_Vista.*")]:
            subprocess.run(["7z", "e", "-y", str(source), member], cwd=tmp,
                           check=True, stdout=subprocess.DEVNULL)
        for src in Path(tmp).glob("_vm3d*_Vista.*"):
            name = src.name[1:].split("_Vista.")[0].replace("_debug", "-debug").replace("_stats", "-stats")
            require(not (directory / name).exists(), "ambiguous driver package")
            shutil.copyfile(src, directory / name)
    for name in ("vm3d.inf", "vm3d.cat", "vm3dmp.sys", "vm3dum64.dll"):
        regular(directory / name)


def prepare(args):
    work = args.work
    src = args.image
    info = regular(src)
    require(info.st_size == 24 << 30 and not (info.st_mode & 0o222),
            "expected a powered-off, read-only 24 GiB Glass7 raw image")
    require(digest(args.runtime) == RUNTIME and digest(args.tools) == TOOLS,
            "wrong SVGA3D runtime or VMware Tools ISO")
    work.mkdir(mode=0o700)
    with tarfile.open(args.runtime, "r:gz") as archive:
        archive.extractall(work, filter="data")
    runtime = work / "aero-runtime"
    regular(runtime / "bin/qemu-system-x86_64")
    with tempfile.TemporaryDirectory(dir=work) as tmp:
        cd = Path(tmp)
        extract(args.tools.resolve(), cd / "driver")
        for name in ("install.cmd", "glass.cmd", "verify.cmd"):
            shutil.copyfile(HERE / name, cd / name.upper())
        for name in ("G7D3D.EXE", "G7D11.EXE", "G7GLASS.EXE"):
            shutil.copyfile(ROOT / "build/x64" / name, cd / name)
        subprocess.run(["xorriso", "-as", "mkisofs", "-quiet", "-iso-level", "3", "-J",
                        "-o", work / "display.iso", cd], check=True)
    source_hash = digest(src)
    disk = work / "desktop.raw"
    if src.stat().st_dev == work.stat().st_dev:
        subprocess.run(["/bin/cp", "-c", src.resolve(), disk], check=True)
        disk.chmod(0o600)
    else:
        shutil.copyfile(src, disk)
    require(digest(disk) == source_hash, "source changed while copying")
    files = [p for p in runtime.rglob("*") if p.is_file()] + [work / "display.iso"]
    save(work / "profile.json", dict(source_sha256=source_hash,
         files={str(p.relative_to(work)): digest(p) for p in files}))
    print("Created a separate Windows disk. Boot with --media and run D:\\INSTALL.CMD.")


def boot(args):
    work = args.work
    profile = json.loads((work / "profile.json").read_text())
    for name, expected in profile["files"].items():
        require((work / name).resolve().is_relative_to(work) and digest(work / name) == expected,
                f"changed host dependency: {name}")
    disk = work / "desktop.raw"
    info = regular(disk)
    require(info.st_size == 24 << 30 and info.st_uid == os.getuid() and not (info.st_mode & 0o077),
            "expected private 24 GiB guest copy")
    runtime = work / "aero-runtime"
    logs = Path(tempfile.mkdtemp(prefix=time.strftime("boot-%Y%m%d-%H%M%S-"), dir=work))
    env = os.environ.copy()
    # Match the vGPU9 compatibility options in aero-on-apple-silicon.
    for option in ("VMVGA_SHADER_CACHE", "DXVK_CHUNK_FREE_GRACE", "DXVK_MVK_COMPLETION_FENCE",
                   "DXVK_MVK_STATIC_VERTEX_STRIDES", "DXVK_HOLD_EMPTY_CHUNKS",
                   "DXVK_FORCE_DEPTH_LOAD", "DXVK_FORCE_COLOR_LOAD", "DXVK_NO_COLOR_STORE_DISCARD",
                   "VMVGA_DMA_PARTIAL_UPLOAD", "VMVGA_X8_AS_A8", "VMVGA_DYNAMIC_RES",
                   "VMVGA_ARTIFACT_FULL_REPLAY", "VMVGA_REPLAY_NORESET", "VMVGA_PRESERVE_ON_RECREATE",
                   "VMVGA_CLEAR_PRESERVE", "VMVGA_D3D9_EXTRA_CAPS"):
        env[option] = "1"
    env.update(VMVGA_LIBDIR=str(runtime / "lib"), VK_DRIVER_FILES=str(ICD),
               DXVK_LOG_PATH=str(logs), DXVK_LOG_LEVEL="info", DXVK_CONFIG="dxvk.numCompilerThreads = 3",
               DXVK_PIPELINE_CACHE_FILE=str(work / "pipelines.cache"), SDL_RENDER_DRIVER="opengl")
    command = [runtime / "bin/qemu-system-x86_64", "-L", runtime / "share/qemu", "-name", "Glass7 Aero",
               "-machine", "pc,vmport=on,hpet=on,usb=off", "-accel", "tcg,tb-size=1024,thread=multi",
               "-cpu", "Westmere", "-smp", "2,sockets=1,cores=2,threads=1", "-m", "2048",
               "-smbios", "type=1,manufacturer=VMware,product=VMware Virtual Platform", "-rtc", "base=utc",
               "-display", "none" if args.headless else "sdl,window-close=off",
               "-vga", "none", "-device", "vmvga,vgpu=9,vgamem_mb=256", "-nic", "none",
               "-parallel", "none", "-monitor", "none", "-serial", "file:" + str(logs / "com1.log"),
               "-drive", "file=desktop.raw,format=raw,if=ide,index=0,media=disk", "-boot", "order=c"]
    if args.media:
        command += ["-drive", "file=display.iso,media=cdrom,if=ide,index=2,readonly=on"]
    if args.snapshot:
        command += ["-snapshot"]
    if args.headless:
        command += ["-no-reboot"]
    print(f"Host logs in {logs}", flush=True)
    with (logs / "host.log").open("xb") as log:
        result = subprocess.run(command, env=env, cwd=work, stdout=log, stderr=log)
    save(logs / "session.json", dict(exit_code=result.returncode, snapshot=args.snapshot,
         media=args.media, source_sha256=profile["source_sha256"], runtime_sha256=RUNTIME,
         host_sha256=digest(logs / "host.log"), serial_sha256=digest(logs / "com1.log")))
    return result.returncode


def main():
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    actions = parser.add_subparsers(required=True)
    init = actions.add_parser("prepare")
    init.set_defaults(action=prepare)
    for option in ("image", "runtime", "tools"):
        init.add_argument("--" + option, type=Path, required=True)
    run = actions.add_parser("boot")
    run.set_defaults(action=boot)
    run.add_argument("--media", action="store_true", help="attach the private driver and probe CD")
    run.add_argument("--snapshot", action="store_true", help="discard writes when QEMU exits")
    run.add_argument("--headless", action="store_true", help="unattended lab boot, stop on restart")
    for sub in (init, run):
        sub.add_argument("--work", required=True, type=Path)
    args = parser.parse_args()
    require(platform.system() == "Darwin" and platform.machine() == "arm64" and ICD.is_file(),
            "requires an Apple Silicon Mac with Homebrew MoltenVK")
    require(not args.work.is_symlink(), "use a private workspace directory")
    args.work = args.work.resolve()
    require(not args.work.is_relative_to(ROOT), "keep Windows media outside this repository")
    if args.action == boot:
        info = args.work.stat()
        require(info.st_uid == os.getuid() and not info.st_mode & 0o077, "owner-only directory required")
    return args.action(args)


if __name__ == "__main__":
    raise SystemExit(main())
