# windows-sunxi

> English | [中文](README.zh.md)

Windows on ARM64 drivers and user-mode graphics/multimedia stacks for Allwinner (`sunxi`) SoCs.

Companion UEFI/ACPI firmware: **[edk2-sunxi](https://github.com/BigfootACA/edk2-sunxi)** (generates ACPI tables and `_DSD` device properties from Linux Device Trees).

> [!WARNING]
> **Active Development**: These drivers are still under active development and are intended for bring-up, testing, and evaluation rather than production use. Features, INF definitions, and interfaces may change without notice, and prebuilt packages are test-signed only. Back up your data before deploying to hardware.

## Downloads

Automated rolling development builds are published on GitHub Releases:

- **Latest rolling dev build**: [GitHub Releases (`dev`)](https://github.com/BigfootACA/windows-sunxi/releases/tag/dev) (`windows-sunxi-arm64-drivers-<YY.MM.DD.NN>.7z` and `.sha256`)
- **All releases**: [GitHub Releases](https://github.com/BigfootACA/windows-sunxi/releases)

Each release archive includes test-signed ARM64 driver packages (`drivers/`), ARM64 + WOW64 x86 graphics/video UMDs, diagnostic probe tools (`tools/`), and the test signing certificate (`sunxi-test-signing.cer`).

For full device flashing and offline image creation instructions, see the **[Installation Guide](docs/en/install.md)**.

## Architecture & Design Principles

- **Bind to IP blocks, not SoCs**: Drivers match hardware IP blocks via ACPI `_HID` (`ACPI\RADXA000`–`ACPI\RADXAFFF`) and select IP revisions at runtime through `_DSD` `compatible` strings.
- **Two unified build targets (no per-board builds)**:
  - **A53 build** (`ARMv8.0`, Windows 10 2004+): runs across all supported families, including Cortex-A53 (`sun50i`).
  - **A55 build** (`ARMv8.2`, Windows 11 23H2+): default build for Cortex-A55 / A76 families (`sun55i`, `sun60i`, `sun65i`).
- **Dual-architecture user-mode graphics & video**: Full ARM64 + 32-bit x86 (WOW64) user-mode stacks for Direct3D 9/11/12, Vulkan 1.4, OpenGL 4.0, OpenCL 3.0, and Media Foundation hardware codecs.

## Target SoC Families

| Family | Representative SoCs | CPU | GPU | Bring-Up Status |
|---|---|---|---|---|
| **sun60i** (`sun60iw2`) | A733 / A735 / T736 | 2× A76 + 6× A55 | PowerVR BXM-4-64 MC1 | ✅ Primary bring-up (Radxa Cubie A7Z & CM-A7, Windows 11 ARM64) |
| **sun55i** (`sun55iw3`) | A523 / A527 / T527 | 8× A55 | Mali-G57 MC1 | 🚧 Planned (shared IP drivers ready for bring-up) |
| **sun65i** | A333 / A537 / T536 | A55-class | TBD | ⏳ Planned |
| **sun50i** (`sun50iw9`) | H616 / H618 | 4× A53 (ARMv8.0) | Mali-G31 MP2 | ⏳ Planned (A53 build, Win10 2004 – Win11 23H2) |

---

## Driver Status Matrix

Legend: ✅ Board-verified on A733 (A7Z / CM-A7) · 🚧 In progress / partially board-verified · 🟡 Build-only / hardware-gated · ⏸️ Paused

### Display & Graphics

| Driver | Hardware ID | Framework / Scope | Status | Details |
|---|---|---|---|---|
| [`sunxi_gpu`](drivers/sunxi_gpu/) | `ACPI\RADXA800` / `801` / `802` | WDDM 3.2 (6-node VidSch, 40-bit GpuMmu), DE352 4K30/TFBD/MPO3/HDR10/RTWB/AWonder, D3D12 FL12_0 (SM 6.5), D3D11 FL11_1, D3D9/DXVA2, Vulkan 1.4.348 (WSI zero-copy + Video Enc/Dec), OpenGL 4.0, OpenCL 3.0 (ARM64 + x86 WOW64) | ✅ | [Status Matrix](docs/en/status/sunxi_gpu.md) |

### Multimedia & AI Acceleration

| Driver | Hardware ID | Framework / Scope | Status | Details |
|---|---|---|---|---|
| [`sunxi_cedar_ve`](drivers/sunxi_cedar_ve/) | `ACPI\RADXA900` / `901` | KMDF Cedar VE hardware decode (H.264/HEVC/VP8/VP9/VC-1/MPEG/MJPEG) + VE2 hardware encode (H.264/HEVC/MJPEG up to 4K, ARM64 + x86) | 🚧 | [Status Matrix](docs/en/status/sunxi_cedar_ve.md) |
| [`sunxi_video_mft`](umd/sunxi_video_mft/) | System MFT (via GPU/VE INF) | Media Foundation HW decode & encode MFTs (ARM64 + x86 WOW64, zero-copy direct transcode) | ✅ | [Status Matrix](docs/en/status/sunxi_video_mft.md) |
| [`sunxi_vivante_npu`](drivers/sunxi_vivante_npu/) | `ACPI\RADXA920` | WDDM ComputeAccelerator + UMD12 GPUVA + ONNX Runtime EP / Windows ML (INT8/FP16/FP32, MobileNetV2 INT8) | 🚧 | [Status Matrix](docs/en/status/sunxi_vivante_npu.md) |
| [`sunxi_deinterlacer`](drivers/sunxi_deinterlacer/) | `ACPI\RADXA940` | KMDF DI 3.x de-interlacer & TNR, wired to D3D11 VideoProcessorBlt | ✅ | [Status Matrix](docs/en/status/sunxi_deinterlacer.md) |
| [`sunxi_g2d`](drivers/sunxi_g2d/) | `ACPI\RADXA910` | KMDF 2D graphics engine (fill/blit/blend/rotate/scale/CSC) | ✅ | [Status Matrix](docs/en/status/sunxi_g2d.md) |
| [`sunxi_vin_camera`](drivers/sunxi_vin_camera/) | `ACPI\RADXA930` | KMDF / AVStream VIN & MIPI CSI-2 camera driver (IMX214, optional ISP0/VIPP0 for 720p/1080p, 4K NEON, 13 MP RAW10, AE/AWB, IOMMU) | ✅ | [Status Matrix](docs/en/status/sunxi_vin_camera.md) |

### Power & Thermal

| Driver | Hardware ID | Framework / Scope | Status | Details |
|---|---|---|---|---|
| [`sunxi_pep`](drivers/sunxi_pep/) | `ACPI\RADXA001` | WDM PoFx PEP (clocks, resets, power domains, regulators, CPU/GPU/VE/DMC/NSI DVFS) | 🚧 | [Status Matrix](docs/en/status/sunxi_pep.md) |
| [`sunxi_axp_pmic`](drivers/sunxi_axp_pmic/) | `ACPI\RADXA500` | KMDF + SPB X-Powers AXP8191 regulator provider & IRQ dispatcher | ✅ | [Status Matrix](docs/en/status/sunxi_axp_pmic.md) |
| [`sunxi_axp_battery`](drivers/sunxi_axp_battery/) | `ACPI\RADXA502` | KMDF Battery class minidriver | 🟡 | [Status Matrix](docs/en/status/sunxi_axp_battery.md) |
| [`sunxi_thermal_sensor`](drivers/sunxi_thermal_sensor/) | `ACPI\RADXA510` / `512` | KMDF 5-channel THS sensor + 6 ACPI thermal zones (`_PSV`/`_CRT`) | ✅ | [Status Matrix](docs/en/status/sunxi_thermal_sensor.md) |
| [`sunxi_pwm_fan`](drivers/sunxi_pwm_fan/) | `ACPI\RADXA511` | KMDF PWM active cooling fan client | ✅ | [Status Matrix](docs/en/status/sunxi_pwm_fan.md) |

### Storage

| Driver | Hardware ID | Framework / Scope | Status | Details |
|---|---|---|---|---|
| [`sunxi_dw_ufs`](drivers/sunxi_dw_ufs/) | `ACPI\RADXA200` | Storport miniport for DesignWare UFSHCI (Windows 11 boot storage, TRIM) | 🚧 | [Status Matrix](docs/en/status/sunxi_dw_ufs.md) |
| [`sunxi_mmc`](drivers/sunxi_mmc/) | `ACPI\RADXA210` | sdport miniport for SD/MMC/SDIO (boot, hotplug; 1.8 V UHS-I/HS200 tuning ongoing) | 🚧 | [Status Matrix](docs/en/status/sunxi_mmc.md) |

### Bus & SoC Peripherals

| Driver | Hardware ID | Framework / Scope | Status | Details |
|---|---|---|---|---|
| [`sunxi_gpio`](drivers/sunxi_gpio/) | `ACPI\RADXA100` | KMDF + GpioClx pin controller & GPIO (NCAT2) | ✅ | [Status Matrix](docs/en/status/sunxi_gpio.md) |
| [`sunxi_i2c`](drivers/sunxi_i2c/) | `ACPI\RADXA110` | KMDF + SpbCx TWI I2C master (`v101`) | ✅ | [Status Matrix](docs/en/status/sunxi_i2c.md) |
| [`sunxi_uart`](drivers/sunxi_uart/) | `ACPI\RADXA120` | KMDF + SerCx2 DesignWare APB UART | ✅ | [Status Matrix](docs/en/status/sunxi_uart.md) |
| [`sunxi_pwm`](drivers/sunxi_pwm/) | `ACPI\RADXA130` | KMDF PWM controller (`v203`/`v204`, `IOCTL_PWM_*`) | ✅ | [Status Matrix](docs/en/status/sunxi_pwm.md) |
| [`sunxi_gpadc`](drivers/sunxi_gpadc/) | `ACPI\RADXA170` | KMDF GPADC v101 multi-channel ADC | ✅ | [Status Matrix](docs/en/status/sunxi_gpadc.md) |
| [`sunxi_dma`](drivers/sunxi_dma/) | `ACPI\RADXA140` | Windows HAL extension (`HalExtSunxiDma.dll`, CSRT) | 🟡 | [Status Matrix](docs/en/status/sunxi_dma.md) |
| [`sunxi_dw_pcie`](drivers/sunxi_dw_pcie/) | `ACPI\RADXA150` | Reserved PCIe companion (live NVMe runs via firmware ECAM + inbox `pci.sys`) | 🟡 | [Status Matrix](docs/en/status/sunxi_dw_pcie.md) |
| [`sunxi_spi`](drivers/sunxi_spi/) | `ACPI\RADXA160` | KMDF + SpbCx SPI master (PIO) | 🟡 | [Status Matrix](docs/en/status/sunxi_spi.md) |

### USB

| Driver | Hardware ID | Framework / Scope | Status | Details |
|---|---|---|---|---|
| [`sunxi_usb_typec`](drivers/sunxi_usb_typec/) | `ACPI\RADXA310` | KMDF + UcmTcpciCx Type-C controller & DP Alt provider | 🚧 | [Status Matrix](docs/en/status/sunxi_usb_typec.md) |
| [`sunxi_ehci`](drivers/sunxi_ehci/) | `ACPI\RADXA321` | KMDF + UCX 1.4 USB 2.0 EHCI host (non-coherent DMA safe) | ✅ | [Status Matrix](docs/en/status/sunxi_ehci.md) |
| [`sunxi_ohci`](drivers/sunxi_ohci/) | `ACPI\RADXA320` | KMDF + UCX 1.4 USB 1.1 OHCI companion host | ✅ | [Status Matrix](docs/en/status/sunxi_ohci.md) |
| [`sunxi_urs_ext`](drivers/sunxi_urs_ext/) | `ACPI\RADXA301` | INF extension configuring inbox DWC3 URS dual-role switching | ✅ | [Status Matrix](docs/en/status/sunxi_urs_ext.md) |
| [`sunxi_musb`](drivers/sunxi_musb/) | `ACPI\RADXA340`–`342` | KMDF + UrsCx/UCX/UFX Mentor MUSB OTG controller | 🟡 | [Status Matrix](docs/en/status/sunxi_musb.md) |
| [`sunxi_usb_role_switch`](drivers/sunxi_usb_role_switch/) | `ACPI\RADXA330` | KMDF + UrsCx dual-role switch for non-TCPC boards | 🟡 | [Status Matrix](docs/en/status/sunxi_usb_role_switch.md) |

### Network

| Driver | Hardware ID | Framework / Scope | Status | Details |
|---|---|---|---|---|
| [`sunxi_wireless_power`](drivers/sunxi_wireless_power/) | `ACPI\RADXA410` | KMDF wireless module (Wi-Fi + BT) power & reset controller | ✅ | [Status Matrix](docs/en/status/sunxi_wireless_power.md) |
| [`sunxi_gmac`](drivers/sunxi_gmac/) | `ACPI\RADXA400` | KMDF + NDIS 6.x DesignWare GMAC Ethernet miniport | 🟡 | [Status Matrix](docs/en/status/sunxi_gmac.md) |
| [`aicsemi_aic8800`](drivers/aicsemi_aic8800/) | `USB\VID_A69C&PID_8D80`/`8D81` | Open-source AICSemi AIC8800 USB firmware loader & WiFiCx wireless driver (Wi-Fi 5 board-verified) | 🚧 | [Status Matrix](docs/en/status/aicsemi_aic8800.md) |

### Audio, Input & Misc

| Driver | Hardware ID | Framework / Scope | Status | Details |
|---|---|---|---|---|
| [`sunxi_audio`](drivers/sunxi_audio/) | `ACPI\RADXA700`–`730` | PortCls / WaveRT audio (HDMI, I2S, DMIC, SPDIF) | 🟡 | [Status Matrix](docs/en/status/sunxi_audio.md) |
| [`sunxi_axp_power_key`](drivers/sunxi_axp_power_key/) | `ACPI\RADXA501` | KMDF HID power button minidriver | ✅ | [Status Matrix](docs/en/status/sunxi_axp_power_key.md) |
| [`sunxi_adc_keys`](drivers/sunxi_adc_keys/) | `ACPI\RADXA600` | KMDF HID LRADC analog key minidriver | ✅ | [Status Matrix](docs/en/status/sunxi_adc_keys.md) |
| [`sunxi_gt911_touch`](drivers/sunxi_gt911_touch/) | `ACPI\RADXA630` | KMDF HID Goodix GT911 5-point I2C touchscreen minidriver | ✅ | [Status Matrix](docs/en/status/sunxi_gt911_touch.md) |
| [`sunxi_infrared_remote`](drivers/sunxi_infrared_remote/) | `ACPI\RADXA610` / `611` | KMDF HID IR receiver (verified) & IR transmitter (built) | 🚧 | [Status Matrix](docs/en/status/sunxi_infrared_remote.md) |
| [`sunxi_leds`](drivers/sunxi_leds/) | `ACPI\RADXA620` | KMDF onboard GPIO LEDs driver | ✅ | [Status Matrix](docs/en/status/sunxi_leds.md) |
| [`sunxi_rgb_led`](drivers/sunxi_rgb_led/) | `ACPI\RADXA621` | KMDF addressable RGB LEDC controller | 🟡 | [Status Matrix](docs/en/status/sunxi_rgb_led.md) |

### Security, System & Debug

| Driver | Hardware ID | Framework / Scope | Status | Details |
|---|---|---|---|---|
| [`sunxi_optee`](drivers/sunxi_optee/) | `ACPI\RADXA040` | KMDF OP-TEE SMC client (fTPM + StMM UEFI NV variables) | ✅ | [Status Matrix](docs/en/status/sunxi_optee.md) |
| [`sunxi_crypto`](drivers/sunxi_crypto/) | `ACPI\RADXAA00` | KMDF CE v2.3 hardware crypto (AES/GCM/SHA private IOCTL) | ✅ | [Status Matrix](docs/en/status/sunxi_crypto.md) |
| [`sunxi_iommu`](drivers/sunxi_iommu/) | `ACPI\RADXA030` | KMDF IOMMU page-table manager (primary live; Instance 0 partial) | 🚧 | [Status Matrix](docs/en/status/sunxi_iommu.md) |
| [`sunxi_watchdog`](drivers/sunxi_watchdog/) | `ACPI\RADXA020` | KMDF system-hang watchdog (`wdt-v103`) | ✅ | [Status Matrix](docs/en/status/sunxi_watchdog.md) |
| [`sunxi_msgbox`](drivers/sunxi_msgbox/) | `ACPI\RADXA010` | KMDF inter-processor mailbox (reserved; SCP owned by PSCI) | 🟡 | [Status Matrix](docs/en/status/sunxi_msgbox.md) |
| [`sunxi_debugport`](drivers/sunxi_debugport/) | `ACPI\RADXA300`, `ACPI\HISI0031` | INF-only null-service placeholder for KDNET/SPCR debug ports | ✅ | [Status Matrix](docs/en/status/sunxi_debugport.md) |

---

## Repository Layout

```text
docs/                 Documentation and per-driver status matrices (en / zh)
lib/
  sunxi_common/       Shared ACPI _DSD parsing, register helpers, clocks/resets, logging
  optee_rawfs/        OP-TEE raw partition filesystem support for StMM UEFI variables
drivers/              Kernel-mode & device driver sources (flat layout)
umd/                  Standalone user-mode components (e.g., Media Foundation video MFTs)
external/             Submodules / third-party shader & Mesa stacks (mesa, dxbc-spirv, dxil-spirv)
patches/              Submodule patches applied by tools/apply-patches.{sh,ps1}
props/                Shared MSBuild / WDK property sheets
tools/                Build, packaging, test-signing, hardware probes, and trace analyzers
tests/                Hardware verification & regression suites (gpu, video, system, sunxi_kmdf_smoke)
windows-sunxi.sln     Visual Studio / WDK solution for kernel drivers & WDK UMDs
```

## Building

1. **Kernel drivers & WDK user-mode DLLs** (Windows x64 host with Visual Studio + Windows Driver Kit):
   - Build via `windows-sunxi.sln` or `tools/build.ps1` (supports ARM64 and Win32 for WOW64 UMD targets).
   - `sunxi_gpu.vcxproj` automatically downloads PowerVR firmware (`rogue_36.56.104.183_v1.fw`, SHA-256 verified) from Imagination's upstream `linux-firmware` repository via `tools/fetch-powervr-fw.ps1` during build (or run `tools/fetch-powervr-fw.sh` on Linux; override via `POWERVR_FW_URL` or skip with `/p:SkipPowerVrFwFetch=true`).
   - Enable test signing on the target board (`bcdedit /set testsigning on`) and sign packages with `tools/test-sign.ps1`.
2. **Mesa-based graphics UMDs** (Linux cross-build via LLVM-MinGW):
   - ARM64 UMDs (`sunxi_gpu_umd.dll`, `sunxi_gpu_wgl.dll`, `vulkan_powervr_mesa.dll`, `sunxi_gpu_opencl.dll`): `tools/mesa-g1-arm64.sh`
   - 64-bit UMDs as ARM64X (for ARM64 and emulated x64 programs, including D3D12 and the video MFT; run the step above first): `tools/mesa-g1-arm64x.sh`
   - 32-bit x86 WOW64 UMDs: `tools/mesa-g1-x86.sh`
   - 32-bit x86 Video MFT: `tools/build-video-mft-x86.sh`

## License

The Allwinner (`sunxi`) Windows drivers and `lib/sunxi_common` in this repository are licensed under **[GNU General Public License v2.0 or later (`GPL-2.0-or-later`)](LICENSE)**, except where a file or subdirectory explicitly specifies another license:

- **UAPI headers shared with user-mode stacks** (e.g., `sunxi_gpu_uapi.h`, `sunxi_ve_gpu_input.h`): dual-licensed `GPL-2.0-or-later OR MIT`.
- **Per-component / third-party exceptions**:
  - `drivers/sunxi_usb_typec/`: MIT (Microsoft WDK UcmTcpciCx sample derivative; see `LICENSE` in directory).
  - `drivers/sunxi_gpu/firmware/`: Imagination Technologies firmware license (`LICENSE.powervr`).
  - `drivers/sunxi_vivante_npu/winml_ep/ort/`: MIT (Microsoft ONNX Runtime C API headers).
  - `lib/optee_rawfs/`: `BSD-2-Clause-Patent`.
  - `external/` (`mesa`, `dxbc-spirv`, `dxil-spirv`): remain under their respective upstream licenses (MIT / Apache-2.0 / Zlib).
