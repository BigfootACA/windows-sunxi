# `sunxi_pep` — Allwinner Platform Power Engine Plugin (PoFx PEP) Status Matrix

> [中文](../../zh/status/sunxi_pep.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_pep/`](../../../drivers/sunxi_pep/) |
| **Hardware ID / Binding** | `ACPI\RADXA001` |
| **Windows Setup Class** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | WDM PoFx PEP (centralized clocks, resets, power domains, regulators & CPU/GPU/VE/DMC/NSI DVFS) |
| **Verification** | Radxa Cubie A7Z, CM-A7 & Cubie A7A (core runtime component, stress-tested on hardware) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| Clock, Reset, Power-Domain & Regulator Leasing | ✅ | Provides unified on-demand clock/power gating for GPU, VE, NPU, storage & peripherals with `DisableMask` rollback |
| CPU Cluster, GPU & VE Dynamic Frequency Scaling (DVFS) | ✅ | Supports A76/A55 clusters, PowerVR GPU & Cedar VE 600 MHz scaling with thermal zone integration |
| DRAM / DSU / NSI Dynamic Scaling (DMC DVFS) | 🚧 | 1-hour stress test & NSI scaling pass (idle polling cut ~74%); board power profiling in progress |
| NSI Bandwidth / QoS Control | 🟡 | Bus priorities are set by the firmware at hand-off; the driver takes no part. On the A7Z all 11 ports (display, e-ink, deinterlacer, G2D, three VE ports, ISP, CSI and both IOMMUs) now get the values of the device tree. Earlier firmware wrote only the two IOMMU ports and took the others for powered off. The gain under load is small: with the GPU busy, the 1080p encode engine time per frame drops by about 0.4%, and the GPU scores stay the same. Not yet written to UFS; CM-A7 / A7A not tested |

## Known Limitations & Notes

- PEP relies on firmware ACPI `_DSD` tables for OPP/PLL/domain topology.
- `21.9.5.737` (host-verified and board-verified on CM-A7 & Cubie A7A): hardens clock gate, DMC/VE policy, ACPI parser and DPM unregister paths, fixes PPM `STOP`/`START` reset and regulator lock ordering, tightens GPU/DMC/G2D/VE/NPU concurrency and `StartPep` rollback guards. Cold-booted cleanly on CM-A7 (`oem17.inf`, 6 ACPI thermal zones `42.5–47.5 °C`, live DVFS verified on both little and big clusters `55.1% → 100.0%` / `0.0% → 100.0%`) and Cubie A7A (`oem137.inf`, 6 thermal zones `28.8–32.5 °C`, CPU `2002 MHz`) with zero System Event Log errors.
