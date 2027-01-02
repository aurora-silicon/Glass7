# SPDX-License-Identifier: MIT
"""Compose the 16-vCPU offline J516c desktop presenter for RAM console or --live-status."""
from pathlib import Path
import json
import re
import shutil
import subprocess
import tempfile

from .. import compose as agx

HERE = Path(__file__).resolve().parent
# Rebuilt twice with the public Mesa revision recorded by the compiler.
# A receipt beside the header cannot on its own authenticate executable data.
BUNDLE_SHA256 = "76ceee70fd2b9e3eaf1294232c9f80ae57ad6d0955746954aacc56b347bb4b94"
# Legacy 40-byte present shader bundle (accepted for existing builds without ZC).
LEGACY_BUNDLE_SHA256 = "df8f91d0ef26444fa0f332198c21bed1f707fcabd046f1964244c7ec0cce803d"
LEGACY_CS_SOURCE_SHA256 = "ccb3bb1236b64e1f769106f8a1b24f5df199230bfcd7d75839cd3b5c117c3b57"
RENDER_BUNDLE_SHA256 = "a3aba01911e4ff51965ab5bc719f9027c39ec58eeef646bd359452615bd9b373"

# Exact offline translation of the G7D3D SM2 pair. Never load guest-provided code.
SM2_BUNDLE_SHA256 = "45a7c74587dfe365f93516cca1b0f8edf285095f698191260295553b53121699"
SM2_VS_SHA256 = "829593654cebf38446642dd0fe6e9ab8707d67c0337d143bb1526e5a82855428"
SM2_PS_SHA256 = "47845f2eebea353abad6091551bdeec1c2b563672d24799ccd71f3d91e8a03c2"


def verify_sm2(directory):
    header = directory / "g7_render_bundle.h"
    manifest = directory / "shader_program.json"
    for path in (header, manifest):
        if path.is_symlink() or not path.is_file():
            agx.fail(f"expected regular SM2 artifact: {path}")
    receipt = json.loads(manifest.read_text())
    pair = receipt["d3d9"]
    if (agx.sha256_file(header) != SM2_BUNDLE_SHA256 or
            receipt["outputs"][header.name] != SM2_BUNDLE_SHA256 or
            receipt["schema"] != "glass7.agx.d3d9-shader-cache.v1" or
            receipt["chip"] != "G15C" or receipt["isa_encoding"] != "AGX3B" or
            receipt["options"] != dict(point_clamp=False, resident_sampler_mask=0, y_flip=True) or
            pair["vertex_stride_bytes"] != 32 or
            pair["vs_const_gpu_va"] != "0x4000000400" or pair["ps_const_gpu_va"] != "0x4000000600" or
            pair["vs"]["sha256"] != SM2_VS_SHA256 or pair["ps"]["sha256"] != SM2_PS_SHA256):
        agx.fail("unqualified SM2 render program")
    return receipt


INERT_AGX_CAP = (
    "STATIC\n"
    "BOOLEAN\n"
    "GxpAgxCapabilityLive (\n"
    "  VOID\n"
    "  )\n"
    "{\n"
    "  return (BOOLEAN)(FALSE);\n"
    "}\n"
)

INERT_SERIAL_IN = (
    "STATIC CSM_BOOL UefiSerialIn (void *Ctx, CSM_U8 *OutByte) {\n"
    "  (void)Ctx; (void)OutByte;\n"
    "  return CSM_FALSE;\n"
    "}\n"
)

POWER_HVC_HEAD = (
    "  Args.Arg0 = AURORA_CSM_CTL_MAGIC;\n"
    "  Args.Arg1 = AURORA_CSM_CTL_OP_POWER;\n"
)

LIVE_IDLE_ANCHOR = (
    "  // A read-only HVC lets Aura reflect an already pending timer on return.\n"
    "  (VOID)QueryAuraCsmCaps (NULL, NULL, NULL);\n"
    "  CSM_U32 Count = G7PollFirmwareInput (Ctx, Events, MaxEvents);\n"
)

STOP_ANCHOR = (
    "  if (((H->AuraCaps & AURORA_CSM_CTL_CAP_POWER) == 0ULL) ||\n"
    "      (!Force && !H->PowerSessionOpen)) {"
)


def verify_bundle(folder):
    bundle = folder / "g7_present_bundle.h"
    receipt_path = folder / "present_shader.json"
    if bundle.is_symlink() or not bundle.is_file():
        agx.fail("unexpected desktop shader bundle")
    bundle_sha = agx.sha256_file(bundle)
    if bundle_sha == BUNDLE_SHA256:
        expected_cs_sha = agx.sha256_file(HERE / "g7_present.comp")
    elif bundle_sha == LEGACY_BUNDLE_SHA256:
        expected_cs_sha = LEGACY_CS_SOURCE_SHA256
    else:
        agx.fail("unexpected desktop shader bundle")
    if receipt_path.is_symlink() or not receipt_path.is_file():
        agx.fail("missing desktop shader receipt")
    receipt = json.loads(receipt_path.read_bytes())
    if (receipt.get("schema") != "glass7.agx.present-compute-shader.v1" or
            receipt.get("chip") != "G15C" or receipt.get("isa_encoding") != "AGX3B" or
            receipt.get("outputs", {}).get(bundle.name) != bundle_sha or
            receipt.get("cs_source_sha256") != expected_cs_sha or
            receipt.get("compiler_source_sha256") != agx.sha256_file(HERE / "g7_present_compiler.c")):
        agx.fail("desktop shader receipt differs from the G15C build inputs")
    return receipt


def bundle_supports_zerocopy(folder):
    bundle = folder / "g7_present_bundle.h"
    return (not bundle.is_symlink() and bundle.is_file() and
            agx.sha256_file(bundle) == BUNDLE_SHA256)


def detect_profile(overlay, text):
    if (any(tok in text for tok in (
            "G7AgxHost.inc", "G7AgxSelfTest", "G7PresentFrame.inc",
            "#define G7_AGX_MODE_ID")) or
            any((overlay / name).exists() or (overlay / name).is_symlink()
                for name in ("G7AgxHost.inc", "G7Agx.lib", "g7_present.h",
                             "G7PresentFrame.inc", "G7PresentBench.inc"))):
        agx.fail("overlay already contains AGX presentation hooks")
    disk = overlay / "Glass7Disk.inc"
    if disk.is_symlink() or not disk.is_file():
        agx.fail("missing standalone persistent Glass7Disk.inc")
    disk_text = disk.read_text(encoding="utf-8")
    if ('_Static_assert (GXP_NCPU == 16, "J516c standalone profile");' not in disk_text or
            "G7Commit (" not in disk_text or
            "AURORA_XFER_REG_FEATURES) & BIT30" not in disk_text or
            "PollLegacyPower (H, UefiNowNs (H), FALSE);" not in disk_text):
        agx.fail("need the 16-vCPU standalone persistent disk overlay")
    if ("#define GXP_BUILD_CAPS       0x3u" not in text or
            INERT_AGX_CAP not in text or
            "G9Radio.inc" in text or "G9Wifi" in text or
            "ScaleDstToSrc" in text or "PackSpan30BitNeon" in text or
            "cooling reliability patch v1" not in text or
            "STATIC BOOLEAN CaptureOff = TRUE;" not in text or
            "CaptureOff = FALSE;" in text or
            "STATIC BOOLEAN G9Private = TRUE;" not in text):
        agx.fail("need a fresh offline J516c overlay with guest GPU access and fast-display disabled")

    if text.count(POWER_HVC_HEAD) != 1:
        agx.fail("missing unique power HVC block in AuroraCsmUefiHost.c")
    hvc_start = text.index(POWER_HVC_HEAD) + len(POWER_HVC_HEAD)
    hvc_end = text.find("  ArmCallHvc (&Args);\n", hvc_start)
    if hvc_end < 0 or hvc_end - hvc_start > 1024:
        agx.fail("malformed power HVC block in AuroraCsmUefiHost.c")
    power_body = text[hvc_start:hvc_end]

    console_file = overlay / "Glass7Console.inc"
    has_console_file = console_file.exists() or console_file.is_symlink()
    has_console_inc = '#include "Glass7Console.inc"' in text
    has_console_pump = "G7PumpConsole" in text
    has_any_console = has_console_file or has_console_inc or has_console_pump

    has_live_power = (
        "  Args.Arg2 = CsmTotalInsnCount (H->Machine);\n" in power_body and
        "  Args.Arg3 = H->LastPresentW | ((UINT64)H->LastPresentH << 32);\n" in power_body and
        "  Args.Arg4 = G7PauseNs / 1000ULL;\n" in power_body
    )
    has_any_power_args = bool(power_body.strip())

    if has_any_console and (has_live_power or has_any_power_args):
        agx.fail("conflicting RAM console and --live-status overlays")
    if has_any_console:
        if (not has_console_file or console_file.is_symlink() or not console_file.is_file() or
                '#include "Glass7Console.inc"\n' not in text or
                "  G7PumpConsole ();\n" not in text):
            agx.fail("incomplete RAM console overlay")
        return "trial-console"
    if has_live_power:
        if "G7PresentBench" in text:
            agx.fail("benchmark receipt hooks are forbidden in --live-status overlay")
        if text.count(INERT_SERIAL_IN) != 1:
            agx.fail("--live-status overlay must keep guest serial input disabled")
        if text.count(LIVE_IDLE_ANCHOR) != 1:
            agx.fail("missing unique UefiPollInput read-only HVC anchor for --live-status")
        return "live-status"
    if has_any_power_args:
        agx.fail("unrecognized power HVC overlay; expected --live-status")
    agx.fail("need either the RAM bench console or the --live-status installed overlay")


ACCEL2D_STATE_TYPEDEF = """#ifdef G7_ACCEL2D
typedef struct {
  volatile CSM_U32 Status;        // BAR2 +0x618: G7_2D_STATUS_*
  CSM_U32          Caps;          // BAR2 +0x614: G7_2D_CAP_*
  CSM_U32          DescLo;        // BAR2 +0x61C: 64 KiB desc page GPA [31:0]
  CSM_U32          DescHi;        // BAR2 +0x620: 64 KiB desc page GPA [63:32]
  CSM_U64          DescGpa;       // Combined 64-bit guest physical address
  CSM_U32          SubmittedSeq;  // BAR2 +0x624: last accepted submit seq
  volatile CSM_U32 DoneSeq;       // BAR2 +0x628: last retired batch seq
  volatile CSM_U32 LastErr;       // BAR2 +0x62C: last G7_2D_ERR_*
  CSM_U32          SyncArg;       // BAR2 +0x634: surf_id argument for SYNC_OP
  CSM_U32          LastSyncOp;    // BAR2 +0x630: last sync opcode
  CSM_U32          PendingKind;   // 0=none, 1=submit, 2=sync
  CSM_U32          PendingSeq;    // Snapshot of submit seq
  CSM_U32          PendingSyncOp; // Snapshot of sync opcode
  CSM_U32          PendingSyncArg;// Snapshot of sync arg
  CSM_U64          PendingDescGpa;// Snapshot of desc GPA
#ifdef G7_ZEROCOPY_SCANOUT
  volatile CSM_U32 ZcVbeEpoch;    // Bumped on VBE mode / geometry writes (BgaRegs[1..7])
  volatile CSM_U32 ZcBar0Epoch;   // Bumped on guest CPU LFB MMIO writes
#endif
} G7_ACCEL2D_STATE;
#endif
"""

ACCEL2D_MMIO_DISPATCH = """#ifdef G7_ACCEL2D
  if (Off >= G7_2D_REG_BASE && Off <= G7_2D_REG_END) {
    CSM_BOOL Kick = CSM_FALSE;
    CSM_U32  Val  = G7Accel2dRegister (M, Off, Write != NULL, Write ? CsmReadLe32 (Write) : 0u, &Kick);
    if (Read) CsmWriteLe32 (Read, Val);
    CsmDevUnlock (M);
    if (Kick) {
      if (CsmGetVcpuId () == 0u) {
        if (M->Host.BspService &&
            (M->NumVcpus <= 1u || __atomic_load_n (&M->DevLockOwner, __ATOMIC_RELAXED) == 0u)) {
          M->Host.BspService (M->Host.Ctx);
        }
      } else {
        CsmWakeEvent ();
      }
    }
    return CSM_TRUE;
  }
#endif
"""

RENDER3D_STATE_TYPEDEF = """#ifdef G7_RENDER3D
typedef struct {
  volatile CSM_U32 Status;           // BAR2 +0x64C: 0=disabled, G7_3D_STATUS_*
  CSM_U32          Caps;             // BAR2 +0x648: G7_3D_CAP_*
  CSM_U32          RingGpaLo;        // BAR2 +0x650: cmd ring GPA [31:0]
  CSM_U32          RingGpaHi;        // BAR2 +0x654: cmd ring GPA [63:32]
  CSM_U32          RingBytes;        // BAR2 +0x658: cmd ring bytes (32..262144)
  volatile CSM_U32 CompletedSeq;     // BAR2 +0x660: last retired batch sequence
  volatile CSM_U32 LastErr;          // BAR2 +0x664: last G7_3D_ERR_*
  volatile CSM_U32 BatchCount;       // BAR2 +0x668: monotonic lifetime retired batches
  volatile CSM_U32 DrawCount;        // BAR2 +0x66C: monotonic lifetime retired 3D draws
  volatile CSM_U32 FaultCount;       // BAR2 +0x670: monotonic lifetime fault/reject count
  volatile CSM_U64 GpuUs;            // BAR2 +0x674/+0x678: monotonic lifetime GPU active us
  volatile CSM_U32 Pending;          // 1 when a batch doorbell awaits BSP service
  volatile CSM_U32 ResetPending;     // 1 when a soft reset ("RST3") awaits BSP service
  CSM_U32          HardFault;        // 1 when terminally faulted (latch until reboot)
  CSM_U32          PendingSeq;       // Snapshot of doorbell target seq
  CSM_U64          PendingRingGpa;   // Snapshot of ring GPA
  CSM_U32          PendingRingBytes; // Snapshot of ring bytes
} G7_RENDER3D_STATE;
#endif
"""

RENDER3D_MMIO_DISPATCH = """#ifdef G7_RENDER3D
  if (Off >= G7_3D_REG_BASE && Off <= G7_3D_REG_END) {
    CSM_BOOL Kick = CSM_FALSE;
    CSM_U32  Val  = G7Render3dRegister (M, Off, Write != NULL, Write ? CsmReadLe32 (Write) : 0u, &Kick);
    if (Read) CsmWriteLe32 (Read, Val);
    CsmDevUnlock (M);
    if (Kick) {
      if (CsmGetVcpuId () == 0u) {
        if (M->Host.BspService &&
            (M->NumVcpus <= 1u || __atomic_load_n (&M->DevLockOwner, __ATOMIC_RELAXED) == 0u)) {
          M->Host.BspService (M->Host.Ctx);
        }
      } else {
        CsmWakeEvent ();
      }
    }
    return CSM_TRUE;
  }
#endif
"""


def patch_accel2d_csm(directory: Path, *, zerocopy: bool = False) -> None:
    """Wire BAR2 +0x610..+0x63C accel2d register hooks cleanly into AuroraCsm."""
    mach_path = directory / "AuroraCsmMachine.h"
    dev_path = directory / "AuroraCsmDevices.c"
    if mach_path.is_symlink() or not mach_path.is_file():
        agx.fail("missing AuroraCsmMachine.h for accel2d")
    if dev_path.is_symlink() or not dev_path.is_file():
        agx.fail("missing AuroraCsmDevices.c for accel2d")

    mach = mach_path.read_text(encoding="utf-8")
    if "G7_ACCEL2D_STATE" in mach:
        agx.fail("AuroraCsmMachine.h already contains accel2d hooks")
    mach = agx.replace_exact(
        mach,
        '#include "AuroraCsmTypes.h"\n',
        '#include "AuroraCsmTypes.h"\n' + ACCEL2D_STATE_TYPEDEF,
        "accel2d_state_typedef",
    )
    mach = agx.replace_exact(
        mach,
        "  CSM_U64  WddmVsyncNextNs;     // Next virtual 60 Hz VSync timestamp when bit1 enabled\n",
        "  CSM_U64  WddmVsyncNextNs;     // Next virtual 60 Hz VSync timestamp when bit1 enabled\n"
        "#ifdef G7_ACCEL2D\n"
        "  G7_ACCEL2D_STATE G7Accel2d;\n"
        "#endif\n",
        "accel2d_vga_field",
    )
    mach_path.write_text(mach, encoding="utf-8")

    dev = dev_path.read_text(encoding="utf-8")
    if "G7Accel2d.inc" in dev:
        agx.fail("AuroraCsmDevices.c already contains accel2d hooks")
    dev = agx.replace_exact(
        dev,
        "CSM_BOOL\nCsmVgaWddmMmio (",
        '#ifdef G7_ACCEL2D\n#include "G7Accel2d.inc"\n#endif\n\nCSM_BOOL\nCsmVgaWddmMmio (',
        "accel2d_devices_include",
    )
    tri_cond = "  if (Off < 0x600u || (Off > 0x60Cu && Off < G7_TRI_BASE) || (Off & 3u) != 0u ||\n"
    plain_cond = "  if (Off < 0x600u || Off > 0x60Cu || (Off & 3u) != 0u ||\n"
    if tri_cond in dev:
        dev = agx.replace_exact(
            dev,
            tri_cond,
            "#ifdef G7_ACCEL2D\n"
            "  if (Off < 0x600u || (Off > 0x63Cu && Off < G7_TRI_BASE) || (Off & 3u) != 0u ||\n"
            "#else\n"
            + tri_cond +
            "#endif\n",
            "accel2d_mmio_range_tri",
        )
    else:
        dev = agx.replace_exact(
            dev,
            plain_cond,
            "#ifdef G7_ACCEL2D\n"
            "  if (Off < 0x600u || Off > 0x63Cu || (Off & 3u) != 0u ||\n"
            "#else\n"
            + plain_cond +
            "#endif\n",
            "accel2d_mmio_range_plain",
        )
    bar2_anchor = (
        "  Bar2 = CsmReadLe32 (D->Cfg + 0x18) & 0xFFFFF000u;\n"
        "  if ((CSM_U64)Bar2 != (Addr - (CSM_U64)Off)) {\n"
        "    CsmDevUnlock (M);\n"
        "    return CSM_FALSE;\n"
        "  }\n\n"
    )
    dev = agx.replace_exact(
        dev,
        bar2_anchor,
        bar2_anchor + ACCEL2D_MMIO_DISPATCH,
        "accel2d_mmio_dispatch",
    )
    if zerocopy:
        bga_anchor = "        V->BgaRegs[V->BgaIndex] = (CSM_U16)(Val & 0xFFFFu);\n"
        dev = agx.replace_exact(
            dev,
            bga_anchor,
            "#ifdef G7_ZEROCOPY_SCANOUT\n"
            "        CSM_U16  OldBgaVal = V->BgaRegs[V->BgaIndex];\n"
            "        CSM_U16  NewBgaVal = (CSM_U16)(Val & 0xFFFFu);\n"
            "#endif\n"
            + bga_anchor +
            "#ifdef G7_ZEROCOPY_SCANOUT\n"
            "        if (V->BgaIndex >= 1u && V->BgaIndex <= 7u &&\n"
            "            (V->BgaIndex == 4u || NewBgaVal != OldBgaVal)) {\n"
            "          __atomic_add_fetch (&V->G7Accel2d.ZcVbeEpoch, 1u, __ATOMIC_RELEASE);\n"
            "        }\n"
            "#endif\n",
            "zerocopy_vbe_epoch",
        )
        mmu_path = directory / "AuroraCsmMmu.c"
        if mmu_path.is_symlink() or not mmu_path.is_file():
            agx.fail("missing AuroraCsmMmu.c for zero-copy scanout")
        mmu = mmu_path.read_text(encoding="utf-8")
        lfb_anchor = (
            "        CsmCopyMem(M->Vram + (Addr - CSM_GPA_LFB_BASE), Src, Chunk);\n"
            "        M->Vga.Dirty = CSM_TRUE;\n"
        )
        mmu = agx.replace_exact(
            mmu,
            lfb_anchor,
            lfb_anchor +
            "#ifdef G7_ZEROCOPY_SCANOUT\n"
            "        __atomic_add_fetch(&M->Vga.G7Accel2d.ZcBar0Epoch, 1u, __ATOMIC_RELEASE);\n"
            "#endif\n",
            "zerocopy_bar0_epoch",
        )
        mmu_path.write_text(mmu, encoding="utf-8")
    dev_path.write_text(dev, encoding="utf-8")

    for src in (
        HERE / "G7Accel2d.inc",
        HERE / "G7Accel2dService.inc",
        HERE.parents[2] / "drivers/graphics/wddm/accel2d_abi.h",
    ):
        shutil.copyfile(src, directory / src.name)
    if zerocopy:
        for src in (
            HERE / "g7_zerocopy_present.h",
            HERE / "G7ZeroCopyScanout.inc",
        ):
            shutil.copyfile(src, directory / src.name)


def patch_render3d_csm(directory: Path) -> None:
    """Wire BAR2 +0x640..+0x67C render3d ('G73D') hooks cleanly into AuroraCsm."""
    mach_path = directory / "AuroraCsmMachine.h"
    dev_path = directory / "AuroraCsmDevices.c"
    if mach_path.is_symlink() or not mach_path.is_file():
        agx.fail("missing AuroraCsmMachine.h for render3d")
    if dev_path.is_symlink() or not dev_path.is_file():
        agx.fail("missing AuroraCsmDevices.c for render3d")

    mach = mach_path.read_text(encoding="utf-8")
    if "G7_RENDER3D_STATE" in mach:
        agx.fail("AuroraCsmMachine.h already contains render3d hooks")
    mach = agx.replace_exact(
        mach,
        '#include "AuroraCsmTypes.h"\n',
        '#include "AuroraCsmTypes.h"\n' + RENDER3D_STATE_TYPEDEF,
        "render3d_state_typedef",
    )
    mach = agx.replace_exact(
        mach,
        "  CSM_U64  WddmVsyncNextNs;     // Next virtual 60 Hz VSync timestamp when bit1 enabled\n",
        "  CSM_U64  WddmVsyncNextNs;     // Next virtual 60 Hz VSync timestamp when bit1 enabled\n"
        "#ifdef G7_RENDER3D\n"
        "  G7_RENDER3D_STATE G7Render3d;\n"
        "#endif\n",
        "render3d_vga_field",
    )
    mach_path.write_text(mach, encoding="utf-8")

    dev = dev_path.read_text(encoding="utf-8")
    if "G7Render3d.inc" in dev:
        agx.fail("AuroraCsmDevices.c already contains render3d hooks")
    dev = agx.replace_exact(
        dev,
        "CSM_BOOL\nCsmVgaWddmMmio (",
        '#ifdef G7_RENDER3D\n#include "G7Render3d.inc"\n#endif\n\nCSM_BOOL\nCsmVgaWddmMmio (',
        "render3d_devices_include",
    )

    a2d_tri_block = (
        "#ifdef G7_ACCEL2D\n"
        "  if (Off < 0x600u || (Off > 0x63Cu && Off < G7_TRI_BASE) || (Off & 3u) != 0u ||\n"
        "#else\n"
        "  if (Off < 0x600u || (Off > 0x60Cu && Off < G7_TRI_BASE) || (Off & 3u) != 0u ||\n"
        "#endif\n"
    )
    a2d_plain_block = (
        "#ifdef G7_ACCEL2D\n"
        "  if (Off < 0x600u || Off > 0x63Cu || (Off & 3u) != 0u ||\n"
        "#else\n"
        "  if (Off < 0x600u || Off > 0x60Cu || (Off & 3u) != 0u ||\n"
        "#endif\n"
    )
    tri_cond = "  if (Off < 0x600u || (Off > 0x60Cu && Off < G7_TRI_BASE) || (Off & 3u) != 0u ||\n"
    plain_cond = "  if (Off < 0x600u || Off > 0x60Cu || (Off & 3u) != 0u ||\n"
    if a2d_tri_block in dev:
        dev = agx.replace_exact(
            dev,
            a2d_tri_block,
            "#if defined(G7_RENDER3D)\n"
            "  if (Off < 0x600u || (Off > 0x67Cu && Off < G7_TRI_BASE) || (Off & 3u) != 0u ||\n"
            "#elif defined(G7_ACCEL2D)\n"
            "  if (Off < 0x600u || (Off > 0x63Cu && Off < G7_TRI_BASE) || (Off & 3u) != 0u ||\n"
            "#else\n"
            + tri_cond +
            "#endif\n",
            "render3d_mmio_range_a2d_tri",
        )
    elif a2d_plain_block in dev:
        dev = agx.replace_exact(
            dev,
            a2d_plain_block,
            "#if defined(G7_RENDER3D)\n"
            "  if (Off < 0x600u || Off > 0x67Cu || (Off & 3u) != 0u ||\n"
            "#elif defined(G7_ACCEL2D)\n"
            "  if (Off < 0x600u || Off > 0x63Cu || (Off & 3u) != 0u ||\n"
            "#else\n"
            + plain_cond +
            "#endif\n",
            "render3d_mmio_range_a2d_plain",
        )
    elif tri_cond in dev:
        dev = agx.replace_exact(
            dev,
            tri_cond,
            "#ifdef G7_RENDER3D\n"
            "  if (Off < 0x600u || (Off > 0x67Cu && Off < G7_TRI_BASE) || (Off & 3u) != 0u ||\n"
            "#else\n"
            + tri_cond +
            "#endif\n",
            "render3d_mmio_range_tri",
        )
    else:
        dev = agx.replace_exact(
            dev,
            plain_cond,
            "#ifdef G7_RENDER3D\n"
            "  if (Off < 0x600u || Off > 0x67Cu || (Off & 3u) != 0u ||\n"
            "#else\n"
            + plain_cond +
            "#endif\n",
            "render3d_mmio_range_plain",
        )

    bar2_anchor = (
        "  Bar2 = CsmReadLe32 (D->Cfg + 0x18) & 0xFFFFF000u;\n"
        "  if ((CSM_U64)Bar2 != (Addr - (CSM_U64)Off)) {\n"
        "    CsmDevUnlock (M);\n"
        "    return CSM_FALSE;\n"
        "  }\n\n"
    )
    dev = agx.replace_exact(
        dev,
        bar2_anchor,
        bar2_anchor + RENDER3D_MMIO_DISPATCH,
        "render3d_mmio_dispatch",
    )
    dev_path.write_text(dev, encoding="utf-8")

    for src in (
        HERE.parent / "render/G7Render3d.inc",
        HERE.parent / "render/G7Render3dService.inc",
        HERE.parents[2] / "drivers/graphics/wddm/render3d_abi.h",
    ):
        shutil.copyfile(src, directory / src.name)
    bridge_hdr = HERE.parent / "render/g7_render3d_bridge_api.h"
    if bridge_hdr.is_file() and not bridge_hdr.is_symlink():
        shutil.copyfile(bridge_hdr, directory / bridge_hdr.name)


def patch_host(overlay, triangle=False, combined=False, accel2d=False, render3d=False):
    if combined and not triangle:
        agx.fail("combined profile requires triangle=True")
    if accel2d and triangle and not combined:
        agx.fail("accel2d requires desktop present (VM_present)")
    host = overlay / "AuroraCsmUefiHost.c"
    if host.is_symlink() or not host.is_file():
        agx.fail("missing AuroraCsmUefiHost.c in overlay")
    orig = host.read_text(encoding="utf-8")
    profile = detect_profile(overlay, orig)
    if profile == "live-status" and (triangle or combined):
        agx.fail("installed --live-status profile forbids --agx-triangle")
    has_present = (not triangle) or combined
    text = orig
    replace = agx.replace_exact
    text = replace(text, '#include "Glass7Disk.inc"\n',
                   '#include "Glass7Disk.inc"\n#define G7_AGX_MODE_ID 4u\n'
                   '#include "G7AgxHost.inc"\n', "desktop admission")
    if triangle:
        if profile != "trial-console":
            agx.fail("triangle submission requires the RAM trial console")
        defines = (
            '#define G7_NATIVE_TRIANGLES 1\n'
            '#define G7_COMBINED_PRESENT_TRIANGLE 1\n'
            '#define G7_AGX_MODE_ID 4u'
            if combined else
            '#define G7_NATIVE_TRIANGLES 1\n#define G7_AGX_MODE_ID 4u'
        )
        text = replace(text, '#define G7_AGX_MODE_ID 4u', defines, "triangle profile")
    if has_present:
        text = replace(text, "STATIC void UefiPresentFb (",
                       '#include "g7_present.h"\n#include "G7PresentFrame.inc"\n\n'
                       'STATIC void UefiPresentFb (', "desktop presenter")
        anchor = "  // Compute target rect: Aspect-Preserving"
        text = replace(text, anchor,
                       "  if (G7PresentFrame (Host, Pixels, W, H, Pitch)) return;\n\n" + anchor,
                       "desktop fallback")
    # Run before AP TTBR0 cloning and startup, with the final BSP MMIO guard
    # already in place. g7_agx_map probes access to *every* SGX/ASC page before
    # the first read, and APs then inherit a DRAM-only table excluding WC/MMIO.
    anchor = "    M->GxpBudget = 2u;\n"
    text = replace(text, anchor, anchor +
                   "    PollLegacyPower (H, UefiNowNs (H), FALSE);\n"
                   "    G7AgxSelfTest (H);\n", "start desktop")
    # Manual power release, AP park failure, and every CloseLegacyPower path
    # share ReleaseLegacyPowerSession. Stop the GPU unconditionally before any
    # early return or fan session release.
    text = replace(text, STOP_ANCHOR, "  G7PresentAbort ();\n" + STOP_ANCHOR, "stop desktop")
    if profile == "trial-console":
        text = replace(text, "  G7PumpConsole ();\n",
                       "  G7PresentService ();\n  G7PumpConsole ();\n",
                       "service idle firmware")
    else:
        text = replace(text, LIVE_IDLE_ANCHOR,
                       "  // A read-only HVC lets Aura reflect an already pending timer on return.\n"
                       "  G7PresentService ();\n"
                       "  (VOID)QueryAuraCsmCaps (NULL, NULL, NULL);\n"
                       "  CSM_U32 Count = G7PollFirmwareInput (Ctx, Events, MaxEvents);\n",
                       "service idle firmware")
    if has_present or accel2d or render3d:
        bsp_disk_done = "    __atomic_store_n (&H->BspDiskReq.State, 2u, __ATOMIC_RELEASE);\n  }\n}\n"
        svc_calls = ""
        if has_present:
            svc_calls += "    G7DisplayPromotionPoll (H);\n"
        if accel2d:
            svc_calls += "    G7Accel2dService (H->Machine);\n"
        if render3d:
            svc_calls += "    G7Render3dService (H->Machine);\n"
        text = replace(
            text,
            bsp_disk_done,
            "    __atomic_store_n (&H->BspDiskReq.State, 2u, __ATOMIC_RELEASE);\n"
            "  }\n"
            "  if (H->Machine != NULL) {\n"
            + svc_calls +
            "  }\n"
            "}\n",
            "accel2d bsp service",
        )

    # Post-transform fail-closed safety audits.
    if text.count("{") - text.count("}") != orig.count("{") - orig.count("}"):
        agx.fail("internal check failed: brace balance changed in AuroraCsmUefiHost.c")
    for token in agx.FORBIDDEN_SMC_TOKENS:
        if token in text and token not in orig:
            agx.fail(f"safety check failed: forbidden SMC token {token!r} introduced")
    if "#define GXP_BUILD_CAPS       0x3u" not in text or INERT_AGX_CAP not in text:
        agx.fail("safety check failed: guest GPU capability must remain disabled")
    for func in ("TempSave", "TempSend"):
        if re.search(rf"(?<!STATIC BOOLEAN )\b{func}\s*\(", text):
            agx.fail(f"upload safety check failed: live {func}() call remained")
    if (text.count("G7AgxSelfTest (H);") != 1 or
            text.count("G7PresentFrame (Host, Pixels, W, H, Pitch)") != int(has_present) or
            text.count("G7DisplayPromotionPoll (H);") != int(has_present) or
            text.count("G7PresentService ();") != 1 or
            text.count("G7PresentAbort ();") != 1 or
            text.count("G7Accel2dService (H->Machine);") != int(accel2d) or
            text.count("G7Render3dService (H->Machine);") != int(render3d)):
        agx.fail("safety check failed: unexpected desktop hook count")
    if profile == "live-status" and (
            "G7_NATIVE_TRIANGLES" in text or "G7_COMBINED_PRESENT_TRIANGLE" in text):
        agx.fail("safety check failed: triangle hooks leaked into --live-status")
    if combined and ("#define G7_NATIVE_TRIANGLES 1" not in text or
                     "#define G7_COMBINED_PRESENT_TRIANGLE 1" not in text):
        agx.fail("safety check failed: missing combined feature defines")
    if not (text.index("MinGuardBase") <
            text.index("G7AgxSelfTest (H);") <
            text.index("ApTtbr0El1 = UefiBuildApDramOnlyTtbr0 (") <
            text.index("ExitReason = CsmMachineRun (M);")):
        agx.fail("unexpected desktop launch order")
    if not (text.index('#include "G7AgxHost.inc"') <
            text.index('#include "G7PresentFrame.inc"' if has_present else 'STATIC void UefiPresentFb (') <
            text.index("PollLegacyPower (")):
        agx.fail("unexpected desktop declaration order before PollLegacyPower")
    if not (text.index("STATIC void UefiPresentFb (") <
            text.index("STATIC CSM_U32 UefiPollInput (") <
            text.index("G7PresentService ();") <
            text.index("STATIC CSM_U64 UefiGetTicksNs (")):
        agx.fail("idle firmware service must run inside UefiPollInput outside UefiPresentFb")
    if profile == "live-status":
        if ("Glass7Console.inc" in text or "G7PumpConsole" in text or
                "G7PresentBench" in text or text.count(INERT_SERIAL_IN) != 1):
            agx.fail("safety check failed: console or guest input leaked into --live-status")

    host.write_text(text, encoding="utf-8")
    if profile == "trial-console" and has_present:
        # Correlate the private bench stream with completed desktop copies.
        console = overlay / "Glass7Console.inc"
        hook = "      G7Rx = Args.Arg3;"
        console.write_text('#include "G7PresentBench.inc"\n' + replace(
            console.read_text(encoding="utf-8"), hook,
            "      G7PresentBench (Args.Arg3, (UINT32)Args.Arg2);\n" + hook,
            "console correlation"), encoding="utf-8")
    return profile


def compose_desktop(source, output, glass, shaders, render_shaders=None, *, triangle=False,
                    accel2d=False, render3d=False, target="j516c"):
    agx.validate_target_board(target)
    if render_shaders is not None and not triangle:
        agx.fail("render shader directory requires triangle=True")
    combined = bool(triangle and render_shaders is not None)
    if accel2d and triangle and not combined:
        agx.fail("accel2d requires --agx-present (VM_present)")
    if render3d and triangle and not combined:
        agx.fail("render3d requires --agx-present (VM_present)")
    overlay = output / "overlay"
    agx.verify_mu_export(source)
    agx.ensure_no_symlinks(overlay, "overlay")
    agx.ensure_no_symlinks(shaders, "shaders")
    if combined:
        agx.ensure_no_symlinks(render_shaders, "render_shaders")
    host = HERE.parent / "host"
    includes = [host / "G7AgxHost.inc"]
    render_receipt = None
    sm2 = combined and (render_shaders / "shader_program.json").exists()
    if combined:
        receipt = verify_bundle(shaders)
        if sm2:
            render_receipt = verify_sm2(render_shaders)
        else:
            render_receipt = agx.verify_shader_dir(render_shaders)
            if agx.sha256_file(render_shaders / "g7_render_bundle.h") != RENDER_BUNDLE_SHA256:
                agx.fail("unqualified triangle shader bundle")
        subprocess.run(["git", "apply", host / "triangle.patch"], cwd=overlay, check=True)
        includes.extend([
            HERE / "g7_present.h",
            HERE / "G7PresentFrame.inc",
            HERE.parents[2] / "drivers/graphics/wddm/triangle.h",
            host / "G7Triangle.inc",
            host / "G7TriangleService.inc",
        ])
    elif triangle:
        receipt = agx.verify_shader_dir(shaders)
        if agx.sha256_file(shaders / "g7_render_bundle.h") != RENDER_BUNDLE_SHA256:
            agx.fail("unqualified triangle shader bundle")
        subprocess.run(["git", "apply", host / "triangle.patch"], cwd=overlay, check=True)
        includes.extend([HERE.parents[2] / "drivers/graphics/wddm/triangle.h",
                         host / "G7Triangle.inc", host / "G7TriangleService.inc"])
    else:
        receipt = verify_bundle(shaders)
        includes.extend([HERE / "g7_present.h", HERE / "G7PresentFrame.inc"])
    if accel2d:
        zerocopy = bool(((not triangle) or combined) and bundle_supports_zerocopy(shaders))
        patch_accel2d_csm(overlay, zerocopy=zerocopy)
        for req_name in ("G7Accel2d.inc", "G7Accel2dService.inc", "accel2d_abi.h"):
            req_path = overlay / req_name
            if req_path.is_symlink() or not req_path.is_file():
                agx.fail(f"missing accel2d overlay artifact: {req_name}")
        if zerocopy:
            for req_name in ("g7_zerocopy_present.h", "G7ZeroCopyScanout.inc"):
                req_path = overlay / req_name
                if req_path.is_symlink() or not req_path.is_file():
                    agx.fail(f"missing zero-copy overlay artifact: {req_name}")
    else:
        zerocopy = False
    if render3d:
        patch_render3d_csm(overlay)
        for req_name in ("G7Render3d.inc", "G7Render3dService.inc", "render3d_abi.h"):
            req_path = overlay / req_name
            if req_path.is_symlink() or not req_path.is_file():
                agx.fail(f"missing render3d overlay artifact: {req_name}")
    profile = patch_host(overlay, triangle, combined=combined, accel2d=accel2d, render3d=render3d)
    agx.patch_inf(source / agx.CSM_REL / "AuroraCsm.inf", overlay / "AuroraCsm.inf",
                  accel2d=accel2d, zerocopy=zerocopy, render3d=render3d)
    if profile == "trial-console" and ((not triangle) or combined):
        includes.append(HERE / "G7PresentBench.inc")
    for path in includes:
        shutil.copyfile(path, overlay / path.name)
    if sm2:
        queue = overlay / "G7Triangle.inc"
        queue.write_text("#define G7_PINNED_SM2 1\n" + queue.read_text())
    lib_mode = "combined" if combined else ("triangle" if triangle else "present")
    with tempfile.TemporaryDirectory(dir=output) as tmp:
        lib, probe, inputs = agx.build_agx_library(
            glass_root=glass.resolve(), mode=lib_mode,
            shader_dir=shaders,
            render_shader_dir=render_shaders if combined else None,
            sm2_pin=SM2_BUNDLE_SHA256 if sm2 else None,
            accel2d=accel2d,
            zerocopy=zerocopy,
            render3d=render3d,
            target=target,
            work_dir=Path(tmp), overlay_dir=overlay, tools=agx.resolve_tools())
    audit = dict(
        target=target,
        profile=profile,
        firmware=agx.MU_PIN,
        shader=receipt,
        library=lib,
        link=probe,
        core_inputs=inputs,
        guest_writes="persistent" if profile == "live-status" else "RAM",
        guest_gpu_caps=0,
        agx_reserve_mib=1632 + (160 if accel2d else 0) + (64 if render3d else 0),
        agx_reserve_limit_mib=2048,
        hardware_tested=False,
    )
    if combined:
        audit["combined"] = True
        audit["desktop_present"] = True
        audit["native_triangles"] = True
        audit["render_shader"] = render_receipt
        if sm2:
            audit["sm2_bundle_sha256"] = SM2_BUNDLE_SHA256
    elif triangle:
        audit["native_triangles"] = True
    if accel2d:
        audit["accel2d"] = True
        audit["wddm_irq"] = True
        audit["installed_accel2d"] = (profile == "live-status")
        audit["zerocopy_scanout"] = zerocopy
    if render3d:
        audit["render3d"] = True
    (output / "desktop.json").write_text(json.dumps(audit, indent=2) + "\n")
