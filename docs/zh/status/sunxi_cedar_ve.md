# `sunxi_cedar_ve` — Cedar 视频编解码引擎内核驱动（VE / VE2）状态矩阵

> 中文 | [English](../../en/status/sunxi_cedar_ve.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_cedar_ve/`](../../../drivers/sunxi_cedar_ve/) |
| **硬件 ID / 匹配方式** | ACPI\RADXA900（解码器 VE）、ACPI\RADXA901（编码器 VE2） |
| **Windows 安装类** | MEDIA (`{4d36e96c-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | KMDF 内核驱动（同服务挂载解码器与编码器）+ 集成系统编码 MFT 注册 |
| **验证状态** | Radxa Cubie A7Z & CM-A7（Allwinner A733，ARM64 + x86 WOW64 实机验证） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| H.264 / HEVC（含 Main 10）/ VP8 / VP9 硬件解码 | ✅ | 与 FFmpeg 参考逐比特一致，联动 D3D11 DXVA / D3D9 DXVA2 / D3D12 / Vulkan |
| MPEG-1/2 / MJPEG / MPEG-4 Part 2 / H.263 / FLV1 / VC-1 硬解 | 🟡 | 经硬件 MFT / DXVA 全通（VC-1 SP/MP/AP 渐进与多切片/隔行通过）；MPEG-4 隔行+qpel 仍存在细微色度取整误差 |
| VE2 H.264 / HEVC / MJPEG 硬件编码（最高 4K） | ✅ | ARM64 & x86 双架构实测通过，支持 CQP / 平均码率 / CBR + VUI/HRD/SEI，动态改码率/GOP/模式与强制 IDR |
| GPU NV12 分散页纹理零拷贝直传（IOMMU） | ✅ | 720p/1080p/4K 纹理直连与双槽只读码流输出已双架构验证，无回读 |
| 32 位 x86（WOW64）系统编码 MFT | ✅ | 双视图 INF 注册，ARM64 与 x86 编码输出逐字节一致 |
| 高分辨率 P 帧编码与实时采集 | 🚧 | 单参考 P 帧当前上限 `768×432`，720p/1080p/4K 为全 IDR；文件转码持续 30 fps 仍受存储写盘长尾波动影响 |

## 已知限制与备注

- 非提权用户对 `RADXA901` 仅具只写权限（应用编码路径），诊断与可写输入映射需管理员/SYSTEM 权限；直接 D3D12 编码非提权访问待后续统一 ACL。
- 高清（>768×432）帧间 P 帧编码及真实摄像头采集路径尚未完成板测。
