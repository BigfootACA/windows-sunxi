# `sunxi_musb` — Allwinner Mentor MUSB OTG 双角色控制器驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_musb.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_musb/`](../../../drivers/sunxi_musb/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA340`、`ACPI\RADXA341`、`ACPI\RADXA342`、`URS\SUNXI_MUSB_FUNCTION`、`URS\SUNXI_MUSB_HOST` |
| **Windows 安装类** | USB (`{36fc9e60-c465-11cf-8056-444553540000}`) |
| **驱动模型** | KMDF + UrsCx（双角色父驱动）+ UCX（主机子设备）+ UFX（设备子设备） |
| **验证状态** | 已完成三角色源码实现、主机单测与编译；A7Z USB0 默认用于 KDNET 或 DWC3，MUSB 实机待适用板卡验收 |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| UrsCx 双角色父驱动 + UCX 主机 + UFX 设备 | 🟡 | 已加固寄存器/FIFO/EP0/Babble/IRQL/取消与电源生命周期路径并扩展 `test_musb_hw.c` 单测，待使用 MUSB OTG 的平台（如 `sun55i`/`sun50i`）实机验收 |

## 已知限制与备注

- A733 板卡当前 USB0 走 DWC3，本驱动尚未在实机上跑全量主机/设备角色切换。
