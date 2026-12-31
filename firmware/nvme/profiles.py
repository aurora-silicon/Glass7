"""Keep the paired J516c build and the Mu overlay on the same feature set."""

OPTIONS = {
    "--trial-timing": "measure elapsed cooling, display and I/O time",
    "--trial-console": "use the dedicated USB COM1 console and RAM-only guest writes",
    "--fine-timer": "experimental 1 ms EFI timer tick during Windows",
    "--adaptive-cooling": "experimental removal of the fixed wait on verified cool samples",
    "--live-status": "publish transmit-only USB counters on the installed desktop",
    "--fast-display": "experimental NEON updates for native display output",
}


def add_options(parser):
    for flag, help_text in OPTIONS.items():
        parser.add_argument(flag, action="store_true", help=help_text)


def flags(args):
    return [flag for flag in OPTIONS if getattr(args, flag[2:].replace("-", "_"))]


def validate_options(parser, args):
    if args.live_status and args.trial_console:
        parser.error("--live-status excludes --trial-console")
    if args.adaptive_cooling and not ((args.trial_console or args.live_status) and args.fine_timer):
        parser.error("--adaptive-cooling requires --fine-timer and a USB status or console profile")
    if flags(args) and not args.trial_timing:
        parser.error("diagnostic options require --trial-timing")
