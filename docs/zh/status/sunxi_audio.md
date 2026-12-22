# `sunxi_audio` — Allwinner 综合音频驱动（HDMI / I2S / DMIC / SPDIF）状态矩阵

> 中文 | [English](../../en/status/sunxi_audio.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_audio/`](../../../drivers/sunxi_audio/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA700`、`ACPI\RADXA710`、`ACPI\RADXA720`、`ACPI\RADXA730` |
| **Windows 安装类** | MEDIA (`{4d36e96c-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | ACX 1.1 / WaveRT 音频驱动（集成 DW HDMI Audio、I2S、DMIC、SPDIF） |
| **验证状态** | Radxa CM-A7（`24.1.0.7`：HDMI 音频绑定 `sunxi_gpu`、热插拔/ELD、GPU 热重启同步解绑、WASAPI 共享/独占与 WinMM 48 kHz 放音及静音控制已实机验证）；Radxa Cubie A7Z（设备管理器枚举正常） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| DW HDMI 音频输出（`RADXA710` + `RADXA700\3`） | ✅ | 已与 `sunxi_gpu`（`1.0.0.687`）打通 HDMI 音频提供者接口（PnP 接口 + `\Callback\SunxiHdmiAudio` + EDID/ELD 同步 + `ACXJACK`/`ACXMUTE`），在 CM-A7 实机通过 WASAPI 共享/独占 48 kHz 放音、`ConfigureAudio` 与 `SetAudioMute` 验证 |
| I2S 音频接口（`RADXA700`） | 🟡 | I2S WaveRT 渲染链路（`SunxiI2sRender`）已随 HDMI Hub 在 CM-A7 实机验证；外接模拟/I2S Codec 放音与录音路径待外设验证 |
| DMIC 数字麦克风与 SPDIF（`RADXA720` / `RADXA730`） | 🟡 | 源码已合入并随统一 INF 构建，待对应硬件接口验证 |

## 已知限制与备注

- HDMI 音频端点在 CM-A7 上已完成 WASAPI 共享/独占 48 kHz 放音及 DW-HDMI 寄存器编程验证；更高采样率（96 / 192 kHz）与长时间 A/V 同步量化采集待后续完善。
