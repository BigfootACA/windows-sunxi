/* SPDX-License-Identifier: GPL-2.0-only */
#include <initguid.h>
#include "sdio_kmdf.h"
#include "aic_sdio.h"
#include <ntddsd.h>

enum {
    CARD_TAG = 'dSiA',
    CARD_LINE = 64,             // cache line of every ARM64 host so far
    CARD_ADDRESS_MAX = 0x1ffff,
    // R5: checksum, illegal command, general, function number, out of range.
    CARD_R5_ERRORS = 0xcb
};

struct AIC_CARD {
    SDBUS_INTERFACE_STANDARD Bus;
    AIC_CARD_EVENTS Events;
    PVOID Owner;
    // Taken by every request and every callback; run down by Stop.
    EX_RUNDOWN_REF Users;
    volatile LONG Gone;
    volatile LONG Unacknowledged;
    BOOLEAN Started;
    UCHAR Function;
};

static BOOLEAN Lost(NTSTATUS Status)
{
    switch (Status) {
    case STATUS_NO_SUCH_DEVICE:
    case STATUS_DEVICE_DOES_NOT_EXIST:
    case STATUS_DEVICE_NOT_CONNECTED:
    case STATUS_DEVICE_REMOVED:
    case STATUS_DELETE_PENDING:
    case STATUS_NO_MEDIA_IN_DEVICE:
        return TRUE;
    default:
        return FALSE;
    }
}

VOID AicCardGone(AIC_CARD *Card, NTSTATUS Status)
{
    if (!InterlockedExchange(&Card->Gone, 1))
        Card->Events.Gone(Card->Owner, Status);
}

// The caller holds Users, or is the only one that uses the card.
static NTSTATUS Submit(AIC_CARD *Card, SDBUS_REQUEST_PACKET *Packet)
{
    NTSTATUS status;

    if (ReadAcquire(&Card->Gone))
        return STATUS_DEVICE_NOT_CONNECTED;
    status = SdBusSubmitRequest(Card->Bus.Context, Packet);
    // Other errors are for the caller, which may try again.
    if (Lost(status))
        AicCardGone(Card, status);
    return status;
}

static NTSTATUS Property(AIC_CARD *Card, BOOLEAN Set, SDBUS_PROPERTY Which, PVOID Value, ULONG Length)
{
    SDBUS_REQUEST_PACKET packet;

    RtlZeroMemory(&packet, sizeof(packet));
    packet.RequestFunction = Set ? SDRF_SET_PROPERTY : SDRF_GET_PROPERTY;
    packet.Parameters.GetSetProperty.Property = Which;
    packet.Parameters.GetSetProperty.Buffer = Value;
    packet.Parameters.GetSetProperty.Length = Length;
    return Submit(Card, &packet);
}

static NTSTATUS SetInterrupt(AIC_CARD *Card, BOOLEAN On)
{
    return Property(Card, TRUE, SDP_FUNCTION_INT_ENABLE, &On, sizeof(On));
}

static SDBUS_CALLBACK_ROUTINE CardInterrupt;
_Use_decl_annotations_
static VOID CardInterrupt(PVOID Context, ULONG Type)
{
    AIC_CARD *card = Context;

    if (Type != SDBUS_INTTYPE_DEVICE)
        return;
    // Set first: when Stop is ahead, the next Start acknowledges. To do it
    // here would bring the same interrupt back at once, for ever.
    InterlockedExchange(&card->Unacknowledged, 1);
    if (!ExAcquireRundownProtection(&card->Users))
        return;
    card->Events.Interrupt(card->Owner);
    ExReleaseRundownProtection(&card->Users);
}

VOID AicCardAcknowledge(AIC_CARD *Card)
{
    if (!ExAcquireRundownProtection(&Card->Users))
        return;
    if (InterlockedExchange(&Card->Unacknowledged, 0))
        (VOID)Card->Bus.AcknowledgeInterrupt(Card->Bus.Context);
    ExReleaseRundownProtection(&Card->Users);
}

NTSTATUS AicCardOpen(WDFDEVICE Device, const AIC_CARD_EVENTS *Events, PVOID Owner, AIC_CARD **Card)
{
    SDBUS_INTERFACE_PARAMETERS parameters;
    AIC_CARD *card;
    NTSTATUS status;

    PAGED_CODE();
    *Card = NULL;
    card = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*card), CARD_TAG);
    if (!card)
        return STATUS_INSUFFICIENT_RESOURCES;
    card->Events = *Events;
    card->Owner = Owner;
    // Closed until Start: an interrupt may come as soon as it is connected.
    ExInitializeRundownProtection(&card->Users);
    ExWaitForRundownProtectionRelease(&card->Users);

    status = SdBusOpenInterface(WdfDeviceWdmGetPhysicalDevice(Device), &card->Bus,
                                sizeof(card->Bus), SDBUS_INTERFACE_VERSION);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(card, CARD_TAG);
        return status;
    }
    RtlZeroMemory(&parameters, sizeof(parameters));
    parameters.Size = sizeof(parameters);
    parameters.TargetObject = WdfDeviceWdmGetAttachedDevice(Device);
    parameters.DeviceGeneratesInterrupts = TRUE;
    parameters.CallbackRoutine = CardInterrupt;
    parameters.CallbackRoutineContext = card;
    status = card->Bus.InitializeInterface(card->Bus.Context, &parameters);
    if (NT_SUCCESS(status))
        status = Property(card, FALSE, SDP_FUNCTION_NUMBER, &card->Function, sizeof(card->Function));
    if (NT_SUCCESS(status) && (card->Function < 1 || card->Function > 7))
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
    if (!NT_SUCCESS(status)) {
        AicCardClose(card);
        return status;
    }
    *Card = card;
    return STATUS_SUCCESS;
}

VOID AicCardClose(AIC_CARD *Card)
{
    PAGED_CODE();
    if (!Card)
        return;
    AicCardStop(Card);
    // The last reference: no callback comes after this.
    Card->Bus.InterfaceDereference(Card->Bus.Context);
    ExFreePoolWithTag(Card, CARD_TAG);
}

NTSTATUS AicCardStart(AIC_CARD *Card)
{
    USHORT block = AIC_CARD_BLOCK;
    NTSTATUS status;

    PAGED_CODE();
    if (Card->Started)
        return STATUS_INVALID_DEVICE_STATE;
    status = Property(Card, TRUE, SDP_FUNCTION_BLOCK_LENGTH, &block, sizeof(block));
    if (!NT_SUCCESS(status))
        return status;
    ExReInitializeRundownProtection(&Card->Users);
    Card->Started = TRUE;
    AicCardAcknowledge(Card);
    status = SetInterrupt(Card, TRUE);
    if (!NT_SUCCESS(status))
        AicCardStop(Card);
    return status;
}

VOID AicCardStop(AIC_CARD *Card)
{
    PAGED_CODE();
    if (!Card->Started)
        return;
    Card->Started = FALSE;
    // Try again after an error: a callback after Close would find no card. It
    // also fails when the card is gone, and then nothing interrupts either.
    for (ULONG i = 0; i < 3 && !ReadAcquire(&Card->Gone); i++) {
        if (NT_SUCCESS(SetInterrupt(Card, FALSE)))
            break;
    }
    ExWaitForRundownProtectionRelease(&Card->Users);
}

UCHAR AicCardFunction(const AIC_CARD *Card)
{
    return Card->Function;
}

static NTSTATUS Command(AIC_CARD *Card, SDBUS_REQUEST_PACKET *Packet)
{
    NTSTATUS status;

    Packet->RequestFunction = SDRF_DEVICE_COMMAND;
    Packet->Parameters.DeviceCommand.CmdDesc.CmdClass = SDCC_STANDARD;
    Packet->Parameters.DeviceCommand.CmdDesc.ResponseType = SDRT_5;
    if (!ExAcquireRundownProtection(&Card->Users))
        return STATUS_DEVICE_NOT_CONNECTED;
    status = Submit(Card, Packet);
    ExReleaseRundownProtection(&Card->Users);
    if (NT_SUCCESS(status) && Packet->ResponseLength >= 2 &&
        (Packet->ResponseData.AsUCHAR[1] & CARD_R5_ERRORS))
        status = STATUS_IO_DEVICE_ERROR;
    return status;
}

static NTSTATUS Register(AIC_CARD *Card, BOOLEAN ToCard, UCHAR Function, ULONG Address, UCHAR *Value)
{
    SDBUS_REQUEST_PACKET packet;
    SD_RW_DIRECT_ARGUMENT argument;
    NTSTATUS status;

    if (Function > 7 || Address > CARD_ADDRESS_MAX)
        return STATUS_INVALID_PARAMETER;
    argument.u.AsULONG = 0;
    argument.u.bits.Function = Function;
    argument.u.bits.Address = Address;
    argument.u.bits.WriteToDevice = ToCard ? 1 : 0;
    if (ToCard)
        argument.u.bits.Data = *Value;
    RtlZeroMemory(&packet, sizeof(packet));
    packet.Parameters.DeviceCommand.CmdDesc.Cmd = SDCMD_IO_RW_DIRECT;
    packet.Parameters.DeviceCommand.CmdDesc.TransferDirection = ToCard ? SDTD_WRITE : SDTD_READ;
    packet.Parameters.DeviceCommand.CmdDesc.TransferType = SDTT_CMD_ONLY;
    packet.Parameters.DeviceCommand.Argument = argument.u.AsULONG;
    status = Command(Card, &packet);
    if (NT_SUCCESS(status) && !ToCard)
        *Value = packet.ResponseData.AsUCHAR[0];
    return status;
}

NTSTATUS AicCardRead(AIC_CARD *Card, UCHAR Function, ULONG Address, UCHAR *Value)
{
    *Value = 0;
    return Register(Card, FALSE, Function, Address, Value);
}

NTSTATUS AicCardWrite(AIC_CARD *Card, UCHAR Function, ULONG Address, UCHAR Value)
{
    return Register(Card, TRUE, Function, Address, &Value);
}

NTSTATUS AicCardTransfer(AIC_CARD *Card, BOOLEAN ToCard, UCHAR Function, ULONG Address, UCHAR *Data, ULONG Length)
{
    const BOOLEAN blocks = Length >= AIC_CARD_BLOCK;
    const ULONG count = blocks ? Length / AIC_CARD_BLOCK : Length;
    SDBUS_REQUEST_PACKET packet;
    SD_RW_EXTENDED_ARGUMENT argument;
    NTSTATUS status;
    PMDL mdl;

    if (Function < 1 || Function > 7 || Address > CARD_ADDRESS_MAX || !Length ||
        (blocks && (Length % AIC_CARD_BLOCK || count > AIC_CARD_BLOCKS_MAX)) ||
        (ULONG_PTR)Data % CARD_LINE)
        return STATUS_INVALID_PARAMETER;
    argument.u.AsULONG = 0;
    argument.u.bits.Count = count;
    argument.u.bits.Address = Address;
    argument.u.bits.BlockMode = blocks ? 1 : 0;
    argument.u.bits.Function = Function;
    argument.u.bits.WriteToDevice = ToCard ? 1 : 0;
    // An MDL of its own for every request, since the bus driver may map it.
    // One MDL, not a chain: a chain needs version 4 of the bus driver.
    mdl = IoAllocateMdl(Data, Length, FALSE, FALSE, NULL);
    if (!mdl)
        return STATUS_INSUFFICIENT_RESOURCES;
    MmBuildMdlForNonPagedPool(mdl);
    RtlZeroMemory(&packet, sizeof(packet));
    packet.Parameters.DeviceCommand.CmdDesc.Cmd = SDCMD_IO_RW_EXTENDED;
    packet.Parameters.DeviceCommand.CmdDesc.TransferDirection = ToCard ? SDTD_WRITE : SDTD_READ;
    // CMD12 is for memory cards; the count ends an SDIO transfer.
    packet.Parameters.DeviceCommand.CmdDesc.TransferType =
        count > 1 && blocks ? SDTT_MULTI_BLOCK_NO_CMD12 : SDTT_SINGLE_BLOCK;
    packet.Parameters.DeviceCommand.Argument = argument.u.AsULONG;
    packet.Parameters.DeviceCommand.Mdl = mdl;
    packet.Parameters.DeviceCommand.Length = Length;
    status = Command(Card, &packet);
    IoFreeMdl(mdl);
    // A short transfer leaves the FIFO in the middle of a frame.
    if (NT_SUCCESS(status) && packet.Information != Length)
        status = STATUS_DEVICE_DATA_ERROR;
    return status;
}

/* ---- The AIC8800 on such a card ----------------------------------------- */

/*
 * Locks and life time. aic_sdio.c wants its calls one after the other, so one
 * thread does everything with the chip: the thread that starts and stops the
 * device, or, between Start and Stop, the worker. The interrupt callback only
 * sets a flag and wakes it.
 *
 * Lock guards the send buffers and the two queues. No callback is made with it
 * held. Users is taken by whoever holds a send buffer that is not submitted
 * yet. Stop closes it and waits, ends the worker, stops the card, and then
 * completes what is still in the queues.
 */
enum {
    SDIO_TAG = 'cSiA',
    SDIO_MESSAGE_SENDS = 8,
    // While one batch is on its way, the next one can be put together.
    SDIO_DATA_SENDS = 2 * AIC_SDIO_BATCH,
    SDIO_SENDS = SDIO_MESSAGE_SENDS + SDIO_DATA_SENDS,
    SDIO_SEND_SIZE = AIC_TX_FRAME_MAX,
    // Finds an interrupt that was lost, and a card that is gone.
    SDIO_TICK_US = 250000,
    // Shorter waits need the fine timer: a tick of the clock can take 16 ms,
    // and the firmware may have room again after 1.
    SDIO_FINE_US = 20000,
    SDIO_STALL_US = 100,
    // Common registers of the card, function 0.
    CCCR_IO_ENABLE = 0x02,
    CCCR_IO_READY = 0x03,
    FBR_BLOCK_SIZE = 0x10,
    SDIO_ENABLE_TRIES = 200, // 1 ms each
    // The vendor's Wi-Fi driver first touches the card long after the other
    // driver has started the firmware. How long it needs is not known.
    SDIO_BOOT_US = 100000,
    SDIO_BOOT_TRIES = 5
};
C_ASSERT((ULONG)SDIO_SEND_SIZE >= AIC_SDIO_MESSAGE_MAX);

typedef enum { SdioFree, SdioTaken, SdioQueued } SDIO_SEND_STATE;
typedef struct {
    AIC_SDIO *Sdio;
    BOOLEAN Message;
    SDIO_SEND_STATE State;
    UCHAR *Buffer;
    ULONG Written;
    PVOID Context;
    ULONGLONG SentAt;
} SDIO_SEND;

// In the order of Submit. The worker takes some, and finishes them in order.
typedef struct {
    SDIO_SEND *Items[SDIO_DATA_SENDS];
    ULONG First, Count, Taken;
} SDIO_QUEUE;

struct AIC_SDIO {
    const aic_device_id *Id;
    AIC_CARD *Card;
    UCHAR *Receive, *Send, *Buffers;
    PEX_TIMER Timer;
    UCHAR Enabled; // functions that this driver has enabled, by bit

    AIC_STREAM_EVENTS Events;
    PVOID Owner;
    PKTHREAD Worker;
    KEVENT Wake;
    EX_RUNDOWN_REF Users;
    volatile LONG Gone; // for the life of the AIC_SDIO
    NTSTATUS GoneStatus;
    volatile LONG Running, Broken, Stopping;
    volatile LONG Interrupted;
    BOOLEAN Created, Loaded, Started;

    KSPIN_LOCK Lock;
    SDIO_SEND Sends[SDIO_SENDS];
    SDIO_QUEUE Queues[2]; // data, messages
    ULONG Received;
    ULONGLONG ReceivedAt;

    aic_sdio Chip;
};

/* ---- The callbacks of aic_sdio.c ---------------------------------------- */

static int ChipResult(NTSTATUS Status)
{
    return NT_SUCCESS(Status) ? 0 : Status;
}

static int ChipRead(void *Context, uint8_t Function, uint32_t Address, uint8_t *Value)
{
    AIC_SDIO *sdio = Context;

    return ChipResult(AicCardRead(sdio->Card, Function, Address, Value));
}

static int ChipWrite(void *Context, uint8_t Function, uint32_t Address, uint8_t Value)
{
    AIC_SDIO *sdio = Context;

    return ChipResult(AicCardWrite(sdio->Card, Function, Address, Value));
}

static int ChipFifoRead(void *Context, uint8_t Function, uint32_t Address, uint8_t *Data, uint32_t Length)
{
    AIC_SDIO *sdio = Context;

    return ChipResult(AicCardTransfer(sdio->Card, FALSE, Function, Address, Data, Length));
}

static int ChipFifoWrite(void *Context, uint8_t Function, uint32_t Address, const uint8_t *Data, uint32_t Length)
{
    AIC_SDIO *sdio = Context;

    UNREFERENCED_PARAMETER(Data);
    NT_ASSERT(Data == sdio->Send);
    return ChipResult(AicCardTransfer(sdio->Card, TRUE, Function, Address, sdio->Send, Length));
}

// Of the caller, the worker or the thread that loads: never both.
static VOID Wait(AIC_SDIO *Sdio, ULONG Microseconds, BOOLEAN Wakeable)
{
    PVOID objects[2] = { &Sdio->Wake, Sdio->Timer };
    LARGE_INTEGER due;

    due.QuadPart = -10LL * Microseconds;
    if (Microseconds >= SDIO_FINE_US) {
        if (Wakeable)
            (VOID)KeWaitForSingleObject(&Sdio->Wake, Executive, KernelMode, FALSE, &due);
        else
            (VOID)KeDelayExecutionThread(KernelMode, FALSE, &due);
        return;
    }
    (VOID)ExSetTimer(Sdio->Timer, due.QuadPart, 0, NULL);
    if (Wakeable)
        (VOID)KeWaitForMultipleObjects(2, objects, WaitAny, Executive, KernelMode, FALSE, NULL, NULL);
    else
        (VOID)KeWaitForSingleObject(Sdio->Timer, Executive, KernelMode, FALSE, NULL);
}

static void ChipDelay(void *Context, uint32_t Microseconds)
{
    if (Microseconds < SDIO_STALL_US)
        KeStallExecutionProcessor(Microseconds);
    else
        Wait(Context, Microseconds, FALSE);
}

// The bus driver has done this for the function of the device object, and may
// not know that the chip needs the other one as well.
static int ChipEnable(void *Context, uint8_t Function)
{
    AIC_SDIO *sdio = Context;
    const UCHAR bit = (UCHAR)(1u << Function);
    const ULONG block = 0x100u * Function + FBR_BLOCK_SIZE;
    NTSTATUS status = STATUS_SUCCESS;
    UCHAR value = 0;

    if (Function != AicCardFunction(sdio->Card)) {
        status = AicCardWrite(sdio->Card, 0, block, AIC_SDIO_BLOCK & 0xff);
        if (NT_SUCCESS(status))
            status = AicCardWrite(sdio->Card, 0, block + 1, AIC_SDIO_BLOCK >> 8);
    }
    if (NT_SUCCESS(status))
        status = AicCardRead(sdio->Card, 0, CCCR_IO_ENABLE, &value);
    if (NT_SUCCESS(status) && !(value & bit)) {
        status = AicCardWrite(sdio->Card, 0, CCCR_IO_ENABLE, value | bit);
        if (NT_SUCCESS(status))
            sdio->Enabled |= bit;
    }
    for (ULONG i = 0; NT_SUCCESS(status) && i < SDIO_ENABLE_TRIES; i++) {
        status = AicCardRead(sdio->Card, 0, CCCR_IO_READY, &value);
        if (NT_SUCCESS(status) && (value & bit))
            return 0;
        ChipDelay(sdio, 1000);
    }
    return NT_SUCCESS(status) ? STATUS_IO_TIMEOUT : status;
}

static uint32_t ChipQueued(void *Context, int Message)
{
    AIC_SDIO *sdio = Context;
    const SDIO_QUEUE *queue = &sdio->Queues[!!Message];
    ULONG count;
    KIRQL irql;

    KeAcquireSpinLock(&sdio->Lock, &irql);
    count = queue->Count - queue->Taken;
    KeReleaseSpinLock(&sdio->Lock, irql);
    return count;
}

static const uint8_t *ChipTake(void *Context, int Message, uint32_t *Length)
{
    AIC_SDIO *sdio = Context;
    SDIO_QUEUE *queue = &sdio->Queues[!!Message];
    const SDIO_SEND *send = NULL;
    KIRQL irql;

    KeAcquireSpinLock(&sdio->Lock, &irql);
    if (queue->Taken < queue->Count)
        send = queue->Items[(queue->First + queue->Taken++) % SDIO_DATA_SENDS];
    KeReleaseSpinLock(&sdio->Lock, irql);
    if (!send)
        return NULL;
    // Nobody else changes it before it is finished.
    *Length = send->Written;
    return send->Buffer;
}

static VOID FreeSend(SDIO_SEND *Send)
{
    AIC_SDIO *sdio = Send->Sdio;
    KIRQL irql;

    // It may have carried a key.
    RtlSecureZeroMemory(Send->Buffer, Send->Written);
    KeAcquireSpinLock(&sdio->Lock, &irql);
    Send->State = SdioFree;
    KeReleaseSpinLock(&sdio->Lock, irql);
}

// The oldest one of a queue. FALSE: the queue is empty.
static BOOLEAN FinishSend(AIC_SDIO *Sdio, BOOLEAN Message, NTSTATUS Status)
{
    SDIO_QUEUE *queue = &Sdio->Queues[Message];
    SDIO_SEND *send = NULL;
    PVOID context;
    KIRQL irql;

    KeAcquireSpinLock(&Sdio->Lock, &irql);
    if (queue->Count) {
        send = queue->Items[queue->First];
        queue->First = (queue->First + 1) % SDIO_DATA_SENDS;
        queue->Count--;
        if (queue->Taken)
            queue->Taken--;
    }
    KeReleaseSpinLock(&Sdio->Lock, irql);
    if (!send)
        return FALSE;
    context = send->Context;
    // The buffer is free again before anybody hears of it.
    FreeSend(send);
    if (Sdio->Events.Sent)
        Sdio->Events.Sent(Sdio->Owner, context, Status);
    return TRUE;
}

static void ChipSent(void *Context, int Message, int Status)
{
    AIC_SDIO *sdio = Context;
    NTSTATUS status = STATUS_SUCCESS;

    if (Status) {
        // -1 is of aic_sdio.c itself; the others are what was returned to it.
        status = !ReadAcquire(&sdio->Running) ? STATUS_CANCELLED
               : Status == -1 ? STATUS_UNSUCCESSFUL : (NTSTATUS)Status;
    }
    if (Message) {
        // The copies of a message, which may have been a key.
        RtlSecureZeroMemory(sdio->Chip.message, sizeof(sdio->Chip.message));
        RtlSecureZeroMemory(sdio->Send, AIC_SDIO_MESSAGE_MAX);
    }
    (VOID)FinishSend(sdio, !!Message, status);
}

static void ChipReceived(void *Context, const uint8_t *Data, uint32_t Length)
{
    AIC_SDIO *sdio = Context;
    KIRQL irql;

    KeAcquireSpinLock(&sdio->Lock, &irql);
    sdio->Received++;
    sdio->ReceivedAt = KeQueryInterruptTime();
    KeReleaseSpinLock(&sdio->Lock, irql);
    sdio->Events.Received(sdio->Owner, FALSE, Data, Length);
}

static const aic_sdio_ops ChipOperations = {
    ChipRead, ChipWrite, ChipFifoRead, ChipFifoWrite, ChipEnable, ChipDelay,
    ChipQueued, ChipTake, ChipSent, ChipReceived
};

/* ---- The worker ---------------------------------------------------------- */

static VOID SdioInterrupt(PVOID Owner)
{
    AIC_SDIO *sdio = Owner;

    InterlockedExchange(&sdio->Interrupted, 1);
    (VOID)KeSetEvent(&sdio->Wake, IO_NO_INCREMENT, FALSE);
}

static VOID SdioGone(PVOID Owner, NTSTATUS Status)
{
    AIC_SDIO *sdio = Owner;

    // Once in the life of the card, so nobody else writes the status.
    sdio->GoneStatus = Status;
    InterlockedExchange(&sdio->Gone, 1);
    (VOID)KeSetEvent(&sdio->Wake, IO_NO_INCREMENT, FALSE);
}

static VOID Fail(AIC_SDIO *Sdio, NTSTATUS Status)
{
    if (ReadAcquire(&Sdio->Running) && !InterlockedExchange(&Sdio->Broken, 1))
        Sdio->Events.Failed(Sdio->Owner, Status);
}

static KSTART_ROUTINE SdioWorker;
_Use_decl_annotations_
static VOID SdioWorker(PVOID Context)
{
    AIC_SDIO *sdio = Context;
    ULONGLONG looked = KeQueryInterruptTime();
    BOOLEAN owed = FALSE;

    // A late answer fills the FIFO of the card, which then stops sending.
    (VOID)KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);
    while (!ReadAcquire(&sdio->Stopping)) {
        const BOOLEAN interrupted = InterlockedExchange(&sdio->Interrupted, 0) != 0;
        const ULONGLONG now = KeQueryInterruptTime();
        // Not while the chip is dozing: a look would wake it up.
        const BOOLEAN tick = sdio->Chip.awake && now - looked >= 10ULL * SDIO_TICK_US;
        LONG wait;

        if (interrupted || tick)
            looked = now;
        owed |= interrupted;
        wait = ReadAcquire(&sdio->Gone) ? -1 : aic_sdio_run(&sdio->Chip, interrupted || tick);
        if (wait < 0) {
            Fail(sdio, ReadAcquire(&sdio->Gone) ? sdio->GoneStatus : STATUS_DEVICE_HARDWARE_ERROR);
            break;
        }
        // Not before the FIFO is empty: the same interrupt would come back.
        if (owed && !sdio->Chip.more) {
            owed = FALSE;
            AicCardAcknowledge(sdio->Card);
        }
        if (!wait)
            continue;
        if (wait > SDIO_TICK_US && sdio->Chip.awake)
            wait = SDIO_TICK_US;
        if (wait == AIC_SDIO_IDLE)
            (VOID)KeWaitForSingleObject(&sdio->Wake, Executive, KernelMode, FALSE, NULL);
        else
            Wait(sdio, (ULONG)wait, TRUE);
    }
    (VOID)PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---- The stream ---------------------------------------------------------- */

static PVOID SdioTake(PVOID Stream, BOOLEAN Message, UCHAR **Data, ULONG *Capacity)
{
    AIC_SDIO *sdio = Stream;
    SDIO_SEND *send = NULL;
    KIRQL irql;

    if (!ReadAcquire(&sdio->Running) || ReadAcquire(&sdio->Broken))
        return NULL;
    // Keeps Stop waiting until the buffer is submitted or given back.
    if (!ExAcquireRundownProtection(&sdio->Users))
        return NULL;
    KeAcquireSpinLock(&sdio->Lock, &irql);
    for (ULONG i = 0; i < SDIO_SENDS && !send; i++) {
        if (sdio->Sends[i].Message == !!Message && sdio->Sends[i].State == SdioFree) {
            send = &sdio->Sends[i];
            send->State = SdioTaken;
            send->Written = SDIO_SEND_SIZE;
        }
    }
    KeReleaseSpinLock(&sdio->Lock, irql);
    if (!send) {
        ExReleaseRundownProtection(&sdio->Users);
        return NULL;
    }
    *Data = send->Buffer;
    *Capacity = SDIO_SEND_SIZE;
    return send;
}

static VOID SdioGive(PVOID Send)
{
    SDIO_SEND *send = Send;
    AIC_SDIO *sdio = send->Sdio;

    FreeSend(send);
    ExReleaseRundownProtection(&sdio->Users);
}

static NTSTATUS SdioSubmit(PVOID Send, ULONG Length, PVOID Context)
{
    SDIO_SEND *send = Send;
    AIC_SDIO *sdio = send->Sdio;
    SDIO_QUEUE *queue = &sdio->Queues[send->Message];
    KIRQL irql;

    // The frame header alone is no frame; the next frame has to be aligned.
    if (Length <= 4 || Length > SDIO_SEND_SIZE || (!send->Message && (Length & 3))) {
        SdioGive(send);
        return STATUS_INVALID_PARAMETER;
    }
    KeAcquireSpinLock(&sdio->Lock, &irql);
    if (ReadAcquire(&sdio->Broken) || ReadAcquire(&sdio->Gone)) {
        KeReleaseSpinLock(&sdio->Lock, irql);
        SdioGive(send);
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    send->Context = Context;
    send->Written = Length;
    send->SentAt = KeQueryInterruptTime();
    send->State = SdioQueued;
    queue->Items[(queue->First + queue->Count++) % SDIO_DATA_SENDS] = send;
    KeReleaseSpinLock(&sdio->Lock, irql);
    // From here on the send may be done and somebody else's already.
    (VOID)KeSetEvent(&sdio->Wake, IO_NO_INCREMENT, FALSE);
    ExReleaseRundownProtection(&sdio->Users);
    return STATUS_SUCCESS;
}

static NTSTATUS SdioSend(PVOID Stream, BOOLEAN Message, const UCHAR *Data, ULONG Length)
{
    AIC_SDIO *sdio = Stream;
    ULONG capacity = 0;
    UCHAR *buffer = NULL;
    PVOID send;

    if (!Data || !Length || Length > SDIO_SEND_SIZE)
        return STATUS_INVALID_PARAMETER;
    send = SdioTake(Stream, Message, &buffer, &capacity);
    if (!send)
        return ReadAcquire(&sdio->Running) && !ReadAcquire(&sdio->Broken) ? STATUS_DEVICE_BUSY : STATUS_DEVICE_NOT_CONNECTED;
    RtlCopyMemory(buffer, Data, Length);
    return SdioSubmit(send, Length, NULL);
}

static ULONG Age(ULONGLONG Now, ULONGLONG At)
{
    return Now > At ? (ULONG)((Now - At) / 10000) : 0;
}

static VOID SdioHealth(PVOID Stream, BOOLEAN Message, AIC_PIPE_HEALTH *Health)
{
    AIC_SDIO *sdio = Stream;
    const SDIO_QUEUE *queue = &sdio->Queues[!!Message];
    ULONGLONG now;
    KIRQL irql;

    RtlZeroMemory(Health, sizeof(*Health));
    KeAcquireSpinLock(&sdio->Lock, &irql);
    now = KeQueryInterruptTime();
    // One FIFO for both, and the worker always looks at it.
    Health->Receives = ReadAcquire(&sdio->Running) && !ReadAcquire(&sdio->Broken);
    Health->Received = sdio->Received;
    Health->ReceivedAge = Age(now, sdio->ReceivedAt);
    Health->Sends = queue->Count;
    if (queue->Count)
        Health->SendAge = Age(now, queue->Items[queue->First]->SentAt);
    KeReleaseSpinLock(&sdio->Lock, irql);
}

static NTSTATUS SdioStart(PVOID Stream)
{
    AIC_SDIO *sdio = Stream;
    OBJECT_ATTRIBUTES attributes;
    NTSTATUS status;
    HANDLE thread;

    PAGED_CODE();
    if (sdio->Started)
        return STATUS_INVALID_DEVICE_STATE;
    if (ReadAcquire(&sdio->Gone))
        return STATUS_DEVICE_NOT_CONNECTED;
    if (!sdio->Loaded)
        return STATUS_DEVICE_NOT_READY;
    sdio->ReceivedAt = KeQueryInterruptTime();
    InterlockedExchange(&sdio->Stopping, 0);
    InterlockedExchange(&sdio->Broken, 0);
    // The loader may have left an interrupt that is not acknowledged.
    InterlockedExchange(&sdio->Interrupted, 1);
    InterlockedExchange(&sdio->Running, 1);
    ExReInitializeRundownProtection(&sdio->Users);
    InitializeObjectAttributes(&attributes, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    status = PsCreateSystemThread(&thread, THREAD_ALL_ACCESS, &attributes, NULL, NULL, SdioWorker, sdio);
    if (!NT_SUCCESS(status)) {
        InterlockedExchange(&sdio->Running, 0);
        ExWaitForRundownProtectionRelease(&sdio->Users);
        return status;
    }
    // This cannot fail for a handle that has just been made.
    NT_VERIFY(NT_SUCCESS(ObReferenceObjectByHandle(thread, SYNCHRONIZE, *PsThreadType, KernelMode, (PVOID *)&sdio->Worker, NULL)));
    (VOID)ZwClose(thread);
    sdio->Started = TRUE;
    return STATUS_SUCCESS;
}

static VOID Unload(AIC_SDIO *Sdio)
{
    UCHAR value = 0;

    if (!Sdio->Loaded)
        return;
    Sdio->Loaded = FALSE;
    // Works for a card that is gone as well: the requests fail at once.
    aic_sdio_stop(&Sdio->Chip);
    if (Sdio->Enabled) {
        // The own function is for the bus driver to turn off.
        Sdio->Enabled &= ~(1u << AicCardFunction(Sdio->Card));
        if (Sdio->Enabled && NT_SUCCESS(AicCardRead(Sdio->Card, 0, CCCR_IO_ENABLE, &value)))
            (VOID)AicCardWrite(Sdio->Card, 0, CCCR_IO_ENABLE, value & ~Sdio->Enabled);
        Sdio->Enabled = 0;
    }
    AicCardStop(Sdio->Card);
}

static VOID SdioStop(PVOID Stream)
{
    AIC_SDIO *sdio = Stream;

    PAGED_CODE();
    if (sdio->Started) {
        sdio->Started = FALSE;
        InterlockedExchange(&sdio->Running, 0);
        ExWaitForRundownProtectionRelease(&sdio->Users);
        // The worker looks at this after every message or batch.
        InterlockedExchange(&sdio->Stopping, 1);
        (VOID)KeSetEvent(&sdio->Wake, IO_NO_INCREMENT, FALSE);
        (VOID)KeWaitForSingleObject(sdio->Worker, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(sdio->Worker);
        sdio->Worker = NULL;
    }
    Unload(sdio);
    while (FinishSend(sdio, TRUE, STATUS_CANCELLED))
        ;
    while (FinishSend(sdio, FALSE, STATUS_CANCELLED))
        ;
}

static VOID SdioDelete(PVOID Stream)
{
    AIC_SDIO *sdio = Stream;

    PAGED_CODE();
    SdioStop(sdio);
    sdio->Created = FALSE;
}

static const AIC_BUS_OPERATIONS SdioOperations = {
    SdioStart, SdioStop, SdioDelete, SdioSend, SdioTake, SdioSubmit, SdioGive, SdioHealth
};

NTSTATUS AicBusCreateSdio(AIC_SDIO *Sdio, const AIC_STREAM_EVENTS *Events, PVOID Owner, AIC_BUS_LINK *Link)
{
    PAGED_CODE();
    RtlZeroMemory(Link, sizeof(*Link));
    if (Sdio->Created)
        return STATUS_INVALID_DEVICE_STATE;
    Sdio->Created = TRUE;
    Sdio->Events = *Events;
    Sdio->Owner = Owner;
    Link->Operations = &SdioOperations;
    Link->Stream = Sdio;
    Link->Layout = (aic_tx_bus)aic_sdio_chip_get(Sdio->Id->chip)->layout;
    Link->DataSplit = Link->MessageSplit = AIC_SPLIT_SDIO;
    Link->DataSends = SDIO_DATA_SENDS;
    return STATUS_SUCCESS;
}

/* ---- The device ---------------------------------------------------------- */

// Four hexadecimal digits behind Key, or -1.
static LONG IdField(const WCHAR *Text, ULONG Count, const char *Key)
{
    ULONG length = 0;

    while (Key[length])
        length++;
    for (ULONG i = 0; i + length + 4 <= Count; i++) {
        LONG value = 0;
        ULONG n = 0;

        while (n < length && (Text[i + n] == (WCHAR)Key[n] || Text[i + n] == (WCHAR)(Key[n] | 0x20)))
            n++;
        if (n < length)
            continue;
        for (; n < length + 4; n++) {
            const WCHAR c = Text[i + n];

            if (c >= '0' && c <= '9')
                value = value << 4 | (c - '0');
            else if ((c | 0x20) >= 'a' && (c | 0x20) <= 'f')
                value = value << 4 | ((c | 0x20) - 'a' + 10);
            else
                return -1;
        }
        return value;
    }
    return -1;
}

NTSTATUS AicSdioFind(WDFDEVICE Device, const aic_device_id **Id)
{
    WCHAR text[256];
    LONG vendor, product;
    ULONG length = 0;
    NTSTATUS status;

    PAGED_CODE();
    *Id = NULL;
    // SD\VID_xxxx&PID_xxxx&..., more than once, each for a wider match.
    status = WdfDeviceQueryProperty(Device, DevicePropertyHardwareID, sizeof(text), text, &length);
    if (!NT_SUCCESS(status))
        return status;
    if (length > sizeof(text))
        return STATUS_INVALID_BUFFER_SIZE;
    vendor = IdField(text, length / sizeof(WCHAR), "VID_");
    product = IdField(text, length / sizeof(WCHAR), "PID_");
    if (vendor >= 0 && product >= 0)
        *Id = aic_device_find(AIC_BUS_SDIO, (uint16_t)vendor, (uint16_t)product);
    return *Id ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
}

NTSTATUS AicSdioOpen(WDFDEVICE Device, const aic_device_id *Id, AIC_SDIO **Sdio)
{
    static const AIC_CARD_EVENTS events = { SdioInterrupt, SdioGone };
    AIC_SDIO *sdio;
    NTSTATUS status;

    PAGED_CODE();
    *Sdio = NULL;
    if (!Id || Id->bus != AIC_BUS_SDIO || !aic_sdio_chip_get(Id->chip))
        return STATUS_NOT_SUPPORTED;
    sdio = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*sdio), SDIO_TAG);
    if (!sdio)
        return STATUS_INSUFFICIENT_RESOURCES;
    sdio->Id = Id;
    KeInitializeSpinLock(&sdio->Lock);
    KeInitializeEvent(&sdio->Wake, SynchronizationEvent, FALSE);
    // Closed until Start.
    ExInitializeRundownProtection(&sdio->Users);
    ExWaitForRundownProtectionRelease(&sdio->Users);

    // From a page on, the pool aligns to pages, which is enough for DMA.
    C_ASSERT(AIC_SDIO_RECEIVE_SIZE >= PAGE_SIZE && AIC_SDIO_SEND_SIZE >= PAGE_SIZE);
    sdio->Receive = ExAllocatePool2(POOL_FLAG_NON_PAGED, AIC_SDIO_RECEIVE_SIZE, SDIO_TAG);
    sdio->Send = ExAllocatePool2(POOL_FLAG_NON_PAGED, AIC_SDIO_SEND_SIZE, SDIO_TAG);
    sdio->Buffers = ExAllocatePool2(POOL_FLAG_NON_PAGED, SDIO_SENDS * SDIO_SEND_SIZE, SDIO_TAG);
    sdio->Timer = ExAllocateTimer(NULL, NULL, EX_TIMER_HIGH_RESOLUTION);
    status = sdio->Receive && sdio->Send && sdio->Buffers && sdio->Timer ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
    if (NT_SUCCESS(status)) {
        for (ULONG i = 0; i < SDIO_SENDS; i++) {
            sdio->Sends[i].Sdio = sdio;
            sdio->Sends[i].Message = i < SDIO_MESSAGE_SENDS;
            sdio->Sends[i].Buffer = sdio->Buffers + i * SDIO_SEND_SIZE;
        }
        status = AicCardOpen(Device, &events, sdio, &sdio->Card);
    }
    // The registers of the chip are in function 1, and so is its interrupt.
    if (NT_SUCCESS(status) && AicCardFunction(sdio->Card) != 1)
        status = STATUS_NOT_SUPPORTED;
    if (!NT_SUCCESS(status)) {
        AicSdioClose(sdio);
        return status;
    }
    *Sdio = sdio;
    return STATUS_SUCCESS;
}

VOID AicSdioClose(AIC_SDIO *Sdio)
{
    PAGED_CODE();
    if (!Sdio)
        return;
    SdioStop(Sdio);
    AicCardClose(Sdio->Card);
    if (Sdio->Timer)
        (VOID)ExDeleteTimer(Sdio->Timer, TRUE, TRUE, NULL);
    if (Sdio->Receive)
        ExFreePoolWithTag(Sdio->Receive, SDIO_TAG);
    if (Sdio->Send)
        ExFreePoolWithTag(Sdio->Send, SDIO_TAG);
    if (Sdio->Buffers)
        ExFreePoolWithTag(Sdio->Buffers, SDIO_TAG);
    ExFreePoolWithTag(Sdio, SDIO_TAG);
}

VOID AicSdioGone(AIC_SDIO *Sdio)
{
    AicCardGone(Sdio->Card, STATUS_DEVICE_NOT_CONNECTED);
}

/* ---- Loading ------------------------------------------------------------- */

typedef struct {
    aic_sdio_loader Chip; // first, for aic_sdio_load_send() and _receive()
    AIC_SDIO *Sdio;
    AIC_SDIO_IMAGE Image;
    PVOID Context;
} SDIO_LOAD;

static int LoadResult(const SDIO_LOAD *Load, int Result)
{
    return !Result ? 0 : Load->Sdio->Chip.failed ? STATUS_IO_DEVICE_ERROR : STATUS_IO_TIMEOUT;
}

static int LoadSend(void *Context, uint16_t Request, const uint8_t *Payload, uint16_t Length)
{
    return LoadResult(Context, aic_sdio_load_send(Context, Request, Payload, Length));
}

static int LoadReceive(void *Context, uint16_t *Id, uint8_t *Payload, uint16_t Capacity, uint16_t *Received)
{
    return LoadResult(Context, aic_sdio_load_receive(Context, Id, Payload, Capacity, Received));
}

static void LoadDelay(void *Context, uint32_t Milliseconds)
{
    const SDIO_LOAD *load = Context;

    ChipDelay(load->Sdio, Milliseconds * 1000);
}

static int LoadImage(void *Context, const aic_firmware *Firmware, const uint8_t **Bytes, uint32_t *Size, uint8_t Sha256[AIC_SHA256_SIZE])
{
    const SDIO_LOAD *load = Context;

    return load->Image(load->Context, Firmware, Bytes, Size, Sha256);
}

static void LoadWait(void *Context, uint32_t Microseconds)
{
    const SDIO_LOAD *load = Context;

    // The FIFO has just been found empty. An interrupt that comes from here on
    // ends the wait. Some boot ROMs answer through function 2, which may not
    // interrupt; then the wait takes its full time.
    AicCardAcknowledge(load->Sdio->Card);
    Wait(load->Sdio, Microseconds, TRUE);
}

static NTSTATUS LoadStatus(const aic_loader *Loader, aic_load_status Result)
{
    switch (Result) {
    case AIC_LOAD_OK: return STATUS_SUCCESS;
    case AIC_LOAD_BUS: return Loader->callback_status < -1 ? Loader->callback_status : STATUS_UNSUCCESSFUL;
    case AIC_LOAD_FIRMWARE: return STATUS_INVALID_IMAGE_HASH;
    case AIC_LOAD_TIMEOUT: return STATUS_IO_TIMEOUT;
    case AIC_LOAD_UNSUPPORTED: return STATUS_NOT_SUPPORTED;
    default: return STATUS_DEVICE_PROTOCOL_ERROR;
    }
}

NTSTATUS AicSdioLoad(AIC_SDIO *Sdio, AIC_SDIO_IMAGE Image, PVOID Context, aic_loader *Loader)
{
    static const aic_load_ops operations = { LoadSend, LoadReceive, LoadDelay, LoadImage };
    SDIO_LOAD load = { .Sdio = Sdio, .Image = Image, .Context = Context };
    aic_loader *loader = Loader;
    NTSTATUS status;

    PAGED_CODE();
    // The chip runs its firmware until Stop, and then until it is reset.
    if (Sdio->Started || Sdio->Loaded)
        return STATUS_INVALID_DEVICE_STATE;
    if (ReadAcquire(&Sdio->Gone))
        return STATUS_DEVICE_NOT_CONNECTED;
    if (!loader)
        loader = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*loader), SDIO_TAG);
    if (!loader)
        return STATUS_INSUFFICIENT_RESOURCES;
    aic_load_init(loader, &operations, &load, Sdio->Id);
    // aic_sdio_chip_get() has accepted the chip already.
    (VOID)aic_sdio_init(&Sdio->Chip, &ChipOperations, Sdio, Sdio->Id->chip, Sdio->Receive, Sdio->Send);
    aic_sdio_loader_init(&load.Chip, &Sdio->Chip, LoadWait, &load);
    status = AicCardStart(Sdio->Card);
    if (NT_SUCCESS(status)) {
        Sdio->Loaded = TRUE;
        status = aic_sdio_start(&Sdio->Chip) ? STATUS_IO_DEVICE_ERROR : LoadStatus(loader, aic_load(loader));
    }
    if (NT_SUCCESS(status)) {
        for (ULONG i = 0; i < SDIO_BOOT_TRIES && !ReadAcquire(&Sdio->Gone); i++) {
            ChipDelay(Sdio, SDIO_BOOT_US);
            status = aic_sdio_firmware_started(&Sdio->Chip) ? STATUS_DEVICE_NOT_READY : STATUS_SUCCESS;
            if (NT_SUCCESS(status))
                break;
        }
    }
    if (ReadAcquire(&Sdio->Gone))
        status = STATUS_DEVICE_NOT_CONNECTED;
    if (!NT_SUCCESS(status))
        Unload(Sdio);
    loader->context = NULL; // it was on this stack
    if (!Loader)
        ExFreePoolWithTag(loader, SDIO_TAG);
    return status;
}
