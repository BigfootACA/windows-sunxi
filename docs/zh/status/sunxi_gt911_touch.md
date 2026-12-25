# `sunxi_gt911_touch` — Goodix GT911 I2C 电容触摸屏驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_gt911_touch.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_gt911_touch/`](../../../drivers/sunxi_gt911_touch/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA630`（`\_SB.TWI1.TCH0`，由 UEFI `SunxiTwi.c` 实机探测 GT911 Product ID 后动态发布） |
| **Windows 安装类** | HIDClass (`{745a17a0-74d3-11d0-b6fe-00a0c90f57da}`) |
| **驱动模型** | KMDF `MsHidKmdf` 下层过滤器（SpbCx I2C + GpioClx 被动中断 + 16 ms 单次 Passive 定时器兜底） |
| **验证状态** | Radxa Cubie A7A + Radxa Display 8HD（800×1280 5 点触摸实机交互验证通过） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| I2C 产品 ID 探测与量程读取（`0x8140` / `0x8048`） | ✅ | A7A `TWI1`（`0x14`）实测读出 `PID="911\0"` 并按 ACPI `_DSD` / 芯片配置动态修补 HID 逻辑边界（`800×1280`） |
| Windows Multi-Touch 5 点电容触摸 HID 上报 | ✅ | 枚举 `HID\RADXA630`（`HID-compliant touch screen`），`SM_DIGITIZER=0xC1`、`SM_MAXIMUMTOUCHES=5`，含抬起（`Tip=0`）状态跟踪 |
| GpioClx 边沿中断 + Passive 定时器兜底 | ✅ | `PD18`（pin 114）被动级中断处理，辅以单次 16 ms Passive 定时器防丢抬手事件 |
| 多点触控 Feature 报告（Max Contacts + THQA） | ✅ | 支持 Feature ID 2（最大 5 点）与 Feature ID 3（256 字节 THQA 块） |
| 主机单元测试（`test_gt911.c`） | ✅ | ASan/UBSan 下验证 HID 报告描述符修补与多指按下/移动/抬起状态机全通 |

## 已知限制与备注

- 仅当固件在启动阶段经 I2C 实机探测到 GT911（`0x14` 或 `0x5D`）时才发布 `ACPI\RADXA630`，未接面板时不产生幽灵设备。
- 驱动启动时优先直接探测 I2C，不扰动固件已拉高并锁存地址的 `PD19` 复位脚；仅在首次探测失败时尝试拉高复位脚重试。
