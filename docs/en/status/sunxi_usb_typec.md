# `sunxi_usb_typec` — USB Type-C Port Controller Driver (TCPCI / UCM) Status Matrix

> [中文](../../zh/status/sunxi_usb_typec.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_usb_typec/`](../../../drivers/sunxi_usb_typec/) |
| **Hardware ID / Binding** | `ACPI\RADXA310` |
| **Windows Setup Class** | UCM (`{e6f1aa1c-7f3b-4473-b2e8-c97d8ac71d53}`) |
| **Driver Model** | KMDF + UcmTcpciCx client (ET7304 TCPC + DP Alt Mode negotiation) |
| **Verification** | Radxa Cubie A7Z (attach/detach, orientation, role & DP Alt phase 1 verified on hardware) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| UCM Class & Type-C Attach/Detach/Orientation | ✅ | Verified on A7Z; device-role USB2 HS enumeration verified with `sunxi_urs_ext` |
| DP Alt Mode Negotiation Provider | ✅ | Phase-1 Type-C DP Alt provider verified on A7Z |
| USB3 SuperSpeed Combo PHY & Host Role | 🚧 | Currently enumerates at USB2 HS under Windows; USB3 SS link and OTG host-role testing in progress |

## Known Limitations & Notes

- End-to-end USB-C DP video output and USB3 SuperSpeed link debugging remain in progress.
- `13.46.21.606` (host-verified with C/Python tests and ARM64 WDK `10.0.28000.0` build; A7Z Type-C hardware re-verification pending): extracts portable `tcpci_logic` and `dp_alt_logic`, hardens I2C recovery, async bounds, VBUS rollback, global PLDR reset budget, `ALERT_MASK`/`FAULT` W1C gating, and DP orientation handling.
