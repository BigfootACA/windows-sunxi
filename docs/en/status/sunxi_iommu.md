# `sunxi_iommu` — Allwinner IOMMU Page-Table & Address Translation Driver Status Matrix

> [中文](../../zh/status/sunxi_iommu.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_iommu/`](../../../drivers/sunxi_iommu/) |
| **Hardware ID / Binding** | `ACPI\RADXA030` |
| **Windows Setup Class** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | KMDF kernel infrastructure driver (provides IOVA mapping for DE352, Cedar VE, VE2, CSI) |
| **Verification** | Radxa Cubie A7Z & CM-A7 (primary instance verified for 4K scanout & zero-copy video) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| Primary IOMMU Instance (DE352 4K Scanout / Cursor / RTWB / VE Decode) | ✅ | Scattered physical pages zero-copy mapped with zero page faults across A7Z & CM-A7 |
| IOMMU Instance 0 (VE2 Encode / Camera CSI / ISP) | 🚧 | Verified VE2 master 3 scattered-page 4K transcode on A7Z; permanent enablement & CSI/ISP pending |

## Known Limitations & Notes

- Instance 0 is currently opt-in; warm-reboot and fallback handling remain in progress.
