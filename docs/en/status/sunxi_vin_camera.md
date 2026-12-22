# `sunxi_vin_camera` — Allwinner VIN / MIPI CSI-2 Camera Driver Status Matrix

> [中文](../../zh/status/sunxi_vin_camera.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_vin_camera/`](../../../drivers/sunxi_vin_camera/) |
| **Hardware ID / Binding** | `ACPI\RADXA930` |
| **Windows Setup Class** | Camera (`{ca3e7ab9-b4c3-4ae6-8251-579ef933890f}`) |
| **Driver Model** | KMDF / AVStream camera capture driver (TRM-aligned DMA register table) |
| **Verification** | Build-only (not yet board-tested; requires IOMMU Instance 0 & board sensor ACPI) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| VIN / MIPI CSI-2 Framework & TRM DMA Register Map | 🟡 | Implemented and WDK build-verified; not yet tested on hardware |
| Firmware `RADXA930`, Sensor Driver & Live Capture | ⏳ | Base board DTS disables VIN/sensor nodes; requires physical CSI camera & IOMMU Instance 0 |
| CSIC ISP0 (RAW Processing & 3A) | ⏳ | Planned (requires register docs and live camera bring-up) |

## Known Limitations & Notes

- Build-only status; no live camera capture verified yet.
