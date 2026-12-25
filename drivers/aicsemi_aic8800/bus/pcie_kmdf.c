/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Locks and life time. One DPC does all the work that the chip asks for; the
 * interrupt routine, a timer and Start queue it. It may run on two processors
 * at once, so Servicing lets one of them in and tells it to go round again.
 *
 * Users is taken by the DPC and by whoever holds a send buffer that is not
 * submitted yet. Stop closes it and waits, then halts the chip, and only then
 * completes the sends that the chip still had: it could have read them.
 *
 * Lock guards the send buffers, the transmit ring and the mailbox. No callback
 * is made with it held.
 */
#include <initguid.h>
#include "pcie_kmdf.h"
#include "aic_pcie.h"
#include <wdmguid.h>

enum {
    PCI_TAG = 'pSiA',
    PCI_CHUNK = 32768, // of DMA memory; larger ones are hard to get later on
    PCI_CHUNKS = 40,
    PCI_ALIGNMENT = 64,
    PCI_DATA_SEND_SIZE = 2048,
    PCI_MESSAGE_SENDS = 8,
    PCI_SENDS = PCI_MESSAGE_SENDS + AIC_STREAM_DATA_SENDS,
    PCI_RECEIVE_LIMIT = 64, // frames in one run of the DPC
    // The firmware does not tell when it has read a message. Another one that
    // has come from it since is taken as the sign that it has.
    PCI_MAILBOX_US = 1000,
    // Finds an interrupt that was lost, and a chip that is gone.
    PCI_TICK_MS = 250
};
C_ASSERT((ULONG)PCI_DATA_SEND_SIZE >= AIC_TX_FRAME_MAX);

typedef enum { PciFree, PciTaken, PciQueued } PCI_SEND_STATE;
typedef struct {
    AIC_PCI *Pci;
    BOOLEAN Message;
    PCI_SEND_STATE State;
    UCHAR *Buffer;
    ULONG Address, Size, Written;
    PVOID Context;
    ULONGLONG SentAt;
} PCI_SEND;

struct AIC_PCI {
    const aic_device_id *Id;
    WDFDMAENABLER Dma;
    WDFCOMMONBUFFER Chunks[PCI_CHUNKS];
    ULONG ChunkCount, ChunkUsed;
    BUS_INTERFACE_STANDARD Config;
    PVOID Bars[AIC_PCIE_BARS];
    SIZE_T BarSizes[AIC_PCIE_BARS];

    AIC_STREAM_EVENTS Events;
    PVOID Owner;
    KDPC Dpc;
    KTIMER Timer;
    EX_RUNDOWN_REF Users;
    volatile LONG Gone;           // for the life of the AIC_PCI
    volatile LONG Running, Broken;
    volatile LONG Pending, Servicing;
    BOOLEAN Created, Loaded, Started;

    KSPIN_LOCK Lock;
    PCI_SEND Sends[PCI_SENDS];
    PCI_SEND *Slots[AIC_PCIE_SLOTS_MAX];
    PCI_SEND *Queue[PCI_MESSAGE_SENDS]; // messages for the mailbox
    ULONG QueueFirst, QueueCount;
    BOOLEAN MailboxFree;
    LONGLONG MailboxAt;
    ULONG Received[2]; // data, messages
    ULONGLONG ReceivedAt[2];

    UCHAR Messages[PCI_MESSAGE_SENDS][AIC_PCIE_SEND_MAX];
    aic_pcie Chip;
};

typedef struct {
    AIC_PCI *Pci;
    BOOLEAN MessageSignaled;
} PCI_INTERRUPT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PCI_INTERRUPT, PciInterrupt)

/* ---- The callbacks of aic_pcie.c ---------------------------------------- */

static uint32_t ChipRead(void *Context, unsigned Bar, uint32_t Offset)
{
    AIC_PCI *pci = Context;
    const ULONG value = READ_REGISTER_ULONG((ULONG *)((UCHAR *)pci->Bars[Bar] + Offset));

    KeMemoryBarrier();
    return value;
}

static void ChipWrite(void *Context, unsigned Bar, uint32_t Offset, uint32_t Value)
{
    AIC_PCI *pci = Context;

    KeMemoryBarrier();
    WRITE_REGISTER_ULONG((ULONG *)((UCHAR *)pci->Bars[Bar] + Offset), Value);
}

static uint32_t ConfigRead(void *Context, uint32_t Offset)
{
    AIC_PCI *pci = Context;
    ULONG value = MAXULONG;

    if (pci->Config.GetBusData(pci->Config.Context, PCI_WHICHSPACE_CONFIG, &value, Offset, sizeof(value)) != sizeof(value))
        return MAXULONG;
    return value;
}

static void ConfigWrite(void *Context, uint32_t Offset, uint32_t Value)
{
    AIC_PCI *pci = Context;

    // What a failed write leaves behind shows in the checks of aic_pcie_open().
    (VOID)pci->Config.SetBusData(pci->Config.Context, PCI_WHICHSPACE_CONFIG, &Value, Offset, sizeof(Value));
}

static void ChipDelay(void *Context, uint32_t Microseconds)
{
    LARGE_INTEGER interval;

    UNREFERENCED_PARAMETER(Context);
    if (Microseconds < 100) {
        KeStallExecutionProcessor(Microseconds);
        return;
    }
    interval.QuadPart = -10LL * Microseconds;
    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

static void ChipBarrier(void *Context)
{
    UNREFERENCED_PARAMETER(Context);
    KeMemoryBarrier();
}

static int ChipAllocate(void *Context, uint32_t Size, aic_pcie_buffer *Buffer)
{
    AIC_PCI *pci = Context;
    PHYSICAL_ADDRESS address;
    WDFCOMMONBUFFER chunk;

    Size = (Size + PCI_ALIGNMENT - 1) & ~(ULONG)(PCI_ALIGNMENT - 1);
    if (!pci->ChunkCount || Size > PCI_CHUNK - pci->ChunkUsed) {
        if (Size > PCI_CHUNK - PCI_ALIGNMENT || pci->ChunkCount == PCI_CHUNKS)
            return STATUS_INSUFFICIENT_RESOURCES;
        if (!NT_SUCCESS(WdfCommonBufferCreate(pci->Dma, PCI_CHUNK, WDF_NO_OBJECT_ATTRIBUTES, &chunk)))
            return STATUS_INSUFFICIENT_RESOURCES;
        pci->Chunks[pci->ChunkCount++] = chunk;
        address = WdfCommonBufferGetAlignedLogicalAddress(chunk);
        // The chip has 32 address bits, which is what the enabler asks for.
        if (address.QuadPart < 0 || address.QuadPart > MAXULONG - PCI_CHUNK)
            return STATUS_INSUFFICIENT_RESOURCES;
        RtlZeroMemory(WdfCommonBufferGetAlignedVirtualAddress(chunk), PCI_CHUNK);
        pci->ChunkUsed = (0 - address.LowPart) & (PCI_ALIGNMENT - 1);
    }
    chunk = pci->Chunks[pci->ChunkCount - 1];
    address = WdfCommonBufferGetAlignedLogicalAddress(chunk);
    Buffer->bytes = (UCHAR *)WdfCommonBufferGetAlignedVirtualAddress(chunk) + pci->ChunkUsed;
    Buffer->address = address.LowPart + pci->ChunkUsed;
    pci->ChunkUsed += Size;
    return 0;
}

static VOID Receive(AIC_PCI *Pci, BOOLEAN Message, const uint8_t *Frame, uint32_t Length)
{
    KIRQL irql;

    KeAcquireSpinLock(&Pci->Lock, &irql);
    Pci->Received[Message]++;
    Pci->ReceivedAt[Message] = KeQueryInterruptTime();
    if (Message)
        Pci->MailboxFree = TRUE;
    KeReleaseSpinLock(&Pci->Lock, irql);
    if (!ReadAcquire(&Pci->Broken))
        Pci->Events.Received(Pci->Owner, Message, Frame, Length);
}

static void ChipMessage(void *Context, const uint8_t *Frame, uint32_t Length)
{
    Receive(Context, TRUE, Frame, Length);
}

static void ChipData(void *Context, const uint8_t *Frame, uint32_t Length)
{
    Receive(Context, FALSE, Frame, Length);
}

static const aic_pcie_ops ChipOperations = {
    ChipRead, ChipWrite, ConfigRead, ConfigWrite, ChipDelay, ChipBarrier, ChipAllocate, ChipMessage, ChipData
};

/* ---- Service ------------------------------------------------------------ */

// The caller holds Users, so Stop waits until Failed has returned.
static VOID Fail(AIC_PCI *Pci, NTSTATUS Status)
{
    if (ReadAcquire(&Pci->Running) && !InterlockedExchange(&Pci->Broken, 1))
        Pci->Events.Failed(Pci->Owner, Status);
}

static VOID FreeSend(PCI_SEND *Send)
{
    AIC_PCI *pci = Send->Pci;
    KIRQL irql;

    // It may have carried a key.
    RtlSecureZeroMemory(Send->Buffer, Send->Written);
    KeAcquireSpinLock(&pci->Lock, &irql);
    Send->State = PciFree;
    KeReleaseSpinLock(&pci->Lock, irql);
}

static VOID FinishSend(PCI_SEND *Send, NTSTATUS Status)
{
    AIC_PCI *pci = Send->Pci;
    const PVOID context = Send->Context;

    // The buffer is free again before anybody hears of it.
    FreeSend(Send);
    if (pci->Events.Sent)
        pci->Events.Sent(pci->Owner, context, Status);
}

static VOID FinishData(AIC_PCI *Pci)
{
    for (;;) {
        PCI_SEND *send = NULL;
        KIRQL irql;
        int slot;

        KeAcquireSpinLock(&Pci->Lock, &irql);
        slot = aic_pcie_transmitted(&Pci->Chip);
        if (slot >= 0) {
            send = Pci->Slots[slot];
            Pci->Slots[slot] = NULL;
        }
        KeReleaseSpinLock(&Pci->Lock, irql);
        if (!send)
            break;
        FinishSend(send, STATUS_SUCCESS);
    }
}

static VOID SendMessages(AIC_PCI *Pci)
{
    for (;;) {
        LARGE_INTEGER now, frequency;
        PCI_SEND *send = NULL;
        KIRQL irql;

        KeAcquireSpinLock(&Pci->Lock, &irql);
        // The interrupt time advances too coarsely for this.
        now = KeQueryPerformanceCounter(&frequency);
        if (Pci->QueueCount && !ReadAcquire(&Pci->Broken) &&
            (Pci->MailboxFree || (now.QuadPart - Pci->MailboxAt) * 1000000 / frequency.QuadPart >= PCI_MAILBOX_US)) {
            PCI_SEND *first = Pci->Queue[Pci->QueueFirst];

            // It fails only when the chip is gone; then Stop ends the send.
            if (aic_pcie_send_message(&Pci->Chip, first->Buffer, first->Written) == AIC_PCIE_OK) {
                send = first;
                Pci->QueueFirst = (Pci->QueueFirst + 1) % PCI_MESSAGE_SENDS;
                Pci->QueueCount--;
                Pci->MailboxFree = FALSE;
                Pci->MailboxAt = now.QuadPart;
            }
        }
        KeReleaseSpinLock(&Pci->Lock, irql);
        if (!send)
            break;
        FinishSend(send, STATUS_SUCCESS);
    }
}

// The caller holds Users, so Stop finds the timer that this sets.
static VOID SetTimer(AIC_PCI *Pci)
{
    LARGE_INTEGER due;
    KIRQL irql;

    KeAcquireSpinLock(&Pci->Lock, &irql);
    due.QuadPart = Pci->QueueCount ? -10LL * PCI_MAILBOX_US : -10000LL * PCI_TICK_MS;
    (VOID)KeSetTimer(&Pci->Timer, due, &Pci->Dpc);
    KeReleaseSpinLock(&Pci->Lock, irql);
}

// TRUE: there may be more to receive.
static BOOLEAN Service(AIC_PCI *Pci)
{
    const ULONG reasons = (ULONG)InterlockedExchange(&Pci->Pending, 0) | aic_pcie_interrupt(&Pci->Chip);
    int more;

    if (ReadAcquire(&Pci->Gone) || reasons == AIC_PCIE_GONE) {
        InterlockedExchange(&Pci->Gone, 1);
        Fail(Pci, STATUS_DEVICE_NOT_CONNECTED);
        return FALSE;
    }
    if (reasons & AIC_PCIE_IRQ_ERROR) {
        Fail(Pci, STATUS_DEVICE_HARDWARE_ERROR);
        return FALSE;
    }
    more = aic_pcie_receive(&Pci->Chip, PCI_RECEIVE_LIMIT);
    if (more < 0) {
        InterlockedExchange(&Pci->Gone, 1);
        Fail(Pci, STATUS_DEVICE_NOT_CONNECTED);
        return FALSE;
    }
    FinishData(Pci);
    SendMessages(Pci);
    return more > 0;
}

static KDEFERRED_ROUTINE PciDpc;
_Use_decl_annotations_
static VOID PciDpc(PKDPC Dpc, PVOID Context, PVOID Argument1, PVOID Argument2)
{
    AIC_PCI *pci = Context;
    LONG seen;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Argument1);
    UNREFERENCED_PARAMETER(Argument2);
    if (!ExAcquireRundownProtection(&pci->Users))
        return;
    if (InterlockedIncrement(&pci->Servicing) == 1) {
        do {
            seen = ReadAcquire(&pci->Servicing);
            if (ReadAcquire(&pci->Broken))
                continue;
            if (Service(pci)) {
                // Let others use the processor in between.
                InterlockedExchange(&pci->Servicing, 0);
                (VOID)KeInsertQueueDpc(&pci->Dpc, NULL, NULL);
                break;
            }
        } while (InterlockedCompareExchange(&pci->Servicing, 0, seen) != seen);
        if (!ReadAcquire(&pci->Broken))
            SetTimer(pci);
    }
    ExReleaseRundownProtection(&pci->Users);
}

static EVT_WDF_INTERRUPT_ISR PciIsr;
_Use_decl_annotations_
static BOOLEAN PciIsr(WDFINTERRUPT Interrupt, ULONG MessageId)
{
    const PCI_INTERRUPT *context = PciInterrupt(Interrupt);
    AIC_PCI *pci = context->Pci;
    ULONG reasons = 0, more;

    UNREFERENCED_PARAMETER(MessageId);
    // As the vendor does, until there is none left: another one that came in
    // between may not interrupt again.
    for (ULONG i = 0; i < 4; i++) {
        more = aic_pcie_interrupt(&pci->Chip);
        reasons |= more;
        if (!more || more == AIC_PCIE_GONE)
            break;
    }
    if (reasons) {
        InterlockedOr(&pci->Pending, (LONG)reasons);
        (VOID)KeInsertQueueDpc(&pci->Dpc, NULL, NULL);
    }
    return context->MessageSignaled || (reasons && reasons != AIC_PCIE_GONE);
}

/* ---- The stream ---------------------------------------------------------- */

static PVOID PciTake(PVOID Stream, BOOLEAN Message, UCHAR **Data, ULONG *Capacity)
{
    AIC_PCI *pci = Stream;
    PCI_SEND *send = NULL;
    KIRQL irql;

    if (!ReadAcquire(&pci->Running) || ReadAcquire(&pci->Broken))
        return NULL;
    // Keeps Stop waiting until the buffer is submitted or given back.
    if (!ExAcquireRundownProtection(&pci->Users))
        return NULL;
    KeAcquireSpinLock(&pci->Lock, &irql);
    for (ULONG i = 0; i < PCI_SENDS && !send; i++) {
        if (pci->Sends[i].Message == !!Message && pci->Sends[i].State == PciFree) {
            send = &pci->Sends[i];
            send->State = PciTaken;
            send->Written = send->Size;
        }
    }
    KeReleaseSpinLock(&pci->Lock, irql);
    if (!send) {
        ExReleaseRundownProtection(&pci->Users);
        return NULL;
    }
    *Data = send->Buffer;
    *Capacity = send->Size;
    return send;
}

static VOID PciGive(PVOID Send)
{
    PCI_SEND *send = Send;
    AIC_PCI *pci = send->Pci;

    FreeSend(send);
    ExReleaseRundownProtection(&pci->Users);
}

static NTSTATUS PciSubmit(PVOID Send, ULONG Length, PVOID Context)
{
    PCI_SEND *send = Send;
    AIC_PCI *pci = send->Pci;
    const BOOLEAN message = send->Message;
    NTSTATUS status = STATUS_SUCCESS;
    KIRQL irql;
    int slot;

    if (!Length || Length > send->Size ||
        (message ? aic_pcie_message_size(send->Buffer, Length) < 0 : Length <= pci->Chip.layout->size)) {
        PciGive(send);
        return STATUS_INVALID_PARAMETER;
    }
    KeAcquireSpinLock(&pci->Lock, &irql);
    if (ReadAcquire(&pci->Broken) || ReadAcquire(&pci->Gone)) {
        status = STATUS_DEVICE_NOT_CONNECTED;
    } else {
        send->Context = Context;
        send->Written = Length;
        send->SentAt = KeQueryInterruptTime();
        if (message) {
            pci->Queue[(pci->QueueFirst + pci->QueueCount++) % PCI_MESSAGE_SENDS] = send;
        } else {
            slot = aic_pcie_transmit(&pci->Chip, send->Buffer, send->Address, Length);
            if (slot < 0)
                status = STATUS_DEVICE_NOT_CONNECTED;
            else
                pci->Slots[slot] = send;
        }
        if (NT_SUCCESS(status))
            send->State = PciQueued;
    }
    KeReleaseSpinLock(&pci->Lock, irql);
    if (!NT_SUCCESS(status)) {
        PciGive(send);
        return status;
    }
    // From here on the send may be done and somebody else's already.
    if (message) {
        SendMessages(pci);
        SetTimer(pci);
    }
    ExReleaseRundownProtection(&pci->Users);
    return STATUS_SUCCESS;
}

static NTSTATUS PciSend(PVOID Stream, BOOLEAN Message, const UCHAR *Data, ULONG Length)
{
    AIC_PCI *pci = Stream;
    ULONG capacity = 0;
    UCHAR *buffer = NULL;
    PVOID send;

    if (!Data || !Length || Length > (ULONG)(Message ? AIC_PCIE_SEND_MAX : PCI_DATA_SEND_SIZE))
        return STATUS_INVALID_PARAMETER;
    send = PciTake(Stream, Message, &buffer, &capacity);
    if (!send)
        return ReadAcquire(&pci->Running) && !ReadAcquire(&pci->Broken) ? STATUS_DEVICE_BUSY : STATUS_DEVICE_NOT_CONNECTED;
    RtlCopyMemory(buffer, Data, Length);
    return PciSubmit(send, Length, NULL);
}

static ULONG Age(ULONGLONG Now, ULONGLONG At)
{
    return Now > At ? (ULONG)((Now - At) / 10000) : 0;
}

static VOID PciHealth(PVOID Stream, BOOLEAN Message, AIC_PIPE_HEALTH *Health)
{
    const ULONGLONG now = KeQueryInterruptTime();
    AIC_PCI *pci = Stream;
    KIRQL irql;

    Message = !!Message;
    RtlZeroMemory(Health, sizeof(*Health));
    KeAcquireSpinLock(&pci->Lock, &irql);
    // The chip has all of them, apart from the one that is just being read.
    if (ReadAcquire(&pci->Running) && !ReadAcquire(&pci->Broken))
        Health->Receives = Message ? AIC_PCIE_MESSAGES : AIC_PCIE_RECEIVES;
    Health->Received = pci->Received[Message];
    Health->ReceivedAge = Age(now, pci->ReceivedAt[Message]);
    for (ULONG i = 0; i < PCI_SENDS; i++) {
        const PCI_SEND *send = &pci->Sends[i];

        if (send->Message != Message || send->State != PciQueued)
            continue;
        Health->Sends++;
        if (Age(now, send->SentAt) > Health->SendAge)
            Health->SendAge = Age(now, send->SentAt);
    }
    KeReleaseSpinLock(&pci->Lock, irql);
}

static NTSTATUS PciStart(PVOID Stream)
{
    AIC_PCI *pci = Stream;

    PAGED_CODE();
    if (pci->Started)
        return STATUS_INVALID_DEVICE_STATE;
    if (ReadAcquire(&pci->Gone))
        return STATUS_DEVICE_NOT_CONNECTED;
    if (!pci->Loaded)
        return STATUS_DEVICE_NOT_READY;
    pci->QueueFirst = pci->QueueCount = 0;
    pci->MailboxFree = TRUE;
    pci->ReceivedAt[0] = pci->ReceivedAt[1] = KeQueryInterruptTime();
    InterlockedExchange(&pci->Servicing, 0);
    InterlockedExchange(&pci->Pending, 0);
    InterlockedExchange(&pci->Broken, 0);
    InterlockedExchange(&pci->Running, 1);
    ExReInitializeRundownProtection(&pci->Users);
    pci->Started = TRUE;
    // The firmware may have sent something before the interrupt was connected.
    (VOID)KeInsertQueueDpc(&pci->Dpc, NULL, NULL);
    return STATUS_SUCCESS;
}

static VOID Unload(AIC_PCI *Pci)
{
    if (!Pci->Loaded)
        return;
    Pci->Loaded = FALSE;
    if (ReadAcquire(&Pci->Gone))
        Pci->Chip.gone = 1;
    aic_pcie_close(&Pci->Chip);
}

static VOID PciStop(PVOID Stream)
{
    AIC_PCI *pci = Stream;

    PAGED_CODE();
    if (pci->Started) {
        pci->Started = FALSE;
        InterlockedExchange(&pci->Running, 0);
        ExWaitForRundownProtectionRelease(&pci->Users);
        // Nobody sets the timer any more; the DPC may still be queued, and
        // finds the door closed.
        KeCancelTimer(&pci->Timer);
        KeFlushQueuedDpcs();
    }
    Unload(pci);
    for (ULONG i = 0; i < PCI_SENDS; i++) {
        if (pci->Sends[i].State == PciQueued)
            FinishSend(&pci->Sends[i], STATUS_CANCELLED);
    }
    RtlZeroMemory(pci->Slots, sizeof(pci->Slots));
    pci->QueueCount = 0;
}

static VOID PciDelete(PVOID Stream)
{
    AIC_PCI *pci = Stream;

    PAGED_CODE();
    PciStop(pci);
    pci->Created = FALSE;
}

static const AIC_BUS_OPERATIONS PciOperations = {
    PciStart, PciStop, PciDelete, PciSend, PciTake, PciSubmit, PciGive, PciHealth
};

NTSTATUS AicBusCreatePci(AIC_PCI *Pci, const AIC_STREAM_EVENTS *Events, PVOID Owner, AIC_BUS_LINK *Link)
{
    PAGED_CODE();
    RtlZeroMemory(Link, sizeof(*Link));
    if (Pci->Created)
        return STATUS_INVALID_DEVICE_STATE;
    Pci->Created = TRUE;
    Pci->Events = *Events;
    Pci->Owner = Owner;
    Link->Operations = &PciOperations;
    Link->Stream = Pci;
    Link->Layout = Pci->Id->chip == AIC_CHIP_D80X2 ? AIC_TX_PCIE_X2 : AIC_TX_PCIE;
    Link->DataSplit = AIC_SPLIT_SINGLE;
    Link->MessageSplit = AIC_SPLIT_USB_MESSAGE;
    Link->DataSends = AIC_STREAM_DATA_SENDS;
    return STATUS_SUCCESS;
}

/* ---- The device ---------------------------------------------------------- */

static NTSTATUS CreateInterrupt(AIC_PCI *Pci, WDFDEVICE Device, PCM_PARTIAL_RESOURCE_DESCRIPTOR Raw, PCM_PARTIAL_RESOURCE_DESCRIPTOR Translated)
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_INTERRUPT_CONFIG config;
    WDFINTERRUPT interrupt;
    NTSTATUS status;

    WDF_INTERRUPT_CONFIG_INIT(&config, PciIsr, NULL);
    config.InterruptRaw = Raw;
    config.InterruptTranslated = Translated;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, PCI_INTERRUPT);
    // KMDF connects it after D0Entry, disconnects it before D0Exit, and
    // deletes it after ReleaseHardware.
    status = WdfInterruptCreate(Device, &config, &attributes, &interrupt);
    if (NT_SUCCESS(status)) {
        PciInterrupt(interrupt)->Pci = Pci;
        PciInterrupt(interrupt)->MessageSignaled = !!(Translated->Flags & CM_RESOURCE_INTERRUPT_MESSAGE);
    }
    return status;
}

static NTSTATUS MapResources(AIC_PCI *Pci, WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    const ULONG count = WdfCmResourceListGetCount(Translated);
    BOOLEAN interrupt = FALSE;
    NTSTATUS status;
    ULONG bars = 0;

    for (ULONG i = 0; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(Translated, i);

        if (d->Type == CmResourceTypeMemory && bars < AIC_PCIE_BARS && d->u.Memory.Length) {
            Pci->Bars[bars] = MmMapIoSpaceEx(d->u.Memory.Start, d->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
            if (!Pci->Bars[bars])
                return STATUS_INSUFFICIENT_RESOURCES;
            Pci->BarSizes[bars++] = d->u.Memory.Length;
        } else if (d->Type == CmResourceTypeInterrupt && !interrupt) {
            // One is enough: the chip has one reason register for all.
            status = CreateInterrupt(Pci, Device, WdfCmResourceListGetDescriptor(Raw, i), d);
            if (!NT_SUCCESS(status))
                return status;
            interrupt = TRUE;
        }
    }
    return bars && interrupt ? STATUS_SUCCESS : STATUS_DEVICE_CONFIGURATION_ERROR;
}

static NTSTATUS CreateSends(AIC_PCI *Pci)
{
    for (ULONG i = 0; i < PCI_SENDS; i++) {
        PCI_SEND *send = &Pci->Sends[i];

        send->Pci = Pci;
        send->Message = i < PCI_MESSAGE_SENDS;
        if (send->Message) {
            send->Buffer = Pci->Messages[i];
            send->Size = AIC_PCIE_SEND_MAX;
        } else {
            aic_pcie_buffer buffer;

            if (ChipAllocate(Pci, PCI_DATA_SEND_SIZE, &buffer))
                return STATUS_INSUFFICIENT_RESOURCES;
            send->Buffer = buffer.bytes;
            send->Address = buffer.address;
            send->Size = PCI_DATA_SEND_SIZE;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS ChipStatus(aic_pcie_status Status)
{
    switch (Status) {
    case AIC_PCIE_OK: return STATUS_SUCCESS;
    case AIC_PCIE_UNSUPPORTED: return STATUS_NOT_SUPPORTED;
    case AIC_PCIE_NO_MEMORY: return STATUS_INSUFFICIENT_RESOURCES;
    case AIC_PCIE_WINDOW: return STATUS_DEVICE_CONFIGURATION_ERROR;
    case AIC_PCIE_DMA: return STATUS_ADAPTER_HARDWARE_ERROR;
    case AIC_PCIE_LOST: return STATUS_DEVICE_NOT_CONNECTED;
    case AIC_PCIE_NOT_READY: return STATUS_IO_TIMEOUT;
    default: return STATUS_INVALID_PARAMETER;
    }
}

NTSTATUS AicPciOpen(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated, const aic_device_id *Id, AIC_PCI **Pci)
{
    WDF_DMA_ENABLER_CONFIG dma;
    uint32_t sizes[AIC_PCIE_BARS];
    AIC_PCI *pci;
    NTSTATUS status;

    PAGED_CODE();
    *Pci = NULL;
    if (!Id || Id->bus != AIC_BUS_PCIE)
        return STATUS_NOT_SUPPORTED;
    pci = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*pci), PCI_TAG);
    if (!pci)
        return STATUS_INSUFFICIENT_RESOURCES;
    pci->Id = Id;
    KeInitializeSpinLock(&pci->Lock);
    KeInitializeTimer(&pci->Timer);
    KeInitializeDpc(&pci->Dpc, PciDpc, pci);
    // Closed until Start.
    ExInitializeRundownProtection(&pci->Users);
    ExWaitForRundownProtectionRelease(&pci->Users);

    // The windows of the chip lie in the extended configuration space, which
    // this interface reaches at any IRQL that is needed here.
    status = WdfFdoQueryForInterface(Device, &GUID_BUS_INTERFACE_STANDARD, (PINTERFACE)&pci->Config, sizeof(pci->Config), 1, NULL);
    if (!NT_SUCCESS(status))
        RtlZeroMemory(&pci->Config, sizeof(pci->Config));
    if (NT_SUCCESS(status)) {
        // 32 address bits; the length matters for transfers only.
        WDF_DMA_ENABLER_CONFIG_INIT(&dma, WdfDmaProfileScatterGather, PCI_DATA_SEND_SIZE);
        status = WdfDmaEnablerCreate(Device, &dma, WDF_NO_OBJECT_ATTRIBUTES, &pci->Dma);
    }
    if (NT_SUCCESS(status))
        status = CreateSends(pci);
    if (NT_SUCCESS(status))
        status = MapResources(pci, Device, Raw, Translated);
    if (NT_SUCCESS(status)) {
        for (ULONG i = 0; i < AIC_PCIE_BARS; i++)
            sizes[i] = pci->BarSizes[i] > MAXULONG ? MAXULONG : (uint32_t)pci->BarSizes[i];
        status = ChipStatus(aic_pcie_init(&pci->Chip, &ChipOperations, pci,
            Id->chip == AIC_CHIP_D80X2 ? AIC_TX_PCIE_X2 : AIC_TX_PCIE, sizes));
    }
    if (!NT_SUCCESS(status)) {
        AicPciClose(pci);
        return status;
    }
    *Pci = pci;
    return STATUS_SUCCESS;
}

VOID AicPciClose(AIC_PCI *Pci)
{
    PAGED_CODE();
    if (!Pci)
        return;
    PciStop(Pci);
    // The interrupt is disconnected by now, but its DPC may be queued.
    KeFlushQueuedDpcs();
    for (ULONG i = 0; i < AIC_PCIE_BARS; i++) {
        if (Pci->Bars[i])
            MmUnmapIoSpace(Pci->Bars[i], Pci->BarSizes[i]);
    }
    for (ULONG i = 0; i < Pci->ChunkCount; i++)
        WdfObjectDelete(Pci->Chunks[i]);
    if (Pci->Dma)
        WdfObjectDelete(Pci->Dma);
    if (Pci->Config.InterfaceDereference)
        Pci->Config.InterfaceDereference(Pci->Config.Context);
    ExFreePoolWithTag(Pci, PCI_TAG);
}

VOID AicPciGone(AIC_PCI *Pci)
{
    InterlockedExchange(&Pci->Gone, 1);
    if (!ExAcquireRundownProtection(&Pci->Users))
        return;
    Fail(Pci, STATUS_DEVICE_NOT_CONNECTED);
    ExReleaseRundownProtection(&Pci->Users);
}

/* ---- Loading ------------------------------------------------------------- */

typedef struct {
    aic_pcie *Chip; // first, for aic_pcie_load_send()
    AIC_PCI_IMAGE Image;
    PVOID Context;
} PCI_LOAD;

static int LoadImage(void *Context, const aic_firmware *Firmware, const uint8_t **Bytes, uint32_t *Size, uint8_t Sha256[AIC_SHA256_SIZE])
{
    const PCI_LOAD *load = Context;

    return load->Image(load->Context, Firmware, Bytes, Size, Sha256);
}

static void LoadDelay(void *Context, uint32_t Milliseconds)
{
    UNREFERENCED_PARAMETER(Context);
    ChipDelay(NULL, Milliseconds * 1000);
}

NTSTATUS AicPciLoad(AIC_PCI *Pci, AIC_PCI_IMAGE Image, PVOID Context, aic_loader *Loader)
{
    static const aic_load_ops operations = { aic_pcie_load_send, aic_pcie_load_receive, LoadDelay, LoadImage };
    PCI_LOAD load = { &Pci->Chip, Image, Context };
    aic_loader *loader = Loader;
    aic_load_status result;
    NTSTATUS status;

    PAGED_CODE();
    if (Pci->Started)
        return STATUS_INVALID_DEVICE_STATE;
    if (ReadAcquire(&Pci->Gone))
        return STATUS_DEVICE_NOT_CONNECTED;
    if (!loader)
        loader = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*loader), PCI_TAG);
    if (!loader)
        return STATUS_INSUFFICIENT_RESOURCES;
    aic_load_init(loader, &operations, &load, Pci->Id);
    // From here on the chip may access memory, so it has to be closed.
    Pci->Loaded = TRUE;
    status = ChipStatus(aic_pcie_open(&Pci->Chip));
    if (NT_SUCCESS(status)) {
        loader->subsystem_vendor = (uint16_t)ConfigRead(Pci, FIELD_OFFSET(PCI_COMMON_CONFIG, u.type0.SubVendorID));
        result = aic_load(loader);
        switch (result) {
        case AIC_LOAD_OK:
            break;
        case AIC_LOAD_BUS:
            // Of the bus above, or an NTSTATUS from Image.
            status = loader->callback_status < 0 ? loader->callback_status : ChipStatus((aic_pcie_status)loader->callback_status);
            if (NT_SUCCESS(status))
                status = STATUS_UNSUCCESSFUL;
            break;
        case AIC_LOAD_FIRMWARE: status = STATUS_INVALID_IMAGE_HASH; break;
        case AIC_LOAD_TIMEOUT: status = STATUS_IO_TIMEOUT; break;
        case AIC_LOAD_UNSUPPORTED: status = STATUS_NOT_SUPPORTED; break;
        default: status = STATUS_DEVICE_PROTOCOL_ERROR; break;
        }
    }
    if (Pci->Chip.gone)
        InterlockedExchange(&Pci->Gone, 1);
    if (!NT_SUCCESS(status))
        Unload(Pci);
    loader->context = NULL; // it was on this stack
    if (!Loader)
        ExFreePoolWithTag(loader, PCI_TAG);
    return status;
}
