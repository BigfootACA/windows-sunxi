# `sunxi_musb` — Allwinner Mentor MUSB OTG Dual-Role Controller Driver Status Matrix

> [中文](../../zh/status/sunxi_musb.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_musb/`](../../../drivers/sunxi_musb/) |
| **Hardware ID / Binding** | `ACPI\RADXA340`, `ACPI\RADXA341`, `ACPI\RADXA342`, `URS\SUNXI_MUSB_FUNCTION`, `URS\SUNXI_MUSB_HOST` |
| **Windows Setup Class** | USB (`{36fc9e60-c465-11cf-8056-444553540000}`) |
| **Driver Model** | KMDF + UrsCx (dual-role parent) + UCX (host child) + UFX (function child) |
| **Verification** | Implemented with host unit tests and build-verified; A7Z USB0 uses DWC3/KDNET so MUSB awaits target board |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| UrsCx Parent + UCX Host + UFX Function | 🟡 | Hardened register/FIFO/EP0/babble/IRQL/cancellation paths with expanded `test_musb_hw.c` unit tests; awaiting MUSB-based board verification |

## Known Limitations & Notes

- A733 uses DWC3 on USB0; full on-board role switching awaits a MUSB target.
