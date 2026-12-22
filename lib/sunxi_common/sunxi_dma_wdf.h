/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
#include <wdf.h>
#include "sunxi_dma_mem.h"

typedef struct {
    SUNXI_DMA_RING Ring;
    WDFCOMMONBUFFER Buffer;
} SUNXI_WDF_DMA_ALLOCATION;

// PASSIVE_LEVEL, zero-initialized owner. Free before deleting the DMA enabler.
NTSTATUS SunxiWdfDmaAllocate(WDFDMAENABLER Enabler, SIZE_T Bytes, ULONG Alignment,
    ULONG AddressBits, SUNXI_WDF_DMA_ALLOCATION *Owner);
VOID SunxiWdfDmaFree(SUNXI_WDF_DMA_ALLOCATION *Owner);
