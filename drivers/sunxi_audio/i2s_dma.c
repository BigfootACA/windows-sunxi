/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "i2s_dma.h"

#define SUNXI_I2S_POOL_TAG 's2iS'

typedef struct _SUNXI_PIO_TIMER_CTX {
    SUNXI_I2S_DMA_STREAM *Stream;
} SUNXI_PIO_TIMER_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(SUNXI_PIO_TIMER_CTX, SunxiPioTimerCtx)

static EVT_WDF_TIMER SunxiI2sPioTimerTick;

static VOID
SunxiI2sPioTimerTick(_In_ WDFTIMER Timer)
{
    SUNXI_PIO_TIMER_CTX *tctx = SunxiPioTimerCtx(Timer);
    SUNXI_I2S_DMA_STREAM *s = tctx ? tctx->Stream : NULL;
    if (!s || !s->Running || !s->CommonVa || s->BufferBytes == 0) {
        return;
    }

    KIRQL oldIrql;
    KeAcquireSpinLock(&s->Lock, &oldIrql);
    if (s->Running) {
        uint32_t empty = SunxiI2sHwTxEmptySlots(&s->HwIo);
        if (empty > 128u) empty = 128u;
        const UCHAR *base = (const UCHAR *)s->CommonVa;
        while (empty > 0u) {
            const ULONG remain = (ULONG)(s->BufferBytes - s->PioByteCursor);
            const ULONG wordsAvail = remain / 4u;
            const ULONG chunk = (wordsAvail < empty) ? wordsAvail : empty;
            if (chunk == 0u) {
                s->PioByteCursor = 0u;
                continue;
            }
            const uint32_t written = SunxiI2sHwWriteFifoPio(
                &s->HwIo,
                (const uint32_t *)(base + s->PioByteCursor),
                chunk);
            if (written == 0u) break;
            s->PioByteCursor += written * 4u;
            if (s->PioByteCursor >= s->BufferBytes) {
                s->PioByteCursor -= (ULONG)s->BufferBytes;
            }
            s->BytesPlayedBase += (ULONGLONG)written * 4ULL;
            empty -= written;
        }
    }
    KeReleaseSpinLock(&s->Lock, oldIrql);
}

static IO_ALLOCATION_ACTION
SunxiI2sDmaAdapterControl(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_ PVOID MapRegisterBase,
    _In_ PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);
    SUNXI_I2S_DMA_STREAM *s = (SUNXI_I2S_DMA_STREAM *)Context;
    s->MapRegisterBase = MapRegisterBase;
    return KeepObject;
}

static VOID
SunxiI2sDmaCompletionRoutine(
    _In_ PDMA_ADAPTER DmaAdapter,
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PVOID CompletionContext,
    _In_ DMA_COMPLETION_STATUS Status)
{
    UNREFERENCED_PARAMETER(DmaAdapter);
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Status);
    SUNXI_I2S_DMA_STREAM *s = (SUNXI_I2S_DMA_STREAM *)CompletionContext;
    if (!s) return;
    KIRQL oldIrql;
    KeAcquireSpinLock(&s->Lock, &oldIrql);
    if (s->Running) {
        s->BytesPlayedBase += s->PacketBytes;
    }
    KeReleaseSpinLock(&s->Lock, oldIrql);
}

NTSTATUS SunxiI2sDmaCreate(
    _In_ WDFDEVICE Device,
    _In_ const SUNXI_I2S_HW_IO *HwIo,
    _In_ PHYSICAL_ADDRESS TxFifoPhys,
    _In_ BOOLEAN HasFixedDma,
    _In_ ULONG DmaChannel,
    _In_ ULONG DmaRequestLine,
    _In_ ULONG PacketCount,
    _In_ ULONG PacketBytes,
    _Out_ SUNXI_I2S_DMA_STREAM *Stream)
{
    if (!Device || !HwIo || !Stream || PacketCount == 0u || PacketBytes == 0u || (PacketBytes & 3u) != 0u) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(Stream, sizeof(*Stream));
    KeInitializeSpinLock(&Stream->Lock);
    Stream->HwIo = *HwIo;
    Stream->TxFifoPhys = TxFifoPhys;
    Stream->PacketCount = PacketCount;
    Stream->PacketBytes = PacketBytes;
    Stream->BufferBytes = (SIZE_T)PacketCount * (SIZE_T)PacketBytes;
    Stream->DmaChannel = DmaChannel;
    Stream->DmaRequestLine = DmaRequestLine;

    if (HasFixedDma) {
        DEVICE_DESCRIPTION desc;
        RtlZeroMemory(&desc, sizeof(desc));
        desc.Version = DEVICE_DESCRIPTION_VERSION3;
        desc.Master = FALSE;
        desc.ScatterGather = TRUE;
        desc.DemandMode = TRUE;
        desc.AutoInitialize = TRUE;
        desc.DmaWidth = Width32Bits;
        desc.DmaSpeed = Compatible;
        desc.DmaChannel = DmaChannel;
        desc.DmaRequestLine = DmaRequestLine;
        desc.DmaAddressWidth = 32;
        desc.MaximumLength = (ULONG)Stream->BufferBytes;
        desc.DeviceAddress = TxFifoPhys;

        ULONG mapRegisters = 0;
        PDEVICE_OBJECT pdo = WdfDeviceWdmGetPhysicalDevice(Device);
        PDMA_ADAPTER adapter = IoGetDmaAdapter(pdo, &desc, &mapRegisters);
        if (adapter && adapter->DmaOperations && adapter->DmaOperations->AllocateCommonBuffer) {
            PVOID va = adapter->DmaOperations->AllocateCommonBuffer(
                adapter, (ULONG)Stream->BufferBytes, &Stream->CommonPa, FALSE);
            if (va) {
                RtlZeroMemory(va, Stream->BufferBytes);
                PMDL mdl = IoAllocateMdl(va, (ULONG)Stream->BufferBytes, FALSE, FALSE, NULL);
                if (mdl) {
                    MmBuildMdlForNonPagedPool(mdl);
                    Stream->DmaAdapter = adapter;
                    Stream->CommonVa = va;
                    Stream->BufferMdl = mdl;
                    Stream->UsingSystemDma = TRUE;
                    return STATUS_SUCCESS;
                }
                adapter->DmaOperations->FreeCommonBuffer(
                    adapter, (ULONG)Stream->BufferBytes, Stream->CommonPa, va, FALSE);
            }
            adapter->DmaOperations->PutDmaAdapter(adapter);
        }
    }

    /* PIO fallback buffer + 10 ms periodic feeder timer */
    Stream->CommonVa = ExAllocatePool2(POOL_FLAG_NON_PAGED, Stream->BufferBytes, SUNXI_I2S_POOL_TAG);
    if (!Stream->CommonVa) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Stream->BufferMdl = IoAllocateMdl(Stream->CommonVa, (ULONG)Stream->BufferBytes, FALSE, FALSE, NULL);
    if (!Stream->BufferMdl) {
        ExFreePoolWithTag(Stream->CommonVa, SUNXI_I2S_POOL_TAG);
        Stream->CommonVa = NULL;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    MmBuildMdlForNonPagedPool(Stream->BufferMdl);

    WDF_TIMER_CONFIG tcfg;
    WDF_TIMER_CONFIG_INIT_PERIODIC(&tcfg, SunxiI2sPioTimerTick, 10);
    WDF_OBJECT_ATTRIBUTES tattr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&tattr, SUNXI_PIO_TIMER_CTX);
    tattr.ParentObject = Device;
    NTSTATUS status = WdfTimerCreate(&tcfg, &tattr, &Stream->PioTimer);
    if (!NT_SUCCESS(status)) {
        IoFreeMdl(Stream->BufferMdl);
        ExFreePoolWithTag(Stream->CommonVa, SUNXI_I2S_POOL_TAG);
        Stream->BufferMdl = NULL;
        Stream->CommonVa = NULL;
        return status;
    }
    SunxiPioTimerCtx(Stream->PioTimer)->Stream = Stream;
    Stream->UsingSystemDma = FALSE;
    return STATUS_SUCCESS;
}

VOID SunxiI2sDmaDestroy(_Inout_ SUNXI_I2S_DMA_STREAM *Stream)
{
    if (!Stream) return;
    SunxiI2sDmaStop(Stream);

    if (Stream->PioTimer) {
        WdfTimerStop(Stream->PioTimer, TRUE);
        WdfObjectDelete(Stream->PioTimer);
        Stream->PioTimer = NULL;
    }
    if (Stream->BufferMdl) {
        IoFreeMdl(Stream->BufferMdl);
        Stream->BufferMdl = NULL;
    }
    if (Stream->UsingSystemDma && Stream->DmaAdapter) {
        if (Stream->CommonVa) {
            Stream->DmaAdapter->DmaOperations->FreeCommonBuffer(
                Stream->DmaAdapter, (ULONG)Stream->BufferBytes,
                Stream->CommonPa, Stream->CommonVa, FALSE);
            Stream->CommonVa = NULL;
        }
        Stream->DmaAdapter->DmaOperations->PutDmaAdapter(Stream->DmaAdapter);
        Stream->DmaAdapter = NULL;
    } else if (Stream->CommonVa) {
        ExFreePoolWithTag(Stream->CommonVa, SUNXI_I2S_POOL_TAG);
        Stream->CommonVa = NULL;
    }
}

NTSTATUS SunxiI2sDmaStart(_Inout_ SUNXI_I2S_DMA_STREAM *Stream)
{
    if (!Stream || !Stream->CommonVa) return STATUS_INVALID_DEVICE_STATE;
    if (Stream->Running) return STATUS_SUCCESS;

    Stream->PioByteCursor = 0u;
    Stream->BytesPlayedBase = 0ULL;
    Stream->LastDmaRemaining = (ULONG)Stream->BufferBytes;

    if (Stream->UsingSystemDma && Stream->DmaAdapter && Stream->DmaAdapter->DmaOperations) {
        const DMA_OPERATIONS *ops = Stream->DmaAdapter->DmaOperations;
        ULONG numMapRegs = (ULONG)ADDRESS_AND_SIZE_TO_SPAN_PAGES(Stream->CommonVa, Stream->BufferBytes);
        Stream->MapRegisterBase = NULL;
        NTSTATUS st = ops->AllocateAdapterChannelEx(
            Stream->DmaAdapter,
            NULL,
            NULL,
            numMapRegs,
            DMA_SYNCHRONOUS_CALLBACK,
            SunxiI2sDmaAdapterControl,
            Stream,
            NULL);
        if (!NT_SUCCESS(st)) {
            return st;
        }

        SIZE_T len = Stream->BufferBytes;
        Stream->Running = TRUE;
        st = ops->MapTransferEx(
            Stream->DmaAdapter,
            Stream->BufferMdl,
            Stream->MapRegisterBase,
            0,
            Stream->TxFifoPhys.LowPart,
            (PULONG)&len,
            TRUE, /* WriteToDevice */
            NULL,
            0,
            SunxiI2sDmaCompletionRoutine,
            Stream);
        if (!NT_SUCCESS(st)) {
            Stream->Running = FALSE;
            ops->FreeAdapterChannel(Stream->DmaAdapter);
            Stream->MapRegisterBase = NULL;
            return st;
        }

        SunxiI2sHwStartTx(&Stream->HwIo, TRUE);
        return STATUS_SUCCESS;
    }

    Stream->Running = TRUE;
    SunxiI2sHwStartTx(&Stream->HwIo, FALSE);
    if (Stream->PioTimer) {
        WdfTimerStart(Stream->PioTimer, WDF_REL_TIMEOUT_IN_MS(5));
    }
    return STATUS_SUCCESS;
}

VOID SunxiI2sDmaStop(_Inout_ SUNXI_I2S_DMA_STREAM *Stream)
{
    if (!Stream || !Stream->Running) return;

    SunxiI2sHwStopTx(&Stream->HwIo);

    KIRQL oldIrql;
    KeAcquireSpinLock(&Stream->Lock, &oldIrql);
    Stream->Running = FALSE;
    KeReleaseSpinLock(&Stream->Lock, oldIrql);

    if (Stream->UsingSystemDma && Stream->DmaAdapter && Stream->DmaAdapter->DmaOperations) {
        const DMA_OPERATIONS *ops = Stream->DmaAdapter->DmaOperations;
        if (Stream->MapRegisterBase) {
            if (ops->CancelMappedTransfer) {
                (void)ops->CancelMappedTransfer(Stream->DmaAdapter, Stream->MapRegisterBase);
            }
            if (ops->FlushAdapterBuffersEx) {
                (void)ops->FlushAdapterBuffersEx(
                    Stream->DmaAdapter,
                    Stream->BufferMdl,
                    Stream->MapRegisterBase,
                    0,
                    (ULONG)Stream->BufferBytes,
                    TRUE);
            }
            ops->FreeAdapterChannel(Stream->DmaAdapter);
            Stream->MapRegisterBase = NULL;
        }
    } else if (Stream->PioTimer) {
        WdfTimerStop(Stream->PioTimer, TRUE);
    }
}

VOID SunxiI2sDmaQueryPosition(
    _Inout_ SUNXI_I2S_DMA_STREAM *Stream,
    _Out_ PULONG CurrentPacket,
    _Out_ PULONGLONG BytesPlayed)
{
    ULONG pkt = 0u;
    ULONGLONG total = 0ULL;
    if (!Stream || Stream->BufferBytes == 0) {
        if (CurrentPacket) *CurrentPacket = 0u;
        if (BytesPlayed) *BytesPlayed = 0ULL;
        return;
    }

    if (Stream->UsingSystemDma && Stream->Running && Stream->DmaAdapter &&
        Stream->DmaAdapter->DmaOperations && Stream->DmaAdapter->DmaOperations->ReadDmaCounter) {
        ULONG rem = Stream->DmaAdapter->DmaOperations->ReadDmaCounter(Stream->DmaAdapter);
        if (rem > Stream->BufferBytes) rem = 0u;
        ULONG offset = (ULONG)Stream->BufferBytes - rem;
        if (offset >= Stream->BufferBytes) offset = 0u;
        pkt = offset / Stream->PacketBytes;
        /* Combine hardware TXCNT (sample count * 4) with DMA offset */
        ULONGLONG hwBytes = (ULONGLONG)SunxiI2sHwReadTxCount(&Stream->HwIo) * 4ULL;
        total = (hwBytes >= offset) ? hwBytes : (Stream->BytesPlayedBase + offset);
    } else {
        KIRQL oldIrql;
        KeAcquireSpinLock(&Stream->Lock, &oldIrql);
        pkt = (Stream->PacketBytes > 0u) ? (Stream->PioByteCursor / Stream->PacketBytes) : 0u;
        total = Stream->BytesPlayedBase;
        KeReleaseSpinLock(&Stream->Lock, oldIrql);
    }

    if (pkt >= Stream->PacketCount) pkt %= Stream->PacketCount;
    if (CurrentPacket) *CurrentPacket = pkt;
    if (BytesPlayed) *BytesPlayed = total;
}
