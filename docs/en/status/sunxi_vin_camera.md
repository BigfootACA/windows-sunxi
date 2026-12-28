# `sunxi_vin_camera` camera driver

> [中文](../../zh/status/sunxi_vin_camera.md) | English · [Repository overview](../../../README.md)

The [KMDF parent](../../../drivers/sunxi_vin_camera/), `ACPI\RADXA930`, manages the IMX214, MIPI CSI-2, ISP0, VIPP0 and DMA. Its AVStream child, `SUNXI\VIN_AVSTREAM`, supplies progressive NV12 in the Windows Camera setup class. Install both drivers together with the same INF.

## A7A measurements

Camera driver `1.0.0.22` was tested with a Radxa Cubie A7A, Radxa Camera 13MP (Sony IMX214) and `sunxi_iommu 1.0.0.11`. The table shows native Media Foundation capture with `UseHwIsp=1`. CPU figures include the test application and other system activity.

| Requested mode | Active path | FPS | System CPU | DMA bytes per frame | Frames |
|---|---|---:|---:|---:|---:|
| 1080p30 | ISP0 + VIPP0 | 30.03 | 5.25% | 3,110,400 | 600 |
| 1080p60 | ISP0 + VIPP0 | 60.00 | 9.47% | 3,110,400 | 1200 |
| 720p30 | ISP0 + VIPP0 | 30.03 | 3.51% | 1,382,400 | 600 |
| 3840×2160 | RAW10 + software ISP | 20.41 | 63.54% | 16,588,800 | 1200 |

- The ISP602 size register reads `0x42243328`. Its packed decimal fields indicate a single-channel input limit of 3328 pixels across. Feeding the 3840-wide stream to that channel corrupted roughly 512 columns on the right. The driver checks the sensor size before scaling and selects full-width RAW10 with the NEON software ISP when needed. This preserves the field of view.
- For compatibility, applications can still negotiate 4K at 30 fps. The IMX214 uses 3130 lines at 15.65 microseconds per line, or about 20.41 fps. AVStream reports DMA timestamps and the actual sensor frame duration.
- The 13 MP mode is available only for raw capture. A run of 24 frames at 4208×3120 RAW10 had no drops. All pixels matched the expected values in eight frames at each of two solid sensor levels.

## Processing paths

- ISP0 applies black level correction, demosaicing, white balance and an sRGB transfer curve. VIPP0 produces NV12 and optionally scales to 720p. The parameter load interrupt switches white balance pages. Automatic white balance waits for gains to settle and inverts the color matrix, transfer curve and applied gains. Auto exposure meters the image before any user adjustments. Brightness, contrast and saturation are applied as the driver copies NV12 from the DMA slot into the KS sample. This path still performs one frame copy.
- The software ISP retains defect pixel correction, lens shading compensation, a color matrix and sharpening. The NEON kernels share neighborhood sums during demosaicing and use fixed-point gain multiplication. Gains outside the vector range use full-width scalar arithmetic. All 30,476,448 output bytes across 3,552 cases matched the scalar reference. Hardware lens calibration, defect pixel correction and multichannel 4K remain open. The sensor test pattern checks the transfer curve and primary color channels. Real lighting and lens measurements are still needed for color calibration.
- VIN notifies AVStream after DMA completion. If no frame is ready, the callback keeps the output buffer pending and returns. Stop unregisters notifications and drains frame references before shutting down DMA, scaler, ISP, CSI, MIPI and the sensor. ETW shows IOMMU instance 0 translation switching on and off for CSI master 1 and ISP master 2.
- Set the `UseHwIsp` DWORD under `HKLM\SYSTEM\CurrentControlSet\Services\sunxi_vin_camera\Parameters`. Missing or `0` selects software. A value of `1` prefers hardware. Reopen the stream after changing it. The driver uses software if the required resources or the ISP parameter interrupt are unavailable.

## Encoder integration

VE2 `22.0.0.117` used intra-only encoding and an in-memory MP4 sink. Measured from the timestamps of samples submitted to the encoder, H.264 and HEVC both reached 30.03 fps at 1080p30. At 1080p60 they reached 55.03 and 53.55 fps respectively. At 4K they reached 15.28 and 16.09 fps. All seven MP4 sample counts matched the submitted frame counts. Under load, the application can skip camera frames. Queuing and finalization also affect throughput.

## Reproduce

Run `python3 tests/system/test-camera-isp.py --arm64 --sanitize` from the repository root. The ARM64 comparison requires cross GCC and `qemu-aarch64`.

Build the [capture tester](../../../tests/video/camera-isp-test.cpp) from an ARM64 developer command prompt. Close other camera clients and run the following on A7A with `UseHwIsp=1`.

```bat
cl /std:c++17 /EHsc /O2 /W4 /WX tests\video\camera-isp-test.cpp
camera-isp-test all 900 hybrid
camera-isp-test chart 8 hybrid
camera-isp-test controls-all 12 hybrid
camera-isp-test exposure 8 hybrid
camera-isp-test raw13
```

`hybrid` requires hardware for the first three modes and RAW10 for 4K. Use `sw` to require software on all modes. The tester leaves the registry alone and saves no frames. The last four checks require write access to the camera controller. They temporarily enable the sensor test pattern and verify restoration by reading it back. Continuous capture reports timestamp intervals above 1.5 times the nominal period as `gaps`.

See the Radxa BSP [ISP600 register definitions](https://github.com/radxa/allwinner-bsp/blob/65cfe558f1b1fee58e1f128378b98e3ac206500f/drivers/vin/vin-isp/isp600/isp600_reg_cfg.h) and [DMA140 startup sequence](https://github.com/radxa/allwinner-bsp/blob/65cfe558f1b1fee58e1f128378b98e3ac206500f/drivers/vin/vin-video/vin_video.c).
