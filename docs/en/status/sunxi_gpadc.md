# `sunxi_gpadc` — Allwinner GPADC v101 ADC Driver Status Matrix

> [中文](../../zh/status/sunxi_gpadc.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_gpadc/`](../../../drivers/sunxi_gpadc/) |
| **Hardware ID / Binding** | `ACPI\RADXA170` |
| **Windows Setup Class** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | KMDF driver (channel sampling & voltage read IOCTL) |
| **Verification** | Radxa Cubie A7Z & CM-A7 (verified on both boards) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| Multi-Channel GPADC Hardware Sampling | ✅ | All enabled channels verified on CM-A7 (`0x7F`) and A7Z (`0x0F`) |

## Known Limitations & Notes

- On-demand sampling; continuous DMA streaming not implemented.
