# `sunxi_urs_ext` — DWC3 USB 双角色（URS）INF 扩展配置包状态矩阵

> 中文 | [English](../../en/status/sunxi_urs_ext.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_urs_ext/`](../../../drivers/sunxi_urs_ext/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA301` |
| **Windows 安装类** | Extension |
| **驱动模型** | INF-Only 扩展驱动（为微软收件箱 `urssynopsys.inf` 配置 `RoleSwitchMode=3`） |
| **验证状态** | Radxa Cubie A7Z（设备角色高速枚举实机通过） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| 配合 `sunxi_usb_typec` 触发 URS 设备角色 | ✅ | A7Z J4 口实测拉起 `ufxsynopsys` 并高速枚举 `045e:0651` |
| J4 口主机角色与 USB3 SS | 🚧 | 待配合 Combo PHY 调试完成 USB3 SS 与 OTG 主机验证 |

## 已知限制与备注

- 纯 INF 扩展包，不包含二进制驱动。
