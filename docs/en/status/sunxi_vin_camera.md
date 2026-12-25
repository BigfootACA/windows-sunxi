# `sunxi_vin_camera` — Allwinner VIN / MIPI CSI-2 Camera Driver Status Matrix

> [中文](../../zh/status/sunxi_vin_camera.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_vin_camera/`](../../../drivers/sunxi_vin_camera/) |
| **Hardware ID / Binding** | `ACPI\RADXA930` (KMDF parent) + `SUNXI\VIN_AVSTREAM` (AVStream Windows Camera child PDO) |
| **Windows Setup Class** | Camera (`{ca3e7ab9-b4c3-4ae6-8251-579ef933890f}`) |
| **Driver Model** | KMDF VIN/MIPI/CSI/IMX214 capture driver + WDK AVStream (`ks.sys`) Windows Camera minidriver with ARM64 NEON + dynamic work-stealing Bayer10→NV12 software ISP & 3A |
| **Verification** | Radxa Cubie A7A + Radxa Camera 13MP (Sony IMX214) verified live (`1.0.0.11`): Windows Media Foundation across all 4 modes (`1080p30` 30.03 fps, `1080p60` 60.00 fps, `720p30` 30.03 fps, `4K` 20.41 fps, 0 dropped), KS image controls (AE/AWB/Brightness/Contrast/Saturation/Gain), 1080p/4K/13MP RAW10, and `sunxi_iommu` Instance 0 (`CSI`) scattered-page capture; host ASan/UBSan + QEMU ARM64 NEON bit-exact unit tests pass |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| VIN DMA Engine & 4-Slot Ring Capture (`vin_hw.c`, `cam_ring.c`) | ✅ | Verified live on Cubie A7A across `1920×1080` (10/10, 0 dropped, 33.3 ms), `3840×2160` 4K (5/5, 16.59 MB/frame), and `4208×3120` 13MP (3/3, 26.26 MB/frame) RAW10 |
| A733 MIPI1 Combo PHY + CSI1 Parser + Sony IMX214 (`mipi_csi_hw.c`, `imx214.c`) | ✅ | Verified live on Cubie A7A: SpbCx I2C3 + GpioClx probe (`0x0214`), 4-lane D-PHY RAW10 (`DT=0x2B`, `WC=2400/4800/5260`), CSI1 Parser lock across 1080p30 / 1080p60 / 4K / 13MP |
| Software Bayer10→NV12 ISP (ARM64 NEON + Work-Stealing) & 3A AE/AWB (`isp_bayer.c`, `isp_bayer_neon.c`, `isp_3a.c`) | ✅ | Verified live on Cubie A7A (`1.0.0.11`): sliding-window 1:1 demosaic/DPC NEON, division-free 3:2 downscale NEON (`1080p→720p`), and up to 6-worker atomic work-stealing; locked 60.00 fps (`±0.01 ms`) at `1080p60` and sensor-bound 20.41 fps at `4K` with clean color/3A and zero tile seams |
| Windows Camera AVStream Minidriver & KS Controls (`sunxi_cam_avstream.sys`, `cam_avs_props.c`) | ✅ | Verified live on Cubie A7A via Windows Media Foundation (`1.0.0.11`): 4-mode dynamic switching (`1920×1080@30` 30.03 fps, `1920×1080@60` 60.00 fps, `1280×720@30` 30.03 fps, `3840×2160@30` 20.41 fps, 0 dropped) + Exposure, Brightness, Contrast, Saturation, Auto/Manual WhiteBalance, and Gain controls |
| IOMMU Instance 0 (`CSI`) Zero-Copy Scattered Capture | ✅ | Verified live on Cubie A7A (`sunxi_iommu 1.0.0.9`, `Instance0Once=1`): `Iommu=1` across 1080p, 4K (~66 MB), 13MP (~105 MB), and Media Foundation 1080p NV12 (25/25 frames, zero faults, identical clean output) |
| Hardware CSIC ISP0 Acceleration | ⏳ | Multi-core NEON software ISP already sustains `1080p60` and sensor-max `4K20` in real time; hardware ISP0 offload planned as a follow-up power optimization |

## Known Limitations & Notes

- Live Windows Media Foundation 4-mode NV12 (`1080p30` / `1080p60` / `720p30` / `4K` with 3A AE/AWB and KS controls), `1080p`/`4K`/`13MP` RAW10 capture, and `sunxi_iommu` Instance 0 (`CSI`) scattered-page translation are all board-verified on Radxa Cubie A7A with Radxa Camera 13MP (IMX214).
- `sunxi_iommu` Instance 0 (`CSI`) currently requires `Parameters\Instance0 = 1` (or `Instance0Once = 1`) in `sunxi_iommu 1.0.0.9`; hardware CSIC ISP0 offload remains planned.
