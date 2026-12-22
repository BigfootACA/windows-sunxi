# `sunxi_i2c` — Allwinner TWI I2C 主控制器驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_i2c.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_i2c/`](../../../drivers/sunxi_i2c/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA110` |
| **Windows 安装类** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | KMDF + SpbCx 控制器（支持 `sunxi-twi-v101` 中断驱动引擎） |
| **验证状态** | Radxa Cubie A7Z & CM-A7（多实例实机验证通过） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| 7-bit 主模式 100 / 400 kHz 读写与复合传输 | ✅ | 长期稳定服务 AXP PMIC、USB Type-C 控制器等 SPB 设备 |
| DMA / 高速 1 MHz 模式 | 🟡 | 当前使用中断字节传输模式，已满足现有外设需求 |

## 已知限制与备注

- 仅验证了 `allwinner,sunxi-twi-v101` 变体。
