# `sunxi_wireless_power` — Wireless Module (Wi-Fi + Bluetooth) Board Power & Reset Driver Status Matrix

> [中文](../../zh/status/sunxi_wireless_power.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_wireless_power/`](../../../drivers/sunxi_wireless_power/) |
| **Hardware ID / Binding** | `ACPI\RADXA410` |
| **Windows Setup Class** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | KMDF board power companion driver (regulators, enable GPIOs, LPO clock & power-cycle reset) |
| **Verification** | Radxa Cubie A7Z (FCU760K wireless power control verified on hardware) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| Wireless Module Power-Up Sequencing | ✅ | Reliably powers up the USB1 AIC8800 Wi-Fi + BT module on A7Z |
| User-Mode Power-Cycle Recovery IOCTL | ✅ | `IOCTL_SUNXI_WLAN_POWER_CYCLE` (SYSTEM and administrators only) and its tool `sunxi_wlan_cycle`, used many times on the A7Z: the tool disables the Wi-Fi function, cycles the module power and enables the function when the module is back; Wi-Fi then reconnects by itself. Use the tool rather than the IOCTL alone: that is a surprise removal of the module and has crashed a third-party Wi-Fi driver (`0x139`) |

## Known Limitations & Notes

- Verified on A7Z USB wireless module; SDIO/PCIe wake paths pending matching boards.
