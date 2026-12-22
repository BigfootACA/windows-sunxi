# `sunxi_dma` — Allwinner 系统 DMA 控制器（HAL 扩展）状态矩阵

> 中文 | [English](../../en/status/sunxi_dma.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_dma/`](../../../drivers/sunxi_dma/) |
| **硬件 ID / 匹配方式** | ACPI\RADXA140（CSRT 资源组） |
| **Windows 安装类** | Computer (`{4d36e966-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | Windows HAL Extension DLL（`HalExtSunxiDma.dll`，`nthalext.h` DMA Provider） |
| **验证状态** | 已实现与编译；A7Z 未在生产固件 CSRT 默认挂载（量产需微软签名） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| `HalExtensionInit` 与 `sunxi-dma-v106` 描述符引擎 | 🟡 | 已完成 HAL 扩展实现与编译；测试签名模式下可离线集成，量产需 WHQL/微软签名 |

## 已知限制与备注

- Windows 对 HAL Extension 有严格签名策略；当前音频等驱动内置私有 DMA 或 PIO 路径保证立即可用。
