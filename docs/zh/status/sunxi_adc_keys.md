# `sunxi_adc_keys` — Allwinner LRADC 模拟按键驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_adc_keys.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_adc_keys/`](../../../drivers/sunxi_adc_keys/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA600` |
| **Windows 安装类** | HIDClass (`{745a17a0-74d3-11d0-b6fe-00a0c90f57da}`) |
| **驱动模型** | KMDF HID 键盘微型驱动（6-bit LRADC 通道 0） |
| **验证状态** | Radxa Cubie A7Z（实机枚举加载正常） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| LRADC 电压分档按键 HID 上报 | ✅ | A7Z 实机加载正常，支持 DTS/ACPI 标称按键中心值 |

## 已知限制与备注

- A7Z 仅声明标称中心值未带校准窗口，实机阈值采用默认容差。
