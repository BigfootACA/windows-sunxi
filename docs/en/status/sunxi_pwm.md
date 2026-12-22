# `sunxi_pwm` — Allwinner PWM Controller Driver Status Matrix

> [中文](../../zh/status/sunxi_pwm.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_pwm/`](../../../drivers/sunxi_pwm/) |
| **Hardware ID / Binding** | `ACPI\RADXA130` |
| **Windows Setup Class** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | KMDF Windows PWM DDI controller (`IOCTL_PWM_*`, supports `v203`/`v204`) |
| **Verification** | Radxa Cubie A7Z (3 instances running on hardware, driving PWM fan) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| Per-Channel Period, Duty Cycle & Polarity | ✅ | Supports `sunxi-pwm-v203`/`v204` and drives `sunxi_pwm_fan` speed control |
| Capture Mode & Backlight Integration | 🟡 | Capture mode and panel backlight integration pending physical panel |

## Known Limitations & Notes

- Channel assignments depend on board-level ACPI wiring.
