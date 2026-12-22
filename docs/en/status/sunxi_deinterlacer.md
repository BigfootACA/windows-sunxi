# `sunxi_deinterlacer` — Allwinner DI 3.x Hardware De-Interlacer Driver Status Matrix

> [中文](../../zh/status/sunxi_deinterlacer.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_deinterlacer/`](../../../drivers/sunxi_deinterlacer/) |
| **Hardware ID / Binding** | `ACPI\RADXA940` |
| **Windows Setup Class** | MEDIA (`{4d36e96c-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | KMDF hardware accelerator driver (kernel client interface + private IOCTL) |
| **Verification** | Radxa Cubie A7Z (verified standalone and integrated with `sunxi_gpu` D3D11 Video Processor) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| DI301 Weave / Bob / Motion-Adaptive / Static TNR | ✅ | Verified across 5 resolutions up to 2048×1280 (140 jobs, 0 timeouts, 0 static TNR error) |
| D3D11 `VideoProcessorBlt` Integration | ✅ | Verified both field orders with Bob fallback on missing refs; deferred motion buffers cut memory by 75% |
| YUV420P → NV12/NV21 Hardware Weave | 🟡 | Explicitly rejected before submission due to hardware timeout behavior |

## Known Limitations & Notes

- Primary hardware verification completed on A7Z.
