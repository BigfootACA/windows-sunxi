# `sunxi_infrared_remote` — Allwinner 红外接收与发射驱动（IR_RX / IR_TX）状态矩阵

> 中文 | [English](../../en/status/sunxi_infrared_remote.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_infrared_remote/`](../../../drivers/sunxi_infrared_remote/) |
| **硬件 ID / 匹配方式** | ACPI\RADXA610（IR_RX）、ACPI\RADXA611（IR_TX） |
| **Windows 安装类** | HIDClass (`{745a17a0-74d3-11d0-b6fe-00a0c90f57da}`) |
| **驱动模型** | KMDF HID 遥控器微型驱动（同服务支持接收解码与红外发射） |
| **验证状态** | Radxa Cubie A7Z、CM-A7 与 Cubie A7A（IR_RX 已加载；IR_TX 已构建，待外接红外发射管测波形） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| IR_RX 红外接收与协议解码（`RADXA610`） | ✅ | A7Z 设备枚举加载正常；`1.0.0.3` 已在 CM-A7（`oem16.inf`）与 Cubie A7A（`oem136.inf`）实机加载通过（`Status=OK`，系统事件日志零报错） |
| IR_TX 红外发射（`RADXA611`） | 🚧 | 驱动与测试工具 `tools/ir-transmit.c` 已构建；A7Z/CM-A7 板上无发射 LED，需外接 PH16 红外灯或示波器验证波形 |

## 已知限制与备注

- IR_TX 硬件波形尚未在物理红外发射管上实测。

## IR_TX 1.0.0.3（仅主机验证）

驱动按固件提供的 12 MHz 固定时钟计算载波和脉宽。在选定占空比下，编码器比较相邻
两个合法分频值产生的频率，选择更接近目标的一个。每个非循环包最多使用 128 字节
FIFO，末尾保持低电平。写入 FIFO 前会回读空闲计数阈值和发送启动阈值。

主机测试扫描 20–60 kHz 载波，覆盖全部 65,536 种 NEC 地址和命令组合，并模拟寄存器
写入失败、取消、复位卡住和等待空闲超时。沿用的“长度减一”启动阈值、实际输出频率
与极性仍需示波器验证。参考 A733 用户手册 v0.91 的 PDF 第 1929、1932–1938 页。
