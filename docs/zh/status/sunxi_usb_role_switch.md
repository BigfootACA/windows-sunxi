# `sunxi_usb_role_switch` — 通用 USB 双角色切换驱动（非 TCPC 平台）状态矩阵

> 中文 | [English](../../en/status/sunxi_usb_role_switch.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_usb_role_switch/`](../../../drivers/sunxi_usb_role_switch/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA330` |
| **Windows 安装类** | USB (`{36fc9e60-c465-11cf-8056-444553540000}`) |
| **驱动模型** | KMDF + UrsCx 客户端（面向非 TCPC GPIO/ID 引脚板卡） |
| **验证状态** | 仅编译构建验证（A7Z 使用 TCPC `sunxi_usb_typec`） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| UrsCx 双角色切换框架 | 🟡 | 已加固 ISCR/URS 事件上报、中断同步与状态机回滚并扩展 `test_role_model.c` 单测，待非 TCPC 开发板实机验证 |

## 已知限制与备注

- 尚未在物理非 TCPC 板卡上验证。
