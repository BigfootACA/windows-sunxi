# `sunxi_mmc` — Allwinner SMHC SD / MMC / SDIO Host Controller Driver Status Matrix

> [中文](../../zh/status/sunxi_mmc.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_mmc/`](../../../drivers/sunxi_mmc/) |
| **Hardware ID / Binding** | `ACPI\RADXA210` |
| **Windows Setup Class** | SDHost (`{a0a588a4-c46f-4b37-b7ea-c82fe89870c6}`) |
| **Driver Model** | sdport Miniport (SD, eMMC & SDIO protocol and child device enumeration) |
| **Verification** | Radxa Cubie A7Z & CM-A7 (SD boot, I/O & hotplug verified on hardware) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| SD / eMMC Basic I/O & Boot | ✅ | Verified on both A7Z & CM-A7; sync 4K write improved `21.8×` (`24.6 → 535.4 IOPS`); `24.1.0.17` fixes non-UHS timing/IDMA reset with 160 MB 4-worker mixed-block stress passing SHA256 and zero storage warnings on CM-A7 |
| SD Card Runtime Hotplug | ✅ | Verified drive recovery after hot-unplug/replug with 4 MiB readback verification |
| 1.8 V Signaling (UHS-I SDR50/SDR104/DDR50 & eMMC HS200) | 🚧 | CMD11 & 400 MHz handoff tested; second-pass 1.8 V retention and `SDC2` `tm4` delay calibration in progress |

## Known Limitations & Notes

- Runs stably in standard/high-speed modes; full UHS-I SDR104 and eMMC HS200 tuning is ongoing.
