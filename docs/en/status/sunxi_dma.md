# `sunxi_dma` — Allwinner System DMA Controller (HAL Extension) Status Matrix

> [中文](../../zh/status/sunxi_dma.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_dma/`](../../../drivers/sunxi_dma/) |
| **Hardware ID / Binding** | ACPI\RADXA140 (CSRT Resource Group) |
| **Windows Setup Class** | Computer (`{4d36e966-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | Windows HAL Extension DLL (`HalExtSunxiDma.dll`, `nthalext.h` DMA Provider) |
| **Verification** | Implemented and built; not loaded by default via CSRT on A7Z (production requires Microsoft signing) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| `HalExtensionInit` & `sunxi-dma-v106` Descriptor Engine | 🟡 | Implemented and compiled; test-signing works for bring-up while production requires Microsoft signing |

## Known Limitations & Notes

- Windows enforces strict signing for HAL extensions; audio/bus drivers keep self-contained paths where needed.
