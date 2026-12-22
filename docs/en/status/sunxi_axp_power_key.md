# `sunxi_axp_power_key` — X-Powers AXP PMIC Power Key Driver Status Matrix

> [中文](../../zh/status/sunxi_axp_power_key.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_axp_power_key/`](../../../drivers/sunxi_axp_power_key/) |
| **Hardware ID / Binding** | `ACPI\RADXA501` |
| **Windows Setup Class** | HIDClass (`{745a17a0-74d3-11d0-b6fe-00a0c90f57da}`) |
| **Driver Model** | KMDF HID button minidriver (child of `RADXA500` PMIC IRQ) |
| **Verification** | Radxa Cubie A7Z (board-verified) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| Short/Long Power Button Press HID Reporting | ✅ | Verified triggering Windows power button events on A7Z |

## Known Limitations & Notes

- Depends on `sunxi_axp_pmic` IRQ dispatch.
