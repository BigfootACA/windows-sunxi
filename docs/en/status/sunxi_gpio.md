# `sunxi_gpio` — Allwinner Pin Controller & GPIO Driver Status Matrix

> [中文](../../zh/status/sunxi_gpio.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_gpio/`](../../../drivers/sunxi_gpio/) |
| **Hardware ID / Binding** | `ACPI\RADXA100` |
| **Windows Setup Class** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | KMDF + GpioClx client (NCAT2 main & R-pinctrl controllers) |
| **Verification** | Radxa Cubie A7Z & CM-A7 (dual instances running stably on hardware) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| Full-Bank GPIO Input/Output, Pull & Drive Strength | ✅ | Serves card detect, LEDs, wireless power, and PMIC IRQ lines |
| GPIO Edge/Level Interrupt Dispatch | ✅ | Integrated with GpioClx and verified on hardware |
| Multi-SoC NCAT2 Binding (A733 / A523) | 🟡 | A523 NCAT2 layout implemented; awaiting A523 board test |

## Known Limitations & Notes

- Hardware-tested on A733 (`sun60iw2`); other SoC families pending board test.
