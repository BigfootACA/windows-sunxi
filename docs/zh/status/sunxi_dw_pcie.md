# `sunxi_dw_pcie` — Allwinner DesignWare PCIe 根复合体驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_dw_pcie.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_dw_pcie/`](../../../drivers/sunxi_dw_pcie/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA150` |
| **Windows 安装类** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | KMDF 辅助驱动（固件优先初始化 PCIe / MCFG） |
| **验证状态** | 仅编译保留（CM-A7 NVMe 由固件 ECAM/MCFG 直接交由 Windows 收件箱 `pci.sys` + `stornvme.sys` 稳定驱动） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| 固件 ECAM/MCFG PCIe 枚举（含 CM-A7 NVMe） | ✅ | 由 `edk2-sunxi` 初始化链路并经标准 ACPI PCI0 交给 Windows 原生驱动，无需额外 KMD |
| `RADXA150` Windows 侧控制器补丁驱动 | 🟡 | 保留预留态，当前未在活跃板卡上启用 |

## 已知限制与备注

- PCIe 链路训练与电源恢复依赖固件阶段完成，不支持 Windows 运行期热插拔重训。
