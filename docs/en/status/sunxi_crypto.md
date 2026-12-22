# `sunxi_crypto` — Allwinner CE v2.3 Hardware Crypto Engine Driver Status Matrix

> [中文](../../zh/status/sunxi_crypto.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_crypto/`](../../../drivers/sunxi_crypto/) |
| **Hardware ID / Binding** | `ACPI\RADXAA00` |
| **Windows Setup Class** | SecurityAccelerator (`{268c95a1-edfe-11d3-95c3-0010dc4050a5}`) |
| **Driver Model** | KMDF hardware crypto driver (non-secure CE v5 descriptor DMA + private IOCTL) |
| **Verification** | Radxa Cubie A7Z (bound under `SecurityAccelerator` with private IOCTL crypto) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| Non-Secure CE Enumeration, AES/GCM & SHA Offload | ✅ | Loaded on A7Z with private IOCTL access (A733 lacks hardware RSA, honestly omitted) |
| Windows CNG / BCrypt System Provider Integration | ⏳ | Currently private IOCTL only; system CNG provider not implemented |

## Known Limitations & Notes

- Secure CE window and key slots remain owned by Secure World.
