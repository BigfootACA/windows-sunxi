# `sunxi_ohci` — Allwinner USB 1.1 OHCI Companion Controller Driver (UCX) Status Matrix

> [中文](../../zh/status/sunxi_ohci.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_ohci/`](../../../drivers/sunxi_ohci/) |
| **Hardware ID / Binding** | `ACPI\RADXA320` |
| **Windows Setup Class** | USB (`{36fc9e60-c465-11cf-8056-444553540000}`) |
| **Driver Model** | KMDF + UCX 1.4 (covers full/low-speed HID and isochronous endpoints) |
| **Verification** | Radxa Cubie A7Z (board-verified) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| OHCI Control, Bulk, Interrupt & Isochronous Endpoints | ✅ | Isochronous endpoint acceptance and LS/FS device enumeration verified on A7Z |

## Known Limitations & Notes

- Operates strictly as USB 1.1 companion controller to EHCI.
