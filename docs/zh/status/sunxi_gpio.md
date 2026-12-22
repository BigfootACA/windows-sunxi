# `sunxi_gpio` — Allwinner 引脚控制与 GPIO 驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_gpio.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_gpio/`](../../../drivers/sunxi_gpio/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA100` |
| **Windows 安装类** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | KMDF + GpioClx 客户端（支持 NCAT2 布局主/R 控制器） |
| **验证状态** | Radxa Cubie A7Z & CM-A7（双实例实机稳定运行） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| 全 Bank GPIO 输入/输出与上下拉/驱动强度 | ✅ | 为 SD 卡检测、LED、无线电源、PMIC 中断提供底层引脚服务 |
| GPIO 边沿/电平中断分发 | ✅ | 与 GpioClx 集成稳定工作 |
| 多 SoC NCAT2 绑定（A733 / A523） | 🟡 | 驱动已兼容 A523 NCAT2 布局，A523 待实机验证 |

## 已知限制与备注

- 仅在 A733（`sun60iw2`）完成板测，其余 SoC 家族待实机验证。
