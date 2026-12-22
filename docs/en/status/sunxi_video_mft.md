# `sunxi_video_mft` — Media Foundation Hardware Decode/Encode MFTs (User-Mode DLL) Status Matrix

> [中文](../../zh/status/sunxi_video_mft.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`umd/sunxi_video_mft/`](../../../umd/sunxi_video_mft/) |
| **Hardware ID / Binding** | `Registered as system MFTs via `sunxi_gpu` / `sunxi_cedar_ve` INFs` |
| **Windows Setup Class** | Media Foundation Transform（ARM64 + x86 WOW64 双视图） |
| **Driver Model** | COM / Media Foundation async & sync hardware MFTs (decode + encode) |
| **Verification** | Radxa Cubie A7Z & CM-A7 (verified on ARM64 + x86 WOW64) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| HW Decode MFT (MJPEG / MPEG-4 / H.263 / FLV1 / VC-1) | ✅ | Covers formats inbox decoders cannot route to Cedar VE; auto-selected by Source Reader on ARM64 & x86 |
| HW Encode MFT (H.264 / HEVC / MJPEG) | ✅ | Supports `MFTEnumEx`, Sink Writer MP4 muxing, `ICodecAPI` dynamic bitrate/GOP/CBR-VBR & forced IDR |
| Explicit Zero-Copy Direct Transcode (`SUNXI_VIDEO_DIRECT_OUTPUT`) | ✅ | Verified at 320×240 / 720p / 1080p zero-readback transcode with rational frame clock |
| Experimental Automatic `MF_SA_D3D11_BINDFLAGS` Binding | ⏸️ | Source retained but disabled by default via `SUNXI_MFT_ENABLE_AUTO_BIND_HINT=0` (build-tested only) |

## Known Limitations & Notes

- Verified explicit direct path is default; untested automatic texture binding requires opting in with `SUNXI_MFT_ENABLE_AUTO_BIND_HINT=1`.
