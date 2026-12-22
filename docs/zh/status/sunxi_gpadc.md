# `sunxi_gpadc` — Allwinner GPADC v101 模数转换器驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_gpadc.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_gpadc/`](../../../drivers/sunxi_gpadc/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA170` |
| **Windows 安装类** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | KMDF 驱动（通道采样与电压读出 IOCTL） |
| **验证状态** | Radxa Cubie A7Z & CM-A7（双板实机验证通过） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| 多通道 GPADC 硬件采样读数 | ✅ | CM-A7（掩码 `0x7F`）与 A7Z（掩码 `0x0F`）全部通道板测通过 |

## 已知限制与备注

- 以轮询/按需采样为主，暂未接入连续 DMA 采样流。
