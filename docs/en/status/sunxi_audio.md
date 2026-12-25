# `sunxi_audio` — Allwinner Unified Audio Driver (HDMI / I2S / DMIC / SPDIF) Status Matrix

> [中文](../../zh/status/sunxi_audio.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_audio/`](../../../drivers/sunxi_audio/) |
| **Hardware ID / Binding** | `ACPI\RADXA700`, `ACPI\RADXA710`, `ACPI\RADXA720`, `ACPI\RADXA730` |
| **Windows Setup Class** | MEDIA (`{4d36e96c-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | ACX 1.1 / WaveRT audio driver (DW HDMI Audio, I2S, DMIC & SPDIF) |
| **Verification** | Radxa CM-A7 (`24.1.0.13`: `sunxi_gpu` HDMI audio binding, hotplug/ELD, live GPU restart sync-detach, mute, and WASAPI shared/exclusive 48 / 96 / 192 kHz 16-bit & 24/32-bit playback verified with 0.9985–0.9998× DMA clock lock); Radxa Cubie A7Z (PnP enumeration `Status=OK`) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| DW HDMI Audio Output (`RADXA710` + `RADXA700\3`) | ✅ | Wired to `sunxi_gpu` HDMI audio provider (PnP interface + `\Callback\SunxiHdmiAudio` + EDID/ELD sync + `ACXJACK`/`ACXMUTE`); verified on CM-A7 (`24.1.0.13` + GPU `1.0.0.700`) with event-driven WASAPI exclusive 48 / 96 / 192 kHz (16/16-bit & 24/32-bit, 0.9985–0.9998× clock lock), `ConfigureAudio`, and `SetAudioMute` |
| I2S Audio Interface (`RADXA700`) | 🟡 | I2S WaveRT render path (`SunxiI2sRender`) verified on CM-A7 via HDMI Hub; external analog/I2S codec playback/capture pending hardware |
| DMIC & SPDIF (`RADXA720` / `RADXA730`) | 🟡 | Implemented in unified package; awaiting matching hardware interfaces |

## Known Limitations & Notes

- HDMI audio endpoint verified on CM-A7 across 48 / 96 / 192 kHz (16-bit and 24-in-32-bit) event-driven WASAPI exclusive playback with real-time I2S3 DMA + DW-HDMI ACR clock lock; long-duration A/V sync capture QA and external I2S/DMIC/SPDIF hardware validation remain pending.
