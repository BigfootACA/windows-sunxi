# `sunxi_usb_role_switch` — Generic USB Dual-Role Switch Driver (Non-TCPC Boards) Status Matrix

> [中文](../../zh/status/sunxi_usb_role_switch.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_usb_role_switch/`](../../../drivers/sunxi_usb_role_switch/) |
| **Hardware ID / Binding** | `ACPI\RADXA330` |
| **Windows Setup Class** | USB (`{36fc9e60-c465-11cf-8056-444553540000}`) |
| **Driver Model** | KMDF + UrsCx client (for non-TCPC GPIO/ID-pin boards) |
| **Verification** | Build-only (A7Z uses TCPC `sunxi_usb_typec`) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| UrsCx Dual-Role Switch Framework | 🟡 | Build-verified; awaiting non-TCPC hardware |

## Known Limitations & Notes

- Not yet board-tested on a non-TCPC platform.
