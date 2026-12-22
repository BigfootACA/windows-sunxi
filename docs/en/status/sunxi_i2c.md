# `sunxi_i2c` — Allwinner TWI I2C Master Controller Driver Status Matrix

> [中文](../../zh/status/sunxi_i2c.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_i2c/`](../../../drivers/sunxi_i2c/) |
| **Hardware ID / Binding** | `ACPI\RADXA110` |
| **Windows Setup Class** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | KMDF + SpbCx controller (interrupt-driven `sunxi-twi-v101` engine) |
| **Verification** | Radxa Cubie A7Z & CM-A7 (multi-instance verified on hardware) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| 7-Bit Master 100 / 400 kHz Read/Write & Sequence | ✅ | Continuously serves AXP PMIC, USB Type-C TCPC, and other SPB clients |
| DMA / Fast-Mode Plus (1 MHz) | 🟡 | Uses interrupt-driven byte transfers; DMA/1 MHz not yet required |

## Known Limitations & Notes

- Only `allwinner,sunxi-twi-v101` has been board-verified.
