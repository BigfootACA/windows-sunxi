# `sunxi_ehci` — Allwinner USB 2.0 EHCI Host Controller Driver (UCX) Status Matrix

> [中文](../../zh/status/sunxi_ehci.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_ehci/`](../../../drivers/sunxi_ehci/) |
| **Hardware ID / Binding** | `ACPI\RADXA321` |
| **Windows Setup Class** | USB (`{36fc9e60-c465-11cf-8056-444553540000}`) |
| **Driver Model** | KMDF + UCX 1.4 (handles Allwinner non-coherent DMA cache maintenance) |
| **Verification** | Radxa Cubie A7Z (verified with AIC8800 Wi-Fi/BT and USB peripherals) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| USB 2.0 Control, Bulk & Interrupt Transfers | ✅ | AIC8800 Wi-Fi & BT enumerate and transfer cleanly on A7Z |
| Several Queued Transfers per Bulk Endpoint | ✅ | Since 1.0.0.4: up to 7 receives / 15 sends on the controller at once; on A7Z, Wi-Fi upload went from about 9.6 to 13 MB/s and the peak download from about 15 to 26 MB/s. `Parameters\BulkQueue=0` turns it off |
| Isochronous Transfers | 🟡 | High-speed devices since 1.0.0.6. Tested on the A7Z with the Bluetooth voice endpoints: about 5,000 packets at each of five bandwidth settings, none lost, 1.000 ms apart; explicit start frames work, repeated cancels do not hang. The content of received data and USB audio devices are not verified |
| Isochronous Transfers of Full-Speed Devices behind a High-Speed Hub (siTD) | 🟡 | Since 1.0.0.9: one packet per frame, in micro-frames that the other endpoints behind the same hub leave free. Only host simulation and the build have passed; not verified with a real device such as a USB headset. Receive endpoints with more than 752 bytes and endpoints with a `bInterval` above 4 are accepted but not scheduled |
| Companion Coordination with `sunxi_ohci` | ✅ | High-speed and full/low-speed handoff verified |
| Port Suspend and Resume | 🟡 | Since 1.0.0.8: resume started by the system verified on the A7Z; resume started by the device (remote wake) has only passed host simulation |

## Known Limitations & Notes

- Versions before 1.0.0.2 could lose a transfer under heavy receive load, seen as Wi-Fi drops on A7Z; use a newer version.
- The controller stays in D0 and the driver does not advertise standby wake; waking the system from standby through a USB device is not supported yet.
