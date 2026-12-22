# `sunxi_ehci` — Allwinner USB 2.0 EHCI 主控制器驱动（UCX）状态矩阵

> 中文 | [English](../../en/status/sunxi_ehci.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_ehci/`](../../../drivers/sunxi_ehci/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA321` |
| **Windows 安装类** | USB (`{36fc9e60-c465-11cf-8056-444553540000}`) |
| **驱动模型** | KMDF + UCX 1.4（处理 Allwinner 非一致性 DMA 缓冲维护） |
| **验证状态** | Radxa Cubie A7Z（实机长期挂载 AIC8800 Wi-Fi/BT 及 USB 外设） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| USB 2.0 控制 / 批量 / 中断 / 等时端点传输 | ✅ | A7Z 上 AIC8800 Wi-Fi（MI_02）与蓝牙（MI_00）稳定枚举与通信，ETW 零传输错误 |
| 与 `sunxi_ohci` 伴生控制器协作 | ✅ | 高速与全/低速设备分流正常 |

## 已知限制与备注

- A7Z 偶发 Wi-Fi 断线经 ETW 定位源于第三方 AIC8800 Wi-Fi 驱动，EHCI 层本身无异常。
