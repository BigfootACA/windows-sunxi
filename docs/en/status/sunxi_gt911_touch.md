# `sunxi_gt911_touch` — Goodix GT911 I2C Capacitive Touchscreen Driver Status Matrix

> [中文](../../zh/status/sunxi_gt911_touch.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_gt911_touch/`](../../../drivers/sunxi_gt911_touch/) |
| **Hardware ID / Binding** | `ACPI\RADXA630` (`\_SB.TWI1.TCH0`, dynamically published by UEFI `SunxiTwi.c` after live I2C Product ID probe) |
| **Windows Setup Class** | HIDClass (`{745a17a0-74d3-11d0-b6fe-00a0c90f57da}`) |
| **Driver Model** | KMDF `MsHidKmdf` lower filter (SpbCx I2C + GpioClx passive-level IRQ + one-shot 16 ms passive-level safety timer) |
| **Verification** | Radxa Cubie A7A + Radxa Display 8HD (800×1280 5-point touch verified interactively on hardware) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| I2C Product ID & Resolution Probe (`0x8140` / `0x8048`) | ✅ | Reads `PID="911\0"` on A7A `TWI1` (`0x14`) and patches HID logical bounds (`800×1280`) from `_DSD` / chip config |
| Windows Multi-Touch 5-Contact HID Reporting | ✅ | Enumerates `HID\RADXA630` (`HID-compliant touch screen`), `SM_DIGITIZER=0xC1`, `SM_MAXIMUMTOUCHES=5`, with explicit lift-off (`Tip=0`) tracking |
| GpioClx Edge IRQ + Passive Timer Fallback | ✅ | Passive-level interrupt on `PD18` (pin 114) paired with a one-shot 16 ms passive fallback timer |
| Multi-Touch Feature Reports (Max Contacts + THQA) | ✅ | Responds to Feature ID 2 (max 5 contacts) and Feature ID 3 (256-byte THQA blob) |
| Host Unit Test (`test_gt911.c`) | ✅ | Descriptor patching and multi-contact press/move/lift-off state machine verified under ASan/UBSan |

## Known Limitations & Notes

- Firmware only publishes `ACPI\RADXA630` when a live GT911 replies on `0x14` or `0x5D` at boot, preventing ghost devices on headless boards.
- `EvtPrepareHardware` probes I2C before touching `PD19` (`reset-gpios`) to preserve the firmware address strap; it only drives `PD19` high and retries if the initial probe fails.
