# `sunxi_iommu` — Allwinner IOMMU 页表与地址转译驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_iommu.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_iommu/`](../../../drivers/sunxi_iommu/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA030` |
| **Windows 安装类** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | KMDF 内核基础设施驱动（为 DE352、Cedar VE、VE2、CSI、ISP 等提供 IOVA 映射） |
| **验证状态** | Radxa Cubie A7Z、CM-A7 & Cubie A7A（主实例支撑 4K 显示扫出与视频零拷贝；Instance 0 已实机验证 VE2、CSI 与 ISP0） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| IOMMU 主实例（DE352 4K 扫出 / HW Cursor / RTWB / Cedar VE 解码） | ✅ | 支持分散物理页零拷贝映射，CM-A7 与 A7Z 全量压测零缺页 |
| IOMMU Instance 0（VE2 编码 / 相机 CSI / ISP） | 🚧 | VE2 编码默认可用（找不到连续内存时自动改用分散页，A7Z 输出逐字节一致）；`1.0.0.10` 起相机 CSI 默认可用（A7A 1080p/4K/13 MP RAW10 与 NV12 通过）；`1.0.0.11` 起 ISP（master 2）默认可用（A7A 硬件 ISP0 1080p30/1080p60/4K 与 10 次启停零缺页通过）。相机与编码同时使用尚未测试 |

## 已知限制与备注

- 默认启用，只有明确设为 `0` 才会关闭：`Enable` 不存在，或像某些离线安装工具那样写成错误类型时，都视为启用（`1.0.0.10` 起）。如需关闭，把 `HKLM\SYSTEM\CurrentControlSet\Services\sunxi_iommu\Parameters` 下的 `Enable`（DWORD）设为 `0` 并重启；更新驱动会保留已有的值。关闭后，显示、GPU 和视频驱动需要物理连续内存，大缓冲区可能分配失败，视频解码也会改用复制方式。
- `Enable` 为 `0` 时，把 `EnableOnce` 设为 `1` 可以只在下次启动时启用一次。
- 自 `1.0.0.11` 起，IOMMU Instance 0 默认服务 VE2 编码器、相机（CSI）和 ISP（master 2）。在同一注册表项下把 `Instance0` 设为 `0` 会全部拒绝，设为 `1`（或 `Instance0Once` 设为 `1` 仅对下次启动生效）则显式放行。
