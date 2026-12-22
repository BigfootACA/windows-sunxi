/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
#include <wdf.h>
#include "i2s_hw.h"

/*
 * Cyclic audio buffer + Windows System DMA (FixedDMA -> sunxi_dma HAL extension)
 * with PIO timer fallback when FixedDMA is absent.
 */
typedef struct _SUNXI_I2S_DMA_STREAM {
    PDMA_ADAPTER DmaAdapter;
    PVOID CommonVa;
    PHYSICAL_ADDRESS CommonPa;
    SIZE_T BufferBytes;
    ULONG PacketCount;
    ULONG PacketBytes;
    PMDL BufferMdl;
    PVOID MapRegisterBase;
    BOOLEAN UsingSystemDma;
    BOOLEAN Running;
    ULONG DmaChannel;
    ULONG DmaRequestLine;
    PHYSICAL_ADDRESS TxFifoPhys;
    WDFTIMER PioTimer;
    ULONG PioByteCursor;
    ULONGLONG BytesPlayedBase;
    ULONG LastDmaRemaining;
    SUNXI_I2S_HW_IO HwIo;
    KSPIN_LOCK Lock;
} SUNXI_I2S_DMA_STREAM;

NTSTATUS SunxiI2sDmaCreate(
    _In_ WDFDEVICE Device,
    _In_ const SUNXI_I2S_HW_IO *HwIo,
    _In_ PHYSICAL_ADDRESS TxFifoPhys,
    _In_ BOOLEAN HasFixedDma,
    _In_ ULONG DmaChannel,
    _In_ ULONG DmaRequestLine,
    _In_ ULONG PacketCount,
    _In_ ULONG PacketBytes,
    _Out_ SUNXI_I2S_DMA_STREAM *Stream);

VOID SunxiI2sDmaDestroy(_Inout_ SUNXI_I2S_DMA_STREAM *Stream);

NTSTATUS SunxiI2sDmaStart(_Inout_ SUNXI_I2S_DMA_STREAM *Stream);
VOID SunxiI2sDmaStop(_Inout_ SUNXI_I2S_DMA_STREAM *Stream);

/* Returns current packet index (0..PacketCount-1) and total bytes played since Start. */
VOID SunxiI2sDmaQueryPosition(
    _Inout_ SUNXI_I2S_DMA_STREAM *Stream,
    _Out_ PULONG CurrentPacket,
    _Out_ PULONGLONG BytesPlayed);
