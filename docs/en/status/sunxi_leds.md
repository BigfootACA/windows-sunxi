# `sunxi_leds` — Onboard GPIO Status LEDs Driver Status Matrix

> [中文](../../zh/status/sunxi_leds.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_leds/`](../../../drivers/sunxi_leds/) |
| **Hardware ID / Binding** | `ACPI\RADXA620` |
| **Windows Setup Class** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | KMDF onboard LED control driver (via `sunxi_gpio`) |
| **Verification** | Radxa Cubie A7Z (board-verified) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| Power / Status / Activity GPIO LED Control | ✅ | Loaded and verified on A7Z onboard LEDs |

## Known Limitations & Notes

- PWM breathing LED support is deferred.
