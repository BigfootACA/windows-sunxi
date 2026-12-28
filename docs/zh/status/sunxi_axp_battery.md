# `sunxi_axp_battery` — X-Powers AXP 电池与电量计驱动状态矩阵

> 中文 | [English](../../en/status/sunxi_axp_battery.md) · [返回仓库总览](../../../README.zh.md)

## 基本信息

| 属性 | 说明 |
|---|---|
| **源码路径** | [`drivers/sunxi_axp_battery/`](../../../drivers/sunxi_axp_battery/) |
| **硬件 ID / 匹配方式** | `ACPI\RADXA502` |
| **Windows 安装类** | Battery (`{72631e54-78a4-11d0-bcf7-00aa00b7b32a}`) |
| **驱动模型** | WDM 电池类微型驱动（Battery Class Minidriver，`Battc.lib`） |
| **验证状态** | 编译构建 + 主机单元测试（A7Z 与 CM-A7 无板载电池；AXP8191 仅含稳压器无电池充放电模块，AXP515 BMU 处于禁用状态） |

状态图例：✅ 已实机验证 · 🟡 仅构建 / 部分实现 · 🚧 进行中 · ⏳ 待办 · ⏸️ 已暂停

## 功能子状态矩阵

| 子功能 | 状态 | 说明 |
|---|---|---|
| Windows 电池类微型驱动（`Battc.lib`） | 🟡 | 实现 `QueryTag`、`QueryStatus`、`QueryInformation`（`BatteryInformation` / `BatteryEstimatedTime` / `BatteryTemperature`）、`SetStatusNotify`（校验当前有效标签并配合提供者无条件变更通知）、`DisableStatusNotify` 及 WDM PnP 与设备 D 状态 IRP 处理 |
| 遥测校验与状态机 | 🟡 | 仅完成主机单元测试（GCC/Clang + ASan/UBSan，`tests/system/test-axp-battery.py`、`tests/system/test-driver-units.py`）：覆盖单位换算、充放电/危急标志、电池代际与标签单调性、提供者 `Read` 错误透传及供电门控状态迁移 |
| 父级 BMU Provider 接口绑定（`SUNXI_BATTERY_PROVIDER`） | 🟡 | 通过 `IRP_MN_QUERY_INTERFACE` 消费父级电源管理芯片提供者接口；A7Z/CM-A7 尚未启用 AXP515 硬件提供者 |

## 已知限制与备注

- 当前实测的 A733 开发板均无板载电池组且未启用 AXP515 BMU，在固件建立明确的 BMU 父子关系前，`ResolveExactParent` 保持返回 `STATUS_DEVICE_NOT_READY`。
- 所有 SPB/I2C 寄存器访问均归父级 BMU 提供者负责（见 `battery_provider.h`），`sunxi_axp_battery` 本身不直接执行硬件总线 I/O。
- `IRP_MJ_POWER` 仅响应设备 D 状态 `IRP_MN_SET_POWER`（非 D0 时门控提供者读取，D0 恢复时调用 `BatteryClassStatusNotify`），尚未通过 `PoRequestPowerIrp` 将系统 S-IRP 转换为设备 D-IRP。
