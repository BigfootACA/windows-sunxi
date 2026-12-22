# `sunxi_axp_pmic` — X-Powers AXP 系列 PMIC 驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_axp_pmic.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_axp_pmic/`](../../../drivers/sunxi_axp_pmic/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA500` |
| **Windows 安装类** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | KMDF + SPB（I2C）客户端驱动，向上游提供调压器接口并向子设备分发 IRQ |
| **验证状态** | Radxa Cubie A7Z & CM-A7（AXP8191 实机验证通过） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| AXP8191 调压器开关与调压接口 | ✅ | 经 `sunxi_i2c` 400 kHz SPB 访问 `0x36`，为 `sunxi_pep` 等提供稳定供电轨控制 |
| PMIC 中断分发（电源键 / 过温） | ✅ | 实机稳定驱动 `sunxi_axp_power_key` 等子设备 |
| AXP717 / AXP2202 / AXP313 / AXP323 多芯片变体表 | 🟡 | 按 `_DSD` `compatible` 架构预留，待对应 `sun55i`/`sun50i` 板卡实测 |

## 已知限制与备注

- 整机关机由固件 PSCI/SCP 负责，本驱动不直接接管关机。
