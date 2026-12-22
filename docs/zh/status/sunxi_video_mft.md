# `sunxi_video_mft` — Media Foundation 硬件编解码 MFT（用户态 DLL）状态矩阵

> 中文 | [English](../../en/status/sunxi_video_mft.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`umd/sunxi_video_mft/`](../../../umd/sunxi_video_mft/) |
| **硬件 ID / 匹配方式** | `随 `sunxi_gpu` / `sunxi_cedar_ve` INF 注册为系统 MFT` |
| **Windows 安装类** | Media Foundation Transform（ARM64 + x86 WOW64 双视图） |
| **驱动模型** | COM / Media Foundation 异步与同步硬件 MFT（解码 + 编码） |
| **验证状态** | Radxa Cubie A7Z & CM-A7（ARM64 + x86 WOW64 实机验证） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| 硬件解码 MFT（MJPEG / MPEG-4 / H.263 / FLV1 / VC-1） | ✅ | 补齐 Windows 收件箱解码器无法路由至 Cedar VE 的格式，Source Reader 自动选用，ARM64 & x86 均通过 |
| 硬件编码 MFT（H.264 / HEVC / MJPEG） | ✅ | 支持 `MFTEnumEx` 激活、Sink Writer MP4 封装、`ICodecAPI` 动态码率/GOP/CBR-VBR 切换与强制 IDR |
| 显式零拷贝直连转码（`SUNXI_VIDEO_DIRECT_OUTPUT`） | ✅ | 支持 320×240 / 720p / 1080p 零回读直连转码与有理数帧率时钟（ARM64/x86 字节一致） |
| 通用 MF `MF_SA_D3D11_BINDFLAGS` 自动绑定实验路径 | ⏸️ | 源码已保留，默认通过 `SUNXI_MFT_ENABLE_AUTO_BIND_HINT=0` 关闭（仅完成构建校验，未上板验证） |

## 已知限制与备注

- 默认保持已板测的显式直连路径；未板测的自动纹理绑定提示需显式定义 `SUNXI_MFT_ENABLE_AUTO_BIND_HINT=1` 才启用。
