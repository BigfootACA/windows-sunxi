# `aicsemi_aic8800` — AICSemi AIC8800 Wi-Fi / 蓝牙芯片驱动状态矩阵

> 中文 | [English](../../en/status/aicsemi_aic8800.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/aicsemi_aic8800/`](../../../drivers/aicsemi_aic8800/) |
| **硬件 ID / 匹配方式** | USB\VID_A69C&PID_8D80&MI_02（固件下载）、USB\VID_A69C&PID_8D81&MI_02（Wi-Fi 功能） |
| **Windows 安装类** | System (USB Boot) + Net (Wi-Fi) |
| **驱动模型** | KMDF USB 固件引导驱动 + WiFiCx / NDIS 无线驱动骨架 |
| **验证状态** | 早期构建态（A7Z 当前板上实测 Wi-Fi/BT 使用第三方 AICSemi 闭源驱动 `aicwlan`） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| USB Boot 阶段固件下发（`PID_8D80`） | 🟡 | 已实现引导框架与 INF，待与开源 Wi-Fi 数据面联调 |
| WiFiCx 802.11ax 完整数据面与蓝牙传输 | 🚧 | 处于早期开发阶段，尚未替代厂商闭源驱动 |

## 已知限制与备注

- 第三方闭源 `aicwlan` 在 A7Z 上偶发 3–10 分钟断线卡死，自研开源替换驱动仍在早期阶段。
