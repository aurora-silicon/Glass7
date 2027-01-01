# Glass7 Multi-Target Board Profiles (`glass7.target.v2`)

This directory contains ADT-derived `glass7.target.v2` board profiles for 15
representative Apple Silicon laptops spanning M1 through M6. All profiles
conform to [schema.json](../schema.json) and are generated deterministically by
[adt_extract.py](../../tools/boardgen/adt_extract.py) and validated by
[preflight.py](../../tools/boardgen/preflight.py).

Legacy [j516c.json](../j516c.json) (`aura.windows.boot.v1`) is preserved
untouched for backward compatibility with existing tooling.

## Representative M1–M6 Board Matrix

| Board | SoC | Model | ADT Source | Qualification | DRAM Base (PA) | `/arm-io` Range0 / Doorbell | GPU Backend / ASC Size / Nub | Thermal SMC Keys | Input MTP | Audio Controller | Wireless |
|---|---|---|---|---|---|---|---|---|---|---|---|
| [j313.json](j313.json) | `t8103` (M1) | `MacBookAir10,1` | `live/27.2` | `unverified` | `0x800000000` (36-bit) | `0x200000000` | `G14` / `0x6c000` (`v4`) / `iop-gfx-nub` | fanless (`[]`) | `spi-hid` | `mca` | Broadcom (`bcm4378`) |
| [j316s.json](j316s.json) | `t6000` (M1 Pro) | `MacBookPro18,1` | `live/13.5` | `unverified` | `0x10000000000` (42-bit) | `0x200000000` | `G14` / `0x6c000` (`v4`) / `iop-gfx-nub0` | `F0Md`, `F1Md` | `spi-hid` | `mca` | Broadcom (`bcm4387`) |
| [j316c.json](j316c.json) | `t6001` (M1 Max) | `MacBookPro18,2` | `extracted/27.3` | `unverified` | `0x10000000000` (42-bit) | `0x200000000` | `G14` / `0x6c000` (`v4`) / `iop-gfx-nub0` | `F0Md`, `F1Md` | `spi-hid` | `mca` | Broadcom (`bcm4387`) |
| [j413.json](j413.json) | `t8112` (M2) | `Mac14,2` | `live/13.5` | `unverified` | `0x800000000` (36-bit) | `0x200000000` | `G14` / `0x6c000` (`v4`) / `iop-gfx-nub` | fanless (`[]`) | `dockchannel-mtp` | `mca` | Broadcom (`bcm4387`) |
| [j414s.json](j414s.json) | `t6020` (M2 Pro) | `Mac14,9` | `live/27.2` | `unverified` | `0x10000000000` (42-bit) | `0x200000000` | `G14` / `0x6c000` (`v4`) / `iop-gfx-nub0` | `F0Md`, `F1Md` | `dockchannel-mtp` | `mca` | Broadcom (`bcm4387`) |
| [j416c.json](j416c.json) | `t6021` (M2 Max) | `Mac14,6` | `extracted/27.3` | `unverified` | `0x10000000000` (42-bit) | `0x200000000` | `G14` / `0x6c000` (`v4`) / `iop-gfx-nub0` | `F0Md`, `F1Md` | `dockchannel-mtp` | `mca` | Broadcom (`bcm4387`) |
| [j504.json](j504.json) | `t8122` (M3) | `Mac15,3` | `extracted/27.3` | `unverified` | `0x10000000000` (42-bit) | `0x210000000` | `G15` / `0x6c000` (`v6`) / `iop-gfx-nub` | `F0Md` | `dockchannel-mtp` | `mca` | Broadcom (`bcm4387`) |
| [j514s.json](j514s.json) | `t6030` (M3 Pro) | `Mac15,6` | `live/27.2` | `unverified` | `0x10000000000` (42-bit) | `0x210000000` | `G15` / `0x6c000` (`v6`) / `iop-gfx-nub` | `F0Md`, `F1Md` | `dockchannel-mtp` | `mca` | Broadcom (`bcm4387`) |
| [j516c.json](j516c.json) | `t6031` (M3 Max) | `Mac15,9` | `live/27.2` | **`qualified`** | `0x10000000000` (42-bit) | `0x200000000` | `G15` / `0x6c000` (`v6`) / `iop-gfx-nub0` | `F0Md`, `F1Md` | `dockchannel-mtp` | `mca` | Broadcom (`bcm4387`) |
| [j604.json](j604.json) | `t8132` (M4) | `Mac16,1` | `extracted/27.3` | `unverified` | `0x10000000000` (42-bit) | `0x200000000` | `G15` / `0x88000` (`v6`) / `iop-gfx-nub` | `F0Md` | `dockchannel-mtp` | `iop-audio-controller` | Broadcom (`bcm4387`) |
| [j614s.json](j614s.json) | `t6040` (M4 Pro) | `Mac16,8` | `live/26.6.2` | `unverified` | `0x10000000000` (42-bit) | `0x200000000` | `G16X` / `0x88000` (`v6`) / `iop-gfx-nub0` | `F0Md`, `F1Md` | `dockchannel-mtp` | `iop-audio-controller` | Broadcom (`bcm4387`) |
| [j616c.json](j616c.json) | `t6041` (M4 Max) | `Mac16,5` | `live/27.2` | `unverified` | `0x10000000000` (42-bit) | `0x200000000` | `G16X` / `0x88000` (`v6`) / `iop-gfx-nub0` | `F0Md`, `F1Md` | `dockchannel-mtp` | `iop-audio-controller` | Broadcom (`bcm4387`) |
| [j813.json](j813.json) | `t8142` (M5) | `Mac17,3` | `live/27.2` | `unverified` | `0x10000000000` (42-bit) | `0x210000000` | `AGX3_DUAL` / `0x88000` (`v6`) / `iop-gfx-nub` | fanless (`[]`) | `dockchannel-mtp` | `iop-audio-controller` | Centauri (`N1`) |
| [j716c.json](j716c.json) | `t6050` (M5 Max) | `Mac17,6` | `live/27.2` | `unverified` | `0x10000000000` (42-bit) | `0x200000000` | `AGX3_DUAL` / `0x88000` (`v6`) / `iop-gfx-nub` | `F0md`, `F1md` | `dockchannel-mtp` | `iop-audio-controller` | Centauri (`N1`) |
| [j804.json](j804.json) | `t8152` (M6) | `Mac18,1` | `live/27.2` | `unverified` | `0x10000000000` (42-bit) | `0x200000000` | `G18` / `0x74000` (`v8`) / `iop-gfx-nub` | `F0Md` | `iop-mtp` | `iop-audio-controller` | Centauri (`N1`) |

## Safety Notes

- **MMIO guard quirk isolation**: Only `j516c` carries the `0x400000000` (`0x4000`) guard quirk. On M4 Pro (`j614s`) and M4 Max (`j616c`), live `disp0` begins at `0x400000000`; `preflight.py` rejects any guard quirk that overlaps a live MMIO window.
- **Audio speaker safety**: Every profile pins `audio.amp_hw_unmute = false` and `audio.safety_profile = null` fail-closed.
- **Volatile storage safety**: All 5 Project Mu ANS flags are pinned `"FALSE"` in `storage.volatile_ans_defines`.
- **Qualification boundary**: Only `j516c` is `"qualified"`; all other profiles are `"unverified"` until live bare-metal qualification is completed.
