/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>

// Non-owning descriptor table. Only DeviceAddress is valid for hardware.
typedef struct {
    PVOID CpuAddress;
    PHYSICAL_ADDRESS DeviceAddress;
    SIZE_T Length;
} SUNXI_DMA_RING;

// Nonpaged; through DISPATCH_LEVEL. Caller provides resident storage.
// Zero-initialize Ring before first use; a failed bind preserves the old view.
NTSTATUS SunxiDmaRingBind(SUNXI_DMA_RING *Ring, PVOID CpuAddress,
    PHYSICAL_ADDRESS DeviceAddress, SIZE_T Capacity, SIZE_T RequiredBytes,
    ULONG Alignment, ULONG AddressBits);

typedef struct {
    SUNXI_DMA_RING Ring;
    PDMA_ADAPTER Adapter;
    PVOID Allocation;
    PHYSICAL_ADDRESS LogicalBase;
    ULONG AllocationBytes;
} SUNXI_DMA_ALLOCATION;

// PASSIVE_LEVEL. Zero-initialize the owner. Adapter must outlive allocation.
// Serialize access; stop DMA and relinquish all device ownership before Free.
NTSTATUS SunxiDmaAllocate(PDMA_ADAPTER Adapter, SIZE_T Bytes, ULONG Alignment,
    ULONG AddressBits, SUNXI_DMA_ALLOCATION *Owner);
VOID SunxiDmaFree(SUNXI_DMA_ALLOCATION *Owner);
