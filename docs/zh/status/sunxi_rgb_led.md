# `sunxi_rgb_led` — Allwinner LEDC 可寻址 RGB 灯带控制器驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_rgb_led.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_rgb_led/`](../../../drivers/sunxi_rgb_led/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA621` |
| **Windows 安装类** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | KMDF LEDC 控制器驱动（+ 用户态控制工具） |
| **验证状态** | 仅编译构建验证（A7Z/CM-A7 未接物理可寻址 RGB 灯带） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| LEDC 寄存器编程与 RGB 控制接口 | 🟡 | 驱动与工具编译通过，待接 WS2812 等灯带实测 |

## 已知限制与备注

- 无板载灯珠，未进行物理灯效实测。
