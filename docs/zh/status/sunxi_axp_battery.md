# `sunxi_axp_battery` — X-Powers AXP 电池与电量计驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_axp_battery.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_axp_battery/`](../../../drivers/sunxi_axp_battery/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA502` |
| **Windows 安装类** | Battery (`{72631e54-78a4-11d0-bcf7-00aa00b7b32a}`) |
| **驱动模型** | KMDF 电池类微型驱动（Battery Class Minidriver） |
| **验证状态** | 仅编译构建验证（A7Z 与 CM-A7 无板载电池 / 禁用 AXP515） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| Windows 电池类接口与状态查询 | 🟡 | 完成驱动构建与 INF 分类校验，待带电池/充电芯片的开发板实测 |

## 已知限制与备注

- 当前实测开发板均无电池组，尚未进行充放电板测。
