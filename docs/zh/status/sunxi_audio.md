# `sunxi_audio` — Allwinner 综合音频驱动（HDMI / I2S / DMIC / SPDIF）状态矩阵

> 中文 | [English](../../en/status/sunxi_audio.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_audio/`](../../../drivers/sunxi_audio/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA700`、`ACPI\RADXA710`、`ACPI\RADXA720`、`ACPI\RADXA730` |
| **Windows 安装类** | MEDIA (`{4d36e96c-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | PortCls / WaveRT 音频微型端口（集成 DW HDMI Audio、I2S、DMIC、SPDIF） |
| **验证状态** | Radxa Cubie A7Z（2 实例设备管理器枚举正常 `Status=OK`） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| DW HDMI 音频输出（`RADXA710`） | 🟡 | 已完成硬件时钟/DMA 编程并在 A7Z 正常枚举加载；待系统化端到端音频采集/失真量化验收 |
| I2S 音频接口（`RADXA700`） | 🟡 | I2S 硬件与 DMA 子模块已实现并枚举，待外接模拟/I2S Codec 实测录音放音 |
| DMIC 数字麦克风与 SPDIF（`RADXA720` / `RADXA730`） | 🟡 | 源码已合入并随统一 INF 构建，待对应硬件接口验证 |

## 已知限制与备注

- 目前已完成设备枚举与基础驱动路径，尚未完成长时间音频同步与各采样率量化录音验收。
