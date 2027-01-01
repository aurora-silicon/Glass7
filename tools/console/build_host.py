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
WDDM = ROOT / "drivers/graphics/wddm"
sys.path.insert(0, str(FW))
from prepare import CSM, compose
from agx.present.desktop import patch_accel2d_csm


RENDER3D_DEVICES_DECL = """#ifdef G7_HOST_RENDER3D
#include "render3d_abi.h"
extern CSM_U32 G7HostRender3dRegister (CSM_MACHINE *M, CSM_U32 Off, CSM_BOOL Write,
                                       CSM_U32 Value, CSM_BOOL *KickOut);
#endif

"""

RENDER3D_MMIO_DISPATCH = """#ifdef G7_HOST_RENDER3D
  if (Off >= G7_3D_REG_BASE && Off <= G7_3D_REG_END) {
    CSM_BOOL Kick = CSM_FALSE;
    CSM_U32  Val  = G7HostRender3dRegister (M, Off, Write != NULL, Write ? CsmReadLe32 (Write) : 0u, &Kick);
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

RENDER3D_HOST_BRIDGE = """#include "G7Render3dHost.inc"
extern void *g7_metal_get_device(void);
extern void *g7_metal_get_queue(void);
#ifdef G7_HOST_ACCEL2D
extern int g7_metal_render3d_sync_2d(uint32_t SurfId, uint32_t Dir);
#endif
static int G7HostRender3dGuestTransfer(void *Ctx, uint64_t Gpa, void *HostBuf,
                                       uint32_t Bytes, int IsWrite) {
  CSM_MACHINE *M = (CSM_MACHINE *)Ctx;
  if (!M || !HostBuf || Gpa == 0ULL || Bytes == 0u) return -1;
  if (Gpa + (uint64_t)Bytes < Gpa) return -1;
  if (Gpa >= CSM_GPA_LFB_BASE && Gpa < (CSM_GPA_LFB_BASE + CSM_GPA_LFB_SIZE)) {
    uint64_t Off = Gpa - CSM_GPA_LFB_BASE;
    if (!M->Vram || (uint64_t)Bytes > (CSM_GPA_LFB_SIZE - Off)) return -1;
    if (IsWrite) {
      CsmCopyMem(M->Vram + Off, HostBuf, Bytes);
      g7_r3d_host_mem_barrier();
      M->Vga.Dirty = CSM_TRUE;
    } else {
      g7_r3d_host_mem_barrier();
      CsmCopyMem(HostBuf, M->Vram + Off, Bytes);
    }
    return 0;
  }
  return G7Render3dCsmGuestTransfer(Ctx, Gpa, HostBuf, Bytes, IsWrite);
}
static int G7HostRender3dGuestRead(void *Ctx, uint64_t Gpa, void *Dst, uint32_t Bytes) {
  return G7HostRender3dGuestTransfer(Ctx, Gpa, Dst, Bytes, 0);
}
static int G7HostRender3dGuestWrite(void *Ctx, uint64_t Gpa, const void *Src, uint32_t Bytes) {
  return G7HostRender3dGuestTransfer(Ctx, Gpa, (void *)Src, Bytes, 1);
}
#ifdef G7_HOST_ACCEL2D
static int G7HostRender3dSync2d(void *Ctx, uint32_t SurfId, uint32_t Dir) {
  (void)Ctx;
  return g7_metal_render3d_sync_2d(SurfId, Dir);
}
#endif
static void G7HostRender3dInit(CSM_MACHINE *M) {
  (void)G7Render3dHostInit;
  if (!M) return;
  g7_r3d_host_ops ops;
  memset(&ops, 0, sizeof(ops));
  ops.ctx         = M;
  ops.guest_read  = G7HostRender3dGuestRead;
  ops.guest_write = G7HostRender3dGuestWrite;
#ifdef G7_HOST_ACCEL2D
  ops.sync_2d_surface = G7HostRender3dSync2d;
#endif
  uint32_t rc = g7_r3d_bar2_init(&gG7Render3dBar2, g7_metal_get_device(),
                                 g7_metal_get_queue(), "g7_render3d.metal", &ops);
  if (rc != G7_3D_OK) {
    fprintf(stderr, "[G73D] init failed rc=%u (disabled)\\n", rc);
  }
}
CSM_U32 G7HostRender3dRegister(CSM_MACHINE *M, CSM_U32 Off, CSM_BOOL Write,
                               CSM_U32 Value, CSM_BOOL *KickOut) {
  return G7Render3dRegister(M, Off, Write, Value, KickOut);
}
"""

NET_HOST_BRIDGE = """#include "net_host.h"
static g7_net_host_t *gHostNet = NULL;
static CSM_BOOL HostNetTx(void *Ctx, const CSM_U8 *Frame, CSM_U32 Len) {
  return g7_net_host_csm_tx(Ctx, Frame, Len) != 0 ? CSM_TRUE : CSM_FALSE;
}
static CSM_U32 HostNetRx(void *Ctx, CSM_U8 *OutFrame, CSM_U32 MaxLen) {
  return g7_net_host_csm_rx(Ctx, OutFrame, MaxLen);
}
static CSM_BOOL HostNetLinkUp(void *Ctx) {
  return g7_net_host_csm_link_up(Ctx) != 0 ? CSM_TRUE : CSM_FALSE;
}
static void HostNetGetMac(void *Ctx, CSM_U8 OutMac[6]) {
  g7_net_host_csm_get_mac(Ctx, OutMac);
}
static void HostNetInit(CSM_HOST_OPS *Ops) {
  g7_net_host_config_t Cfg;
  g7_net_host_default_config(&Cfg);
  const char *AllowHost = getenv("G7_NET_ALLOW_HOST_SOCKETS");
  if (AllowHost && AllowHost[0] == '1') {
    Cfg.allow_host_sockets = 1;
  }
  gHostNet = g7_net_host_create(&Cfg);
  if (gHostNet) {
    Ops->Net.Ctx        = gHostNet;
    Ops->Net.NetTx      = HostNetTx;
    Ops->Net.NetRx      = HostNetRx;
    Ops->Net.NetLinkUp  = HostNetLinkUp;
    Ops->Net.NetGetMac  = HostNetGetMac;
    Ops->Net.GetTicksNs = HostGetTicksNs;
  }
}
static void HostNetShutdown(void) {
  if (!gHostNet) return;
  g7_net_host_stats_t St;
  g7_net_host_get_stats(gHostNet, &St);
  fprintf(stderr,
          "[G7NET-HOST] tx=%llu rx=%llu arp=%llu dhcp=%llu/%llu icmp=%llu "
          "dns=%llu/%llu tcp_syn=%llu tcp_est=%llu http=%llu drop=%llu/%llu\\n",
          (unsigned long long)St.tx_frames, (unsigned long long)St.rx_frames,
          (unsigned long long)St.arp_replies, (unsigned long long)St.dhcp_offers,
          (unsigned long long)St.dhcp_acks, (unsigned long long)St.icmp_replies,
          (unsigned long long)St.dns_local_replies, (unsigned long long)St.dns_upstream_queries,
          (unsigned long long)St.tcp_syns, (unsigned long long)St.tcp_established,
          (unsigned long long)St.tcp_local_http_requests,
          (unsigned long long)St.dropped_malformed, (unsigned long long)St.dropped_policy);
  g7_net_host_destroy(gHostNet);
  gHostNet = NULL;
}
"""


def _replace_once(text, old, new, label):
    if text.count(old) != 1:
        raise ValueError(f"unmatched {label}: {old}")
    return text.replace(old, new)


def _patch_render3d_devices(host, *, triangles, accel2d):
    dev_path = host / "AuroraCsmDevices.c"
    dev = dev_path.read_text()
    dev = _replace_once(
        dev,
        "CSM_BOOL\nCsmVgaWddmMmio (",
        RENDER3D_DEVICES_DECL + "CSM_BOOL\nCsmVgaWddmMmio (",
        "render3d devices decl",
    )
    if not triangles:
        if accel2d:
            dev = _replace_once(
                dev,
                "  if (Off < 0x600u || Off > 0x63Cu || (Off & 3u) != 0u ||\n",
                "  if (Off < 0x600u || Off > G7_3D_REG_END || (Off & 3u) != 0u ||\n",
                "render3d accel2d mmio range",
            )
        else:
            dev = _replace_once(
                dev,
                "  if (Off < 0x600u || Off > 0x60Cu || (Off & 3u) != 0u ||\n",
                "  if (Off < 0x600u || (Off > 0x60Cu && Off < G7_3D_REG_BASE) || "
                "Off > G7_3D_REG_END || (Off & 3u) != 0u ||\n",
                "render3d mmio range",
            )
        dev = _replace_once(
            dev,
            "  if (Read) {\n    CSM_U32  Val = 0u;\n    switch (Off) {\n      case 0x600u:",
            RENDER3D_MMIO_DISPATCH
            + "  if (Read) {\n    CSM_U32  Val = 0u;\n    switch (Off) {\n      case 0x600u:",
            "render3d mmio dispatch",
        )
    else:
        dev = _replace_once(
            dev,
            "  if (Off >= G7_TRI_BASE) {\n",
            RENDER3D_MMIO_DISPATCH + "  if (Off >= G7_TRI_BASE) {\n",
            "render3d mmio dispatch before triangle",
        )
    dev_path.write_text(dev)


def build(source, out, *, wddm_irq=False, triangles=False, accel2d=False,
          render3d=False, audio=False, net_full=False, sse4_jit=False):
    if triangles and not wddm_irq:
        raise ValueError("--triangles requires --wddm-irq")
    if accel2d and not (wddm_irq and triangles):
        raise ValueError("--accel2d requires --wddm-irq and --triangles")
    if render3d and not wddm_irq:
        raise ValueError("--render3d requires --wddm-irq")
    if out.is_relative_to(ROOT) or out.is_relative_to(source):
        raise ValueError("choose a new private directory outside the repositories")
    out.mkdir(mode=0o700)
    compose(source, out / "overlay", smp_jit=True, cpus=16, wddm_irq=wddm_irq,
            sse4_jit=sse4_jit)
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
        code = _replace_once(code, old, new, "host adapter")

    metal_flags = []
    csm_flags = []
    extra_objs = []
    extra_frameworks = []
    include_tail = []
    poll_prefix = []
    prerun_init = []
    shutdown_before_metal = []
    shutdown_after_metal = []

    if triangles:
        glue = FW / "agx/host"
        subprocess.run(["git", "apply", glue / "triangle.patch"], cwd=host, check=True)
        for name in ("G7Triangle.inc", "G7TriangleService.inc"):
            shutil.copyfile(glue / name, host / name)
        shutil.copyfile(WDDM / "triangle.h", host / "triangle.h")
        shutil.copyfile(HERE / "triangle.metal", out / "triangle.metal")
        metal_flags.extend(["-DG7_HOST_TRIANGLES", "-I", str(host)])
        include_tail.append('#define G7PresentAbort() abort()\n#include "G7TriangleService.inc"')
        poll_prefix.append("G7TriangleService(((HOST_CTX *)Ctx)->Machine);")
        prerun_init.append("M->Vga.G7TriangleState = G7_TRI_IDLE;")

    if accel2d:
        patch_accel2d_csm(host)
        shutil.copyfile(HERE / "g7_2d.metal", out / "g7_2d.metal")
        metal_flags.extend(["-DG7_HOST_ACCEL2D"])
        csm_flags.extend(["-DG7_ACCEL2D", "-DG7_HOST_ACCEL2D"])
        include_tail.append('#include "G7Accel2dService.inc"')
        prerun_init.append("G7Accel2dHostInit(M);")

    if render3d:
        shutil.copyfile(WDDM / "render3d_abi.h", host / "render3d_abi.h")
        shutil.copyfile(HERE / "render3d_metal.h", host / "render3d_metal.h")
        shutil.copyfile(HERE / "G7Render3dHost.inc", host / "G7Render3dHost.inc")
        shutil.copyfile(HERE / "g7_render3d.metal", out / "g7_render3d.metal")
        _patch_render3d_devices(host, triangles=triangles, accel2d=accel2d)
        metal_flags.extend(["-DG7_HOST_RENDER3D", "-I", str(WDDM)])
        csm_flags.extend(["-DG7_HOST_RENDER3D", "-I", str(WDDM)])
        include_tail.append(RENDER3D_HOST_BRIDGE.rstrip())
        poll_prefix.append("G7Render3dService(((HOST_CTX *)Ctx)->Machine);")
        prerun_init.append("G7HostRender3dInit(M);")
        shutdown_before_metal.append("G7Render3dReport();")

    if accel2d or render3d:
        bsp_lines = [
            "static void HostBspService(void *Ctx) {",
            "  HOST_CTX *H = (HOST_CTX *)Ctx;",
            "  if (!H || !H->Machine || CsmGetVcpuId() != 0u) return;",
            "  extern void GxpPortService(CSM_MACHINE *);",
            "  GxpPortService(H->Machine);",
        ]
        if accel2d:
            bsp_lines.append("  G7Accel2dService(H->Machine);")
        if render3d:
            bsp_lines.append("  G7Render3dService(H->Machine);")
        bsp_lines.append("}")
        include_tail.append("\n".join(bsp_lines))
        code = _replace_once(
            code,
            "Ops.PollInput = HostPollInput;",
            "Ops.PollInput = HostPollInput;\n  Ops.BspService = HostBspService;",
            "bsp service hook",
        )

    if audio:
        subprocess.run(
            ["git", "apply", "--exclude=AuroraCsmUefiHost.c", FW / "audio/audio-hda.patch"],
            cwd=host,
            check=True,
        )
        csm_flags.extend(["-DG7_HOST_AUDIO"])
        extra_frameworks.extend(["-framework", "AudioToolbox"])
        code = _replace_once(
            code,
            "static void HostAudioOutPcm(void *Ctx, const CSM_S16 *Samples, CSM_U32 FrameCount,\n"
            "                            CSM_U32 SampleRateHz, CSM_U32 Channels) {\n"
            "  HOST_CTX *H = (HOST_CTX *)Ctx;\n"
            "  (void)Samples; (void)SampleRateHz; (void)Channels;\n"
            "  if (H) H->AudioFramesOut += FrameCount;\n"
            "}",
            '#include "audio_host.h"\n'
            "static void HostAudioOutPcm(void *Ctx, const CSM_S16 *Samples, CSM_U32 FrameCount,\n"
            "                            CSM_U32 SampleRateHz, CSM_U32 Channels) {\n"
            "  HOST_CTX *H = (HOST_CTX *)Ctx;\n"
            "  if (H) H->AudioFramesOut += FrameCount;\n"
            "  g7_audio_host_submit_pcm(Ctx, Samples, FrameCount, SampleRateHz, Channels);\n"
            "}",
            "audio out hook",
        )
        code = _replace_once(
            code,
            "  Ops.Audio.Ctx = &H;\n  Ops.Audio.AudioOutPcm = HostAudioOutPcm;",
            "  if (!NoPeriph) {\n"
            "    struct g7_audio_host_config AuCfg;\n"
            "    memset(&AuCfg, 0, sizeof(AuCfg));\n"
            '    const char *AuHeadless = getenv("G7_AUDIO_HEADLESS");\n'
            "    AuCfg.mode = (AuHeadless && AuHeadless[0] == '1')\n"
            "                     ? G7_AUDIO_MODE_HEADLESS\n"
            "                     : G7_AUDIO_MODE_LIVE;\n"
            '    AuCfg.wav_out_path = getenv("G7_AUDIO_WAV_OUT");\n'
            "    (void)g7_audio_host_init(&AuCfg);\n"
            "  }\n"
            "  Ops.Audio.Ctx = &H;\n"
            "  Ops.Audio.AudioOutPcm = HostAudioOutPcm;",
            "audio init hook",
        )
        shutdown_after_metal.append(
            "if (!NoPeriph) { g7_audio_host_report(); g7_audio_host_shutdown(); }"
        )

    if net_full:
        csm_flags.extend(["-DG7_HOST_NET", "-DAURORA_CSM_ENABLE_PCNET"])
        include_tail.append(NET_HOST_BRIDGE.rstrip())
        code = _replace_once(
            code,
            "  if (H.PxeSrv) {\n"
            "    CsmPxeTestServerGetOps(H.PxeSrv, &Ops.Net);\n"
            "    Ops.Net.GetTicksNs = HostGetTicksNs;\n"
            "  }",
            "  if (H.PxeSrv) {\n"
            "    CsmPxeTestServerGetOps(H.PxeSrv, &Ops.Net);\n"
            "    Ops.Net.GetTicksNs = HostGetTicksNs;\n"
            "  } else if (!NoPeriph) {\n"
            "    HostNetInit(&Ops);\n"
            "  }",
            "net host init hook",
        )
        shutdown_after_metal.append("HostNetShutdown();")

    if include_tail:
        code = _replace_once(
            code,
            '#include "host.inc"',
            '#include "host.inc"\n' + "\n".join(include_tail),
            "host includes",
        )
    if poll_prefix:
        code = _replace_once(
            code,
            "G7PumpConsole();",
            "\n  ".join([*poll_prefix, "G7PumpConsole();"]),
            "poll input hook",
        )
    if prerun_init:
        code = _replace_once(
            code,
            "CSM_EXIT_REASON Reason = CsmMachineRun(M);",
            "\n  ".join([*prerun_init, "CSM_EXIT_REASON Reason = CsmMachineRun(M);"]),
            "prerun init hook",
        )
    if shutdown_before_metal or shutdown_after_metal:
        shutdown_seq = [*shutdown_before_metal, "g7_metal_report();", *shutdown_after_metal]
        code = _replace_once(
            code,
            "g7_metal_report();",
            "\n  ".join(shutdown_seq),
            "shutdown report hook",
        )

    main.write_text(code)

    subprocess.run(["clang", "-O3", "-fobjc-arc", "-Wall", "-Wextra", "-Werror",
                    *metal_flags, "-I", GPU, "-c", HERE / "metal.m", "-o", out / "metal.o"],
                   check=True)
    if render3d:
        r3d_obj = out / "render3d_metal.o"
        subprocess.run(["clang", "-O3", "-fobjc-arc", "-Wall", "-Wextra", "-Werror",
                        "-I", WDDM, "-c", HERE / "render3d_metal.m", "-o", r3d_obj],
                       check=True)
        extra_objs.append(r3d_obj)
    if audio:
        au_obj = out / "audio_host.o"
        subprocess.run(["clang", "-O3", "-fobjc-arc", "-Wall", "-Wextra", "-Werror",
                        "-c", HERE / "audio_host.m", "-o", au_obj],
                       check=True)
        extra_objs.append(au_obj)
    if net_full:
        net_obj = out / "net_host.o"
        subprocess.run(["clang", "-O3", "-std=c11", "-Wall", "-Wextra", "-Werror",
                        "-c", HERE / "net_host.c", "-o", net_obj],
                       check=True)
        extra_objs.append(net_obj)

    parts = "Core Mmu HwMmu Cpu SseFpu JitA64 Devices NetPxe AudioUsb Storage Acpi Bios Uefi"
    subprocess.run(["clang", "-O3", "-Wall", "-Werror", "-DAURORA_CSM_HOST", *csm_flags,
                    "-I.", "-I", HERE, "-I", FW / "nvme",
                    *(f"AuroraCsm{unit}.c" for unit in parts.split()),
                    main, out / "metal.o", *extra_objs,
                    "-framework", "Metal", "-framework", "Foundation", *extra_frameworks,
                    "-o", out / "bench"],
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
    parser.add_argument("--render3d", action="store_true",
                        help="enable BAR2 +0x640..+0x67C Render3D v2 offload via host Metal")
    parser.add_argument("--audio", action="store_true",
                        help="enable patched ICH6 HDA + ALC269 audio via macOS CoreAudio/headless sink")
    parser.add_argument("--net-full", action="store_true",
                        help="enable host user-space TCP/IP NAT + DHCP/DNS/HTTP gateway on CSM_NET_HOST_OPS")
    parser.add_argument("--sse4-jit", action="store_true",
                        help="enable SSE4.1/4.2, AES-NI, PCLMULQDQ, POPCNT, and LZCNT AArch64 JIT optimizations")
    args = parser.parse_args()
    if args.triangles and not args.wddm_irq:
        parser.error("--triangles requires --wddm-irq")
    if args.accel2d and not (args.wddm_irq and args.triangles):
        parser.error("--accel2d requires --wddm-irq and --triangles")
    if args.render3d and not args.wddm_irq:
        parser.error("--render3d requires --wddm-irq")
    build(args.source.resolve(), args.out.resolve(), wddm_irq=args.wddm_irq,
          triangles=args.triangles, accel2d=args.accel2d, render3d=args.render3d,
          audio=args.audio, net_full=args.net_full, sse4_jit=args.sse4_jit)
