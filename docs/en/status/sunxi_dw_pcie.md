# `sunxi_dw_pcie` — Allwinner DesignWare PCIe Root Complex Driver Status Matrix

> [中文](../../zh/status/sunxi_dw_pcie.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_dw_pcie/`](../../../drivers/sunxi_dw_pcie/) |
| **Hardware ID / Binding** | `ACPI\RADXA150` |
| **Windows Setup Class** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | KMDF companion driver (firmware-first PCIe / MCFG initialization) |
| **Verification** | Build-only / reserved (CM-A7 NVMe runs via firmware ECAM/MCFG and inbox `pci.sys` + `stornvme.sys`) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| Firmware ECAM/MCFG PCIe Enumeration (incl. CM-A7 NVMe) | ✅ | Link initialized by `edk2-sunxi` and handed to inbox Windows `pci.sys` via standard ACPI PCI0 |
| `RADXA150` Windows-Side Companion Driver | 🟡 | Reserved; not activated on current boards |

## Known Limitations & Notes

- PCIe link training relies on firmware; runtime hotplug re-training is not implemented.
