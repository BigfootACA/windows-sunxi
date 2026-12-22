# `sunxi_urs_ext` — DWC3 USB Dual-Role (URS) Extension INF Package Status Matrix

> [中文](../../zh/status/sunxi_urs_ext.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_urs_ext/`](../../../drivers/sunxi_urs_ext/) |
| **Hardware ID / Binding** | `ACPI\RADXA301` |
| **Windows Setup Class** | Extension |
| **Driver Model** | INF-only extension package configuring inbox `urssynopsys.inf` (`RoleSwitchMode=3`) |
| **Verification** | Radxa Cubie A7Z (device-role HS enumeration verified on hardware) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| URS Function Role with `sunxi_usb_typec` | ✅ | Verified bringing up `ufxsynopsys` and enumerating `045e:0651` at HS on A7Z J4 |
| J4 Host Role & USB3 SuperSpeed | 🚧 | Pending Combo PHY USB3 SS and OTG host-role testing |

## Known Limitations & Notes

- INF-only extension; contains no driver binary.
