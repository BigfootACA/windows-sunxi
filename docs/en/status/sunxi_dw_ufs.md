# `sunxi_dw_ufs` — DesignWare UFS Host Controller Driver (Boot Storage) Status Matrix

> [中文](../../zh/status/sunxi_dw_ufs.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_dw_ufs/`](../../../drivers/sunxi_dw_ufs/) |
| **Hardware ID / Binding** | `ACPI\RADXA200` |
| **Windows Setup Class** | SCSIAdapter (`{4d36e97b-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | Storport Miniport (boot-critical driver solving inbox `storufs.sys` non-coherent cache issue) |
| **Verification** | Radxa Cubie A7Z (boots and runs Windows 11 ARM64 from UFS) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| UFSHCI 2.x/3.x Host & Windows Boot Disk | ✅ | Installs and boots Windows 11 ARM64 reliably over HS-G3 Rate B 2-lane link on A7Z |
| TRIM / UNMAP & Throughput Tuning | 🚧 | TRIM verified and sequential write improved; 4K QD32 random write optimization ongoing |
| Crash Dump / Hibernate Path | ⏸️ | Embedded signing completed; A7Z UFS crash-dump write verification deferred |

## Known Limitations & Notes

- CM-A7 lacks UFS hardware; UFS verification is performed on A7Z.
