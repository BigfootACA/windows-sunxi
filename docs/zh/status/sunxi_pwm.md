# `sunxi_pwm` — Allwinner PWM 控制器驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_pwm.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_pwm/`](../../../drivers/sunxi_pwm/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA130` |
| **Windows 安装类** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | KMDF Windows PWM DDI 控制器（`IOCTL_PWM_*`，支持 `v203`/`v204`） |
| **验证状态** | Radxa Cubie A7Z（3 实例实机运行，驱动 PWM 风扇） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| 单通道周期 / 占空比 / 极性编程 | ✅ | 支持 `sunxi-pwm-v203`/`v204`，稳定驱动 `sunxi_pwm_fan` 调速 |
| 多通道捕获与背光集成 | 🟡 | 捕获模式与显示屏背光联动待物理面板接入后验证 |

## 已知限制与备注

- PWM2 与 PEP 调压/风扇协作依赖板级硬件接线定义。
