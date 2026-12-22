# `sunxi_ehci` — Allwinner USB 2.0 EHCI Host Controller Driver (UCX) Status Matrix

> [中文](../../zh/status/sunxi_ehci.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_ehci/`](../../../drivers/sunxi_ehci/) |
| **Hardware ID / Binding** | `ACPI\RADXA321` |
| **Windows Setup Class** | USB (`{36fc9e60-c465-11cf-8056-444553540000}`) |
| **Driver Model** | KMDF + UCX 1.4 (handles Allwinner non-coherent DMA cache maintenance) |
| **Verification** | Radxa Cubie A7Z (verified with AIC8800 Wi-Fi/BT and USB peripherals) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| USB 2.0 Control, Bulk, Interrupt & Isochronous Transfers | ✅ | AIC8800 Wi-Fi & BT enumerate and transfer cleanly on A7Z with zero EHCI ETW errors |
| Companion Coordination with `sunxi_ohci` | ✅ | High-speed and full/low-speed handoff verified |

## Known Limitations & Notes

- Observed Wi-Fi drops on A7Z trace to third-party AIC8800 WLAN driver rather than EHCI.
