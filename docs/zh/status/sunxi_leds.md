# `sunxi_leds` — 板载 GPIO 状态指示灯驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_leds.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_leds/`](../../../drivers/sunxi_leds/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA620` |
| **Windows 安装类** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | KMDF 板载指示灯控制驱动（经 `sunxi_gpio`） |
| **验证状态** | Radxa Cubie A7Z（实机验证通过） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| 电源 / 状态 / 活动 GPIO LED 控制 | ✅ | A7Z 实机正常加载并控制板载 LED |

## 已知限制与备注

- PWM 呼吸灯扩展留待后续按需添加。
