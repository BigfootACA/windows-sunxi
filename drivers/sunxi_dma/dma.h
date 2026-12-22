/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <wdm.h>
#include <nthalext.h>

#define SUNXI_DMA_CHANNELS 16u
#define SUNXI_DMA_DRQ_COUNT 64u
#define SUNXI_DMA_MMIO 0x04601000u
#define SUNXI_DMA_MMIO_BYTES 0x2000u
#define SUNXI_DMA_GSIV 141u
#define SUNXI_DMA_VENDOR 0x58444152u
#define SUNXI_DMA_DEVICE 0xa140u
#define SUNXI_DMA_IP 0x0106u
#define SUNXI_DMA_MAX_LLI 128u
#define SUNXI_DMA_MAX_BLOCK 0x100000u
#define SUNXI_DMA_END 0xfffff800u

typedef struct {
    ULONG Config;
    ULONG Source;
    ULONG Destination;
    ULONG Bytes;
    ULONG Parameter;
    ULONG Next;
} SUNXI_LLI;
C_ASSERT(sizeof(SUNXI_LLI) == 24);

typedef struct {
    ULONG Request;
    ULONG TxFifo;
    ULONG RxFifo;
    UCHAR Width;
} SUNXI_DMA_ENDPOINT;

typedef struct {
    ULONG Count;
    ULONG TotalBytes;
    BOOLEAN Loop;
} SUNXI_DMA_TRANSFER;

typedef struct {
    USHORT OwnedMask;
    UCHAR ChannelCount;
} SUNXI_DMA_CONFIG;

NTSTATUS SunxiDmaReadResources(const CSRT_RESOURCE_GROUP_HEADER *Group,
    SIZE_T Bytes, SUNXI_DMA_CONFIG *Config);
const SUNXI_DMA_ENDPOINT *SunxiDmaFindEndpoint(ULONG Request, ULONG LogicalChannel);
NTSTATUS SunxiDmaValidateDescriptorTable(const SUNXI_LLI *Table,
    ULONGLONG TableAddress, ULONG Capacity);
NTSTATUS SunxiDmaBuildChain(SUNXI_LLI *Table, ULONGLONG TableAddress, ULONG Capacity,
    PDMA_SCATTER_GATHER_LIST Memory, ULONG Request, ULONG LogicalChannel,
    ULONGLONG RegisterAddress, BOOLEAN WriteToDevice, BOOLEAN Loop, ULONG PayloadBits,
    SUNXI_DMA_TRANSFER *Transfer);
