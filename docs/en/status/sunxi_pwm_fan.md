# `sunxi_pwm_fan` — PWM Active Cooling Fan Driver Status Matrix

> [中文](../../zh/status/sunxi_pwm_fan.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_pwm_fan/`](../../../drivers/sunxi_pwm_fan/) |
| **Hardware ID / Binding** | `ACPI\RADXA511` |
| **Windows Setup Class** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | KMDF active cooling client (controls fan duty cycle via `sunxi_pwm`) |
| **Verification** | Radxa Cubie A7Z & CM-A7 (board-verified) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| Thermal-Driven PWM Fan Speed Control | ✅ | Dynamically parses `_DSD` `pwms` / `cooling-levels`; works cleanly with `sunxi_pwm` and `sunxi_thermal_sensor` on A7Z & CM-A7 |

## Known Limitations & Notes

- Requires board PWM fan header and ACPI cooling trip points.
