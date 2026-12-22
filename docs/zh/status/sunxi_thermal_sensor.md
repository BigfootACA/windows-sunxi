# `sunxi_thermal_sensor` — Allwinner THS 片上温度传感器驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_thermal_sensor.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_thermal_sensor/`](../../../drivers/sunxi_thermal_sensor/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA510`、`ACPI\RADXA512` |
| **Windows 安装类** | Thermal (`{ca301ce1-74fc-45ea-a557-461ef48b9e37}`) |
| **驱动模型** | KMDF Windows 温度传感器驱动（`IOCTL_THERMAL_READ_TEMPERATURE`，支持 5 路物理通道 + 6 个 ACPI 热区） |
| **验证状态** | Radxa Cubie A7Z & CM-A7（全 6 通道与被动/临界温控联动实机验收通过） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| 5 路物理 THS 温度读取与 ACPI 热区上报 | ✅ | A7Z 与 CM-A7 均稳定上报主设备与 5 个分通道温度 |
| CPU / GPU / NPU 温控降频联动（`_PSV` 95 °C / `_CRT` 110 °C） | ✅ | 已与 `sunxi_gpu`、`sunxi_vivante_npu` 和 Windows WMI 热区闭环验证 |

## 已知限制与备注

- 温度校准系数依赖 SoC SID/固件表，新家族需补充对应校准参数。
