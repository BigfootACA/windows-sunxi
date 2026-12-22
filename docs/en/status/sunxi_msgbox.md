# `sunxi_msgbox` — Allwinner Msgbox Inter-Processor Messaging Driver Status Matrix

> [中文](../../zh/status/sunxi_msgbox.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_msgbox/`](../../../drivers/sunxi_msgbox/) |
| **Hardware ID / Binding** | `ACPI\RADXA010` |
| **Windows Setup Class** | System (`{4d36e97d-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | KMDF mailbox framework (SCP coprocessor ownership remains with firmware PSCI) |
| **Verification** | Build-only / reserved (A733 SCP power stays owned by firmware PSCI; no Windows firmware loader) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| Msgbox Channel Transport Framework | 🟡 | Compiled and ready; no coprocessor node exposed to Windows on A733 |

## Known Limitations & Notes

- SCP remains exclusively owned by firmware PSCI.
