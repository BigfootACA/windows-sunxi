# `sunxi_axp_power_key` — X-Powers AXP 电源键驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_axp_power_key.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_axp_power_key/`](../../../drivers/sunxi_axp_power_key/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA501` |
| **Windows 安装类** | HIDClass (`{745a17a0-74d3-11d0-b6fe-00a0c90f57da}`) |
| **驱动模型** | KMDF HID 按键微型驱动（挂接 `RADXA500` PMIC 中断） |
| **验证状态** | Radxa Cubie A7Z（实机验证通过） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| 短按/长按电源键 HID 上报 | ✅ | A7Z 实机验证正常触发 Windows 电源按钮事件 |

## 已知限制与备注

- 依赖 `sunxi_axp_pmic` 正常启动并分发 PMIC 中断。
