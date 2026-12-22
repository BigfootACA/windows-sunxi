# `sunxi_g2d` — Allwinner G2D 2D 图形加速引擎驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_g2d.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_g2d/`](../../../drivers/sunxi_g2d/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA910` |
| **Windows 安装类** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | KMDF 硬件加速驱动（直写 Mixer/Rotator + 内核客户端接口） |
| **验证状态** | Radxa Cubie A7Z（实机板测通过） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| 矩形填充 / Blit（BGRA8、RGB565） | ✅ | 实机 `g2d-ioctl-test` 验证通过 |
| Alpha 混合与 90°/180°/270° 旋转/翻转 | ✅ | 支持 src/src-over/dst-over/src-in/dst-in/add 与最高 4096 旋转 |
| 视频格式缩放与色彩空间转换（NV12/NV21/YUYV → BGRA8/RGB565） | ✅ | BT.601/BT.709 转换实测 276 帧通过（均差 0.24–0.29） |
| RCQ 批量命令队列与更多平面 YUV 格式 | 🚧 | 当前采用直写寄存器模式，RCQ 批处理尚未启用 |

## 已知限制与备注

- 部分桌面与视频处理路径优先由 PowerVR GPU 或 DE352 承担，G2D 保持按需调用。
