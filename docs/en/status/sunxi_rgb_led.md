# `sunxi_rgb_led` — Allwinner LEDC Addressable RGB LED Controller Driver Status Matrix

> [中文](../../zh/status/sunxi_rgb_led.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_rgb_led/`](../../../drivers/sunxi_rgb_led/) |
| **Hardware ID / Binding** | `ACPI\RADXA621` |
| **Windows Setup Class** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | KMDF LEDC controller driver (+ user-mode helper) |
| **Verification** | Build-only (A7Z/CM-A7 have no onboard addressable RGB strip) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| LEDC Register Programming & RGB Control Interface | 🟡 | Driver and helper build cleanly; awaiting physical WS2812 strip test |

## Known Limitations & Notes

- No onboard LED strip for physical verification.
