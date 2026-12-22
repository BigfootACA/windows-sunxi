# `sunxi_thermal_sensor` — Allwinner THS On-Chip Thermal Sensor Driver Status Matrix

> [中文](../../zh/status/sunxi_thermal_sensor.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_thermal_sensor/`](../../../drivers/sunxi_thermal_sensor/) |
| **Hardware ID / Binding** | `ACPI\RADXA510`, `ACPI\RADXA512` |
| **Windows Setup Class** | Thermal (`{ca301ce1-74fc-45ea-a557-461ef48b9e37}`) |
| **Driver Model** | KMDF Windows thermal sensor driver (`IOCTL_THERMAL_READ_TEMPERATURE`, 5 physical channels + 6 ACPI thermal zones) |
| **Verification** | Radxa Cubie A7Z & CM-A7 (all 6 thermal zones & passive/critical throttling verified) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| 5-Channel Physical THS Readout & ACPI Thermal Zones | ✅ | All 5 channels and main thermal device verified on A7Z & CM-A7 |
| CPU / GPU / NPU Thermal Throttling (`_PSV` 95 °C / `_CRT` 110 °C) | ✅ | Verified end-to-end with `sunxi_gpu`, `sunxi_vivante_npu`, and Windows WMI thermal zones |

## Known Limitations & Notes

- Calibration coefficients depend on SoC SID/firmware tables.
