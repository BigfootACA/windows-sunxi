# `sunxi_gmac` — Allwinner DesignWare GMAC Gigabit Ethernet Driver Status Matrix

> [中文](../../zh/status/sunxi_gmac.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_gmac/`](../../../drivers/sunxi_gmac/) |
| **Hardware ID / Binding** | `ACPI\RADXA400` |
| **Windows Setup Class** | Net (`{4d36e972-e325-11ce-bfc1-08002be10318}`) |
| **Driver Model** | KMDF + NDIS 6.x miniport driver (supports GMAC / GMAC-210) |
| **Verification** | Build-only (A7Z has no onboard Ethernet; CM-A7 uses PCIe RTL8125; targets GMAC boards like Cubie A5E) |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| NDIS 6.x TX/RX Queues, DMA Rings & MDIO/PHY | 🟡 | Implemented and build-verified; awaiting GMAC-equipped hardware (e.g., A5E) for link & throughput tests |

## Known Limitations & Notes

- Not yet traffic-tested on GMAC hardware.
