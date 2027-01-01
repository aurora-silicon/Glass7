"""Build the opt-in Metal + serial bench on an Apple Silicon development Mac."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
FW = ROOT / "firmware"
GPU = FW / "agx/present"
sys.path.insert(0, str(FW))
from prepare import CSM, compose
from agx.present.desktop import patch_accel2d_csm


def build(source, out, *, wddm_irq=False, triangles=False, accel2d=False):
    if accel2d and not (wddm_irq and triangles):
        raise ValueError("--accel2d requires --wddm-irq and --triangles")
    if out.is_relative_to(ROOT) or out.is_relative_to(source):
        raise ValueError("choose a new private directory outside the repositories")
    out.mkdir(mode=0o700)
    compose(source, out / "overlay", smp_jit=True, cpus=16, wddm_irq=wddm_irq)
    host = out / "host"
    shutil.copytree(source / CSM, host)
    shutil.copytree(out / "overlay", host, dirs_exist_ok=True)
    shutil.copyfile(GPU / "g7_present.metal", out / "g7_present.metal")
    main = host / "tests/AuroraCsmHostMain.c"
    code = main.read_text()
    start = code.index("static void HostPresentFb(")
    end = code.index("static CSM_U16 HostAsciiToPs2", start)
    code = code[:start] + """#include "host.inc"
static void HostPresentFb(void *Ctx, const CSM_U32 *Pixels, CSM_U32 W, CSM_U32 H, CSM_U32 Pitch) {
  ((HOST_CTX *)Ctx)->PresentCount++;
  g7_metal_frame(Pixels, W, H, Pitch);
}

""" + code[end:]
    code = code[:code.index("static void HostSerialOut(")] + code[code.index(
        "static CSM_U64 HostGetTicksNs(void *Ctx) {"):]
    for old, new in [
        ("Ops.SerialOut = HostSerialOut;", "Ops.SerialOut = UefiSerialOut;"),
        ("Ops.SerialIn = HostSerialIn;", "Ops.SerialIn = UefiSerialIn;"),
        ("CSM_U32 MaxEvents) {", "CSM_U32 MaxEvents) {\n  G7PumpConsole();"),
        ("if (H.SerialLog) fclose(H.SerialLog);", "g7_metal_report();"),
        # The disposable launcher requests a restart after a clean COM1 close.
        ("Reason == CSM_EXIT_SHUTDOWN || Reason == CSM_EXIT_MAX_STEPS || Reason == CSM_EXIT_USER_ESC",
         "Reason == CSM_EXIT_REBOOT"),
        ("if (HddPath) {", "if (!HddCow || !HddPath || SerialPath || FbPath) return 2;\n  if (HddPath) {"),
    ]:
        if code.count(old) != 1:
            raise ValueError(f"unmatched host adapter: {old}")
        code = code.replace(old, new)
    metal_flags = []
    csm_flags = []
    if triangles:
        glue = FW / "agx/host"
        subprocess.run(["git", "apply", glue / "triangle.patch"], cwd=host, check=True)
        for name in ("G7Triangle.inc", "G7TriangleService.inc"):
            shutil.copyfile(glue / name, host / name)
        shutil.copyfile(ROOT / "drivers/graphics/wddm/triangle.h", host / "triangle.h")
        shutil.copyfile(HERE / "triangle.metal", out / "triangle.metal")
        metal_flags = ["-DG7_HOST_TRIANGLES", "-I", str(host)]
        for old, new in (
            ('#include "host.inc"', '#include "host.inc"\n#define G7PresentAbort() abort()\n'
             '#include "G7TriangleService.inc"'),
            ("G7PumpConsole();", "G7TriangleService(((HOST_CTX *)Ctx)->Machine);\n  G7PumpConsole();"),
            ("CSM_EXIT_REASON Reason = CsmMachineRun(M);",
             "M->Vga.G7TriangleState = G7_TRI_IDLE;\n  CSM_EXIT_REASON Reason = CsmMachineRun(M);"),
        ):
            if code.count(old) != 1:
                raise ValueError(f"unmatched triangle hook: {old}")
            code = code.replace(old, new)
    if accel2d:
        patch_accel2d_csm(host)
        shutil.copyfile(HERE / "g7_2d.metal", out / "g7_2d.metal")
        metal_flags.extend(["-DG7_HOST_ACCEL2D"])
        csm_flags.extend(["-DG7_ACCEL2D", "-DG7_HOST_ACCEL2D"])
        for old, new in (
            ('#include "G7TriangleService.inc"',
             '#include "G7TriangleService.inc"\n'
             '#include "G7Accel2dService.inc"\n'
             'static void HostBspService(void *Ctx) {\n'
             '  HOST_CTX *H = (HOST_CTX *)Ctx;\n'
             '  if (!H || !H->Machine || CsmGetVcpuId() != 0u) return;\n'
             '  extern void GxpPortService(CSM_MACHINE *);\n'
             '  GxpPortService(H->Machine);\n'
             '  G7Accel2dService(H->Machine);\n'
             '}'),
            ("Ops.PollInput = HostPollInput;",
             "Ops.PollInput = HostPollInput;\n  Ops.BspService = HostBspService;"),
            ("M->Vga.G7TriangleState = G7_TRI_IDLE;",
             "M->Vga.G7TriangleState = G7_TRI_IDLE;\n  G7Accel2dHostInit(M);"),
        ):
            if code.count(old) != 1:
                raise ValueError(f"unmatched accel2d hook: {old}")
            code = code.replace(old, new)
    main.write_text(code)
    subprocess.run(["clang", "-O3", "-fobjc-arc", "-Wall", "-Wextra", "-Werror",
                    *metal_flags, "-I", GPU, "-c", HERE / "metal.m", "-o", out / "metal.o"], check=True)
    parts = "Core Mmu HwMmu Cpu SseFpu JitA64 Devices NetPxe AudioUsb Storage Acpi Bios Uefi"
    subprocess.run(["clang", "-O3", "-DAURORA_CSM_HOST", *csm_flags, "-I.", "-I", HERE, "-I", FW / "nvme",
                    *(f"AuroraCsm{unit}.c" for unit in parts.split()), main, out / "metal.o",
                    "-framework", "Metal", "-framework", "Foundation", "-o", out / "bench"],
                   cwd=host, check=True)


if __name__ == "__main__":
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--wddm-irq", action="store_true",
                        help="experimental VGA BAR2 WDDM interrupt and fence registers on IRQ 10")
    parser.add_argument("--triangles", action="store_true",
                        help="test the native triangle mailbox using host Metal")
    parser.add_argument("--accel2d", action="store_true",
                        help="enable BAR2 +0x610..+0x63C GPU 2D/Quad/Blur8 offload via host Metal")
    args = parser.parse_args()
    if args.triangles and not args.wddm_irq:
        parser.error("--triangles requires --wddm-irq")
    if args.accel2d and not (args.wddm_irq and args.triangles):
        parser.error("--accel2d requires --wddm-irq and --triangles")
    build(args.source.resolve(), args.out.resolve(), wddm_irq=args.wddm_irq,
          triangles=args.triangles, accel2d=args.accel2d)
