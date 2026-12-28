# windows-sunxi

> [English](README.md) | 中文

面向全志（Allwinner / `sunxi`）SoC 的 Windows on ARM64 内核驱动与用户态图形/多媒体驱动栈。

配套 UEFI / ACPI 固件：**[edk2-sunxi](https://github.com/BigfootACA/edk2-sunxi)**（从 Linux Device Tree 自动生成 ACPI 表与 `_DSD` 属性）。

> [!WARNING]
> **正在积极开发中**：本仓库驱动仍处于持续开发与完善阶段，仅面向硬件适配、调试与功能评估，尚不建议用于生产环境。驱动能力、INF 配置与内部接口可能随时调整，且预构建包仅使用测试签名证书签发；在实机部署前请务必备份重要数据。

## 下载

每次提交会自动通过 GitHub Actions 构建并发布滚动开发版驱动包：

- **最新滚动开发版**：[GitHub Releases (`dev`)](https://github.com/BigfootACA/windows-sunxi/releases/tag/dev)（含 `windows-sunxi-arm64-drivers-<YY.MM.DD.NN>.7z` 与 `.sha256` 校验文件）
- **全部发布版本**：[GitHub Releases](https://github.com/BigfootACA/windows-sunxi/releases)

发布压缩包内包含经测试签名的 ARM64 驱动包（`drivers/`）、ARM64 + WOW64 x86 图形与视频用户态栈、硬件探针工具（`tools/`）以及测试签名证书（`sunxi-test-signing.cer`）。

完整的线刷与离线制作镜像安装步骤请参阅 **[安装指南](docs/zh/install.md)**。

## 架构与设计原则

- **按 IP 块而非 SoC 绑定**：驱动通过 ACPI `_HID`（`ACPI\RADXA000`–`ACPI\RADXAFFF`）绑定硬件 IP 模块，并在运行期根据 `_DSD` 中的 `compatible` 字符串选择 IP 变体。
- **双档统一构建（不做按板/按 SoC 定制分支）**：
  - **A53 档**（`ARMv8.0`，Windows 10 2004+）：覆盖全部目标家族，包含 Cortex-A53（`sun50i`）。
  - **A55 档**（`ARMv8.2`，Windows 11 23H2+）：面向 Cortex-A55 / A76 家族（`sun55i`、`sun60i`、`sun65i`）的默认发布档。
- **双架构用户态图形与视频栈**：同时提供原生 ARM64 与 32 位 x86（WOW64）用户态组件，覆盖 Direct3D 9/11/12、Vulkan 1.4、OpenGL 4.0、OpenCL 3.0 与 Media Foundation 硬件编解码。

## 支持的 SoC 家族

| 家族 | 代表 SoC | CPU | GPU | 适配进度 |
|---|---|---|---|---|
| **sun60i**（`sun60iw2`） | A733 / A735 / T736 | 2× A76 + 6× A55 | PowerVR BXM-4-64 MC1 | ✅ 主力验证平台（Radxa Cubie A7Z & CM-A7，Windows 11 ARM64） |
| **sun55i**（`sun55iw3`） | A523 / A527 / T527 | 8× A55 | Mali-G57 MC1 | 🚧 规划中（共享 IP 驱动架构已就绪） |
| **sun65i** | A333 / A537 / T536 | A55 级 | 待确认 | ⏳ 规划中 |
| **sun50i**（`sun50iw9`） | H616 / H618 | 4× A53（ARMv8.0） | Mali-G31 MP2 | ⏳ 规划中（仅 A53 档，Win10 2004 – Win11 23H2） |

---

## 驱动状态总表（Status Matrix）

状态图例：✅ 已在 A733（A7Z / CM-A7）实机验证 · 🚧 进行中 / 部分实机验证 · 🟡 仅构建 / 受硬件条件限制 · ⏸️ 已暂停

### 显示与 GPU

| 驱动 | 硬件 ID | 驱动模型与核心能力 | 状态 | 详细子矩阵 |
|---|---|---|---|---|
| [`sunxi_gpu`](drivers/sunxi_gpu/) | `ACPI\RADXA800` / `801` / `802` | Full WDDM 3.2（6 节点 VidSch、40-bit GpuMmu）、DE352 4K30/TFBD/MPO3/HDR10/RTWB/AWonder、D3D12 FL12_0（SM 6.5）、D3D11 FL11_1、D3D9/DXVA2、Vulkan 1.4.348（零拷贝 WSI + 视频编解码）、OpenGL 4.0、OpenCL 3.0（ARM64 + x86 WOW64） | ✅ | [详细状态](docs/zh/status/sunxi_gpu.md) |

### 多媒体与 AI 加速

| 驱动 | 硬件 ID | 驱动模型与核心能力 | 状态 | 详细子矩阵 |
|---|---|---|---|---|
| [`sunxi_cedar_ve`](drivers/sunxi_cedar_ve/) | `ACPI\RADXA900` / `901` | KMDF Cedar VE 硬件解码（H.264/HEVC/VP8/VP9/VC-1/MPEG/MJPEG）+ VE2 硬件编码（H.264/HEVC/MJPEG 最高 4K，ARM64 + x86） | 🚧 | [详细状态](docs/zh/status/sunxi_cedar_ve.md) |
| [`sunxi_video_mft`](umd/sunxi_video_mft/) | 系统 MFT（随 GPU/VE INF 注册） | Media Foundation 硬件解码与编码 MFT（ARM64 + x86 WOW64，支持显式零拷贝直连转码） | ✅ | [详细状态](docs/zh/status/sunxi_video_mft.md) |
| [`sunxi_vivante_npu`](drivers/sunxi_vivante_npu/) | `ACPI\RADXA920` | WDDM ComputeAccelerator + UMD12 GPUVA + ONNX Runtime EP / Windows ML（INT8/FP16/FP32，MobileNetV2 INT8） | 🚧 | [详细状态](docs/zh/status/sunxi_vivante_npu.md) |
| [`sunxi_deinterlacer`](drivers/sunxi_deinterlacer/) | `ACPI\RADXA940` | KMDF DI 3.x 硬件去交错与 TNR，联动 D3D11 VideoProcessorBlt | ✅ | [详细状态](docs/zh/status/sunxi_deinterlacer.md) |
| [`sunxi_g2d`](drivers/sunxi_g2d/) | `ACPI\RADXA910` | KMDF 2D 图形引擎（填充 / Blit / 混合 / 旋转 / 缩放 / CSC） | ✅ | [详细状态](docs/zh/status/sunxi_g2d.md) |
| [`sunxi_vin_camera`](drivers/sunxi_vin_camera/) | `ACPI\RADXA930` | KMDF / AVStream VIN 与 MIPI CSI-2 相机驱动（IMX214、720p/1080p 可用 ISP0/VIPP0、4K NEON、13 MP RAW10、自动曝光和白平衡、IOMMU） | ✅ | [详细状态](docs/zh/status/sunxi_vin_camera.md) |

### 电源管理与温控

| 驱动 | 硬件 ID | 驱动模型与核心能力 | 状态 | 详细子矩阵 |
|---|---|---|---|---|
| [`sunxi_pep`](drivers/sunxi_pep/) | `ACPI\RADXA001` | WDM PoFx PEP（集中时钟、复位、电源域、供电轨、CPU/GPU/VE/DMC/NSI 调频） | 🚧 | [详细状态](docs/zh/status/sunxi_pep.md) |
| [`sunxi_axp_pmic`](drivers/sunxi_axp_pmic/) | `ACPI\RADXA500` | KMDF + SPB X-Powers AXP8191 调压器提供方与中断分发 | ✅ | [详细状态](docs/zh/status/sunxi_axp_pmic.md) |
| [`sunxi_axp_battery`](drivers/sunxi_axp_battery/) | `ACPI\RADXA502` | KMDF 电池类微型驱动 | 🟡 | [详细状态](docs/zh/status/sunxi_axp_battery.md) |
| [`sunxi_thermal_sensor`](drivers/sunxi_thermal_sensor/) | `ACPI\RADXA510` / `512` | KMDF 5 路物理 THS 传感器 + 6 个 ACPI 热区（`_PSV`/`_CRT` 联动） | ✅ | [详细状态](docs/zh/status/sunxi_thermal_sensor.md) |
| [`sunxi_pwm_fan`](drivers/sunxi_pwm_fan/) | `ACPI\RADXA511` | KMDF PWM 主动冷却风扇客户端 | ✅ | [详细状态](docs/zh/status/sunxi_pwm_fan.md) |

### 存储

| 驱动 | 硬件 ID | 驱动模型与核心能力 | 状态 | 详细子矩阵 |
|---|---|---|---|---|
| [`sunxi_dw_ufs`](drivers/sunxi_dw_ufs/) | `ACPI\RADXA200` | DesignWare UFSHCI Storport 微型端口（Windows 11 系统启动盘、TRIM） | 🚧 | [详细状态](docs/zh/status/sunxi_dw_ufs.md) |
| [`sunxi_mmc`](drivers/sunxi_mmc/) | `ACPI\RADXA210` | SMHC SD/MMC/SDIO sdport 微型端口（启动、热插拔；1.8 V UHS-I/HS200 调优中） | 🚧 | [详细状态](docs/zh/status/sunxi_mmc.md) |

### 总线与片上外设

| 驱动 | 硬件 ID | 驱动模型与核心能力 | 状态 | 详细子矩阵 |
|---|---|---|---|---|
| [`sunxi_gpio`](drivers/sunxi_gpio/) | `ACPI\RADXA100` | KMDF + GpioClx 引脚控制与 GPIO（NCAT2） | ✅ | [详细状态](docs/zh/status/sunxi_gpio.md) |
| [`sunxi_i2c`](drivers/sunxi_i2c/) | `ACPI\RADXA110` | KMDF + SpbCx TWI I2C 主控制器（`v101`） | ✅ | [详细状态](docs/zh/status/sunxi_i2c.md) |
| [`sunxi_uart`](drivers/sunxi_uart/) | `ACPI\RADXA120` | KMDF + SerCx2 DesignWare APB UART 串口 | ✅ | [详细状态](docs/zh/status/sunxi_uart.md) |
| [`sunxi_pwm`](drivers/sunxi_pwm/) | `ACPI\RADXA130` | KMDF PWM 控制器（`v203`/`v204`，`IOCTL_PWM_*`） | ✅ | [详细状态](docs/zh/status/sunxi_pwm.md) |
| [`sunxi_gpadc`](drivers/sunxi_gpadc/) | `ACPI\RADXA170` | KMDF GPADC v101 多通道模数转换器 | ✅ | [详细状态](docs/zh/status/sunxi_gpadc.md) |
| [`sunxi_dma`](drivers/sunxi_dma/) | `ACPI\RADXA140` | Windows HAL 扩展（`HalExtSunxiDma.dll`，CSRT） | 🟡 | [详细状态](docs/zh/status/sunxi_dma.md) |
| [`sunxi_dw_pcie`](drivers/sunxi_dw_pcie/) | `ACPI\RADXA150` | 预留 PCIe 伴生驱动（实机 NVMe 由固件 ECAM + 收件箱 `pci.sys` 驱动） | 🟡 | [详细状态](docs/zh/status/sunxi_dw_pcie.md) |
| [`sunxi_spi`](drivers/sunxi_spi/) | `ACPI\RADXA160` | KMDF + SpbCx SPI 主控制器（PIO） | 🟡 | [详细状态](docs/zh/status/sunxi_spi.md) |

### USB

| 驱动 | 硬件 ID | 驱动模型与核心能力 | 状态 | 详细子矩阵 |
|---|---|---|---|---|
| [`sunxi_usb_typec`](drivers/sunxi_usb_typec/) | `ACPI\RADXA310` | KMDF + UcmTcpciCx Type-C 端口控制器与 DP Alt 协商 | 🚧 | [详细状态](docs/zh/status/sunxi_usb_typec.md) |
| [`sunxi_ehci`](drivers/sunxi_ehci/) | `ACPI\RADXA321` | KMDF + UCX 1.4 USB 2.0 EHCI 主控制器（兼容非一致性 DMA） | ✅ | [详细状态](docs/zh/status/sunxi_ehci.md) |
| [`sunxi_ohci`](drivers/sunxi_ohci/) | `ACPI\RADXA320` | KMDF + UCX 1.4 USB 1.1 OHCI 伴生主控制器 | ✅ | [详细状态](docs/zh/status/sunxi_ohci.md) |
| [`sunxi_urs_ext`](drivers/sunxi_urs_ext/) | `ACPI\RADXA301` | 配置收件箱 DWC3 URS 双角色切换的 INF 扩展包 | ✅ | [详细状态](docs/zh/status/sunxi_urs_ext.md) |
| [`sunxi_musb`](drivers/sunxi_musb/) | `ACPI\RADXA340`–`342` | KMDF + UrsCx/UCX/UFX Mentor MUSB OTG 双角色控制器 | 🟡 | [详细状态](docs/zh/status/sunxi_musb.md) |
| [`sunxi_usb_role_switch`](drivers/sunxi_usb_role_switch/) | `ACPI\RADXA330` | KMDF + UrsCx 非 TCPC 平台双角色切换驱动 | 🟡 | [详细状态](docs/zh/status/sunxi_usb_role_switch.md) |

### 网络

| 驱动 | 硬件 ID | 驱动模型与核心能力 | 状态 | 详细子矩阵 |
|---|---|---|---|---|
| [`sunxi_wireless_power`](drivers/sunxi_wireless_power/) | `ACPI\RADXA410` | KMDF 无线模组（Wi-Fi + 蓝牙）板级电源与复位管理 | ✅ | [详细状态](docs/zh/status/sunxi_wireless_power.md) |
| [`sunxi_gmac`](drivers/sunxi_gmac/) | `ACPI\RADXA400` | KMDF + NDIS 6.x DesignWare GMAC 千兆以太网微型端口 | 🟡 | [详细状态](docs/zh/status/sunxi_gmac.md) |
| [`aicsemi_aic8800`](drivers/aicsemi_aic8800/) | `USB\VID_A69C&PID_8D80`/`8D81` | 开源 AICSemi AIC8800 USB 固件下载与 WiFiCx 无线驱动（Wi-Fi 5 已实机验证） | 🚧 | [详细状态](docs/zh/status/aicsemi_aic8800.md) |

### 音频、输入与杂项

| 驱动 | 硬件 ID | 驱动模型与核心能力 | 状态 | 详细子矩阵 |
|---|---|---|---|---|
| [`sunxi_audio`](drivers/sunxi_audio/) | `ACPI\RADXA700`–`730` | PortCls / WaveRT 综合音频（HDMI、I2S、DMIC、SPDIF） | 🟡 | [详细状态](docs/zh/status/sunxi_audio.md) |
| [`sunxi_axp_power_key`](drivers/sunxi_axp_power_key/) | `ACPI\RADXA501` | KMDF HID 电源键微型驱动 | ✅ | [详细状态](docs/zh/status/sunxi_axp_power_key.md) |
| [`sunxi_adc_keys`](drivers/sunxi_adc_keys/) | `ACPI\RADXA600` | KMDF HID LRADC 模拟按键微型驱动 | ✅ | [详细状态](docs/zh/status/sunxi_adc_keys.md) |
| [`sunxi_gt911_touch`](drivers/sunxi_gt911_touch/) | `ACPI\RADXA630` | KMDF HID Goodix GT911 5 点 I2C 电容触摸屏微型驱动 | ✅ | [详细状态](docs/zh/status/sunxi_gt911_touch.md) |
| [`sunxi_infrared_remote`](drivers/sunxi_infrared_remote/) | `ACPI\RADXA610` / `611` | KMDF HID 红外接收（已加载）与红外发射（已构建） | 🚧 | [详细状态](docs/zh/status/sunxi_infrared_remote.md) |
| [`sunxi_leds`](drivers/sunxi_leds/) | `ACPI\RADXA620` | KMDF 板载 GPIO 指示灯驱动 | ✅ | [详细状态](docs/zh/status/sunxi_leds.md) |
| [`sunxi_rgb_led`](drivers/sunxi_rgb_led/) | `ACPI\RADXA621` | KMDF LEDC 可寻址 RGB 灯带控制器 | 🟡 | [详细状态](docs/zh/status/sunxi_rgb_led.md) |

### 安全、系统基础设施与内核调试

| 驱动 | 硬件 ID | 驱动模型与核心能力 | 状态 | 详细子矩阵 |
|---|---|---|---|---|
| [`sunxi_optee`](drivers/sunxi_optee/) | `ACPI\RADXA040` | KMDF OP-TEE SMC 客户端（fTPM + StMM UEFI 非易失变量） | ✅ | [详细状态](docs/zh/status/sunxi_optee.md) |
| [`sunxi_crypto`](drivers/sunxi_crypto/) | `ACPI\RADXAA00` | KMDF CE v2.3 硬件加密（AES/GCM/SHA 私有 IOCTL） | ✅ | [详细状态](docs/zh/status/sunxi_crypto.md) |
| [`sunxi_iommu`](drivers/sunxi_iommu/) | `ACPI\RADXA030` | KMDF IOMMU 页表管理（主实例已稳定运行；Instance 0 部分验证） | 🚧 | [详细状态](docs/zh/status/sunxi_iommu.md) |
| [`sunxi_watchdog`](drivers/sunxi_watchdog/) | `ACPI\RADXA020` | KMDF 系统挂死看门狗（`wdt-v103`） | ✅ | [详细状态](docs/zh/status/sunxi_watchdog.md) |
| [`sunxi_msgbox`](drivers/sunxi_msgbox/) | `ACPI\RADXA010` | KMDF 核间邮箱（预留；SCP 由固件 PSCI 独占） | 🟡 | [详细状态](docs/zh/status/sunxi_msgbox.md) |
| [`sunxi_debugport`](drivers/sunxi_debugport/) | `ACPI\RADXA300`、`ACPI\HISI0031` | 调试保留端口（KDNET / SPCR）纯 INF 空服务占位包 | ✅ | [详细状态](docs/zh/status/sunxi_debugport.md) |

---

## 目录结构

```text
docs/                 公开文档与各驱动中英文状态矩阵（en / zh）
lib/
  sunxi_common/       公共基础库（ACPI _DSD 解析、寄存器访问、时钟/复位、日志）
  optee_rawfs/        OP-TEE 原始分区文件系统（支撑 StMM UEFI 变量持久化）
drivers/              内核态与设备驱动源码（平铺目录）
umd/                  独立用户态组件（如 Media Foundation 视频编解码 MFT）
external/             第三方图形与着色器编译栈子模块（mesa、dxbc-spirv、dxil-spirv）
patches/              子模块补丁（由 tools/apply-patches.{sh,ps1} 自动应用）
props/                公共 MSBuild / WDK 属性表
tools/                构建、打包、测试签名、硬件探针与 Trace 分析工具
tests/                硬件回归与专项验证测试集（gpu、video、system、sunxi_kmdf_smoke）
windows-sunxi.sln     Visual Studio / WDK 解决方案文件
```

## 构建概览

1. **内核驱动与 WDK 用户态组件**（Windows x64 主机 + Visual Studio + Windows Driver Kit）：
   - 使用 `windows-sunxi.sln` 或 `tools/build.ps1` 构建（支持 ARM64 及 Win32 WOW64 用户态组件）。
   - `sunxi_gpu.vcxproj` 在编译前会自动调用 `tools/fetch-powervr-fw.ps1` 从 Imagination 上游 `linux-firmware` 仓库下载并校验 PowerVR 固件（`rogue_36.56.104.183_v1.fw`，严格核对 SHA-256；Linux 下可运行 `tools/fetch-powervr-fw.sh`，支持通过 `POWERVR_FW_URL` 覆盖或 `/p:SkipPowerVrFwFetch=true` 跳过）。
   - 目标板开启测试签名（`bcdedit /set testsigning on`），通过 `tools/test-sign.ps1` 完成测试签名与目录校验。
2. **基于 Mesa 的用户态图形驱动**（Linux 主机 LLVM-MinGW 交叉构建）：
   - ARM64 用户态（`sunxi_gpu_umd.dll`、`sunxi_gpu_wgl.dll`、`vulkan_powervr_mesa.dll`、`sunxi_gpu_opencl.dll`）：`tools/mesa-g1-arm64.sh`
   - ARM64X 版 64 位用户态（同时供 ARM64 与模拟执行的 x64 程序使用，含 D3D12 与视频 MFT；先运行上一项）：`tools/mesa-g1-arm64x.sh`
   - 32 位 x86（WOW64）用户态：`tools/mesa-g1-x86.sh`
   - 32 位 x86 视频解码 MFT：`tools/build-video-mft-x86.sh`

## 开源协议

本仓库中的全志（`sunxi`）Windows 驱动与 `lib/sunxi_common` 公共库采用 **[GNU General Public License v2.0 or later（`GPL-2.0-or-later`）](LICENSE)** 协议开源；若个别文件或子目录另行声明协议，则以对应声明为准：

- **与用户态图形/视频栈共享的 UAPI 头文件**（如 `sunxi_gpu_uapi.h`、`sunxi_ve_gpu_input.h`）：采用 `GPL-2.0-or-later OR MIT` 双协议。
- **独立组件与第三方例外**：
  - `drivers/sunxi_usb_typec/`：MIT（基于 Microsoft WDK UcmTcpciCx 示例派生，见目录内 `LICENSE`）。
  - `drivers/sunxi_gpu/firmware/`：Imagination Technologies 固件许可（见 `LICENSE.powervr`）。
  - `drivers/sunxi_vivante_npu/winml_ep/ort/`：MIT（Microsoft ONNX Runtime C API 头文件）。
  - `lib/optee_rawfs/`：`BSD-2-Clause-Patent`。
  - `external/`（`mesa`、`dxbc-spirv`、`dxil-spirv`）：各自保留上游开源协议（MIT / Apache-2.0 / Zlib 等）。
