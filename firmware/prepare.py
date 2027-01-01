"""Export and authenticate Mu's opt-in x86 PC profile before loading any tools."""
import argparse
from hashlib import sha256
import io
import json
import os
import shutil
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile

HERE = Path(__file__).resolve().parent
PIN = "f7f88f02b73211e4451894990981be99b3d84dab"
RECEIPTS = {
    "nt5": "4d28da826944a15b6714d19ab1695a77e162c2e44882215bb8471540cc5fcd48"
}
PKG = Path("Silicon/Apple/AppleSiliconPkg")
CSM = PKG / "Application/AuroraCsm"
TOOLS = Path("Tools/LegacyCsm")
INPUTS = (CSM, PKG / "Application/AuroraBios/AuroraMtpInput.c",
          PKG / "Library/DeviceBootManagerLib/DeviceBootManagerLib.c", TOOLS)
PHYSICAL_CPUS = (4, 8, 12, 16)


def verify(source, guest):
    # An editable source.json by itself cannot authenticate executable helpers.
    raw = (source / "source.json").read_bytes()
    if sha256(raw).hexdigest() != RECEIPTS[guest]:
        raise ValueError("unexpected Mu export, guest or revision")
    info = json.loads(raw)
    if (info["schema"], info["mu"], info["target"], info["guest"]) != (1, PIN, "j516c", guest):
        raise ValueError("wrong firmware profile")
    files = {}
    for entry in sorted(source.rglob("*")):
        if entry.is_symlink() or not (entry.is_file() or entry.is_dir()):
            raise ValueError("unexpected link or special file in Mu export")
        if entry.is_file() and entry != source / "source.json":
            files[str(entry.relative_to(source))] = sha256(entry.read_bytes()).hexdigest()
    if files != info["files"]:
        raise ValueError("modified Mu export")
    return info


def export(mu, out, guest):
    if out.exists() or out.is_symlink() or any(out.is_relative_to(d)
                                               for d in (mu, HERE.parent)):
        raise ValueError("select a new private directory outside both repositories")
    with tempfile.TemporaryDirectory(dir=out.parent) as tmp:
        tree = Path(tmp) / "mu"
        tree.mkdir(mode=0o700)
        data = subprocess.check_output(["git", "--no-replace-objects", "-C", mu, "archive",
                                        "--format=tar", PIN, *INPUTS])
        with tarfile.open(fileobj=io.BytesIO(data)) as archive:
            if any(not (item.isfile() or item.isdir()) for item in archive):
                raise ValueError("unexpected link or special file in Mu sources")
            archive.extractall(tree, filter="data")
        subprocess.run([sys.executable, "-B", tree / TOOLS / "export.py", PIN, "j516c", guest],
                       cwd=tree, check=True)
        verify(tree, guest)
        tree.rename(out)


def compose(source, out, interpreter=False, *, smp=False, smp_jit=False, cpus=None, hw_mmu=None,
            wddm_irq=False):
    """Apply NT6 changes to a private copy with Mu's own restart and cooling policy."""
    if hw_mmu is None:
        hw_mmu = smp_jit and cpus == 16
    if hw_mmu and (not smp_jit or cpus != 16 or smp or interpreter):
        raise ValueError("--hw-mmu requires --smp-jit --cpus 16")
    if cpus is not None and (not smp_jit or cpus not in PHYSICAL_CPUS):
        raise ValueError("--cpus requires --smp-jit and a physical J516c worker count")
    verify(source, "nt5")
    out.mkdir(mode=0o700)
    for name in ("AuroraCsmCpu.c", "AuroraCsmUefiHost.c", "AuroraCsmBios.c", "AuroraCsmMachine.h",
                 "AuroraCsmDevices.c", "AuroraCsmMmu.c"):
        shutil.copyfile(source / CSM / name, out / name)
    tools = source / TOOLS
    def patch(path, *options):
        subprocess.run(["git", "apply", "--whitespace=nowarn", *options, path], cwd=out, check=True)
    patch(HERE / "cooling-hooks.patch")
    patch(tools / "restart-power.patch")
    subprocess.run([sys.executable, "-B", tools / "patch_cooling.py",
                    out / "AuroraCsmUefiHost.c"], check=True)
    patch(HERE / "nt6.patch")
    patch(HERE / "diagnostics.patch")
    patch(HERE / "j516c-mmio.patch")
    shutil.copyfile(HERE / "Glass7Disk.inc", out / "Glass7Disk.inc")
    if smp or smp_jit:
        patch(HERE / "dual-disk.patch")
        # Use Mu's authenticated APIC, topology, locking, PSCI and AP park
        # implementations. Only the guest-specific host adapters differ.
        shutil.copyfile(source / CSM / "AuroraCsmCore.c", out / "AuroraCsmCore.c")
        with tempfile.TemporaryDirectory(dir=out.parent) as scratch:
            adapter = Path(scratch) / "nt"
            shutil.copytree(tools / "nt", adapter)
            subprocess.run(["git", "apply", HERE / "nt6-smp.patch"], cwd=adapter, check=True)
            if cpus:
                subprocess.run(["git", "apply", HERE / "nt6-physical.patch"], cwd=adapter, check=True)
            subprocess.run([sys.executable, "-I", "-B", "-c",
                            "import sys; from pathlib import Path; sys.path.insert(0, sys.argv[1]); "
                            "import nt_smp; n=int(sys.argv[4]); "
                            "nt_smp.apply(Path(sys.argv[2]), n, Path(sys.argv[3]), amd64=True, physical=n>2)",
                            adapter, out.resolve(), source.resolve(), str(cpus or 2)], check=True)
        if not cpus:
            patch(HERE / "dual-host.patch")
        patch(HERE / "smp-fetch.patch")
        if cpus:
            # Keep Mu's physical worker scheduling and thermal admission.
            patch(HERE / "dual-jit.patch", "--exclude=AuroraCsmCore.c")
            patch(HERE / "physical-jit.patch")
            if hw_mmu:
                shutil.copyfile(source / CSM / "AuroraCsmHwMmu.c", out / "AuroraCsmHwMmu.c")
                patch(HERE / "physical-hwmmu.patch")
                patch(HERE / "nvme/mu-pool-integrity.patch")
        elif smp_jit:
            patch(HERE / "dual-jit.patch")
        if smp_jit:
            patch(HERE / "jit-sse-neon.patch")
    elif not interpreter:
        host = out / "AuroraCsmUefiHost.c"
        text = host.read_text()
        flag = "ScratchBytes, BootMode, WantTso, FALSE))"
        if text.count(flag) != 1:
            raise ValueError("ambiguous JIT setting")
        host.write_text(text.replace(flag, flag.replace("FALSE", "TRUE")))

    # Only AuroraCsm gets the PM2 sequence. The same MTP source also
    # builds firmware setup, which must keep the original implementation.
    shutil.copyfile(source / CSM / "AuroraCsmBridgeDeps.c", out / "AuroraCsmBridgeDeps.c")
    shutil.copyfile(source / PKG / "Application/AuroraBios/AuroraMtpInput.c", out / "Glass7Mtp.inc")
    patch(HERE / "j516c-trackpad.patch")
    patch(HERE / "ps2-wheel.patch")
    patch(HERE / "vbe.patch")
    patch(HERE / "vbe-bar.patch")
    if wddm_irq:
        patch(HERE / "wddm-irq.patch")


if __name__ == "__main__":
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    inputs = parser.add_mutually_exclusive_group(required=True)
    inputs.add_argument("--mu", type=Path, help="Mu repository containing the pinned revision")
    inputs.add_argument("--source", type=Path, help="already exported Mu PC profile")
    parser.add_argument("--out", type=Path, required=True)
    variant = parser.add_mutually_exclusive_group()
    variant.add_argument("--interpreter", action="store_true",
                         help="diagnose a translation issue with the slower interpreter")
    variant.add_argument("--smp", action="store_true",
                         help="experimental offline two-CPU interpreter for installed x64 disks")
    variant.add_argument("--smp-jit", action="store_true",
                         help="experimental offline SMP translator for installed x64 disks (default 2 CPUs)")
    parser.add_argument("--cpus", type=int, choices=PHYSICAL_CPUS,
                        help="use one physical J516c core per vCPU with --smp-jit")
    parser.add_argument("--hw-mmu", action=argparse.BooleanOptionalAction,
                        help="EL1 shadow paging (default with --smp-jit --cpus 16 only)")
    parser.add_argument("--persistent", action="store_true",
                        help="J516c standalone NVMe profile with a local power guard")
    parser.add_argument("--wddm-irq", action="store_true",
                        help="experimental VGA BAR2 WDDM interrupt and fence registers on IRQ 10")
    from nvme.profiles import add_options, validate_options
    add_options(parser)
    args = parser.parse_args()
    validate_options(parser, args)
    if args.trial_timing and not args.persistent:
        parser.error("--trial-timing requires --persistent")
    if args.persistent and not (args.smp_jit and args.cpus == 16 and args.hw_mmu is not False):
        parser.error("--persistent requires --smp-jit --cpus 16 with hardware paging")
    output = args.out.resolve()
    if output.exists() or args.out.is_symlink() or output.is_relative_to(HERE.parent):
        parser.error("choose a new private directory outside the repository")
    if args.mu and output.is_relative_to(args.mu.resolve()):
        parser.error("output must be outside Mu")
    output.mkdir(mode=0o700)
    source = args.source.resolve() if args.source else output / "mu"
    if args.mu:
        export(args.mu.resolve(), source, "nt5")
    compose(source, output / "overlay", args.interpreter, smp=args.smp, smp_jit=args.smp_jit,
            cpus=args.cpus, hw_mmu=args.hw_mmu, wddm_irq=args.wddm_irq)
    if args.persistent:
        shutil.copyfile(source / CSM / "AuroraCsmStorage.c", output / "overlay/AuroraCsmStorage.c")
        subprocess.run(["git", "apply", "--whitespace=nowarn", HERE / "nvme/mu-storage.patch"],
                       cwd=output / "overlay", check=True)
        subprocess.run(["git", "apply", "--whitespace=nowarn", HERE / "nvme/mu-persistent.patch"],
                       cwd=output / "overlay", check=True)
        subprocess.run(["git", "apply", HERE / "nvme/mu-disk-io.patch"],
                       cwd=output / "overlay", check=True)
        if args.trial_console:
            shutil.copyfile(HERE / "nvme/Glass7Console.inc", output / "overlay/Glass7Console.inc")
        for enabled, patch in ((args.trial_timing, "mu-trial-timing"),
                               (args.trial_console, "mu-console"),
                               (args.fine_timer, "mu-fine-timer"),
                               (args.adaptive_cooling, "mu-thermal-trial"),
                               (args.live_status, "mu-live-status"),
                               (args.fast_display, "mu-fast-display"),
                               (args.ide_only, "mu-ide-only"),
                               (args.worker_wake, "mu-worker-wake")):
            if enabled:
                subprocess.run(["git", "apply", HERE / "nvme" / (patch + ".patch")],
                               cwd=output / "overlay", check=True)
        if args.agx_present or args.agx_triangle:
            from agx.present.desktop import compose_desktop
            try:
                compose_desktop(source, output, *(args.agx_present or args.agx_triangle),
                                triangle=bool(args.agx_triangle), accel2d=args.accel2d)
                if args.live_status:
                    subprocess.run(["git", "apply", HERE / "nvme/mu-agx-live.patch"],
                                   cwd=output / "overlay", check=True)
            except (OSError, ValueError) as exc:
                parser.error(str(exc))
        if args.live_control:
            shutil.copyfile(HERE / "nvme/Glass7Console.inc", output / "overlay/Glass7Console.inc")
            subprocess.run(["git", "apply", HERE / "nvme/mu-live-control.patch"],
                           cwd=output / "overlay", check=True)
    print(output / "overlay")
