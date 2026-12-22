# `sunxi_iommu` — Allwinner IOMMU 页表与地址转译驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_iommu.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_iommu/`](../../../drivers/sunxi_iommu/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA030` |
| **Windows 安装类** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | KMDF 内核基础设施驱动（为 DE352、Cedar VE、VE2、CSI 等提供 IOVA 映射） |
| **验证状态** | Radxa Cubie A7Z & CM-A7（主实例长期稳定支撑 4K 显示扫出与视频零拷贝） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| IOMMU 主实例（DE352 4K 扫出 / HW Cursor / RTWB / Cedar VE 解码） | ✅ | 支持分散物理页零拷贝映射，CM-A7 与 A7Z 全量压测零缺页 |
| IOMMU Instance 0（VE2 编码 / 相机 CSI / ISP） | 🚧 | A7Z 已通过 VE2 master 3 的 4K AVC/HEVC/MJPEG 显式分散页硬件转译；永久常驻开启与 CSI/ISP 联调仍在进行中 |

## 已知限制与备注

- IOMMU Instance 0 当前仅在显式测试模式下启用，温启动与普通输入默认回退仍在完善。
