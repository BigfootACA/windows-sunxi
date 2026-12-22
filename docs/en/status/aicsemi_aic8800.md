# `aicsemi_aic8800` — AICSemi AIC8800 Wi-Fi / Bluetooth Chipset Driver Status Matrix

> [中文](../../zh/status/aicsemi_aic8800.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/aicsemi_aic8800/`](../../../drivers/aicsemi_aic8800/) |
| **Hardware ID / Binding** | USB\VID_A69C&PID_8D80&MI_02 (Firmware Loader), USB\VID_A69C&PID_8D81&MI_02 (Wi-Fi Function) |
| **Windows Setup Class** | System (USB Boot) + Net (Wi-Fi) |
| **Driver Model** | KMDF USB firmware loader + WiFiCx / NDIS wireless driver skeleton |
| **Verification** | Early bring-up / build-only (A7Z currently runs vendor binary `aicwlan` driver for Wi-Fi/BT) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| USB Boot Firmware Download (`PID_8D80`) | 🟡 | Loader skeleton and INF built; pending integration with open-source Wi-Fi data path |
| Full WiFiCx 802.11ax Data Path & BT Transport | 🚧 | Early development; does not yet replace vendor binary driver |

## Known Limitations & Notes

- Vendor `aicwlan` experiences intermittent drops on A7Z; open-source replacement is still early-stage.
