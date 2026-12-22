# `sunxi_vin_camera` — Allwinner VIN / MIPI CSI-2 相机驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_vin_camera.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_vin_camera/`](../../../drivers/sunxi_vin_camera/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA930` |
| **Windows 安装类** | Camera (`{ca3e7ab9-b4c3-4ae6-8251-579ef933890f}`) |
| **驱动模型** | KMDF / AVStream 相机采集驱动（基于 TRM 重写 DMA 寄存器表） |
| **验证状态** | 仅编译构建验证（未上板；依赖 IOMMU Instance 0 与板级 Sensor DTS/ACPI） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| VIN / MIPI CSI-2 驱动框架与 TRM DMA 寄存器表 | 🟡 | 已完成代码编写与 WDK 编译通过，尚未上板联调 |
| 固件 `RADXA930` / Sensor 驱动与硬件出图 | ⏳ | A7Z/CM-A7 基础 DTS 未启用相机节点，需接物理 CSI 模组与 IOMMU Instance 0 |
| CSIC ISP0（RAW 处理与 3A） | ⏳ | 待办（需开源寄存器定义与硬件相机联调） |

## 已知限制与备注

- 当前为仅构建状态，未在物理相机模组上采集出图。
