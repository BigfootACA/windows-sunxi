# `sunxi_pwm_fan` — PWM 主动散热风扇驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_pwm_fan.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_pwm_fan/`](../../../drivers/sunxi_pwm_fan/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA511` |
| **Windows 安装类** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | KMDF 主动冷却客户端（经 `sunxi_pwm` 按温度曲线调节风扇占空比） |
| **验证状态** | Radxa Cubie A7Z & CM-A7（实机验证通过） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| 热区联动 PWM 风扇自动调速 | ✅ | 在 A7Z 与 CM-A7 上动态解析 `_DSD` `pwms` / `cooling-levels`，与 `sunxi_pwm`、`sunxi_thermal_sensor` 协同正常工作 |

## 已知限制与备注

- 依赖板级 PWM 风扇接口与 ACPI 温控档位配置。
