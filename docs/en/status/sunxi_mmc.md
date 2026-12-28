# `sunxi_mmc` — Allwinner SMHC SD / MMC / SDIO Host Controller Driver Status Matrix

> [中文](../../zh/status/sunxi_mmc.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_mmc/`](../../../drivers/sunxi_mmc/) |
| **Hardware ID / Binding** | `ACPI\RADXA210` |
| **Windows Setup Class** | SDHost (`{a0a588a4-c46f-4b37-b7ea-c82fe89870c6}`) |
| **Driver Model** | sdport Miniport (SD, eMMC & SDIO protocol and child device enumeration) |
| **Verification** | Verified on Radxa Cubie A7Z (SD boot, I/O, hotplug) and CM-A7 (SD reads, controller restart) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| SD / eMMC Basic I/O & Boot | ✅ | Verified on both A7Z & CM-A7; sync 4K write improved `21.8×` (`24.6 → 535.4 IOPS`); `24.1.0.17` fixes non-UHS timing/IDMA reset with 160 MB 4-worker mixed-block stress passing SHA256 and zero storage warnings on CM-A7 |
| SD Card Runtime Hotplug | ✅ | On the A7Z the drive returns after unplug and replug, with a matching 4 MiB readback. Needs a card-detect pin (`cd-gpios`); the CM-A7 slot has none, so removal is not detected there |
| SD Card UHS-I (1.8 V, SDR104 at 200 MHz) | 🚧 | `24.1.0.23` and `24.1.0.24` pass on the A7Z: sequential read `22.4 → 81 MB/s`, 1.4 GB read without errors, slot restart works; if no sample point is found, the card goes on at 50 MHz. `24.1.0.25` fixes a card that does not start (Code 10, `STATUS_IO_TIMEOUT`) after the first switch to 1.8 V fails: it works at 50 MHz first and goes to 1.8 V when the speed is set the next time. Verified against the old code with a forced failure; the same error was seen once at boot without a trace, probably because the PMIC driver started late; SDR104 at about 82 MB/s after a cold boot of the A7Z. UHS writes pass on the A7Z (`24.1.0.25`): three rounds of 160 MiB, written and read back without the cache, match byte for byte with no storage warnings; 24–39 MiB/s write, about 80 MiB/s read. The CM-A7 device tree sets `no-1-8-v`, so its slot stays in high-speed mode: `24.1.0.24` reads 2.25 GiB there at 21 MB/s, two passes over the same 1 GiB match, no storage warnings |
| eMMC HS200 | 🚧 | `SDC2` (`v4p6x`) `tm4` delay calibration in progress |

## Known Limitations & Notes

- The SD card supply also feeds other parts of the board and must stay on. A card that was switched to 1.8 V stays there until the board loses power; the driver recognizes it through CMD6 and brings the host IO to 1.8 V without CMD11.
- eMMC runs in high-speed mode; HS200 tuning is ongoing.
- `24.1.0.26` (host-verified with GCC/Clang ASan/UBSan; board-verified on CM-A7 and Cubie A7A, A7Z 1.8 V UHS-I re-test pending): hardens DIRQL/DISPATCH interrupt mask updates and ISR software-mask filtering, SDCLK gating and IDMAC reset across `SdResetHost`/`SdSetPower` reset and recovery paths, sample-delay tap clamping (including the dormant/test-only TM4 seed path) and tuning soft-reset register preservation, PIO `>512`-byte drain and error recovery, eMMC `BUSTEST_W` completion, `BusyWait` re-entrancy/removal, native CD hotplug state reset, `VoltageArmed`/`VoltageUnknown` cleanup, and multi-list PnP resource stripping. On CM-A7 (`oem15.inf`), both `RADXA210\0` and `\2` came online across eMMC boot and secondary SD with a 32 MB write/read SHA-256 match and zero storage errors; on Cubie A7A (`oem135.inf`), cold boot passed with `Status=OK` and zero System Event Log errors.
