# `sunxi_axp_battery` — X-Powers AXP Battery Monitor Driver Status Matrix

> [中文](../../zh/status/sunxi_axp_battery.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_axp_battery/`](../../../drivers/sunxi_axp_battery/) |
| **Hardware ID / Binding** | `ACPI\RADXA502` |
| **Windows Setup Class** | Battery (`{72631e54-78a4-11d0-bcf7-00aa00b7b32a}`) |
| **Driver Model** | KMDF Battery Class Minidriver |
| **Verification** | Build-only (A7Z & CM-A7 have no onboard battery / AXP515 disabled) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| Windows Battery Class Interface & Telemetry | 🟡 | Driver builds cleanly with Battery class INF; requires battery-equipped hardware to verify |

## Known Limitations & Notes

- No battery-equipped board tested yet.
