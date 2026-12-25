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
| TRIM / UNMAP & Throughput Tuning | ✅ | TRIM verified; unbuffered file I/O on the A7Z (64 GB UFS, HS-G3B, two lanes): 1 MB sequential read `957 MB/s` (QD8), sequential write `175 MB/s`, 4K random read `50.9K IOPS`, 4K random write `22.8K IOPS` (QD32). Sequential write does not change with queue depth: the storage chip is the limit |
| Crash Dump / Hibernate Path | 🟡 | A7Z: a forced crash writes a minidump and a kernel dump (4 GB RAM, 706 MB `MEMORY.DMP`) to UFS and the board restarts by itself. Full dumps and hibernation are not tested |

## Known Limitations & Notes

- CM-A7 lacks UFS hardware; UFS verification is performed on A7Z.
