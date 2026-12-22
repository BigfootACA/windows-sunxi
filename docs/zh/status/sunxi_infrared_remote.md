# `sunxi_infrared_remote` — Allwinner 红外接收与发射驱动（IR_RX / IR_TX）状态矩阵

> 中文 | [English](../../en/status/sunxi_infrared_remote.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_infrared_remote/`](../../../drivers/sunxi_infrared_remote/) |
| **硬件 ID / 匹配方式** | ACPI\RADXA610（IR_RX）、ACPI\RADXA611（IR_TX） |
| **Windows 安装类** | HIDClass (`{745a17a0-74d3-11d0-b6fe-00a0c90f57da}`) |
| **驱动模型** | KMDF HID 遥控器微型驱动（同服务支持接收解码与红外发射） |
| **验证状态** | Radxa Cubie A7Z（IR_RX 已加载；IR_TX 已构建，待外接红外发射管测波形） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| IR_RX 红外接收与协议解码（`RADXA610`） | ✅ | A7Z 设备枚举加载正常 |
| IR_TX 红外发射（`RADXA611`） | 🚧 | 驱动与测试工具 `tools/ir-transmit.c` 已构建；A7Z/CM-A7 板上无发射 LED，需外接 PH16 红外灯或示波器验证波形 |

## 已知限制与备注

- IR_TX 硬件波形尚未在物理红外发射管上实测。
