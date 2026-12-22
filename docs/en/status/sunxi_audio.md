# `sunxi_audio` — Allwinner Unified Audio Driver (HDMI / I2S / DMIC / SPDIF) Status Matrix

> [中文](../../zh/status/sunxi_audio.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_audio/`](../../../drivers/sunxi_audio/) |
| **Hardware ID / Binding** | `ACPI\RADXA700`, `ACPI\RADXA710`, `ACPI\RADXA720`, `ACPI\RADXA730` |
| **Windows Setup Class** | MEDIA (`{4d36e96c-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | PortCls / WaveRT audio miniport (DW HDMI Audio, I2S, DMIC & SPDIF) |
| **Verification** | Radxa Cubie A7Z (2 instances enumerated with `Status=OK`) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| DW HDMI Audio Output (`RADXA710`) | 🟡 | Hardware programming & PnP enumeration verified on A7Z; systematic end-to-end audio capture validation pending |
| I2S Audio Interface (`RADXA700`) | 🟡 | I2S hardware & DMA implemented and enumerated; analog/I2S codec playback/capture pending |
| DMIC & SPDIF (`RADXA720` / `RADXA730`) | 🟡 | Implemented in unified package; awaiting matching hardware interfaces |

## Known Limitations & Notes

- Device enumeration complete; long-duration A/V sync and multi-rate capture QA pending.
