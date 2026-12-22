# `sunxi_uart` — Allwinner DesignWare APB UART Serial Driver Status Matrix

> [中文](../../zh/status/sunxi_uart.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_uart/`](../../../drivers/sunxi_uart/) |
| **Hardware ID / Binding** | `ACPI\RADXA120` |
| **Windows Setup Class** | Ports (`{4d36e978-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | KMDF + SerCx2 serial driver (PIO + 256-byte FIFO) |
| **Verification** | Radxa Cubie A7Z (SerCx2 interface verified on hardware) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| SerCx2 Read/Write & 256-Byte FIFO | ✅ | Verified opening and communicating over SerCx interface on A7Z UART1 |
| Legacy Win32 `COMx` Symbolic Link | 🟡 | Exposes SerCx friendly name rather than legacy `COM1`; UART0 stays reserved for SPCR console |

## Known Limitations & Notes

- DMA transfer mode not yet enabled.
