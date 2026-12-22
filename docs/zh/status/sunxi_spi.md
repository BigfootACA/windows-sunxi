# `sunxi_spi` — Allwinner SPI 主控制器驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_spi.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_spi/`](../../../drivers/sunxi_spi/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA160` |
| **Windows 安装类** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | KMDF + SpbCx SPI 控制器（PIO 传输） |
| **验证状态** | 仅编译构建验证（A7Z 基础 DTS 未启用对外 SPI 设备） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| SpbCx PIO 读写与时钟/模式配置 | 🟡 | 驱动实现与编译通过，待接物理 SPI 外设验证 |

## 已知限制与备注

- 未进行物理 SPI 外设波形与收发板测。
