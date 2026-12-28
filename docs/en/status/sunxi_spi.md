# Allwinner SPI controller (`sunxi_spi`)

[中文](../../zh/status/sunxi_spi.md) · [Driver](../../../drivers/sunxi_spi/)

**1.0.0.1 — ARM64 build and host tests only.** No physical SPI peripheral
was exercised. This KMDF/SpbCx driver matches `ACPI\RADXA160`.

| Path | Offline coverage |
|---|---|
| Clock and chip select | Firmware supplies a fixed module clock. The target must match it exactly (187.5 kHz to 100 MHz). Modes 0-3, both polarities, native CS 0-3 gated by the firmware mask. |
| PIO | 8-bit MSB-first four-wire reads/writes, up to 32 transfers sharing one CS assertion, fragmented MDLs and 64-byte bursts. No per-transfer delays. |
| Full duplex | One write followed by one read descriptor, simultaneous clocks, zero padding for a short write, discarded excess input and caller byte counts. |
| Recovery | All four FIFO errors, short reads, stuck XCH, timeout, cancellation, soft-reset failure, retry, D0/D3 and a missing MMIO mapping. |

Run `python3 tests/system/test-spi-host.py` from the repository root.
The test uses the actual transfer and completion routines with mock MMIO and
OS callbacks. Hardware timing, interrupts and sleep transitions need board
verification. Firmware owns the clock divider. The driver does not write the
legacy offset 0x24 or the bit-aligned clock register.

References include A733 User Manual v0.91, PDF pp. 1428, 1430-1443 and 1450,
and Microsoft's [full-duplex transfer requirements](https://learn.microsoft.com/en-us/windows-hardware/drivers/spb/handling-ioctl-spb-full-duplex-requests).
