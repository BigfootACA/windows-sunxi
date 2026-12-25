# `sunxi_iommu` — Allwinner IOMMU Page-Table & Address Translation Driver Status Matrix

> [中文](../../zh/status/sunxi_iommu.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_iommu/`](../../../drivers/sunxi_iommu/) |
| **Hardware ID / Binding** | `ACPI\RADXA030` |
| **Windows Setup Class** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | KMDF kernel infrastructure driver (provides IOVA mapping for DE352, Cedar VE, VE2, CSI, ISP) |
| **Verification** | Radxa Cubie A7Z, CM-A7 & Cubie A7A (primary instance verified for 4K scanout & zero-copy video; instance 0 verified for VE2, CSI & ISP0) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| Primary IOMMU Instance (DE352 4K Scanout / Cursor / RTWB / VE Decode) | ✅ | Scattered physical pages zero-copy mapped with zero page faults across A7Z & CM-A7 |
| IOMMU Instance 0 (VE2 Encode / Camera CSI / ISP) | 🚧 | On by default for VE2 encoder (switches to scattered pages when contiguous memory is unavailable, byte-identical on A7Z), CSI (`1.0.0.10`, 1080p/4K/13 MP RAW10 & NV12 on A7A), and ISP (`1.0.0.11`, master 2 verified on A7A with hardware ISP0 across 1080p30/1080p60/4K and 10x start/stop with zero faults). Camera and encoder at the same time remain untested |

## Known Limitations & Notes

- On by default. Only an explicit `0` turns it off: a missing `Enable` value, or one of the wrong type as some offline installers write it, counts as on (since `1.0.0.10`). To turn it off, set `Enable` (DWORD) to `0` under `HKLM\SYSTEM\CurrentControlSet\Services\sunxi_iommu\Parameters` and restart; driver updates keep an existing value. With it off, the display, GPU and video drivers need physically contiguous memory: large buffers may fail to allocate, and video decoding falls back to copying.
- With `Enable` at `0`, setting `EnableOnce` to `1` turns it on for the next boot only.
- Since `1.0.0.11`, instance 0 serves the VE2 encoder, camera (CSI) and ISP (master 2) by default. Under the same registry key, `Instance0` = `0` refuses all three, and `Instance0` = `1` (or `Instance0Once` = `1` for the next boot only) permits them explicitly.
