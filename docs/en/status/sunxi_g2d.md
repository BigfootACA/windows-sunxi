# `sunxi_g2d` — Allwinner G2D 2D Graphics Accelerator Driver Status Matrix

> [中文](../../zh/status/sunxi_g2d.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_g2d/`](../../../drivers/sunxi_g2d/) |
| **Hardware ID / Binding** | `ACPI\RADXA910` |
| **Windows Setup Class** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | KMDF hardware accelerator driver (direct mixer/rotator programming + kernel client interface) |
| **Verification** | Radxa Cubie A7Z (board-verified) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| Rect Fill & Blit (BGRA8, RGB565) | ✅ | Verified on A7Z via `g2d-ioctl-test` |
| Alpha Blending & 90°/180°/270° Rotate/Flip | ✅ | Supports Porter-Duff blend modes and rotation/flip up to 4096 |
| Video Scale & CSC (NV12/NV21/YUYV → BGRA8/RGB565) | ✅ | BT.601/BT.709 verified across 276 VE-decoded frames (mean error 0.24–0.29) |
| RCQ Command Queue & Additional Planar YUV Formats | 🚧 | Currently uses direct register mode; RCQ batching not yet enabled |

## Known Limitations & Notes

- Desktop/video paths primarily use PowerVR GPU or DE352; G2D is invoked on demand.
