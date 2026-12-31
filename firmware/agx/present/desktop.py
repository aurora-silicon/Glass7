# SPDX-License-Identifier: MIT
"""Compose only the 16-vCPU offline J516c RAM console with a BSP presenter."""
from pathlib import Path
import json
import shutil
import tempfile

from .. import compose as agx

HERE = Path(__file__).resolve().parent
# Rebuilt twice with the public Mesa revision recorded by the compiler.
# A receipt beside the header cannot on its own authenticate executable data.
BUNDLE_SHA256 = "df8f91d0ef26444fa0f332198c21bed1f707fcabd046f1964244c7ec0cce803d"


def verify_bundle(folder):
    bundle = folder / "g7_present_bundle.h"
    if bundle.is_symlink() or not bundle.is_file() or agx.sha256_file(bundle) != BUNDLE_SHA256:
        agx.fail("unexpected desktop shader bundle")
    receipt = json.loads((folder / "present_shader.json").read_bytes())
    if (receipt.get("schema") != "glass7.agx.present-compute-shader.v1" or
            receipt.get("chip") != "G15C" or receipt.get("isa_encoding") != "AGX3B" or
            receipt.get("outputs", {}).get(bundle.name) != BUNDLE_SHA256 or
            receipt.get("cs_source_sha256") != agx.sha256_file(HERE / "g7_present.comp") or
            receipt.get("compiler_source_sha256") != agx.sha256_file(HERE / "g7_present_compiler.c")):
        agx.fail("desktop shader receipt differs from the G15C build inputs")
    return receipt


def patch_host(overlay):
    host = overlay / "AuroraCsmUefiHost.c"
    text = host.read_text()
    if ("#define GXP_BUILD_CAPS       0x3u" not in text or "G9Radio.inc" in text or
            "G7PumpConsole ();" not in text or "G7AgxHost.inc" in text):
        agx.fail("need a fresh offline bench console with guest GPU access disabled")
    replace = agx.replace_exact
    text = replace(text, '#include "Glass7Disk.inc"\n',
                   '#include "Glass7Disk.inc"\n#define G7_AGX_MODE_ID 4u\n'
                   '#include "G7AgxHost.inc"\n', "desktop admission")
    text = replace(text, "STATIC void UefiPresentFb (",
                   '#include "g7_present.h"\n#include "G7PresentFrame.inc"\n\n'
                   'STATIC void UefiPresentFb (', "desktop presenter")
    anchor = "  // Compute target rect: Aspect-Preserving"
    text = replace(text, anchor,
                   "  if (G7PresentFrame (Host, Pixels, W, H, Pitch)) return;\n\n" + anchor,
                   "desktop fallback")
    # Run before AP startup, with the final BSP MMIO guard already in place.
    # g7_agx_map probes access to *every* SGX/ASC page before the first read.
    anchor = "    M->GxpBudget = 2u;\n"
    text = replace(text, anchor, anchor +
                   "    PollLegacyPower (H, UefiNowNs (H), FALSE);\n"
                   "    G7AgxSelfTest (H);\n", "start desktop")
    if not text.index("MinGuardBase") < text.index("G7AgxSelfTest (H);") < text.index("ExitReason = CsmMachineRun (M);"):
        agx.fail("unexpected desktop launch order")
    # The manual power release key and the worker-park exit share this
    # function. Stop the GPU before either can release the fan session.
    anchor = "  ZeroMem (&CloseArgs, sizeof (CloseArgs));"
    text = replace(text, anchor, "  G7PresentAbort ();\n" + anchor, "stop desktop")
    text = replace(text, "  G7PumpConsole ();",
                   "  G7PresentService ();\n  G7PumpConsole ();",
                   "service idle firmware")
    host.write_text(text)
    # Correlate the private bench stream with completed desktop copies.
    console = overlay / "Glass7Console.inc"
    hook = "      G7Rx = Args.Arg3;"
    console.write_text('#include "G7PresentBench.inc"\n' + replace(
        console.read_text(), hook, "      G7PresentBench (Args.Arg3, (UINT32)Args.Arg2);\n" + hook,
        "console correlation"))


def compose_desktop(source, output, glass, shaders):
    overlay = output / "overlay"
    agx.verify_mu_export(source)
    receipt = verify_bundle(shaders)
    patch_host(overlay)
    agx.patch_inf(source / agx.CSM_REL / "AuroraCsm.inf", overlay / "AuroraCsm.inf")
    for path in (HERE.parent / "host/G7AgxHost.inc", HERE / "g7_present.h",
                 HERE / "G7PresentFrame.inc", HERE / "G7PresentBench.inc"):
        shutil.copyfile(path, overlay / path.name)
    with tempfile.TemporaryDirectory(dir=output) as tmp:
        lib, probe, inputs = agx.build_agx_library(
            glass_root=glass.resolve(), mode="present", shader_dir=shaders,
            work_dir=Path(tmp), overlay_dir=overlay, tools=agx.resolve_tools())
    audit = dict(target="j516c", firmware=agx.MU_PIN, shader=receipt, library=lib,
                 link=probe, core_inputs=inputs, guest_writes="RAM", hardware_tested=False)
    (output / "desktop.json").write_text(json.dumps(audit, indent=2) + "\n")
