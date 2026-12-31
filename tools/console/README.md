# Glass7 bench console

## Failure cases and acceptance criteria

Use an offline disposable x64 NT 6 desktop. Keep the production disk and
network unavailable. Check these cases before interpreting a timing result.

* A missing port, a second owner, an absent lab marker, an unsupported OS or
  a disconnected reader must never stall boot or create a background service.
* Ignore corrupt, oversized, partial, replayed or cross-session replies.
  Recover framing after reconnect. No command text reaches a shell, the
  keyboard, the firmware exit chord or a guest file. Never log arbitrary UART
  traffic, screenshots, titles, names or contents.
* Check both directions through the Windows serial driver, including requests
  split across reads, stale replies, invalid commands and recovery. On SMP,
  responses can originate on an AP. Never call UEFI or touch USB from that AP.
  Keep device locks out of USB and cooling waits. Disconnected or full USB
  must not block the guest. Do not reuse the primary proxy endpoint.
* The shell window can predate the responsive taskbar or the actual folder
  view. Reject an existing folder and check the visible child view as well as
  its parent before closing the test window. Limit all waits. A responsive
  UI or a GDI result alone says nothing about hardware acceleration.
* Check the original image digest, snapshot mode, guest edition, CPU count,
  reported mode, a fresh request ID per transaction and clean completion.
  Save only filtered numeric results and hashes. A QEMU run exercises Windows
  COM1 but cannot establish J516c USB routing, real speed or GPU execution.
* Check the System and Application channels from inside Windows. An empty
  channel must be distinguishable from access denial, a read failure or
  a malformed record. Bound the backward scan. Return numeric counts and
  event metadata only. Never accept an arbitrary channel, read Security,
  open a backup, clear a log or export insertion strings. Do not attribute
  older records to this boot.
* For offline reports reject writable input, invalid partition bounds,
  missing logs and truncated chunks. Ignore preallocated space beyond
  the declared chunks. A report of a pristine base image must never be
  described as a record of the installed desktop. Use a powered-off,
  consistent view with its published writes applied.

For the J516c RAM trial, reject a nonmatching base, seal or guest boot line,
a writable or short input, a large delta, duplicate or out-of-range sectors,
a damaged reconstructed line and an exhausted RAM pool. The previous
persistent overlay must neither supply reads nor receive writes. The only
allowed persistent output is the existing private trial receipt. Compare
both on-disk map banks before and after any hardware run.

## Build a disposable Windows image

Run `make console-x64` from the Glass7 root. In a private copy of an installed
offline desktop with the lab logon hook already set up, put
`build/x64/G7CON.EXE` in `C:\Glass7\G7LAB` alongside the existing
`disposable.nt6` marker. Replace only the disposable copy's
`C:\Glass7\RUN.CMD` with [console.cmd](console.cmd). Shut down the copy and
make the raw image read-only. The launcher requests a normal restart after
the console ends, including after the five-minute session limit or an error.
Leave the production image untouched.

The x64 utility runs in the foreground, opens COM1 exclusively at 115200 8N1
and accepts a fixed diagnostic vocabulary. It has no login, command shell,
network listener or service. Use a trusted private cable. CRC32 checks line
integrity and the host matches replies to its request ID. Neither mechanism
authenticates the other end. Anyone controlling the cable can exercise the
diagnostics and end the disposable run.

| Command | Result |
| --- | --- |
| `ping` | Protocol version and NT build |
| `status` | Logical CPUs, uptime, free memory, mode, taskbar responsiveness and folder presence |
| `load` | One guest second of aggregate CPU busy and user time |
| `system`, `application` | Last 256 records in the named Windows log, counts by severity and the newest error or warning ID, record number and Unix time |
| `storage` | Presence of PhysicalDrive0, PhysicalDrive1 and CdRom0 in the live DOS device namespace. Returns only flags or a lookup error. |
| `folder` | Open the system drive in Explorer, wait for a visible responsive shell view, then close the test window |
| `done` | Close the utility and let the disposable launcher restart the guest |

`busy=1` means the taskbar is unresponsive or a folder already exists. It
is not a launch time. Check status before retrying. Leave the desktop idle
during this operation. Folder timing uses the Windows clock. The host
round trip includes the close and USB transport.

## Reproduce without the J516c

Use a private directory outside the repositories, an authenticated Mu
export and the read-only image above. Both commands boot the image with
private writes and wait for the launcher to request restart. No physical
drives or guest network devices are needed.

~~~sh
python3.12 -B tools/console/qualify.py --image "$BENCH" --cpus 16 --out "$LAB/qemu"
python3.12 -B tools/console/build_host.py --source "$MU_EXPORT" --out "$LAB/metal"
python3.12 -B tools/console/qualify.py --image "$BENCH" --cpus 2 \
  --bench "$LAB/metal/bench" --out "$LAB/host"
~~~

QEMU exercises stock emulated 16550 hardware. The Apple Silicon host run
uses the actual Glass7 UART and firmware console queues with a local socket
in place of EL2 USB. Its offscreen Metal adapter verifies scaled real guest
frames without saving their contents. Each run writes a filtered
`receipt.json` only after live round trips, normal guest completion and
a second full disk hash. Keep `private.log` local.

For an installed guest the separate status monitor must never forward
COM1, debug logs, guest addresses or input from USB. Use a single secondary
endpoint. Missing host, cable removal, a stalled reader or a failed gadget
must not stop Windows, its cooling controller or its disk. Check for increasing
instruction, I/O and thermal counters without a driver in the installed image.

## Reading Windows events

On a console image with the event commands, request `system application`
over the same link. Each walks at most 256 records backwards with the
classic Windows Event Log API. `type=1` means error and `type=2` means
warning. Zero record and type mean no warning or error in this sample.
`log_error` is a Windows error code, never an empty result. Event IDs
are provider-specific. Compare the record and timestamp against the
offline report before diagnosing a failure. The reader does not filter
by boot or clear the logs.

For a powered-off, read-only, **merged** copy of the guest disk with NTFS
in the first MBR partition, use a private environment outside the checkout.
A bare base image only describes the starting state. The physical 32 GiB
partition includes a seal and two banks of mappings and is not a raw guest
image. A verified virtual disk reader can pass the same merged view to
`event_report.report()` without making another disk copy.

~~~sh
uv venv --python python3.12 "$LAB/event-tools"
uv pip install --python "$LAB/event-tools/bin/python" dissect.ntfs==3.16 evtx==0.19.0
"$LAB/event-tools/bin/python" -B tools/console/event_report.py \
  --image "$MERGED" --out "$LAB/events.json"
~~~

The report includes System, Application and Diagnostics-Performance
metadata plus numeric timing fields, including boot durations from event
100. It omits the Security channel, account names, computer names, raw
messages, paths and insertion strings. Keep the report private. Compare
record IDs as well as dates because the guest clock may change at boot.
