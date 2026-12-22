# `sunxi_deinterlacer` — Allwinner DI 3.x 硬件去交错器驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_deinterlacer.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_deinterlacer/`](../../../drivers/sunxi_deinterlacer/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA940` |
| **Windows 安装类** | MEDIA (`{4d36e96c-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | KMDF 硬件加速驱动（内核客户端接口 + 私有 IOCTL） |
| **验证状态** | Radxa Cubie A7Z（独立驱动与 `sunxi_gpu` D3D11 视频处理器联动均已板测通过） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| DI301 织帧 / Bob / 运动自适应单双输出 / 静态 TNR | ✅ | 320×240 至 2048×1280 五档分辨率共 140 任务零超时，静态 TNR 误差为 0 |
| D3D11 `VideoProcessorBlt` 硬件联动 | ✅ | 前后参考帧双场序像素校验通过，缺参考帧自动回退 Bob；运动标志缓冲按需延后分配减省 75% 内存 |
| YUV420P → NV12/NV21 硬件织帧 | 🟡 | 硬件存在超时行为，驱动在提交前显式拒绝该组合转换 |

## 已知限制与备注

- CM-A7 上未单独重复全套 DI 压测，主验收在 A7Z 完成。
