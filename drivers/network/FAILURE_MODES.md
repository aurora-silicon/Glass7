# Failure Modes — Glass7 NT 6.0–6.3 x64 NDIS 6.0 Network Driver (`g7net.sys`)

Documented before writing any driver, INF, helper, or verification code, per
`AGENTS.md`. Covers the native AMD64 NDIS 6.0 Ethernet miniport (`g7net.sys`),
its INF (`g7net.inf`), optional adapter-binding/validation helper
(`g7netbind.exe`), and the L2 Ethernet data path connecting Windows Vista
(NT 6.0), Windows 7 (NT 6.1), and Windows 8.1 (NT 6.3) x64
to the Apple built-in Wi-Fi radio bridge (`G9Tx`/`G9Rx`/`G9Link`/`G9Mac`)
exposed by Mu/Aura NT desktop firmware via AMD PCnet-PCI (`PCI\VEN_1022&DEV_2000`).

---

## 1. Firmware / Emulated PCnet-PCI Hardware Failure Modes

1. **FM-01 — Wrong PCI NIC personality or foreign device binding**:
   - Without `AURORA_CSM_ENABLE_PCNET` + `Ops.UsePcnet=1` (as enabled by the
     built-in Wi-Fi bridge when `G9Ready` is true), AuroraCsm exposes Intel
     82540EM (`PCI\VEN_8086&DEV_100E`), which already has inbox drivers on
     NT 6.0–6.3 x64. Binding `g7net.sys` to a non-PCnet device or generic
     `PCI\CC_0200` would hijack unrelated adapters or access wrong I/O registers.
   - **Mitigation**: `g7net.inf` matches ONLY
     `PCI\VEN_1022&DEV_2000&SUBSYS_20001022&REV_02` and `PCI\VEN_1022&DEV_2000`.
     `MiniportInitializeEx` reads the 64-byte PCI Type 0 configuration header via
     `NdisMGetBusData(PCI_WHICHSPACE_CONFIG)` and fails closed with
     `NDIS_STATUS_ADAPTER_NOT_FOUND` unless `VendorID == 0x1022`,
     `DeviceID == 0x2000`, `BaseClass == 0x02`, `SubClass == 0x00`, and
     `(HeaderType & 0x7F) == 0x00`.

2. **FM-02 — Missing or malformed PnP BAR/IRQ resources**:
   - `MiniportInitParameters->AllocatedResources` may omit the 32-byte BAR0 I/O
     port range (`0xC080`), omit BAR1 32-byte MMIO (`0xFEB80000`), omit the PCI
     interrupt descriptor, or supply an undersized BAR (`< 32` bytes).
   - **Mitigation**: Require `CmResourceTypeInterrupt` AND either a
     `CmResourceTypePort` (`Length >= 32`) or fallback `CmResourceTypeMemory`
     (`Length >= 32`). Fail closed cleanly with zero leaked mappings.

3. **FM-03 — WIO vs DWIO register-mode desynchronization across reset/re-init**:
   - `AuroraCsmPcnetImpl.h` starts in 16-bit WIO mode after power-on or WIO
     reset (`+0x14`), enters 32-bit DWIO mode permanently on a 32-bit write to
     RDP (`+0x10`), and preserves DWIO on a 32-bit read of DWIO reset (`+0x18`).
     If a prior boot/reset left the controller in either mode, issuing only one
     reset offset could leave register offsets (`RAP` at `+0x12` vs `+0x14`,
     `BDP` at `+0x16` vs `+0x1C`) misaligned.
   - **Mitigation**: Issue 16-bit WIO reset (`+0x14`) AND 32-bit DWIO reset
     (`+0x18`), stall 10 us, perform a 32-bit write of `0` to RDP (`+0x10`) to
     force DWIO deterministically, verify `CSR88` bit 0 is `1` and `!= 0xFFFF`,
     program `BCR20 = 0x0002` (`SWSTYLE=2`) and verify `SSIZE32` (`bit 8`) reads
     back set.

4. **FM-04 — 32-bit DMA address ceiling violation (`> 4 GiB` or `>= FwReserveBase`)**:
   - AMD PCnet SWSTYLE=2 uses 32-bit physical addresses (`CSR1`/`CSR2`, `RDRA`,
     `TDRA`, descriptor `Addr`), and `AuroraCsmDevices.c` `PcnetDmaRangeValid()`
     rejects any DMA above `0xFFFFFFFF` (or above `FwReserveBase`), latching
     `CSR0.MERR` and stopping init/DMA. On x64 NT 6.0–6.3 guests with `>= 4 GiB`
     RAM, allocating DMA memory with 64-bit addressing enabled would return an
     address above 4 GiB.
   - **Mitigation**: Register Scatter/Gather DMA via
     `NdisMRegisterScatterGatherDma` with `Flags = 0` (clearing
     `NDIS_SG_DMA_64_BIT_ADDRESS`), forcing HAL/NDIS to allocate shared DMA
     memory strictly below 4 GiB. Additionally check `DmaPhys.HighPart == 0`,
     `(ULONGLONG)DmaPhys.LowPart + G7NET_DMA_TOTAL <= 0xFFFFFFFFULL`, and
     16-byte alignment before programming the Init Block, failing closed on any
     violation. Verify `CSR0.IDON == 1` and `CSR0.MERR == 0` after `CSR0.INIT`.

5. **FM-05 — IEEE 802.3 4-byte FCS not stripped on RX or undersized TX frame**:
   - `AuroraCsmPcnetImpl.h` appends a 4-byte IEEE 802.3 CRC-32 FCS to every
     received frame (`TotalLen = 64..1518`, reported in `Misc & 0x0FFF`). Passing
     the trailing FCS to `tcpip.sys` corrupts IPv4/UDP/DHCP payload lengths or
     causes dropped ARP/DHCP frames. Conversely, transmitting frames shorter
     than 60 bytes without zero-padding risks runt rejection.
   - **Mitigation**: On RX, verify `OWN==0`, `ERR==0`, `STP|ENP==0x03000000`,
     subtract 4 bytes from `mcnt` when `mcnt >= 18`, enforce `14 <= len <= 1514`,
     and re-arm descriptor `Misc = 0`, barrier, `Status = 0x8000F000 | (-1536 & 0xFFF)`.
     On TX, reject `< 14` or `> 1514` bytes and zero-pad `14..59`-byte frames
     to 60 bytes.

6. **FM-06 — Invalid or zero APROM MAC address**:
   - A malformed or uninitialized APROM returning `00:00:00:00:00:00` or a
     multicast bit (`mac[0] & 1`) would break ARP/DHCP and violate Ethernet rules.
   - **Mitigation**: Validate `PermMac` is non-zero unicast before proceeding
     (fail closed with `NDIS_STATUS_ADAPTER_NOT_FOUND` if invalid). Honor
     optional valid unicast `NetworkAddress` registry override via
     `NdisOpenConfigurationEx` + `NdisReadNetworkAddress`.

---

## 2. NDIS 6.0 ABI, SMP Concurrency & Interrupt Failure Modes

7. **FM-07 — NDIS 5.1 deprecation/removal on NT 6.2–6.3 or `NDIS_MINIPORT_BLOCK` offset drift**:
   - Legacy NDIS 5.1 drivers rely on `NDIS_MINIPORT_BLOCK` internal struct
     offsets (such as `+0x1B0` for `PacketIndicateHandler`) and are deprecated/removed
     in Windows 8.1 (NT 6.3).
   - **Mitigation**: Implement a genuine native **NDIS 6.0** (`MajorNdisVersion=6`,
     `MinorNdisVersion=0`) x64 miniport using exclusively documented NDIS 6.0
     `NDIS.SYS` exports present from Windows Vista RTM (6.0.6000) through
     Windows 8.1 (6.3.9600), with compile-time `_Static_assert` checks verifying
     exact WDK AMD64 struct sizes, `DECLSPEC_ALIGN(16)` fields in
     `NET_BUFFER_LIST`/`NET_BUFFER`, and `NDIS_SIZEOF_*_REVISION_1` values.

8. **FM-08 — SMP/DIRQL `RAP` register corruption between ISR and DPC/Send/OID paths**:
   - PCnet uses an indirect `RAP`/`RDP`/`BDP` register pair. On SMP NT 6.0–6.3
     guests (or single-CPU DIRQL preemption), if `MiniportSendNetBufferLists`,
     `MiniportCheckForHangEx`, or `MiniportOidRequest` writes `RAP` while
     `MiniportInterrupt` (DIRQL) also writes `RAP = 0`, the interrupted thread
     can write `LADRF`/`BCR` data into `CSR0` (accidentally setting `STOP` and
     killing the NIC).
   - **Mitigation**: Serialize ALL post-registration `CSR`/`BCR`/`RAP` register
     accesses outside the ISR through `NdisMSynchronizeWithInterruptEx`, which
     acquires the `KINTERRUPT` spinlock at DIRQL — matching `MiniportInterrupt`
     on all CPUs. (Only `MiniportShutdownEx` during bugcheck bypasses
     synchronization to issue a direct `CSR0=STOP`.)

9. **FM-09 — Shared PCI IRQ 11 storm or foreign interrupt mis-claim**:
   - Slot `00:03.0` shares PCI `INTA#` (IRQ 11 / GSI 11) with USB UHCI/xHCI.
     Returning `TRUE` when `CSR0.INTR == 0` steals interrupts from sibling
     devices; failing to mask `INEA` and clear W1C bits (`0x7F00`) in the ISR
     causes an interrupt storm on level-triggered IRQ 11.
   - **Mitigation**: In `G7NetInterrupt` (ISR), read `CSR0`; if `(csr0 & INTR) == 0`,
     immediately set `*QueueDefaultInterruptDpc = FALSE` and return `FALSE`.
     When `(csr0 & INTR) != 0`, write `csr0 & PCNET_CSR0_W1C` (acknowledging
     latched W1C bits while clearing `INEA`), set `*QueueDefaultInterruptDpc = TRUE`,
     and re-enable `INEA` only at the end of `G7NetInterruptDpc` (if not
     halting/paused).

10. **FM-10 — Multi-`NET_BUFFER` NBL premature completion or `NdisGetDataBuffer` aliasing bug**:
    - In NDIS 6.0, a single `NET_BUFFER_LIST` can carry multiple `NET_BUFFER`s,
      and `NdisGetDataBuffer(nb, len, dst, 1, 0)` returns a pointer into the
      original MDL (NOT `dst`) when the packet is already contiguous. Failing to
      copy when `ptr != dst` transmits zeroed DMA buffers; completing an NBL
      after its first NB causes use-after-free when subsequent NBs finish.
    - **Mitigation**: Check `if (ptr != dst) g7_copy(dst, ptr, len);`. Count
      all NBs in each NBL before enqueueing, store the remaining in-flight NB
      reference count in `nbl->MiniportReserved[0]`, and call
      `NdisMSendNetBufferListsComplete` for an NBL only when its last NB
      completes (or immediately with `NDIS_STATUS_RESOURCES`/`NDIS_STATUS_PAUSED`
      if the ring cannot accommodate the NBL).

11. **FM-11 — `MiniportPause` / `MiniportHaltEx` race with outstanding RX NBLs or active DPC**:
    - Freeing the RX NBL pool or completing `MiniportPause` while protocol
      drivers still own indicated RX `NET_BUFFER_LIST`s (or while a DPC is
      indicating frames) causes a kernel bugcheck (`BUGCODE_NDIS_DRIVER`).
    - **Mitigation**: Track both `OutstandingRx` and `InDpc` under `a->Lock`.
      In `MiniportPause`, mask interrupts, mark `Paused = TRUE`, complete any
      queued TX NBLs with `NDIS_STATUS_PAUSED`, and return `NDIS_STATUS_PENDING`
      if `OutstandingRx > 0 || InDpc`; call `NdisMPauseComplete` exactly once
      when the final NBL returns in `MiniportReturnNetBufferLists` (and DPC has
      exited). Provide a dedicated `RxSyncSlot` using `NDIS_RECEIVE_FLAGS_RESOURCES`
      when async RX slots run low so frames are not silently dropped under burst.

12. **FM-12 — Link-state / MediaSense stagnation after Wi-Fi association**:
    - When Windows boots before the Apple built-in Wi-Fi radio associates,
      `G9Link()` is `FALSE` (`BCR4.LEDOUT == 0`). After Wi-Fi associates, PCnet
      does not raise a dedicated link-change IRQ. If the driver never polls
      `BCR4`, Windows keeps the adapter "Network cable unplugged" and `dhcpcsvc`
      never sends `DHCPDISCOVER`.
    - **Mitigation**: Poll `BCR4` bit 15 (`LEDOUT`) in both `G7NetInterruptDpc`
      and the 2-second `MiniportCheckForHangEx` timer. On every state change,
      emit `NdisMIndicateStatusEx` with `NDIS_STATUS_LINK_STATE` (`NDIS_LINK_STATE`
      Rev 1: `MediaConnectStateConnected` / `100 Mbps` / `FullDuplex` or
      `MediaConnectStateDisconnected` / `0 bps` / `Unknown`), triggering NDIS
      MediaSense and automatic Windows DHCP discovery.

13. **FM-13 — Missing mandatory NDIS 6.0 INF keywords or OIDs**:
    - On NT 6.0–6.3, omitting `*IfType = 6`, `*MediaType = 0`, or
      `*PhysicalMediaType = 14` in the INF causes NDIS to refuse to initialize
      the miniport. Using `%13%` (Win10 1803+) instead of `%12%` fails install
      on Vista–8.1. Omitting `UpperRange = "ndis5"` prevents `tcpip.sys` from
      binding. Omitting `OID_GEN_STATISTICS`, `OID_GEN_LINK_STATE`,
      `OID_GEN_INTERRUPT_MODERATION`, `OID_GEN_CURRENT_PACKET_FILTER`, or
      `OID_802_3_MULTICAST_LIST` breaks NDIS 6.0 / `tcpip.sys` / `netsh` / DHCP.
    - **Mitigation**: Include all mandatory NDIS 6.0 INF directives (`NTamd64.6.0`,
      `Characteristics = 0x84`, `BusType = 5`, `*IfType = 6`, `*MediaType = 0`,
      `*PhysicalMediaType = 14`, `UpperRange = "ndis5"`, `LowerRange = "ethernet"`,
      `%12%\g7net.sys`) and implement the complete mandatory NDIS 6.0 802.3 OID set.

---

## 3. Privacy, Admission, Signing & Build/Toolchain Failure Modes

14. **FM-14 — Leakage of MAC addresses, IPv4/IPv6 addresses, SSIDs, GUIDs, or secrets**:
    - On J516c, AuroraCsm forwards the physical Mac's Wi-Fi MAC onto PCnet.
      Kernel debug prints or helper CLI output containing MACs, IPs, DHCP/DNS
      server addresses, hostnames, GUIDs, PnP instance IDs, or credentials
      violate workspace privacy requirements.
    - **Mitigation**: `g7net.sys` contains ZERO `DbgPrint`/`DbgPrintEx`/
      `NdisWriteErrorLogEntry` calls, scrubs DMA and RX buffers on init/reset/halt,
      and never touches Wi-Fi control ports (`0x5040..0x504C`). Optional helper
      `g7netbind.exe` classifies MACs (`VALID_UNICAST_GLOBAL` / `LOCAL` / `INVALID`)
      and IPv4 addresses (RFC scope + prefix length only) and NEVER prints raw
      addresses, GUIDs, instance paths, hostnames, or file paths.

15. **FM-15 — Cross-build PE32+ / Ring-0 ABI hazards (FPU/SSE, checksum, relocs, `.pdata`, CRT, dependencies)**:
    - Ring-0 code using XMM/FPU instructions corrupts user-mode FP state or
      bugchecks; missing/bad PE checksum fails `MmLoadSystemImage`; missing
      `.reloc` or `.pdata` UNWIND_INFO v1 breaks ASLR/SEH on AMD64; importing
      NDIS 6.1+ exports (`NdisMQueueDpcEx`, etc.) or CRT DLLs breaks Vista RTM
      (NT 6.0.6000); depending on GlassXP/Glass9x paths breaks standalone builds.
    - **Mitigation**: Compile with `-mno-red-zone -mgeneral-regs-only -ffreestanding -fno-stack-protector -fno-builtin -fno-tree-loop-distribute-patterns`,
      subsystem `native:6.0`, OS version `6.0`, `--enable-reloc-section`,
      `--no-insert-timestamp`, linking ONLY `-lndis -lhal`. Enforce every check
      automatically in `verify_network.py` (PE32+ audit, exact NT 6.0 export
      allow-list, zero FPU/SSE disassembly scan, INF audit, deterministic
      rebuild SHA-256, and host-emulated wire-level E2E tests).

16. **FM-16 — Kernel Mode Code Signing (KMCS) & security boundary violations**:
    - 64-bit Windows Vista, 7, and 8.1 enforce KMCS for kernel drivers.
      An unsigned cross-built `g7net.sys` will fail to load (`Code 52`) unless
      the operator explicitly uses Windows' built-in lab/test mode (e.g., F8
      "Disable Driver Signature Enforcement" or a lab test-signing certificate
      on a disposable guest). Attempting to bypass KMCS or tamper with security
      policy is strictly forbidden.
    - **Mitigation**: Never implement any signing/security bypass. Omit bogus
      `CatalogFile` entries for unsigned local builds, document standard Windows
      operator test-mode loading procedures clearly, and record KMCS requirement
      as an explicit limitation.

17. **FM-17 — Exposed Apple internal storage (`PCI\VEN_106B`) or USB/host networking drift**:
    - Running experimental guest drivers with physical Mac storage exposed
      violates disposable-disk isolation; adding USB/host networking violates
      scope.
    - **Mitigation**: `g7net.sys` touches strictly PCI `1022:2000`. Optional
      `g7netbind.exe` checks for `PCI\VEN_106B` and fails closed (exit `2`)
      before performing any binding action if Apple PCI storage is exposed.
