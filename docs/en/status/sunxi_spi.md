# `sunxi_spi` — Allwinner SPI Master Controller Driver Status Matrix

> [中文](../../zh/status/sunxi_spi.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_spi/`](../../../drivers/sunxi_spi/) |
| **Hardware ID / Binding** | `ACPI\RADXA160` |
| **Windows Setup Class** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | KMDF + SpbCx SPI controller (PIO transfers) |
| **Verification** | Build-only (base A7Z DTS enables no SPI controller) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| SpbCx PIO Read/Write & Clock/Mode Config | 🟡 | Implemented and build-verified; awaiting board with enabled SPI peripheral |

## Known Limitations & Notes

- Not yet verified with a physical SPI peripheral.
