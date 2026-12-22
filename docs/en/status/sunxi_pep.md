# `sunxi_pep` — Allwinner Platform Power Engine Plugin (PoFx PEP) Status Matrix

> [中文](../../zh/status/sunxi_pep.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_pep/`](../../../drivers/sunxi_pep/) |
| **Hardware ID / Binding** | `ACPI\RADXA001` |
| **Windows Setup Class** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | WDM PoFx PEP (centralized clocks, resets, power domains, regulators & CPU/GPU/VE/DMC/NSI DVFS) |
| **Verification** | Radxa Cubie A7Z & CM-A7 (core runtime component, stress-tested on hardware) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| Clock, Reset, Power-Domain & Regulator Leasing | ✅ | Provides unified on-demand clock/power gating for GPU, VE, NPU, storage & peripherals with `DisableMask` rollback |
| CPU Cluster, GPU & VE Dynamic Frequency Scaling (DVFS) | ✅ | Supports A76/A55 clusters, PowerVR GPU & Cedar VE 600 MHz scaling with thermal zone integration |
| DRAM / DSU / NSI Dynamic Scaling (DMC DVFS) | 🚧 | 1-hour stress test & NSI scaling pass (idle polling cut ~74%); board power profiling in progress |
| NSI Bandwidth / QoS Control | 🟡 | Implemented and build-verified; dedicated board tuning pending |

## Known Limitations & Notes

- PEP relies on firmware ACPI `_DSD` tables for OPP/PLL/domain topology.
