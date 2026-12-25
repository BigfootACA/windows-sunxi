# `sunxi_vin_camera` — Allwinner VIN / MIPI CSI-2 相机驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_vin_camera.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_vin_camera/`](../../../drivers/sunxi_vin_camera/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA930`（KMDF 父设备）+ `SUNXI\VIN_AVSTREAM`（AVStream Windows 相机子 PDO） |
| **Windows 安装类** | Camera (`{ca3e7ab9-b4c3-4ae6-8251-579ef933890f}`) |
| **驱动模型** | KMDF VIN/MIPI/CSI/IMX214 采集驱动 + WDK AVStream (`ks.sys`) Windows 相机微驱动（内置 ARM64 NEON + 动态任务窃取多核 Bayer10→NV12 软件 ISP 与 3A） |
| **验证状态** | Radxa Cubie A7A + Radxa Camera 13MP（Sony IMX214）实机全通（`1.0.0.11`）：Windows Media Foundation 四档模式（`1080p30` 30.03 fps、`1080p60` 60.00 fps、`720p30` 30.03 fps、`4K` 20.41 fps，全零丢帧）、KS 图像控制（AE/AWB/亮度/对比度/饱和度/增益）、1080p/4K/13MP RAW10 与 `sunxi_iommu` Instance 0（`CSI`）分散页采集全部通过；主机 ASan/UBSan + QEMU ARM64 NEON 逐位一致性单元测试全过 |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| VIN DMA 引擎与 4 槽位环形缓冲采集（`vin_hw.c`、`cam_ring.c`） | ✅ | 已在 Cubie A7A 实机通过 `1920×1080`（10/10 零丢帧、33.3 ms）、`3840×2160` 4K（5/5，16.59 MB/帧）与 `4208×3120` 13MP（3/3，26.26 MB/帧）RAW10 采集 |
| A733 MIPI1 Combo PHY + CSI1 Parser + Sony IMX214（`mipi_csi_hw.c`、`imx214.c`） | ✅ | 已在 Cubie A7A 实机验证：SpbCx I2C3 + GpioClx 探测（`0x0214`）、4-lane D-PHY RAW10（`DT=0x2B`、`WC=2400/4800/5260`）、CSI1 Parser 多档分辨率锁定（支持 1080p30/1080p60/4K/13MP） |
| 软件 Bayer10→NV12 ISP（ARM64 NEON + 多核任务窃取）与 3A AE/AWB（`isp_bayer.c`、`isp_bayer_neon.c`、`isp_3a.c`） | ✅ | 已在 Cubie A7A 实机验证（`1.0.0.11`）：1:1 去马赛克/DPC 滑动窗口 NEON、无除法 3:2 降采样 NEON（`1080p→720p`）及最多 6 核原子动态任务窃取；`1080p60` 稳定 60.00 fps（±0.01 ms）、`4K` 稳定 20.41 fps（紧贴传感器上限），色彩与 3A 曝光收敛干净无拼接缝 |
| Windows 相机 AVStream 微驱动与 KS 属性控制（`sunxi_cam_avstream.sys`、`cam_avs_props.c`） | ✅ | 已在 Cubie A7A 通过 Windows Media Foundation 实机验证（`1.0.0.11`）：支持四档动态模式切换（`1920×1080@30` 30.03 fps、`1920×1080@60` 60.00 fps、`1280×720@30` 30.03 fps、`3840×2160@30` 20.41 fps，全零丢帧）及曝光/亮度/对比度/饱和度/自动与手动白平衡/增益控制 |
| IOMMU Instance 0（`CSI`）零拷贝分散页采集 | ✅ | 已在 Cubie A7A 实机验证（`sunxi_iommu 1.0.0.9`、`Instance0Once=1`）：1080p、4K（~66 MB）、13MP（~105 MB）及 Media Foundation 1080p NV12（25/25 帧）均确认 `Iommu=1` 零缺页、成图干净无花屏 |
| 硬件 CSIC ISP0 加速 | ⏳ | 当前 NEON 多核软件 ISP 已满足 `1080p60` 与 `4K20` 传感器满速实时输出；硬件 ISP0 卸载计划作为后续功耗优化推进 |

## 已知限制与备注

- 已在 Radxa Cubie A7A + Radxa Camera 13MP（IMX214）上实机打通 Windows Media Foundation 四档 NV12（`1080p30` / `1080p60` / `720p30` / `4K` 含 3A AE/AWB 与 KS 控制）、`1080p`/`4K`/`13MP` RAW10 以及 `sunxi_iommu` Instance 0（`CSI`）分散页转译采集。
- `sunxi_iommu 1.0.0.9` 当前需设置 `Parameters\Instance0 = 1`（或 `Instance0Once = 1`）开启 CSI Instance 0 转译；硬件 CSIC ISP0 卸载待后续补齐。
