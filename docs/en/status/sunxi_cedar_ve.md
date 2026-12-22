# `sunxi_cedar_ve` — Cedar Video Engine Kernel Driver (VE / VE2) Status Matrix

> [中文](../../zh/status/sunxi_cedar_ve.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_cedar_ve/`](../../../drivers/sunxi_cedar_ve/) |
| **Hardware ID / Binding** | ACPI\RADXA900 (Decoder VE), ACPI\RADXA901 (Encoder VE2) |
| **Windows Setup Class** | MEDIA (`{4d36e96c-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | KMDF kernel driver (shared service for decoder & encoder) + system encoder MFT registration |
| **Verification** | Radxa Cubie A7Z & CM-A7 (Allwinner A733, verified on ARM64 + x86 WOW64) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| H.264 / HEVC (incl. Main 10) / VP8 / VP9 HW Decode | ✅ | Bit-exact vs FFmpeg reference; wired to D3D11 DXVA, D3D9 DXVA2, D3D12 & Vulkan |
| MPEG-1/2 / MJPEG / MPEG-4 Part 2 / H.263 / FLV1 / VC-1 Decode | 🟡 | Verified via HW MFT & DXVA (incl. VC-1 SP/MP/AP); minor chroma rounding residual on interlaced+qpel MPEG-4 |
| VE2 H.264 / HEVC / MJPEG HW Encode (up to 4K) | ✅ | Verified on ARM64 & x86; supports CQP, average bitrate, CBR with VUI/HRD/SEI, dynamic bitrate/GOP/mode switching & forced IDR |
| Zero-Copy Scattered GPU NV12 Texture Input (IOMMU) | ✅ | 720p/1080p/4K direct texture input & dual-slot read-only bitstream verified on both arches |
| 32-bit x86 (WOW64) System Encoder MFT | ✅ | Dual-view INF registration; byte-identical output between ARM64 and x86 |
| High-Resolution P-Frame Encode & Live Capture | 🚧 | Single-ref P-frames currently capped at `768×432`; 720p/1080p/4K use all-IDR; sustained 30 fps file transcode impacted by storage tail latency |

## Known Limitations & Notes

- Non-elevated users have write-only access to `RADXA901` (app encode path); diagnostic & writable-input mappings require admin/SYSTEM.
- HD (>768×432) inter-frame P-frame encoding and live camera capture are not yet board-verified.
