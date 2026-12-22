# `sunxi_watchdog` — Allwinner SoC 看门狗驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_watchdog.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_watchdog/`](../../../drivers/sunxi_watchdog/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA020` |
| **Windows 安装类** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | KMDF 系统挂死看门狗驱动（`allwinner,wdt-v103`） |
| **验证状态** | Radxa Cubie A7Z（实机稳定运行） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| 硬件看门狗喂狗与挂死复位保护 | ✅ | A7Z 上 `WDT0` 正常加载运行 |

## 已知限制与备注

- 当前仅验证 `allwinner,wdt-v103` 寄存器布局。
