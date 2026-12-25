/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
#include <wdf.h>
#include "i2s_hw.h"

/*
 * Cyclic playback buffer for one I2S transmitter.
 *
 * With a DMA channel (the second memory resource of the I2S device: the 0x40
 * bytes of channel registers the firmware handed over) the channel walks a
 * ring of descriptors, one per packet, and needs no interrupt. Without one a
 * 1 ms timer fills the FIFO.
 */
#define SUNXI_I2S_DMA_CHANNEL_BYTES 0x40u

typedef struct _SUNXI_I2S_DMA_LLI SUNXI_I2S_DMA_LLI;

/* CompletedPacket counts from 0 since the stream was prepared. */
typedef VOID SUNXI_I2S_PACKET_DONE(_In_ PVOID Context, _In_ ULONGLONG CompletedPacket);

typedef struct _SUNXI_I2S_DMA_STREAM {
    SUNXI_I2S_HW_IO HwIo;
    PUCHAR ChannelRegs;          /* NULL: timer-fed */
    ULONG RequestLine;
    ULONG FifoPhys;
    ULONG SampleBytes;           /* 2 or 4: one FIFO write per sample */

    PVOID BufferVa;              /* non-cached, below 4 GiB */
    PMDL BufferMdl;
    ULONG BufferPhys;
    SIZE_T BufferBytes;
    ULONG PacketCount;
    ULONG PacketBytes;
    SUNXI_I2S_DMA_LLI *Lli;      /* own page: the buffer is mapped to user mode */
    ULONG LliPhys;

    WDFTIMER Timer;
    SUNXI_I2S_PACKET_DONE *PacketDone;
    PVOID PacketDoneContext;

    KSPIN_LOCK Lock;             /* guards everything below */
    BOOLEAN Armed;               /* started since the last stop (running or paused) */
    BOOLEAN Running;
    ULONG LastOffset;            /* the channel's last read offset in the ring */
    ULONG PioByteCursor;
    ULONGLONG SamplesSent;
    ULONGLONG SamplesPlayed;
    ULONGLONG PacketsReported;
} SUNXI_I2S_DMA_STREAM;

typedef struct {
    SUNXI_I2S_HW_IO HwIo;
    PHYSICAL_ADDRESS TxFifoPhys;
    PUCHAR ChannelRegs;
    ULONG RequestLine;
    ULONG SampleBytes;
    ULONG PacketCount;
    ULONG PacketBytes;
    SUNXI_I2S_PACKET_DONE *PacketDone;
    PVOID PacketDoneContext;
} SUNXI_I2S_DMA_CONFIG;

NTSTATUS SunxiI2sDmaCreate(
    _In_ WDFDEVICE Device,
    _In_ const SUNXI_I2S_DMA_CONFIG *Config,
    _Out_ SUNXI_I2S_DMA_STREAM *Stream);
VOID SunxiI2sDmaDestroy(_Inout_ SUNXI_I2S_DMA_STREAM *Stream);

/* Start from the first packet, or go on after a pause. PASSIVE_LEVEL. */
NTSTATUS SunxiI2sDmaStart(_Inout_ SUNXI_I2S_DMA_STREAM *Stream);
VOID SunxiI2sDmaPause(_Inout_ SUNXI_I2S_DMA_STREAM *Stream);
VOID SunxiI2sDmaStop(_Inout_ SUNXI_I2S_DMA_STREAM *Stream);

/* Stop a channel whatever state it was left in. */
VOID SunxiI2sDmaQuiesceChannel(_In_ PUCHAR ChannelRegs);

/* Packets fetched since the stream was prepared, and bytes that left the FIFO. */
VOID SunxiI2sDmaQueryPosition(
    _Inout_ SUNXI_I2S_DMA_STREAM *Stream,
    _Out_opt_ PULONG CurrentPacket,
    _Out_opt_ PULONGLONG BytesPlayed);
