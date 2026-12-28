# `sunxi_usb_typec` — USB Type-C 端口控制器驱动（TCPCI / UCM）状态矩阵

> 中文 | [English](../../en/status/sunxi_usb_typec.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_usb_typec/`](../../../drivers/sunxi_usb_typec/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA310` |
| **Windows 安装类** | UCM (`{e6f1aa1c-7f3b-4473-b2e8-c97d8ac71d53}`) |
| **驱动模型** | KMDF + UcmTcpciCx 客户端（支持 ET7304 等 TCPC + DP Alt Mode 协商） |
| **验证状态** | Radxa Cubie A7Z（热插拔、正反插、数据角色与 DP Alt 阶段 1 已实机验证） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| UCM 安装类与 Type-C 插拔 / 正反插检测 | ✅ | A7Z 双接口启用，配合 `sunxi_urs_ext` 实测设备角色高速枚举通过 |
| DP Alt Mode 协商提供方 | ✅ | 第一阶段 Type-C DP Alt Provider 已在 A7Z 板测通过 |
| USB3 SuperSpeed / Combo PHY 与主机角色实测 | 🚧 | Windows 下当前以 USB2 高速枚举，USB3 SS 链路与 OTG 主机角色外设实测仍在进行中 |

## 已知限制与备注

- USB-C DP Alt 端到端视频输出及 USB3 SS 链路调试待继续推进。
- `13.46.21.606`（已通过宿主机 C/Python 单测与 ARM64 WDK `10.0.28000.0` 构建；A7Z Type-C 端口实机复测待补）：拆出可移植的 `tcpci_logic` 与 `dp_alt_logic`，加固 I2C 恢复、异步边界、VBUS 回滚、全局 PLDR 复位预算、`ALERT_MASK`/`FAULT` W1C 门控与 DP 正反插方向处理。
