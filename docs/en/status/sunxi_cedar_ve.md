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
| System Encoder MFT for x64 programs (emulated) | ✅ | The 64-bit encoder library is ARM64X since `22.0.0.117`; before that, x64 programs could not load the hardware encoder. Tested on the A7Z with H.264, HEVC and MJPEG at 720p and 1080p P frames with CBR: byte-identical output from ARM64, x64 and x86; on the CM-A7 and the Cubie A7A with H.264 at 720p, ARM64 and x64 identical |
| High-Resolution P-Frame Encode & Live Capture | ✅ | Single-ref P-frames up to `3840×2160`, verified at 540p, 720p, 1080p and 4K on the A7Z, and at 720p, 1080p and 4K on the CM-A7; live camera input verified on the Cubie A7A (IMX214): 1080p30 H.264 at 29.7 fps and HEVC at 29.4 fps; the software ISP takes CPU time, so 1080p60 records at 42 fps and 4K HEVC at 14 fps |

## Known Limitations & Notes

- A 3840×2160 H.264 picture takes about 31 ms (measured on the A7Z at 600 MHz), close to the rated limit of the engine (4096×2304@30). Players drop frames at 4K30; 1080p60 plays in real time.
- Non-elevated users have write-only access to `RADXA901` (app encode path); diagnostic & writable-input mappings require admin/SYSTEM. Up to `22.0.0.115` they could not open the encoder at all; fixed in `22.0.0.116` and verified on both boards.
- 4K P-frames are supported since `22.0.0.115` (needs the IOMMU; falls back to all-IDR when memory is short): on the A7Z an H.264 P picture takes about 29 ms of hardware time, and a 30 Mbps transcode averages about 44 dB luma PSNR (H.264 and HEVC, first 2 seconds). The longest 4K clip tested is 60 seconds, on the A7Z: 1799 frames, 43.85 dB mean and 39.72 dB lowest for HEVC, 43.77 and 41.24 dB for H.264. On the CM-A7 the 4K output of all five input paths matches the A7Z on both architectures (12 frames per run). 4K file transcoding is not real time: 60 seconds of 4K30 take 149 seconds to HEVC and 163 seconds to H.264 on the A7Z. Live camera capture is not yet board-verified. The longest continuous 1080p encode tested is a 40-second clip. `22.0.0.114` passes the 720p and 1080p CBR and P-frame tests on the CM-A7 (24 frames per run, identical output from all five input paths); longer encodes were only tested on the A7Z.
