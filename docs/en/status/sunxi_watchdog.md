# `sunxi_watchdog` — Allwinner SoC Watchdog Driver Status Matrix

> [中文](../../zh/status/sunxi_watchdog.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_watchdog/`](../../../drivers/sunxi_watchdog/) |
| **Hardware ID / Binding** | `ACPI\RADXA020` |
| **Windows Setup Class** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | KMDF system-hang watchdog driver (`allwinner,wdt-v103`) |
| **Verification** | Radxa Cubie A7Z (running stably on hardware) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| Hardware Watchdog Keep-Alive & Hang Reset | ✅ | Loaded and running on A7Z `WDT0` |

## Known Limitations & Notes

- Verified on `allwinner,wdt-v103` register layout.
