/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "i2s_dma.h"

/* A733 user manual 13.1: channel registers (offsets in the channel's 0x40 bytes). */
#define DMA_CH_ENABLE       0x00u
#define DMA_CH_PAUSE        0x04u
#define DMA_CH_DESC         0x08u
#define DMA_CH_SOURCE       0x10u
#define DMA_CH_IRQ_ENABLE   0x34u
#define DMA_CH_IRQ_PENDING  0x38u
#define DMA_CH_IRQ_ALL      0xFu
#define DMA_CH_DESC_HIGH    0x3Cu

/* Descriptor configuration word: source in the low half, destination in the high half. */
#define DMA_CFG_DRQ_DRAM    1u
#define DMA_CFG_IO_MODE     (1u << 8)
#define DMA_CFG_WIDTH_SHIFT 9u
#define DMA_CFG_DEST_SHIFT  16u
#define DMA_WAIT_CYCLES     8u
#define DMA_MAX_PACKAGE     0x1FFFFFCu

struct _SUNXI_I2S_DMA_LLI {
    ULONG Config;
    ULONG Source;
    ULONG Destination;
    ULONG Bytes;
    ULONG Parameter;
    ULONG Next;
};
C_ASSERT(sizeof(SUNXI_I2S_DMA_LLI) == 24);

typedef struct {
    SUNXI_I2S_DMA_STREAM *Stream;
} SUNXI_I2S_TIMER_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(SUNXI_I2S_TIMER_CTX, SunxiI2sTimerCtx)

static EVT_WDF_TIMER SunxiI2sTimerTick;

static VOID ChannelWrite(_In_ PUCHAR regs, _In_ ULONG offset, _In_ ULONG value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(regs + offset), value);
}

VOID SunxiI2sDmaQuiesceChannel(_In_ PUCHAR ChannelRegs)
{
    ChannelWrite(ChannelRegs, DMA_CH_PAUSE, 1u);
    ChannelWrite(ChannelRegs, DMA_CH_ENABLE, 0u);
    ChannelWrite(ChannelRegs, DMA_CH_PAUSE, 0u);
    ChannelWrite(ChannelRegs, DMA_CH_IRQ_ENABLE, 0u);
    ChannelWrite(ChannelRegs, DMA_CH_IRQ_PENDING, DMA_CH_IRQ_ALL);
    /* One beat may still be in flight. The channel only reads memory. */
    KeStallExecutionProcessor(10);
}

/*
 * Lock held. The CPU path counts what it writes; the channel is followed by its read address,
 * looked at every millisecond, long before it can go around the ring. TXCNT is not used:
 * measured on the A733 it advances once per frame, not once per sample as documented.
 */
static VOID UpdateCounters(_Inout_ SUNXI_I2S_DMA_STREAM *s)
{
    if (!s->Armed) return;
    if (s->ChannelRegs) {
        const ULONG source = READ_REGISTER_ULONG((volatile ULONG *)(s->ChannelRegs + DMA_CH_SOURCE));
        const ULONG ring = (ULONG)s->BufferBytes;
        ULONG offset = source - s->BufferPhys;
        if (offset <= ring) {
            offset = (offset % ring) / s->SampleBytes * s->SampleBytes;
            s->SamplesSent += ((offset + ring - s->LastOffset) % ring) / s->SampleBytes;
            s->LastOffset = offset;
        }
    }

    ULONG empty = SunxiI2sHwTxEmptySlots(&s->HwIo);
    if (empty > SUNXI_I2S_TXFIFO_SAMPLES) empty = SUNXI_I2S_TXFIFO_SAMPLES;
    const ULONG waiting = SUNXI_I2S_TXFIFO_SAMPLES - empty;
    const ULONGLONG played = s->SamplesSent > waiting ? s->SamplesSent - waiting : 0u;
    if (played > s->SamplesPlayed) s->SamplesPlayed = played;
}

/* Lock held. */
static VOID FillFifo(_Inout_ SUNXI_I2S_DMA_STREAM *s)
{
    ULONG empty = SunxiI2sHwTxEmptySlots(&s->HwIo);
    if (empty > SUNXI_I2S_TXFIFO_SAMPLES) empty = SUNXI_I2S_TXFIFO_SAMPLES;
    while (empty > 0u) {
        const ULONG left = (ULONG)(s->BufferBytes - s->PioByteCursor) / s->SampleBytes;
        const ULONG chunk = min(left, empty);
        const ULONG written = SunxiI2sHwWriteFifoPio(&s->HwIo,
            (const UCHAR *)s->BufferVa + s->PioByteCursor, s->SampleBytes, chunk);
        if (written == 0u) break;
        s->PioByteCursor += written * s->SampleBytes;
        s->SamplesSent += written;
        if (s->PioByteCursor >= s->BufferBytes) s->PioByteCursor = 0u;
        empty -= written;
    }
}

_Use_decl_annotations_
static VOID SunxiI2sTimerTick(WDFTIMER Timer)
{
    SUNXI_I2S_DMA_STREAM *s = SunxiI2sTimerCtx(Timer)->Stream;
    ULONGLONG first = 0u, end = 0u;
    KIRQL irql;

    KeAcquireSpinLock(&s->Lock, &irql);
    if (s->Running) {
        if (!s->ChannelRegs) FillFifo(s);
        UpdateCounters(s);
        first = s->PacketsReported;
        end = s->SamplesSent * s->SampleBytes / s->PacketBytes;
        s->PacketsReported = end;
    }
    KeReleaseSpinLock(&s->Lock, irql);

    if (s->PacketDone && s->PacketCount > 1u) {
        for (; first < end; ++first) s->PacketDone(s->PacketDoneContext, first);
    }
}

static PVOID AllocateLowMemory(_In_ SIZE_T bytes, _In_ ULONG protect, _Out_ ULONG *phys)
{
    PHYSICAL_ADDRESS low = {0}, high, boundary = {0};
    high.QuadPart = MAXULONG;
    *phys = 0u;
    /* Whole pages: the ring is mapped to user mode, so no stale data may follow it. */
    bytes = ROUND_TO_PAGES(bytes);
    PVOID va = MmAllocateContiguousNodeMemory(bytes, low, high, boundary,
        protect, MM_ANY_NODE_OK);
    if (va) {
        RtlZeroMemory(va, bytes);
        *phys = (ULONG)MmGetPhysicalAddress(va).QuadPart;
    }
    return va;
}

static VOID BuildRing(_Inout_ SUNXI_I2S_DMA_STREAM *s)
{
    const ULONG width = (s->SampleBytes == 2u ? 1u : 2u) << DMA_CFG_WIDTH_SHIFT;
    const ULONG config = (DMA_CFG_DRQ_DRAM | width) |
        ((s->RequestLine | DMA_CFG_IO_MODE | width) << DMA_CFG_DEST_SHIFT);

    for (ULONG i = 0; i < s->PacketCount; ++i) {
        s->Lli[i].Config = config;
        s->Lli[i].Source = s->BufferPhys + i * s->PacketBytes;
        s->Lli[i].Destination = s->FifoPhys;
        s->Lli[i].Bytes = s->PacketBytes;
        s->Lli[i].Parameter = DMA_WAIT_CYCLES;
        s->Lli[i].Next = s->LliPhys + ((i + 1u) % s->PacketCount) * sizeof(s->Lli[0]);
    }
    KeMemoryBarrier();
}

_Use_decl_annotations_
NTSTATUS SunxiI2sDmaCreate(
    WDFDEVICE Device,
    const SUNXI_I2S_DMA_CONFIG *Config,
    SUNXI_I2S_DMA_STREAM *Stream)
{
    RtlZeroMemory(Stream, sizeof(*Stream));
    if ((Config->SampleBytes != 2u && Config->SampleBytes != 4u) ||
        Config->PacketCount == 0u || Config->PacketBytes == 0u ||
        Config->PacketBytes > DMA_MAX_PACKAGE || (Config->PacketBytes % Config->SampleBytes) != 0u ||
        Config->PacketCount > PAGE_SIZE / sizeof(SUNXI_I2S_DMA_LLI) ||
        Config->TxFifoPhys.HighPart != 0 || Config->RequestLine > 63u) {
        return STATUS_INVALID_PARAMETER;
    }

    KeInitializeSpinLock(&Stream->Lock);
    Stream->HwIo = Config->HwIo;
    Stream->ChannelRegs = Config->ChannelRegs;
    Stream->RequestLine = Config->RequestLine;
    Stream->FifoPhys = Config->TxFifoPhys.LowPart;
    Stream->SampleBytes = Config->SampleBytes;
    Stream->PacketCount = Config->PacketCount;
    Stream->PacketBytes = Config->PacketBytes;
    Stream->BufferBytes = (SIZE_T)Config->PacketCount * Config->PacketBytes;
    Stream->PacketDone = Config->PacketDone;
    Stream->PacketDoneContext = Config->PacketDoneContext;

    NTSTATUS status = STATUS_INSUFFICIENT_RESOURCES;

    /* The channel does not snoop; the CPU reads through the cache the user mapping uses. */
    Stream->BufferVa = AllocateLowMemory(Stream->BufferBytes,
        Stream->ChannelRegs ? (PAGE_READWRITE | PAGE_NOCACHE) : PAGE_READWRITE, &Stream->BufferPhys);
    if (!Stream->BufferVa) goto fail;
    Stream->BufferMdl = IoAllocateMdl(Stream->BufferVa, (ULONG)ROUND_TO_PAGES(Stream->BufferBytes),
        FALSE, FALSE, NULL);
    if (!Stream->BufferMdl) goto fail;
    MmBuildMdlForNonPagedPool(Stream->BufferMdl);

    if (Stream->ChannelRegs) {
        Stream->Lli = AllocateLowMemory(PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE, &Stream->LliPhys);
        if (!Stream->Lli) goto fail;
        BuildRing(Stream);
    }

    {
        WDF_TIMER_CONFIG config;
        WDF_TIMER_CONFIG_INIT_PERIODIC(&config, SunxiI2sTimerTick, 1);
        config.AutomaticSerialization = FALSE;
        config.UseHighResolutionTimer = WdfTrue;
        WDF_OBJECT_ATTRIBUTES attributes;
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, SUNXI_I2S_TIMER_CTX);
        attributes.ParentObject = Device;
        status = WdfTimerCreate(&config, &attributes, &Stream->Timer);
        if (!NT_SUCCESS(status)) goto fail;
        SunxiI2sTimerCtx(Stream->Timer)->Stream = Stream;
    }
    return STATUS_SUCCESS;

fail:
    SunxiI2sDmaDestroy(Stream);
    return status;
}

_Use_decl_annotations_
VOID SunxiI2sDmaDestroy(SUNXI_I2S_DMA_STREAM *Stream)
{
    SunxiI2sDmaStop(Stream);
    if (Stream->Timer) {
        WdfTimerStop(Stream->Timer, TRUE);
        WdfObjectDelete(Stream->Timer);
        Stream->Timer = NULL;
    }
    if (Stream->BufferMdl) {
        IoFreeMdl(Stream->BufferMdl);
        Stream->BufferMdl = NULL;
    }
    if (Stream->Lli) {
        MmFreeContiguousMemory(Stream->Lli);
        Stream->Lli = NULL;
    }
    if (Stream->BufferVa) {
        MmFreeContiguousMemory(Stream->BufferVa);
        Stream->BufferVa = NULL;
    }
}

_Use_decl_annotations_
NTSTATUS SunxiI2sDmaStart(SUNXI_I2S_DMA_STREAM *Stream)
{
    KIRQL irql;
    if (!Stream->BufferVa) return STATUS_INVALID_DEVICE_STATE;

    KeAcquireSpinLock(&Stream->Lock, &irql);
    if (Stream->Running) {
        KeReleaseSpinLock(&Stream->Lock, irql);
        return STATUS_SUCCESS;
    }
    if (Stream->Armed) {
        SunxiI2sHwResumeTx(&Stream->HwIo, Stream->ChannelRegs != NULL);
    } else {
        Stream->LastOffset = 0u;
        Stream->PioByteCursor = 0u;
        Stream->SamplesSent = 0u;
        Stream->SamplesPlayed = 0u;
        Stream->PacketsReported = 0u;
        if (Stream->ChannelRegs) {
            SunxiI2sDmaQuiesceChannel(Stream->ChannelRegs);
            ChannelWrite(Stream->ChannelRegs, DMA_CH_DESC_HIGH, 0u);
            ChannelWrite(Stream->ChannelRegs, DMA_CH_DESC, Stream->LliPhys);
            ChannelWrite(Stream->ChannelRegs, DMA_CH_ENABLE, 1u);
        }
        SunxiI2sHwStartTx(&Stream->HwIo, Stream->ChannelRegs != NULL);
        Stream->Armed = TRUE;
    }
    Stream->Running = TRUE;
    KeReleaseSpinLock(&Stream->Lock, irql);

    if (Stream->Timer) WdfTimerStart(Stream->Timer, WDF_REL_TIMEOUT_IN_MS(1));
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID SunxiI2sDmaPause(SUNXI_I2S_DMA_STREAM *Stream)
{
    KIRQL irql;
    KeAcquireSpinLock(&Stream->Lock, &irql);
    if (Stream->Running) {
        /* The channel stays armed and waits for the next request. */
        SunxiI2sHwPauseTx(&Stream->HwIo);
        UpdateCounters(Stream);
        Stream->Running = FALSE;
    }
    KeReleaseSpinLock(&Stream->Lock, irql);
    if (Stream->Timer) WdfTimerStop(Stream->Timer, TRUE);
}

_Use_decl_annotations_
VOID SunxiI2sDmaStop(SUNXI_I2S_DMA_STREAM *Stream)
{
    KIRQL irql;
    SunxiI2sDmaPause(Stream);
    KeAcquireSpinLock(&Stream->Lock, &irql);
    if (Stream->Armed) {
        if (Stream->ChannelRegs) SunxiI2sDmaQuiesceChannel(Stream->ChannelRegs);
        SunxiI2sHwStopTx(&Stream->HwIo);
        Stream->Armed = FALSE;
    }
    KeReleaseSpinLock(&Stream->Lock, irql);
}

_Use_decl_annotations_
VOID SunxiI2sDmaQueryPosition(
    SUNXI_I2S_DMA_STREAM *Stream,
    PULONG CurrentPacket,
    PULONGLONG BytesPlayed)
{
    ULONGLONG packet = 0u, bytes = 0u;
    KIRQL irql;

    if (Stream->BufferVa) {
        KeAcquireSpinLock(&Stream->Lock, &irql);
        UpdateCounters(Stream);
        packet = Stream->SamplesSent * Stream->SampleBytes / Stream->PacketBytes;
        bytes = Stream->SamplesPlayed * Stream->SampleBytes;
        KeReleaseSpinLock(&Stream->Lock, irql);
    }
    if (CurrentPacket) *CurrentPacket = (ULONG)packet;
    if (BytesPlayed) *BytesPlayed = bytes;
}
