# `sunxi_msgbox` — Allwinner Msgbox 核间通信驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_msgbox.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_msgbox/`](../../../drivers/sunxi_msgbox/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA010` |
| **Windows 安装类** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | KMDF 核间邮箱框架（协处理器所有权保留给固件 PSCI/SCP） |
| **验证状态** | 仅编译保留（A733 SCP 电源管理由固件 PSCI 独占，Windows 不主动加载协处理器固件） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| Msgbox 通道通信框架 | 🟡 | 代码与编译就绪，当前 A733 平台未向 Windows 暴露协处理器节点 |

## 已知限制与备注

- SCP 由固件 PSCI 独占，暂不对 Windows 开放。
