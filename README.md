# Glass7

Driver bring-up for Windows Vista and Windows 7 on Apple silicon, starting with the **M3 Max (J516c)**. The target is the PC-compatible hardware presented to Windows by [AuroraCsm](https://github.com/aurora-silicon/mu). The ARM64 side controls the physical hardware.

## Establish a Plug and Play baseline

Build the two diagnostic executables with Make and the x86 and x64 MinGW-w64 cross compilers.

```sh
make
```

Copy the executable matching the guest architecture to a disposable Windows installation. In a command prompt run one of the following.

```bat
g7pnp-x86.exe > before.txt
g7pnp-x64.exe > before.txt
```

The probe queries present PCI devices through SetupAPI and Configuration Manager. Each row contains the PCI bus, device and function, the hexadecimal device-node status flags and the hexadecimal problem code. It omits instance paths. A zero problem code means the device node has no reported problem. Confirm actual functionality with a workload.

A question mark marks missing data. Exit code 0 means enumeration completed, 1 indicates incomplete or unavailable data and 2 indicates an output error. A complete inventory can still contain failing devices. Both probes are cross-built for subsystem 6.0. Running them on Vista and 7 remains a separate validation step.

## Driver work

| Target | First check |
| --- | --- |
| Vista SP2, x86 and x64 | Capture the PCI baseline, boot with inbox VGA and confirm keyboard and pointer input |
| Windows 7 SP1, x86 and x64 | Record changes in resource assignment, driver binding and display mode transitions |

Keep each architecture and OS build separate. Match the boot disk and firmware revision between runs. Save the baseline, load one candidate driver, reboot, repeat the probe to a different file and verify the target device in Device Manager. Record the driver revision, firmware configuration, guest OS build, workload result and rollback result. Keep disk images, proprietary SDKs and private logs out of Git.

The adjacent projects are [Glass9x](https://github.com/aurora-silicon/Glass9x) for 95 and 98 SE and [GlassXP](https://github.com/aurora-silicon/GlassXP) for Me and NT 5.
