# Glass7 Network Driver (`g7net`) — NT 6.0–6.3 x64 NDIS 6.0 Miniport

Native 64-bit (`x86_64`) **NDIS 6.0** Ethernet miniport driver (`g7net.sys`), PnP INF (`g7net.inf`), and optional privacy-safe adapter binding / DHCP validation helper (`g7netbind.exe`) for **Windows Vista, Windows 7, and Windows 8.1 x64** (`NT 6.0`–`6.3`).

## Architecture & Firmware Backing

When the Mu/Aura NT desktop firmware activates the onboard Apple built-in Wi-Fi radio (`G9Ready` via `G9Radio.inc` and `mu/Tools/LegacyCsm/radio.patch`), `AuroraCsm` wires the radio's L2 Ethernet frame path (`G9Tx`, `G9Rx`, `G9Link`, `G9Mac`) into its emulated AMD PCnet-PCI (`Am79C970`) NIC at PCI `00:03.0`:

- **PCI IDs**: `PCI\VEN_1022&DEV_2000&SUBSYS_20001022&REV_02` (compatible ID `PCI\VEN_1022&DEV_2000`)
- **Resources**: BAR0 32-byte I/O window (default `0xC080`), BAR1 32-byte MMIO window (default `0xFEB80000`, automatic fallback if I/O port BAR is absent), shared level-triggered `INTA#` IRQ (default IRQ 11)
- **DMA Constraint**: `AuroraCsmDevices.c` (`PcnetDmaRangeValid`) requires all PCnet init block, TX/RX descriptor rings, and frame buffers to reside strictly below `4 GiB` (`< 0x100000000`, 32-bit physical addresses, also below firmware reserve). `g7net.sys` registers a 32-bit DMA object (`Flags = 0` in `NDIS_SG_DMA_DESCRIPTION`) and explicitly checks `HighPart == 0`, 32-bit range non-wrap, and 16-byte alignment before writing `IADR`.
- **Link & MediaSense**: `AuroraCsmPcnetImpl.h` maps `G9Link()` onto `BCR4` bit 15 (`LEDOUT`) once `BCR4 = 0x00C0` is programmed. `g7net.sys` polls `BCR4` in its interrupt DPC and 2-second `MiniportCheckForHangEx` handler and delivers `NDIS_STATUS_LINK_STATE` via `NdisMIndicateStatusEx` so Windows MediaSense triggers DHCP automatically when Wi-Fi associates after boot.
- **Why Native NDIS 6.0 (not NDIS 5.1)**: Windows Vista–8.1 x64 dropped inbox AMD PCnet drivers while retaining inbox Intel e1000 (`8086:100E`) drivers. NDIS 5.x miniports rely on undocumented internal `NDIS_MINIPORT_BLOCK` offsets and were deprecated/removed on Windows 8.1 (`NT 6.2`–`6.3`). Native NDIS 6.0 (`Major=6, Minor=0`, Revision 1 structs) runs uniformly across NT 6.0, 6.1, 6.2, and 6.3 using only documented Vista-RTM `NDIS.SYS` exports.
- **Isolation & Scope**: Zero GlassXP or Glass9x build/runtime dependencies, zero USB or host networking, zero control-plane/Wi-Fi credential handling, and zero logging of MAC addresses, IP addresses, SSIDs, BSSIDs, GUIDs, hostnames, or secrets (`g7net.sys` emits zero debug strings; `g7netbind.exe` prints only coarse privacy-safe classifications).

## Standalone Build & Host Verification

Build from the Glass7 repository root (requires `x86_64-w64-mingw32-gcc`, `x86_64-w64-mingw32-objdump`, `python3`, and host `cc` for ASan/UBSan E2E):

```sh
# Clean cross-build -> build/x64/g7net.sys, build/x64/g7net.inf, build/x64/g7netbind.exe
make -C drivers/network clean all

# Static PE32+ / INF / Vista-RTM import allow-list / zero-FPU-SSE / determinism audit
make -C drivers/network verify

# Full host E2E: static audit + determinism + ASan/UBSan E2E (standalone PCnet,
# real Mu AuroraCsmPcnetImpl.h, and g7netbind PII-scrub & guard suite)
make -C drivers/network e2e
```

Outputs are written to `build/x64/`:
- `build/x64/g7net.sys` — Native AMD64 NDIS 6.0 kernel miniport (`Subsystem=NATIVE:6.0`, `OS=6.0`, `DYNAMIC_BASE|NX_COMPAT`, valid PE checksum, `.pdata` UNWIND_INFO v1, `.reloc`, zero W+X, zero FPU/SSE).
- `build/x64/g7net.inf` — ASCII CRLF `NTamd64.6.0` INF targeting only `PCI\VEN_1022&DEV_2000&SUBSYS_20001022&REV_02` and `PCI\VEN_1022&DEV_2000` (never matches `8086:100E` or generic `PCI\CC_0200`).
- `build/x64/g7netbind.exe` — Optional freestanding x64 console utility (`Subsystem=WINDOWS_CUI:6.0`, zero CRT) for pre-bind guard checks, explicit adapter binding, and privacy-safe DHCP status validation.

## Exact Runtime Dependencies

### `g7net.sys` (Kernel Mode, NT 6.0–6.3 x64)

No `NTOSKRNL.EXE`, no `DbgPrint`, no CRT, no GlassXP/Glass9x components, and no NDIS 6.1+ exports.

- **`HAL.dll`** (1 symbol): `KeStallExecutionProcessor`
- **`NDIS.SYS`** (37 Vista-RTM NDIS 6.0 symbols):
  `NdisAcquireSpinLock`, `NdisAllocateMdl`, `NdisAllocateMemoryWithTagPriority`, `NdisAllocateNetBufferAndNetBufferList`, `NdisAllocateNetBufferListPool`, `NdisAllocateSpinLock`, `NdisCloseConfiguration`, `NdisDprAcquireSpinLock`, `NdisDprReleaseSpinLock`, `NdisFreeMdl`, `NdisFreeMemory`, `NdisFreeNetBufferList`, `NdisFreeNetBufferListPool`, `NdisFreeSpinLock`, `NdisGetDataBuffer`, `NdisMAllocateSharedMemory`, `NdisMDeregisterInterruptEx`, `NdisMDeregisterIoPortRange`, `NdisMDeregisterMiniportDriver`, `NdisMDeregisterScatterGatherDma`, `NdisMFreeSharedMemory`, `NdisMGetBusData`, `NdisMIndicateReceiveNetBufferLists`, `NdisMIndicateStatusEx`, `NdisMMapIoSpace`, `NdisMPauseComplete`, `NdisMRegisterInterruptEx`, `NdisMRegisterIoPortRange`, `NdisMRegisterMiniportDriver`, `NdisMRegisterScatterGatherDma`, `NdisMSendNetBufferListsComplete`, `NdisMSetMiniportAttributes`, `NdisMSynchronizeWithInterruptEx`, `NdisMUnmapIoSpace`, `NdisOpenConfigurationEx`, `NdisReadNetworkAddress`, `NdisReleaseSpinLock`

### `g7netbind.exe` (User Mode, Optional, NT 6.0–6.3 x64)

Freestanding Win32 x64 executable (zero CRT / `msvcrt.dll`).

- **Static imports**:
  - **`ADVAPI32.dll`** (3): `RegCloseKey`, `RegOpenKeyExA`, `RegQueryValueExA`
  - **`KERNEL32.dll`** (15): `ExitProcess`, `FreeLibrary`, `GetCommandLineA`, `GetFileAttributesA`, `GetFullPathNameA`, `GetLastError`, `GetModuleHandleA`, `GetProcAddress`, `GetProcessHeap`, `GetStdHandle`, `GetVersionExA`, `HeapAlloc`, `HeapFree`, `LoadLibraryA`, `WriteFile`
  - **`SETUPAPI.dll`** (5): `CM_Get_DevNode_Status`, `SetupDiDestroyDeviceInfoList`, `SetupDiEnumDeviceInfo`, `SetupDiGetClassDevsA`, `SetupDiGetDeviceRegistryPropertyA`
- **Dynamic optional lookups (`GetModuleHandleA` / `LoadLibraryA` + `GetProcAddress`)**:
  - `ntdll.dll`: `RtlGetVersion` (accurate NT 6.0–6.3 reporting on Windows 8.1 without an application manifest)
  - `iphlpapi.dll`: `GetAdaptersInfo`, `GetIfEntry`, `GetPerAdapterInfo` (read-only DHCP/link classification)
  - `newdev.dll`: `UpdateDriverForPlugAndPlayDevicesA` (invoked only on `/bind`, strictly with `InstallFlags = 0`)

## Signing Requirement (x64 KMCS)

64-bit Windows Vista through 8.1 enforces Kernel-Mode Code Signing (KMCS). `g7net.sys` built by `make` is unsigned and `g7net.inf` omits `CatalogFile=` so an unsigned staging directory never references a missing `.cat` file. Before deploying to a 64-bit Windows guest:

1. Generate the signed catalog and embed Authenticode signatures using standard Windows WDK tools on a signing host:
   - Add `CatalogFile=g7net.cat` under `[Version]` in the staging copy of `g7net.inf`.
   - Generate `g7net.cat` with `inf2cat /driver:<pkg_dir> /os:Vista_X64,7_X64,8_X64,6_3_X64`.
   - Sign both `g7net.sys` and `g7net.cat` with `signtool sign` using either a production/WHQL cross-signed certificate (for standard KMCS) or a disposable lab test-signing certificate (for offline disposable lab guests with Windows `testsigning` enabled).
2. Never attempt to bypass KMCS or force-load unsigned drivers.

## Unattended Installation (Signed `g7net` in an Elevated Offline Disposable Lab)

The steps below use only standard inbox Windows administration tools and documented x64 driver-signing trust workflows. Assume an **elevated** `cmd.exe` on an **offline disposable Windows Vista / 7 / 8.1 x64 lab guest** with the signed package placed in `C:\g7net\` (`g7net.sys`, `g7net.inf` with `CatalogFile=g7net.cat`, `g7net.cat`, optional `g7netbind.exe`, and — if lab-test-signed — the public certificate `lab-signing.cer`; never copy private `.pfx` keys to the guest).

### 1. Pre-flight Admission & Hardware Check

Confirm the guest is NT 6.0–6.3 x64, Apple PCI (`VEN_106B`) storage is not exposed, and `PCI\VEN_1022&DEV_2000` is enumerated:

```bat
C:\g7net\g7netbind.exe /status
```

Expect `MAC_STORAGE_GUARD=PASS` and `PCNET_PRESENT=YES` (exit code `1` with `NET_STATE=DRIVER_NOT_BOUND` before binding; exit code `2` aborts immediately if the OS is unsupported or `VEN_106B` is present).

### 2. Enable Standard Test-Signing Mode (Lab Test Certificates Only)

Skip this step if `g7net.sys` and `g7net.cat` are WHQL-signed or Microsoft cross-signed for standard x64 KMCS. For a disposable offline lab signed with a self-issued lab certificate:

```bat
bcdedit /set testsigning on
shutdown /r /t 0
```

Wait for the guest to reboot into standard Windows Test Mode before loading the driver.

### 3. Pre-Trust the Lab Public Certificate (Eliminates Interactive UI Prompts Offline)

Importing the public `.cer` into both `Root` and `TrustedPublisher` lets SetupAPI / PnP install the signed package completely unattended without displaying the "Would you like to install this device software?" dialog and without requiring internet access:

```bat
certutil -addstore -f Root C:\g7net\lab-signing.cer
certutil -addstore -f TrustedPublisher C:\g7net\lab-signing.cer
```

### 4. Stage and Bind Non-Interactively

Use the inbox Vista–8.1 `pnputil.exe` syntax (`-i -a`; note that Windows 10's `/add-driver /install` switches do not exist on NT 6.0–6.3):

```bat
pnputil -i -a C:\g7net\g7net.inf
```

If the `PCI\VEN_1022&DEV_2000` node was already present as an unknown Ethernet Controller and did not re-bind immediately, invoke the explicit hardware-ID binder (uses `UpdateDriverForPlugAndPlayDevicesA` with `InstallFlags = 0`, never `INSTALLFLAG_FORCE`):

```bat
C:\g7net\g7netbind.exe /bind C:\g7net\g7net.inf
```

Verify service and PnP state:

```bat
sc query g7net
```

Expected: `STATE : 4 RUNNING`, and in `g7netbind.exe /status` (or `g7pnp-x64.exe`): `DRIVER_SERVICE=G7NET`, `PNP_PROBLEM=0x00000000`.

### Optional: Pre-Boot Offline Image Staging (Mounted Disposable WIM/VHD)

For disposable lab images serviced offline before first boot (using Windows 7+ DISM / WAIK / ADK):

```bat
dism /Image:C:\mount /Add-Driver /Driver:C:\g7net\g7net.inf
```

DISM verifies the catalog signature by default (do not pass `/ForceUnsigned`). If using a lab test certificate, also configure `bcdedit /store <mounted_BCD> /set {default} testsigning on` and run the `certutil -addstore` commands in your unattended first-boot setup script before device binding.

## Interactive Binding (Manual Device Manager Flow)

On an interactive desktop session with a signed/trusted `g7net` package:

1. Open **Device Manager** (`devmgmt.msc`).
2. Locate **Ethernet Controller** under *Other devices* (confirm Hardware IDs show `PCI\VEN_1022&DEV_2000&SUBSYS_20001022&REV_02`).
3. Right-click -> **Update Driver Software...** -> **Browse my computer for driver software** -> select the folder containing `g7net.inf`, `g7net.cat`, and `g7net.sys`.
4. Confirm **Glass7 AMD PCnet-PCI NDIS 6.0 Ethernet Adapter** appears under *Network adapters* with no warning icon.

## Validating DHCP (Privacy-Safe)

1. Ensure the Apple built-in Wi-Fi link is associated via the firmware/control path so `AuroraCsm` reflects `G9Link() == 1` in `BCR4.LEDOUT`.
2. Wait a few seconds for Windows MediaSense (`NDIS_STATUS_LINK_STATE`) to trigger DHCP discovery, or run `ipconfig /renew` locally if the adapter was bound before association.
3. Run the privacy-safe validator:

   ```bat
   C:\g7net\g7netbind.exe /status
   ```

   Expected ready output (exit code `0`, containing zero raw MACs, IPv4 addresses, SSIDs, BSSIDs, GUIDs, or file paths):

   ```text
   OS_NT_VERSION=6.1
   MAC_STORAGE_GUARD=PASS
   PCNET_PRESENT=YES
   PCNET_ID=1022_2000_SUBSYS_20001022_REV02
   ALT_NIC_PRESENT=NONE
   DRIVER_SERVICE=G7NET
   PNP_STATUS=0x00000008
   PNP_PROBLEM=0x00000000
   MAC_CLASS=VALID_UNICAST_GLOBAL
   LINK_STATE=UP
   DHCP_STATE=LEASE_ACTIVE
   IPV4_SCOPE=RFC1918_192_168
   IPV4_PREFIX_LEN=24
   HAS_GATEWAY=YES
   HAS_DNS=YES
   NET_STATE=READY
   ```

4. If checking interactively with `ipconfig /all` or `netsh interface ip show config`, keep raw MAC addresses, assigned IPs, gateways, DNS servers, SSIDs, and adapter GUIDs out of committed or shared logs.

## Limitations

- **Verification Scope**. The host exercises the miniport against Mu's PCnet implementation under ASan and UBSan. On the J516c, Windows PE on Vista SP2 and Windows 7 SP1 loaded G7NET and used a DHCP lease. See the [hardware record](../../docs/hardware.md) for the separate inbox driver runs and verification limits.
- **KMCS Signing**: Produced binaries are unsigned; x64 NT 6.0–6.3 requires Authenticode + catalog signing (and standard Windows `testsigning` + `TrustedPublisher` trust when using a disposable lab test certificate).
- **32-Bit DMA Window**: PCnet (`Am79C970`) and `AuroraCsmDevices.c` `PcnetDmaRangeValid()` strictly require shared DMA memory `< 4 GiB` (and below `FwReserveBase`); initialization fails cleanly (`NDIS_STATUS_RESOURCES`) if Windows allocates shared DMA above 4 GiB.
- **L2 Data Path Only**: `g7net.sys` presents an 802.3 Ethernet data path backed by the firmware Wi-Fi bridge (`G9Tx`/`G9Rx`/`G9Link`/`G9Mac`); Wi-Fi scanning, association, and credentials remain outside this driver.
- **No Hardware Offloads**: No TCP/UDP/IP checksum offload, LSO, RSS, VLAN tagging, jumbo frames (> 1514 bytes), or Wake-on-LAN (matching PCnet-PCI and `AuroraCsm` firmware capabilities).
- **Single-Packet Bounce Copy**: TX/RX use preallocated contiguous `< 4 GiB` shared-memory bounce buffers (16 TX slots, 64 RX slots) to guarantee strict 32-bit DMA compatibility across arbitrary guest physical memory layouts.
