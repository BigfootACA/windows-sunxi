# `sunxi_adc_keys` — Allwinner LRADC Analog Keys Driver Status Matrix

> [中文](../../zh/status/sunxi_adc_keys.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_adc_keys/`](../../../drivers/sunxi_adc_keys/) |
| **Hardware ID / Binding** | `ACPI\RADXA600` |
| **Windows Setup Class** | HIDClass (`{745a17a0-74d3-11d0-b6fe-00a0c90f57da}`) |
| **Driver Model** | KMDF HID keyboard minidriver (6-bit LRADC channel 0) |
| **Verification** | Radxa Cubie A7Z (enumerated and loaded on hardware) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| LRADC Voltage-Ladder Key HID Reporting | ✅ | Loaded on A7Z with DTS/ACPI nominal key voltage centers |

## Known Limitations & Notes

- Uses default tolerance window when board ACPI omits calibrated thresholds.
