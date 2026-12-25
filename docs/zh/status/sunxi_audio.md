# `sunxi_audio` — Allwinner 综合音频驱动（HDMI / I2S / DMIC / SPDIF）状态矩阵

> 中文 | [English](../../en/status/sunxi_audio.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_audio/`](../../../drivers/sunxi_audio/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA700`、`ACPI\RADXA710`、`ACPI\RADXA720`、`ACPI\RADXA730` |
| **Windows 安装类** | MEDIA (`{4d36e96c-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | ACX 1.1 / WaveRT 音频驱动（集成 DW HDMI Audio、I2S、DMIC、SPDIF） |
| **验证状态** | Radxa CM-A7（`24.1.0.13`：HDMI 音频绑定 `sunxi_gpu`、热插拔/ELD、GPU 热重启同步解绑、静音控制，以及 WASAPI 共享/事件驱动独占 48 / 96 / 192 kHz 16-bit 与 24/32-bit 放音已实机验证，DMA 时钟比 0.9985–0.9998×）；Radxa Cubie A7Z（设备管理器枚举正常） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| DW HDMI 音频输出（`RADXA710` + `RADXA700\3`） | ✅ | 已与 `sunxi_gpu` 打通 HDMI 音频提供者接口（PnP 接口 + `\Callback\SunxiHdmiAudio` + EDID/ELD 同步 + `ACXJACK`/`ACXMUTE`），在 CM-A7（`24.1.0.13` + GPU `1.0.0.700`）实机通过事件驱动 WASAPI 独占 48 / 96 / 192 kHz（16/16-bit 与 24/32-bit，DMA 时钟比 0.9985–0.9998×）、`ConfigureAudio` 与 `SetAudioMute` 验证 |
| I2S 音频接口（`RADXA700`） | 🟡 | I2S WaveRT 渲染链路（`SunxiI2sRender`）已随 HDMI Hub 在 CM-A7 实机验证；外接模拟/I2S Codec 放音与录音路径待外设验证 |
| DMIC 数字麦克风与 SPDIF（`RADXA720` / `RADXA730`） | 🟡 | 源码已合入并随统一 INF 构建，待对应硬件接口验证 |

## 已知限制与备注

- HDMI 音频端点在 CM-A7 上已完成 48 / 96 / 192 kHz（16-bit 与 24-in-32-bit）事件驱动 WASAPI 独占放音与 I2S3 DMA / DW-HDMI ACR 实时时钟锁相验证；长时间 A/V 同步采集量化及外接 I2S/DMIC/SPDIF 硬件验证待后续完善。
