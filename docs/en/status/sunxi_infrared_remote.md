# `sunxi_infrared_remote` — Allwinner Infrared Receiver & Transmitter Driver (IR_RX / IR_TX) Status Matrix

> [中文](../../zh/status/sunxi_infrared_remote.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_infrared_remote/`](../../../drivers/sunxi_infrared_remote/) |
| **Hardware ID / Binding** | ACPI\RADXA610 (IR_RX), ACPI\RADXA611 (IR_TX) |
| **Windows Setup Class** | HIDClass (`{745a17a0-74d3-11d0-b6fe-00a0c90f57da}`) |
| **Driver Model** | KMDF HID remote minidriver (shared service for IR receive decode & IR transmit) |
| **Verification** | Radxa Cubie A7Z (IR_RX loaded; IR_TX built, awaiting external IR emitter LED) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| IR_RX Receive & Protocol Decode (`RADXA610`) | ✅ | Enumerated and running on A7Z |
| IR_TX Transmit (`RADXA611`) | 🚧 | Driver & `tools/ir-transmit.c` built; A7Z/CM-A7 lack onboard IR LED (requires external LED/scope on PH16) |

## Known Limitations & Notes

- IR_TX waveform not yet measured on a physical IR LED.
