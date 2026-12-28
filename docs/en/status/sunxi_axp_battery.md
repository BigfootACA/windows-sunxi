# `sunxi_axp_battery` — X-Powers AXP Battery Monitor Driver Status Matrix

> [中文](../../zh/status/sunxi_axp_battery.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_axp_battery/`](../../../drivers/sunxi_axp_battery/) |
| **Hardware ID / Binding** | `ACPI\RADXA502` |
| **Windows Setup Class** | Battery (`{72631e54-78a4-11d0-bcf7-00aa00b7b32a}`) |
| **Driver Model** | WDM Battery Class Minidriver (`Battc.lib`) |
| **Verification** | Build-only + host unit tests (A7Z & CM-A7 have no onboard battery; AXP8191 is a regulator-only PMIC and AXP515 BMU is disabled) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| Windows Battery Class Minidriver (`Battc.lib`) | 🟡 | Implements `QueryTag`, `QueryStatus`, `QueryInformation` (`BatteryInformation`, `BatteryEstimatedTime`, `BatteryTemperature`), `SetStatusNotify` (active-tag validation with unconditional provider notifications), `DisableStatusNotify`, and WDM PnP/device D-state IRP handling |
| Telemetry Validation & State Machine | 🟡 | Host-tested only under GCC/Clang with ASan/UBSan (`tests/system/test-axp-battery.py`, `tests/system/test-driver-units.py`): unit scaling, critical/charging/discharging flags, pack generation/tag monotonicity, provider `Read` error propagation, and power-gate state transitions |
| Parent BMU Provider Binding (`SUNXI_BATTERY_PROVIDER`) | 🟡 | Consumes `IRP_MN_QUERY_INTERFACE` provider contract; parent AXP515 hardware provider is not enabled on A7Z/CM-A7 |

## Known Limitations & Notes

- No battery-equipped A733 board with an enabled AXP515 BMU has been tested yet; `ResolveExactParent` intentionally returns `STATUS_DEVICE_NOT_READY` until a firmware-verified BMU child relationship exists.
- All SPB/I2C register I/O belongs to the parent BMU provider (`battery_provider.h`); `sunxi_axp_battery` performs no direct hardware I/O.
- `IRP_MJ_POWER` reacts to device D-state `IRP_MN_SET_POWER` IRPs (gating provider reads in non-D0 and notifying `BatteryClassStatusNotify` on D0), but this FDO does not yet synthesize D-IRPs from system S-IRPs via `PoRequestPowerIrp`.
