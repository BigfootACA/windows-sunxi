# `sunxi_gmac` — Allwinner DesignWare GMAC Ethernet

[中文](../../zh/status/sunxi_gmac.md) · English · [Repository overview](../../../README.md)

The [NDIS 6.30 miniport](../../../drivers/sunxi_gmac/) binds to `ACPI\RADXA400`
on the Radxa Cubie A7A. GMAC0 uses DWMAC 5.20 at `0x04500000` and the
firmware-selected PHY at address 1 (ID `7b74:4412`).

| Version | Verification | Result |
|---|---|---|
| 1.0.0.2 | A7A hardware | With the cable connected at boot, Windows reported a 1 Gbps link and traffic passed. This is the negotiated rate, not a throughput measurement. |
| 1.0.0.3 | A7A hardware | Cold and warm restarts with the cable connected passed. The adapter (oem93.inf) negotiated 1 Gbps. The board operator reported stable SSH and no observed packet loss during GPU regression tests. |
| 1.0.0.3 | Host tests | Unplugged boot, insertion, removal, 10/100/1000 Mbps full and half duplex, MDIO failures, queue recovery and pause/restart passed offline. Physical cable hotplug and 100/1000 Mbps transitions are pending. |

## Link recovery

The first unplugged-boot observation included a kernel debugger break before
the 2-second poll could run. It does not establish a hardware failure in 1.0.0.2.
Version 1.0.0.3 requires both the poll timer and its worker to be allocated.
A one-second timer queues a passive worker even without packet interrupts.
The worker reads BMSR twice at the same PHY address, checks the negotiated
capabilities and samples BMSR again before reporting a change to NDIS.

A disconnect closes packet admission and stops DMA before descriptor reuse.
On reconnection the driver rebuilds the rings and restarts both queues.
A live rate or duplex change preserves the ring indices and reissues the tails.

Run `python3 tests/system/test-gmac-link.py` from the repository root.
For hardware verification, boot without a cable, insert it with the kernel
running, check link speed and bidirectional traffic, then unplug and repeat
with 100 Mbps and 1 Gbps peers. Record any reset or need to restart the adapter.
