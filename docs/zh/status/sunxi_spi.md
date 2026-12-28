# 全志 SPI 主控制器（`sunxi_spi`）

[English](../../en/status/sunxi_spi.md) · [驱动源码](../../../drivers/sunxi_spi/)

**1.0.0.1 仅通过 ARM64 构建和主机测试，尚未连接物理 SPI 外设。**
驱动采用 KMDF 和 SpbCx，匹配 `ACPI\RADXA160`。

| 功能 | 离线回归范围 |
|---|---|
| 时钟与片选 | 固件提供固定模块时钟，目标速率必须与其一致，范围为 187.5 kHz 至 100 MHz。覆盖模式 0–3、两种片选极性和固件掩码允许的原生 CS 0–3。 |
| PIO | 四线、8 位、高位先行的读写，最多 32 段共用一次片选，支持分段 MDL 和 64 字节突发。不支持段间延时。 |
| 全双工 | 一写一读两个描述符，同时收发。写缓冲区较短时补零，读缓冲区较短时丢弃多余输入，仅统计调用方数据。 |
| 恢复 | 收发 FIFO 四种错误、短读、XCH 卡住、超时、取消、软复位失败与重试、D0/D3 切换、寄存器映射缺失。 |

在仓库根目录运行 `python3 tests/system/test-spi-host.py`。测试模拟寄存器和系统回调，
执行实际传输及完成逻辑。硬件时序、中断和睡眠恢复仍待实测。
时钟分频归固件管理，驱动不会写旧版控制器的 0x24 或位对齐模式的时钟寄存器。

参考 A733 用户手册 v0.91 的 PDF 第 1428、1430–1443、1450 页及
[微软全双工传输要求](https://learn.microsoft.com/en-us/windows-hardware/drivers/spb/handling-ioctl-spb-full-duplex-requests)。
