# `sunxi_wireless_power` — 无线模组（Wi-Fi + 蓝牙）板级电源与复位管理驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_wireless_power.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_wireless_power/`](../../../drivers/sunxi_wireless_power/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA410` |
| **Windows 安装类** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | KMDF 板级电源伴生驱动（供电轨、使能 GPIO、LPO 时钟、下电重上电复位） |
| **验证状态** | Radxa Cubie A7Z（FCU760K 无线模组供电实机验证通过） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| 无线模组上电时序与电源管理 | ✅ | A7Z 上稳定拉起 USB1 AIC8800 Wi-Fi + 蓝牙模组 |
| 用户态按需断电重上电恢复 IOCTL | ✅ | `IOCTL_SUNXI_WLAN_POWER_CYCLE`（仅限 SYSTEM 和管理员）与配套工具 `sunxi_wlan_cycle` 已在 A7Z 实机多次使用：工具先停用 Wi-Fi 功能，再断电重上电，模组重新枚举后自动启用，Wi-Fi 自行重连。请使用该工具，不要直接调用 IOCTL：直接调用等同于突然拔除模组，曾使第三方 Wi-Fi 驱动崩溃（`0x139`） |

## 已知限制与备注

- 目前主要在 A7Z USB 模组上验证，SDIO/PCIe 无线模组唤醒链路待对应板卡测试。
