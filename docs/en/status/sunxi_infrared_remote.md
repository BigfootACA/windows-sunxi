# `sunxi_infrared_remote` — Allwinner Infrared Receiver & Transmitter Driver (IR_RX / IR_TX) Status Matrix

> [中文](../../zh/status/sunxi_infrared_remote.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_infrared_remote/`](../../../drivers/sunxi_infrared_remote/) |
| **Hardware ID / Binding** | ACPI\RADXA610 (IR_RX), ACPI\RADXA611 (IR_TX) |
| **Windows Setup Class** | HIDClass (`{745a17a0-74d3-11d0-b6fe-00a0c90f57da}`) |
| **Driver Model** | KMDF HID remote minidriver (shared service for IR receive decode & IR transmit) |
| **Verification** | Radxa Cubie A7Z, CM-A7 & Cubie A7A (IR_RX loaded; IR_TX built, awaiting external IR emitter LED) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| IR_RX Receive & Protocol Decode (`RADXA610`) | ✅ | Enumerated and running on A7Z; `1.0.0.3` live-loaded (`Status=OK`, zero System Event Log errors) on CM-A7 (`oem16.inf`) and Cubie A7A (`oem136.inf`) |
| IR_TX Transmit (`RADXA611`) | 🚧 | Driver & `tools/ir-transmit.c` built; A7Z/CM-A7 lack onboard IR LED (requires external LED/scope on PH16) |

## Known Limitations & Notes

- IR_TX waveform not yet measured on a physical IR LED.

## IR_TX 1.0.0.3 (host verification only)

The fixed 12 MHz transmitter clock drives the carrier and the pulse timing.
The encoder compares the two adjacent legal carrier frequencies and selects
the closer one for the selected duty ratio. Each non-cyclic packet fits the
128-byte FIFO and ends low. The driver checks the idle and start thresholds
before writing any FIFO data.

The host suite sweeps 20-60 kHz, checks all 65,536 NEC address/command pairs
and exercises register failures, cancellation, stuck reset and idle timeout
using simulated MMIO. The inherited count-minus-one start threshold and the
physical output frequency and polarity still need scope verification.
See A733 User Manual v0.91, PDF pages 1929 and 1932-1938.
