"""Keep the paired target build and the Mu overlay on the same feature set."""
from pathlib import Path

DEFAULT_TARGET = "j516c"

OPTIONS = {
    "--trial-timing": "measure elapsed cooling, display and I/O time",
    "--trial-console": "use the dedicated USB COM1 console and RAM-only guest writes",
    "--fine-timer": "experimental 1 ms EFI timer tick during Windows",
    "--adaptive-cooling": "remove the cooling wait floor on verified cool samples (< 75 C)",
    "--live-control": "connect the paired maintenance client to the installed Windows COM1 port",
    "--live-status": "publish transmit-only USB counters on the installed desktop",
    "--worker-wake": "reserve idle CPU grants for a mid-window wakeup",
    "--ide-only": "present the Windows disk only on its PIIX IDE controller",
    "--fast-display": "experimental NEON updates for native display output",
    "--accel2d": "experimental BAR2 +0x610..+0x63C GPU 2D/Quad/Blur8 compute offload",
    "--render3d": "experimental BAR2 +0x640..+0x67C Native AGX Render3D v2 ('G73D') offload",
}

FEATURE_OPTIONS = {
    "--audio": "enable ICH6 HDA + SB16/OPL2 virtual audio (audio-hda.patch)",
    "--usb": "enable virtual UHCI + xHCI + BOT USB controllers (usb-xhci-uhci.patch)",
    "--power-acpi": "enable ACPI laptop brightness, display idle and S3 hooks (acpi-brightness-sleep.patch)",
    "--highmem": "enable >2 GiB guest RAM and 64-bit PCI _CRS (highmem-4g.patch)",
    "--ahci-only": "present the Windows disk only on ICH9 AHCI Port 0 with 64-bit multi-PRDT DMA (ahci-fast-io.patch)",
    "--sse4-jit": "enable SSE4.1/4.2/POPCNT/LSE2 JIT optimizations on top of SSE-NEON (jit-sse4-opt.patch)",
}


def add_options(parser):
    for flag, help_text in OPTIONS.items():
        parser.add_argument(flag, action="store_true", help=help_text)
    for flag, help_text in FEATURE_OPTIONS.items():
        parser.add_argument(flag, action="store_true", help=help_text)
    parser.add_argument("--agx-triangle", nargs=2, type=Path, metavar=("GLASS", "SHADERS"),
                        help="RAM-only native triangle trial (CPU scanout, or combined with --agx-present)")
    parser.add_argument("--agx-present", nargs=2, type=Path, metavar=("GLASS", "SHADERS"),
                        help="G15C desktop conversion using a public Glass checkout and compiled bundle")


def diagnostic_flags(args):
    result = [flag for flag in OPTIONS if getattr(args, flag[2:].replace("-", "_"))]
    if args.agx_present:
        result.extend(["--agx-present", *map(str, args.agx_present[:2])])
    if args.agx_triangle:
        result.extend(["--agx-triangle", *map(str, args.agx_triangle[:2])])
    return result


def feature_flags(args):
    return [flag for flag in FEATURE_OPTIONS if getattr(args, flag[2:].replace("-", "_"))]


def target_flags(args):
    target = getattr(args, "target", DEFAULT_TARGET)
    return ["--target", target] if target and target != DEFAULT_TARGET else []


def flags(args):
    return diagnostic_flags(args) + feature_flags(args) + target_flags(args)


def validate_options(parser, args):
    if args.agx_triangle and args.agx_present:
        if (args.fast_display or not args.wddm_irq or not args.adaptive_cooling or
                not args.trial_console or args.live_status or args.live_control):
            parser.error(
                "combined --agx-present --agx-triangle requires RAM-only "
                "--trial-console --adaptive-cooling --wddm-irq and excludes "
                "--fast-display/--live-status/--live-control"
            )
        if args.agx_present[0].resolve() != args.agx_triangle[0].resolve():
            parser.error("combined --agx-present and --agx-triangle must share the same GLASS checkout")
        if args.agx_present[1].resolve() == args.agx_triangle[1].resolve():
            parser.error("combined --agx-present and --agx-triangle require distinct present and render shader directories")
        args.agx_present = [args.agx_present[0], args.agx_present[1], args.agx_triangle[1]]
    elif args.agx_triangle and (args.fast_display or not args.wddm_irq or
                                not args.adaptive_cooling or not args.trial_console or args.live_status):
        parser.error("--agx-triangle needs --trial-console --adaptive-cooling --wddm-irq and CPU scanout")
    if args.accel2d:
        if (not args.wddm_irq or not args.agx_present or args.fast_display or
                not args.adaptive_cooling or
                not (args.trial_console or args.live_status)):
            parser.error(
                "--accel2d requires --agx-present --adaptive-cooling --wddm-irq "
                "with either --trial-console or --live-status and excludes "
                "--fast-display"
            )
    if args.render3d:
        if (not args.wddm_irq or not args.agx_present or args.fast_display or
                not args.adaptive_cooling or
                not (args.trial_console or args.live_status)):
            parser.error(
                "--render3d requires --agx-present --adaptive-cooling --wddm-irq "
                "with either --trial-console or --live-status and excludes "
                "--fast-display"
            )
    if args.agx_present and (args.fast_display or not args.adaptive_cooling):
        parser.error("--agx-present requires --adaptive-cooling and excludes --fast-display")
    if args.live_control and not args.live_status:
        parser.error("--live-control requires --live-status")
    if args.live_status and args.trial_console:
        parser.error("--live-status excludes --trial-console")
    if args.adaptive_cooling and not (args.trial_console or args.live_status):
        parser.error("--adaptive-cooling requires a USB status or console profile")
    if diagnostic_flags(args) and not args.trial_timing:
        parser.error("diagnostic options require --trial-timing")

    # Cross-patch mutual-exclusion rules for daily-driver opt-in firmware patches.
    # Each rule reflects verified overlapping hunks in the immutable patch series so
    # composition fails closed with an actionable error instead of a broken overlay.
    if args.ahci_only and args.ide_only:
        parser.error(
            "--ahci-only excludes --ide-only "
            "(conflicting PIIX3 IDE/ICH9 AHCI disk topology in AuroraCsmDevices.c and AuroraCsmStorage.c)"
        )
    if args.audio and args.usb:
        parser.error(
            "--audio excludes --usb "
            "(overlapping PCI config-space and host-enable hunks in AuroraCsmDevices.c and AuroraCsmUefiHost.c)"
        )
    if args.audio and args.power_acpi:
        parser.error(
            "--audio excludes --power-acpi "
            "(overlapping UEFI_CSM_HOST_CTX and Ops wiring hunks in AuroraCsmUefiHost.c)"
        )
    if args.audio and args.ahci_only:
        parser.error(
            "--audio excludes --ahci-only "
            "(overlapping Ops.DisableUsb wiring hunk in AuroraCsmUefiHost.c)"
        )
    if args.usb and args.ahci_only:
        parser.error(
            "--usb excludes --ahci-only "
            "(overlapping PIIX3 IDETIM/UHCI PCI init hunk in AuroraCsmDevices.c)"
        )
    if args.power_acpi and args.highmem:
        parser.error(
            "--power-acpi excludes --highmem "
            "(overlapping FACS/DSDT setup hunk in AuroraCsmAcpi.c)"
        )
    if args.power_acpi and args.ahci_only:
        parser.error(
            "--power-acpi excludes --ahci-only "
            "(overlapping CSM_HOST_OPS and Ops wiring hunks in AuroraCsmMachine.h and AuroraCsmUefiHost.c)"
        )
    if args.power_acpi and args.trial_timing:
        parser.error(
            "--power-acpi excludes --trial-timing "
            "(overlapping CsmVgaPresentIfDirty hunk in AuroraCsmCore.c)"
        )
