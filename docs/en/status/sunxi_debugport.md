# `sunxi_debugport` — Debug Reserved Port Null-Service INF Package Status Matrix

> [中文](../../zh/status/sunxi_debugport.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_debugport/`](../../../drivers/sunxi_debugport/) |
| **Hardware ID / Binding** | ACPI\RADXA300 (USB0 KDNET), ACPI\HISI0031 (UART0 SPCR) |
| **Windows Setup Class** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | INF-only null-service package preventing yellow bangs on debugger-owned ports |
| **Verification** | Radxa Cubie A7Z & CM-A7 (in active use) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| Bind DBG2 USB0 & SPCR UART0 Cleanly | ✅ | Loads no binary and touches no registers; Device Manager stays clean |

## Known Limitations & Notes

- INF-only placeholder; superseded by higher-version function drivers when enabled.
