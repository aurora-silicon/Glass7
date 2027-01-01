"""Keep the paired J516c build and the Mu overlay on the same feature set."""
from pathlib import Path

OPTIONS = {
    "--trial-timing": "measure elapsed cooling, display and I/O time",
    "--trial-console": "use the dedicated USB COM1 console and RAM-only guest writes",
    "--fine-timer": "experimental 1 ms EFI timer tick during Windows",
    "--adaptive-cooling": "use a 1 ms minimum wait on verified cool samples",
    "--live-control": "connect the paired maintenance client to the installed Windows COM1 port",
    "--live-status": "publish transmit-only USB counters on the installed desktop",
    "--worker-wake": "reserve idle CPU grants for a mid-window wakeup",
    "--ide-only": "present the Windows disk only on its PIIX IDE controller",
    "--fast-display": "experimental NEON updates for native display output",
    "--accel2d": "experimental BAR2 +0x610..+0x63C GPU 2D/Quad/Blur8 compute offload",
}


def add_options(parser):
    for flag, help_text in OPTIONS.items():
        parser.add_argument(flag, action="store_true", help=help_text)
    parser.add_argument("--agx-triangle", nargs=2, type=Path, metavar=("GLASS", "SHADERS"),
                        help="RAM-only J516c native triangle trial (CPU scanout, or combined with --agx-present)")
    parser.add_argument("--agx-present", nargs=2, type=Path, metavar=("GLASS", "SHADERS"),
                        help="G15C desktop conversion using a public Glass checkout and compiled bundle")


def flags(args):
    result = [flag for flag in OPTIONS if getattr(args, flag[2:].replace("-", "_"))]
    if args.agx_present:
        result.extend(["--agx-present", *map(str, args.agx_present[:2])])
    if args.agx_triangle:
        result.extend(["--agx-triangle", *map(str, args.agx_triangle[:2])])
    return result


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
                args.live_status or args.live_control or not args.trial_console or
                not args.adaptive_cooling):
            parser.error(
                "--accel2d requires RAM-only --agx-present --trial-console "
                "--adaptive-cooling --wddm-irq and excludes "
                "--fast-display/--live-status/--live-control"
            )
    if args.agx_present and (args.fast_display or not args.adaptive_cooling):
        parser.error("--agx-present requires --adaptive-cooling and excludes --fast-display")
    if args.live_control and not args.live_status:
        parser.error("--live-control requires --live-status")
    if args.live_status and args.trial_console:
        parser.error("--live-status excludes --trial-console")
    if args.adaptive_cooling and not (args.trial_console or args.live_status):
        parser.error("--adaptive-cooling requires a USB status or console profile")
    if flags(args) and not args.trial_timing:
        parser.error("diagnostic options require --trial-timing")
