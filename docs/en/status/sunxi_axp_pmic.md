# `sunxi_axp_pmic` — X-Powers AXP Family PMIC Driver Status Matrix

> [中文](../../zh/status/sunxi_axp_pmic.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_axp_pmic/`](../../../drivers/sunxi_axp_pmic/) |
| **Hardware ID / Binding** | `ACPI\RADXA500` |
| **Windows Setup Class** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | KMDF + SPB (I2C) client driver exposing regulator interface and dispatching child IRQs |
| **Verification** | Radxa Cubie A7Z & CM-A7 (AXP8191 verified on hardware) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| AXP8191 Regulator Enable/Disable & Voltage Control | ✅ | Accessed via 400 kHz SPB at `0x36`, supplying voltage control to `sunxi_pep` |
| PMIC Interrupt Dispatch (Power Key / Over-Temp) | ✅ | Reliably drives child devices such as `sunxi_axp_power_key` |
| AXP717 / AXP2202 / AXP313 / AXP323 Variant Tables | 🟡 | Structured via `_DSD` `compatible` tables; awaiting `sun55i`/`sun50i` hardware verification |

## Known Limitations & Notes

- System power-off is handled by firmware PSCI/SCP rather than this driver.
