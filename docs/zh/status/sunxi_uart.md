# `sunxi_uart` — Allwinner DesignWare APB UART 串口驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_uart.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_uart/`](../../../drivers/sunxi_uart/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA120` |
| **Windows 安装类** | Ports (`{4d36e978-e325-11ce-bfc1-08002be10318}`) |
| **驱动模型** | KMDF + SerCx2 串口驱动（PIO + 256B FIFO） |
| **验证状态** | Radxa Cubie A7Z（SerCx2 接口实机验证通过） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| SerCx2 读写与 256 字节 FIFO 通信 | ✅ | A7Z UART1 实测可正常打开 SerCx 接口通信 |
| 传统 Win32 `COMx` 符号链接 | 🟡 | 按 SerCx2 模型暴露友好名称，不提供传统 `COM1` 路径；UART0 保留给固件 SPCR 控制台 |

## 已知限制与备注

- 尚未接入 DMA 传输模式。
