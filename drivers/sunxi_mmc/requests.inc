#define IDMA_CHAIN BIT32(4)
#define IDMA_FIRST BIT32(3)
#define IDMA_LAST BIT32(2)
#define IDMA_NO_INTERRUPT BIT32(1)
#define IDMA_OWN BIT32(31)
#define MMC_COMMAND_DEADLINE (1LL * 1000 * 1000 * 10)
#define MMC_TRANSFER_DEADLINE (10LL * MMC_COMMAND_DEADLINE)
// R1b/R5b and write-program busy (DAT0 low): spin briefly inline in RequestDpc
// to cover typical flash page-program latency without timer overhead, then poll
// via a high-resolution EX_TIMER (250 us) instead of a tick-quantized 15.6 ms
// KTIMER. An eMMC SWITCH may stay busy for GENERIC_CMD6_TIME (hundreds of ms),
// bounded by the request deadline.
#define MMC_BUSY_SPIN_US 250
#define MMC_BUSY_POLL (50LL * 10)
#define MMC_INTERRUPT_EPOCH (1ULL << 32)
#define MMC_INTERRUPT_BITS (MMC_INTERRUPT_EPOCH - 1)

// The ISR publishes command and DMA flags with the epoch read before MMIO.
// A DPC left over from an older request cannot consume that request's flags
// for a reused SDPORT_REQUEST address.
static VOID InvalidateInterruptResult(MMC_SLOT *slot)
{
    ULONGLONG value = (ULONGLONG)InterlockedOr64(&slot->InterruptResult, 0);
    InterlockedExchange64(&slot->InterruptResult,
        (LONG64)((value & ~MMC_INTERRUPT_BITS) + MMC_INTERRUPT_EPOCH));
}

static VOID LatchInterruptResult(MMC_SLOT *slot, ULONGLONG epoch, ULONG raw, ULONG dma)
{
    ULONGLONG flags = (raw & 0xffffu) | ((dma & 0xffffu) << 16);
    LONG64 value = InterlockedOr64(&slot->InterruptResult, 0);
    while (((ULONGLONG)value & ~MMC_INTERRUPT_BITS) == epoch) {
        LONG64 previous = InterlockedCompareExchange64(&slot->InterruptResult,
            value | (LONG64)flags, value);
        if (previous == value) return;
        value = previous;
    }
}

static NTSTATUS BuildDma(MMC_SLOT *slot, const SDPORT_COMMAND *cmd, PULONG base)
{
    const SCATTER_GATHER_LIST *list = cmd->ScatterGatherList;
    ULONG length = 0;
    ULONG descCount = 0;
    ULONG limit = slot->Variant->DescriptorLimit;
    ULONG header = FIELD_OFFSET(SCATTER_GATHER_LIST, Elements);
    const SUNXI_DMA_RING *ring = &slot->Descriptors.Ring;
    const SIZE_T capacity = ring->Length / sizeof(IDMA_DESCRIPTOR);
    if (!ring->CpuAddress || !capacity || !limit || (limit & 3u) || !cmd->Length || cmd->Length > MMC_MAX_DATA ||
        !list || cmd->ScatterGatherListSize < header ||
        list->NumberOfElements == 0 ||
        list->NumberOfElements > (cmd->ScatterGatherListSize - header) / sizeof(list->Elements[0])) {
        return STATUS_INVALID_PARAMETER;
    }
    for (ULONG i = 0; i < list->NumberOfElements; ++i) {
        const SCATTER_GATHER_ELEMENT *entry = &list->Elements[i];
        ULONGLONG address = (ULONGLONG)entry->Address.QuadPart;
        if (!entry->Length || entry->Length > cmd->Length - length ||
            (address & 3) || (entry->Length & 3) || address > MAXULONG ||
            entry->Length - 1 > MAXULONG - address) {
            return STATUS_INVALID_PARAMETER;
        }
        ULONG needed = 1 + (entry->Length - 1) / limit;
        if (needed > capacity - descCount) return STATUS_INVALID_BUFFER_SIZE;
        descCount += needed;
        length += entry->Length;
    }
    if (length != cmd->Length) return STATUS_INVALID_BUFFER_SIZE;
    IDMA_DESCRIPTOR *descriptors = ring->CpuAddress;
    ULONGLONG device = (ULONGLONG)ring->DeviceAddress.QuadPart;
    ULONG n = 0;
    for (ULONG i = 0; i < list->NumberOfElements; ++i) {
        ULONGLONG address = (ULONGLONG)list->Elements[i].Address.QuadPart;
        ULONG left = list->Elements[i].Length;
        while (left) {
            if (n >= descCount) return STATUS_INVALID_BUFFER_SIZE;
            ULONG chunk = min(left, limit);
            BOOLEAN last = n + 1 == descCount;
            descriptors[n].Flags = IDMA_OWN | IDMA_CHAIN |
                (n == 0 ? IDMA_FIRST : 0) | (last ? IDMA_LAST : IDMA_NO_INTERRUPT);
            descriptors[n].Bytes = chunk;
            descriptors[n].Buffer = (ULONG)(address >> slot->AddressShift);
            descriptors[n].Next = last ? 0 :
                (ULONG)((device + ((ULONGLONG)n + 1) * sizeof(IDMA_DESCRIPTOR)) >> slot->AddressShift);
            ++n;
            left -= chunk;
            address += chunk;
        }
    }
    if (n != descCount) return STATUS_INVALID_BUFFER_SIZE;
    KeMemoryBarrier();
    *base = (ULONG)(device >> slot->AddressShift);
    return STATUS_SUCCESS;
}

static VOID MovePio(MMC_SLOT *slot, const SDPORT_COMMAND *cmd, BOOLEAN drain)
{
    ULONG block = cmd->TransferDirection == SdTransferDirectionRead ? StatusFifoEmpty : StatusFifoFull;
    ULONG limit = drain ? ((cmd->Length - slot->DataOffset + 3u) / 4u) : 256u;
    for (ULONG words = 0; words < limit && slot->DataOffset < cmd->Length; ++words) {
        if (MmcRead(slot, SmStatus) & block) break;
        ULONG word = 0;
        ULONG length = min(sizeof(word), cmd->Length - slot->DataOffset);
        PUCHAR buffer = cmd->DataBuffer + slot->DataOffset;
        if (cmd->TransferDirection == SdTransferDirectionRead) {
            word = MmcRead(slot, slot->Variant->FifoOffset);
            RtlCopyMemory(buffer, &word, length);
        } else {
            RtlCopyMemory(&word, buffer, length);
            MmcWrite(slot, slot->Variant->FifoOffset, word);
        }
        slot->DataOffset += length;
    }
}

static VOID QuiesceTransfer(MMC_SLOT *slot)
{
    InterlockedExchange(&slot->RequestInterrupts, 0);
    MmcApplyInterrupts(slot);
    MmcWrite(slot, SmIdie, 0);
    if (slot->Dma) {
        MmcWrite(slot, SmDmac, DmacReset);
        if (!NT_SUCCESS(SunxiPoll32(&slot->Mmio, SmDmac, DmacReset, 0, 10000)))
            slot->RecoveryRequired = TRUE;
        MmcWrite(slot, SmGctrl, MmcRead(slot, SmGctrl) | GctrlDmaReset | GctrlFifoReset);
        if (!NT_SUCCESS(SunxiPoll32(&slot->Mmio, SmGctrl, GctrlDmaReset | GctrlFifoReset, 0, 10000)))
            slot->RecoveryRequired = TRUE;
        MmcWrite(slot, SmIdst, 0x337);
        MmcWrite(slot, SmGctrl, (MmcRead(slot, SmGctrl) & ~(GctrlDma | GctrlSoftReset | GctrlFifoReset | GctrlDmaReset)) | GctrlAhb);
        slot->Dma = FALSE;
    }
}

static NTSTATUS StartCommand(MMC_SLOT *slot, PSDPORT_REQUEST Request)
{
    const SDPORT_COMMAND *cmd = &Request->Command;
    ULONG command, events, flags;
    ULONG dmaBase = 0;
    NTSTATUS status;
    BOOLEAN data = Request->Type == SdRequestTypeCommandWithTransfer;

    if (Request->Type != SdRequestTypeCommandNoTransfer && !data) return STATUS_NOT_SUPPORTED;
    if (cmd->Index > 63 || cmd->UseAutoCmd23) return STATUS_NOT_SUPPORTED;

    command = (ULONG)cmd->Index | CmdStart;
    if (cmd->Index == 0) command |= CmdInit;
    if (cmd->Type == SdCommandTypeAbort || cmd->Index == 12) command |= CmdAbort;
    else command |= CmdWaitData;
    switch (cmd->ResponseType) {
    case SdResponseTypeNone: break;
    case SdResponseTypeR2: command |= CmdLong; /* fall through */
    case SdResponseTypeR1: case SdResponseTypeR1B: case SdResponseTypeR5:
    case SdResponseTypeR5B: case SdResponseTypeR6:
        command |= CmdResponse | CmdCrc;
        break;
    case SdResponseTypeR3: case SdResponseTypeR4: command |= CmdResponse; break;
    default: return STATUS_INVALID_PARAMETER;
    }

    slot->AutoStop = FALSE;
    slot->Dma = FALSE;
    slot->DataOffset = 0;
    slot->TransferDone = FALSE;
    // Busy after the response (R1b/R5b) or after a write's data: the card
    // holds DAT0 low while it programs. sdport follows SDHCI, whose transfer
    // complete for a write comes only after that busy ends, and issues the
    // next command (CMD23, CMD17...) at once; a card still in prg state does
    // not answer it. So a write completes only once DAT0 is released too.
    slot->BusyResponse = cmd->ResponseType == SdResponseTypeR1B || cmd->ResponseType == SdResponseTypeR5B ||
        (data && cmd->TransferType >= SdTransferTypeSingleBlock && cmd->TransferDirection == SdTransferDirectionWrite);
    slot->BusyWait = FALSE;
    slot->VoltageCommand = cmd->Index == 11 && cmd->Class != SdCommandClassApp &&
        !slot->FixedIo18 && !slot->NonRemovable &&
        (slot->UhsSdr50 || slot->UhsDdr50 || slot->UhsSdr104) &&
        slot->PmicPath[0] && slot->GpioPath[0] && (slot->RailName[0] || slot->Rail18[0]);
    if (slot->VoltageCommand) {
        slot->VoltageArmed = FALSE;
        status = MmcUpdateClock(slot, TRUE);
        if (!NT_SUCCESS(status)) return status;
    }
    if (slot->VoltageCommand) command |= CmdVoltage;
    events = SDPORT_EVENT_CARD_RESPONSE;
    flags = MMC_INT_ERROR | IntCommandDone;
    if (slot->VoltageCommand) flags |= IntVoltageDone;
    if (data) {
        if (!cmd->BlockSize || !cmd->BlockCount || !cmd->Length || cmd->Length > MMC_MAX_DATA ||
            (ULONG)cmd->BlockSize * (ULONG)cmd->BlockCount != cmd->Length ||
            (cmd->TransferDirection != SdTransferDirectionRead &&
             cmd->TransferDirection != SdTransferDirectionWrite)) {
            ULONG len = cmd->Length, blocks = cmd->BlockCount, bsz = cmd->BlockSize, idx = cmd->Index;
            TraceLoggingWrite(SunxiTrace,"DbgReject",TraceLoggingUInt32(idx,"Idx"),TraceLoggingUInt32(len,"Length"),
                TraceLoggingUInt32(blocks,"BlockCount"),TraceLoggingUInt32(bsz,"BlockSize"),TraceLoggingUInt32(MMC_MAX_DATA,"MaxData"));
            return STATUS_INVALID_PARAMETER;
        }
        command |= CmdData;
        if (cmd->TransferDirection == SdTransferDirectionWrite) command |= CmdWrite;
        if (cmd->UseAutoCmd12 && cmd->TransferType == SdTransferTypeMultiBlock && cmd->Index != 53) {
            slot->AutoStop = TRUE;
            command |= CmdAutoStop;
        }
        events |= SDPORT_EVENT_CARD_RW_END;
        flags |= slot->AutoStop ? IntAutoDone : IntDataDone;
        if (cmd->TransferMethod == SdTransferMethodSgDma) {
            status = BuildDma(slot, cmd, &dmaBase);
            if (!NT_SUCCESS(status)) return status;
            slot->Dma = TRUE;
            events |= SDPORT_EVENT_DMA_COMPLETE;
        } else if (cmd->TransferMethod == SdTransferMethodPio && cmd->DataBuffer) {
            flags |= cmd->TransferDirection == SdTransferDirectionRead ? IntRxRequest : IntTxRequest;
        } else {
            return STATUS_NOT_SUPPORTED;
        }
    }

    InvalidateInterruptResult(slot);
    MmcWrite(slot, SmRint, MAXULONG & ~(IntSdio | MMC_INT_CARD));
    MmcWrite(slot, SmIdst, 0x337);
    if (data) {
        MmcWrite(slot, SmBlockSize, cmd->BlockSize);
        MmcWrite(slot, SmByteCount, cmd->Length);
        if (MmcUhsCapable(slot)) {
            SetReadThreshold(slot, cmd->TransferDirection == SdTransferDirectionRead &&
                NeedsTuning(slot) ? cmd->BlockSize : 0);
        }
        if (slot->Dma) {
            MmcWrite(slot, SmFifoTrigger, slot->Variant->FifoTrigger);
            MmcWrite(slot, SmGctrl, MmcRead(slot, SmGctrl) | GctrlDmaReset | GctrlFifoReset);
            status = SunxiPoll32(&slot->Mmio, SmGctrl, GctrlDmaReset | GctrlFifoReset, 0, 10000);
            if (!NT_SUCCESS(status)) {
                slot->RecoveryRequired = TRUE;
                slot->Dma = FALSE;
                return status;
            }
            MmcWrite(slot, SmDmac, DmacReset);
            status = SunxiPoll32(&slot->Mmio, SmDmac, DmacReset, 0, 10000);
            if (!NT_SUCCESS(status)) {
                slot->RecoveryRequired = TRUE;
                slot->Dma = FALSE;
                return status;
            }
            MmcWrite(slot, SmIdst, 0x337);
            MmcWrite(slot, SmGctrl, (MmcRead(slot, SmGctrl) & ~GctrlAhb) | GctrlDma);
            MmcWrite(slot, SmDlba, dmaBase);
            MmcWrite(slot, SmDmac, DmacBurst | DmacOn);
            MmcWrite(slot, SmIdie, MMC_ID_ERROR |
                (cmd->TransferDirection == SdTransferDirectionRead ? IdRx : IdTx));
        } else {
            MmcWrite(slot, SmFifoTrigger, 1);
            MmcWrite(slot, SmGctrl, (MmcRead(slot, SmGctrl) & ~GctrlDma) | GctrlAhb | GctrlFifoReset);
            status = SunxiPoll32(&slot->Mmio, SmGctrl, GctrlFifoReset, 0, 10000);
            if (!NT_SUCCESS(status)) {
                slot->RecoveryRequired = TRUE;
                return status;
            }
            if (cmd->TransferDirection == SdTransferDirectionWrite) MovePio(slot, cmd, FALSE);
            if (slot->DataOffset == cmd->Length) flags &= ~IntTxRequest;
        }
    }
    Request->RequiredEvents = events;
    Request->Status = STATUS_PENDING;
    slot->Current = Request;
    slot->ResetStatus = STATUS_SUCCESS;
    LARGE_INTEGER due;
    due.QuadPart = -(data || slot->BusyResponse ? MMC_TRANSFER_DEADLINE : MMC_COMMAND_DEADLINE);
    slot->RequestDeadline = KeQueryInterruptTime() + (ULONGLONG)(-due.QuadPart);
    KeSetTimer(&slot->RequestTimer, due, &slot->RequestTimerDpc);
    InterlockedExchange(&slot->RequestInterrupts, (LONG)flags);
    MmcApplyInterrupts(slot);
    ULONG argument = cmd->Argument;
    if (cmd->Index == 0) slot->HsFallback = FALSE;
    if (data && StaleUhsSwitch(slot, cmd)) {
        slot->HsFallback = FALSE;
        argument = (argument & ~15u) | 1u;
    }
    MmcWrite(slot, SmArgument, argument);
    MmcWrite(slot, SmCommand, command);
    return STATUS_PENDING;
}

static NTSTATUS IssueRequest(_In_ PVOID Extension, _In_ PSDPORT_REQUEST Request)
{
    MMC_SLOT *slot = Extension;
    NTSTATUS status;
    KIRQL irql;
    BOOLEAN transfer = Request->Type == SdRequestTypeStartTransfer;
    ULONG seq = (ULONG)InterlockedIncrement(&slot->DbgSeq); // telemetry only

    KeAcquireSpinLock(&slot->RequestLock, &irql);
    if (slot->Stopping) status = STATUS_DELETE_PENDING;
    else if (slot->Current) status = STATUS_DEVICE_BUSY;
    else if (MediaAbsent(slot)) status = STATUS_NO_MEDIA_IN_DEVICE;
    else if (slot->RecoveryRequired) status = STATUS_IO_DEVICE_ERROR;
    else if (!transfer) status = StartCommand(slot, Request);
    else if (!slot->TransferDone) status = STATUS_INVALID_DEVICE_STATE;
    else {
        slot->TransferDone = FALSE;
        Request->Status = STATUS_SUCCESS;
        status = STATUS_SUCCESS;
    }
    if (status == STATUS_PENDING) slot->DbgCurSeq = seq; // telemetry only
    KeReleaseSpinLock(&slot->RequestLock, irql);
    {
        // Telemetry only: plain ULONG copies of every logged field.
        ULONG slotNo = MMC_DBG_SLOT, reqType = (ULONG)Request->Type;
        ULONG cmdIdx = (ULONG)Request->Command.Index, cmdType = (ULONG)Request->Command.Type;
        ULONG cmdClass = (ULONG)Request->Command.Class, resp = (ULONG)Request->Command.ResponseType;
        ULONG xferType = (ULONG)Request->Command.TransferType;
        ULONG dir = (ULONG)Request->Command.TransferDirection, method = (ULONG)Request->Command.TransferMethod;
        ULONG arg = Request->Command.Argument, bcnt = Request->Command.BlockCount;
        ULONG bsz = Request->Command.BlockSize, len = Request->Command.Length;
        ULONG ac12 = Request->Command.UseAutoCmd12, ac23 = Request->Command.UseAutoCmd23;
        TraceLoggingWrite(SunxiTrace,"DbgIssue",TraceLoggingUInt32(Request->Command.Index,"Idx"),TraceLoggingUInt32(Request->Type,"Type"),TraceLoggingHexInt32(status,"Status"),
            TraceLoggingUInt32(seq,"Seq"),TraceLoggingUInt32(slotNo,"Slot"),TraceLoggingUInt32(reqType,"ReqType"),
            TraceLoggingUInt32(cmdType,"CmdType"),TraceLoggingUInt32(cmdClass,"CmdClass"),TraceLoggingUInt32(cmdIdx,"CmdIdx"),
            TraceLoggingUInt32(resp,"RespType"),TraceLoggingUInt32(xferType,"XferType"),TraceLoggingUInt32(dir,"Dir"),
            TraceLoggingUInt32(method,"Method"),TraceLoggingHexUInt32(arg,"Arg"),TraceLoggingUInt32(bcnt,"BlockCount"),
            TraceLoggingUInt32(bsz,"BlockSize"),TraceLoggingUInt32(len,"Length"),TraceLoggingUInt32(ac12,"AutoCmd12"),
            TraceLoggingUInt32(ac23,"AutoCmd23"));
    }
    if (transfer && status == STATUS_SUCCESS) SdPortCompleteRequest(Request, status);
    return status;
}

static VOID GetResponse(_In_ PVOID Extension, _In_ PSDPORT_COMMAND Command, _Out_ PVOID Buffer)
{
    MMC_SLOT *slot = Extension;
    ULONG response[4];
    if (Command->ResponseType == SdResponseTypeNone) {
        *(PUCHAR)Buffer = 0;
        {
            ULONG slotNo = MMC_DBG_SLOT, idx = (ULONG)Command->Index, rt = (ULONG)Command->ResponseType, w0 = 0;
            TraceLoggingWrite(SunxiTrace,"DbgResp",TraceLoggingUInt32(slotNo,"Slot"),TraceLoggingUInt32(idx,"Idx"),TraceLoggingUInt32(rt,"RespType"),TraceLoggingHexUInt32(w0,"W0"));
        }
        return;
    }
    response[0] = MmcRead(slot, SmResponse);
    if (Command->ResponseType == SdResponseTypeR2) {
        for (ULONG i = 1; i < RTL_NUMBER_OF(response); ++i) response[i] = MmcRead(slot, SmResponse + 4*i);
        for (ULONG i = 0; i < 3; ++i) response[i] = (response[i] >> 8) | (response[i+1] << 24);
        response[3] >>= 8;
        RtlCopyMemory(Buffer, response, sizeof(response));
        TraceLoggingWrite(SunxiTrace,"DbgR2",TraceLoggingHexUInt32(response[0],"W0"),TraceLoggingHexUInt32(response[1],"W1"),TraceLoggingHexUInt32(response[2],"W2"),TraceLoggingHexUInt32(response[3],"W3"),TraceLoggingUInt32(Command->Index,"Idx"));
    } else {
        RtlCopyMemory(Buffer, response, sizeof(response[0]));
    }
    {
        ULONG slotNo = MMC_DBG_SLOT, idx = (ULONG)Command->Index, rt = (ULONG)Command->ResponseType, w0 = response[0];
        TraceLoggingWrite(SunxiTrace,"DbgResp",TraceLoggingUInt32(slotNo,"Slot"),TraceLoggingUInt32(idx,"Idx"),TraceLoggingUInt32(rt,"RespType"),TraceLoggingHexUInt32(w0,"W0"));
    }
}

static VOID DecodeInterrupt(const MMC_SLOT *slot, ULONG raw, ULONG dma,
    PULONG Events, PULONG Errors)
{
    *Events = 0;
    *Errors = 0;
    if (raw & (slot->VoltageCommand ? IntVoltageDone : IntCommandDone))
        *Events |= SDPORT_EVENT_CARD_RESPONSE;
    if (raw & (slot->AutoStop ? IntAutoDone : IntDataDone)) *Events |= SDPORT_EVENT_CARD_RW_END;
    if (raw & IntRxRequest) *Events |= SDPORT_EVENT_BUFFER_FULL;
    if (raw & IntTxRequest) *Events |= SDPORT_EVENT_BUFFER_EMPTY;
    if (dma & (IdRx | IdTx)) *Events |= SDPORT_EVENT_DMA_COMPLETE;
    if (raw & IntResponseTimeout) *Errors |= SDPORT_ERROR_CMD_TIMEOUT;
    if (raw & IntResponseCrc) *Errors |= SDPORT_ERROR_CMD_CRC_ERROR;
    if (raw & IntResponseError) *Errors |= SDPORT_ERROR_CMD_END_BIT_ERROR;
    if (raw & IntDataTimeout) *Errors |= SDPORT_ERROR_DATA_TIMEOUT;
    if (raw & IntDataCrc) *Errors |= SDPORT_ERROR_DATA_CRC_ERROR;
    if (raw & (IntStartBit | IntEndBit)) *Errors |= SDPORT_ERROR_DATA_END_BIT_ERROR;
    if (raw & (IntFifoError | IntHardwareLock)) *Errors |= SDPORT_GENERIC_IO_ERROR;
    if (dma & MMC_ID_ERROR) *Errors |= SDPORT_ERROR_ADMA_ERROR;
    if (*Errors) *Events |= SDPORT_EVENT_ERROR;
}

static BOOLEAN Interrupt(_In_ PVOID Extension, _Out_ PULONG Events, _Out_ PULONG Errors,
    _Out_ PBOOLEAN CardChange, _Out_ PBOOLEAN Sdio, _Out_ PBOOLEAN Tuning)
{
    MMC_SLOT *slot = Extension;
    ULONGLONG epoch = (ULONGLONG)InterlockedOr64(&slot->InterruptResult, 0) & ~MMC_INTERRUPT_BITS;
    ULONG raw = MmcRead(slot, SmMint);
    ULONG dma = MmcRead(slot, SmIdst) & MmcRead(slot, SmIdie);
    ULONG async = (ULONG)InterlockedOr(&slot->AsyncInterrupts, 0);
    ULONG reqMask = (ULONG)InterlockedOr(&slot->RequestInterrupts, 0);
    ULONG reqRaw = raw & reqMask & 0xffffu;
    *CardChange = (raw & async & MMC_INT_CARD) != 0;
    *Sdio = (raw & async & IntSdio) != 0;
    *Tuning = FALSE;
    DecodeInterrupt(slot, reqRaw, dma, Events, Errors);
    if (!raw && !dma) return FALSE;
    if (reqRaw || dma) LatchInterruptResult(slot, epoch, reqRaw, dma);
    if (*Sdio) InterlockedAnd(&slot->AsyncInterrupts, (LONG)~(ULONG)IntSdio);
    if (*Sdio || (raw & ~async & (IntSdio | MMC_INT_CARD))) MmcApplyInterrupts(slot);
    if (raw) MmcWrite(slot, SmRint, raw);
    if (dma) MmcWrite(slot, SmIdst, dma);
    return TRUE;
}

static PSDPORT_REQUEST TakeRequest(MMC_SLOT *slot, NTSTATUS status)
{
    PSDPORT_REQUEST request = slot->Current;
    KeCancelTimer(&slot->RequestTimer);
    if (slot->BusyTimer) ExCancelTimer(slot->BusyTimer, NULL);
    QuiesceTransfer(slot);
    InvalidateInterruptResult(slot);
    slot->Current = NULL;
    slot->BusyWait = FALSE;
    slot->TransferDone = NT_SUCCESS(status) && request->Type == SdRequestTypeCommandWithTransfer;
    // A card left at 1.8 V (warm reset, slot restart) answers S18A=0, and
    // CMD11 is not for it. It lists SDR50, SDR104 and DDR50 in CMD6 check mode
    // only while it signals at 1.8 V, in group 1 of the 64-byte switch status
    // (bits 415:400). sdport then selects such a function without CMD11. Hide
    // them when the IO cannot follow the card to 1.8 V.
    const SDPORT_COMMAND *cmd = &request->Command;
    if (slot->TransferDone && StaleUhsSwitch(slot, cmd)) {
        // Report the card's real selection. Never raise the clock to UHS.
        ULONG selected = cmd->DataBuffer[16] & 15u;
        slot->HsFallback = selected == 1;
        TraceLoggingWrite(SunxiTrace,"SdHsFallback",TraceLoggingUInt32(cmd->Argument & 15,"Requested"),
            TraceLoggingUInt32(selected,"Selected"));
    }
    if (slot->TransferDone && MmcUhsCapable(slot) && !slot->AtIo18 &&
        cmd->Index == 6 && cmd->Class != SdCommandClassApp && !(cmd->Argument & BIT32(31)) &&
        cmd->TransferDirection == SdTransferDirectionRead && cmd->Length == 64 &&
        cmd->TransferMethod == SdTransferMethodPio && cmd->DataBuffer) {
        slot->CardAt18 = (cmd->DataBuffer[13] & 0x1c) != 0 && !slot->VoltageUnknown &&
            slot->PmicPath[0] && slot->GpioPath[0] && (slot->RailName[0] || slot->Rail18[0]);
        if (!slot->CardAt18) {
            cmd->DataBuffer[12] = 0;
            cmd->DataBuffer[13] &= 3;
        }
    }
    if (slot->VoltageCommand) slot->VoltageArmed = NT_SUCCESS(status);
    request->RequiredEvents = 0;
    request->Status = status;
    return request;
}

static VOID HandleTimerExpiry(MMC_SLOT *slot)
{
    PSDPORT_REQUEST request = NULL;
    NTSTATUS status = STATUS_IO_TIMEOUT;
    KIRQL irql;

    KeAcquireSpinLock(&slot->RequestLock, &irql);
    if (slot->Current && !NT_SUCCESS(slot->ResetStatus)) {
        status = slot->ResetStatus;
        if (status == STATUS_NO_MEDIA_IN_DEVICE) RecoverController(slot);
        request = TakeRequest(slot, status);
    } else if (slot->Current) {
        ULONGLONG now = KeQueryInterruptTime();
        if (MediaAbsent(slot)) {
            status = STATUS_NO_MEDIA_IN_DEVICE;
            RecoverController(slot);
            request = TakeRequest(slot, status);
        } else if (slot->BusyWait && !(MmcRead(slot, SmStatus) & StatusCardBusy)) {
            ULONG waitedUs = (ULONG)((now - slot->BusyStart) / 10), seq = slot->DbgCurSeq;
            TraceLoggingWrite(SunxiTrace,"DbgBusyDone",TraceLoggingUInt32(seq,"Seq"),TraceLoggingUInt32(waitedUs,"WaitedUs"));
            status = STATUS_SUCCESS;
            request = TakeRequest(slot, status);
        } else if (now < slot->RequestDeadline) {
            LONGLONG remaining = (LONGLONG)(slot->RequestDeadline - now);
            if (slot->BusyWait && slot->BusyTimer) {
                LONGLONG poll = remaining < MMC_BUSY_POLL ? remaining : MMC_BUSY_POLL;
                ExSetTimer(slot->BusyTimer, -poll, 0, NULL);
            } else {
                LARGE_INTEGER due;
                due.QuadPart = -remaining;
                if (slot->BusyWait && due.QuadPart < -MMC_BUSY_POLL) due.QuadPart = -MMC_BUSY_POLL;
                KeSetTimer(&slot->RequestTimer, due, &slot->RequestTimerDpc);
            }
        } else {
            TraceBusState(slot, MAXULONG, slot->Current->Command.Index, slot->DbgCurSeq, status);
            RecoverController(slot);
            request = TakeRequest(slot, status);
        }
    }
    KeReleaseSpinLock(&slot->RequestLock, irql);
    if (request) {
        // Telemetry only: timeout/reset completion; no new request can be
        // issued before SdPortCompleteRequest, so DbgCurSeq is still this one.
        ULONG slotNo = MMC_DBG_SLOT, seq = slot->DbgCurSeq, st = (ULONG)status;
        TraceLoggingWrite(SunxiTrace,"DbgTimerDone",TraceLoggingUInt32(slotNo,"Slot"),TraceLoggingUInt32(seq,"Seq"),TraceLoggingHexInt32(st,"Status"));
    }
    if (request) SdPortCompleteRequest(request, status);
}

static VOID RequestTimerDpc(_In_ PKDPC Dpc, _In_opt_ PVOID Context,
    _In_opt_ PVOID Argument1, _In_opt_ PVOID Argument2)
{
    MMC_SLOT *slot = CONTAINING_RECORD(Dpc, MMC_SLOT, RequestTimerDpc);
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Argument1);
    UNREFERENCED_PARAMETER(Argument2);
    HandleTimerExpiry(slot);
}

static VOID BusyTimerCallback(_In_ PEX_TIMER Timer, _In_opt_ PVOID Context)
{
    UNREFERENCED_PARAMETER(Timer);
    if (Context) HandleTimerExpiry((MMC_SLOT *)Context);
}

static VOID StopRequests(MMC_SLOT *slot)
{
    KIRQL irql;
    KeAcquireSpinLock(&slot->RequestLock, &irql);
    slot->Stopping = TRUE;
    InterlockedExchange(&slot->AsyncInterrupts, 0);
    InterlockedExchange(&slot->RequestInterrupts, 0);
    MmcApplyInterrupts(slot);
    KeCancelTimer(&slot->RequestTimer);
    if (slot->BusyTimer) ExCancelTimer(slot->BusyTimer, NULL);
    if (slot->Current) {
        ResetController(slot, GctrlSoftReset | GctrlFifoReset | GctrlDmaReset);
        slot->ResetStatus = STATUS_DELETE_PENDING;
        KeInsertQueueDpc(&slot->RequestTimerDpc, NULL, NULL);
    }
    KeReleaseSpinLock(&slot->RequestLock, irql);
    KeFlushQueuedDpcs();
    if (slot->BusyTimer) {
        ExDeleteTimer(slot->BusyTimer, TRUE, TRUE, NULL);
        slot->BusyTimer = NULL;
    }
}

static VOID RequestDpc(_In_ PVOID Extension, _Inout_ PSDPORT_REQUEST Request,
    _In_ ULONG Events, _In_ ULONG Errors)
{
    MMC_SLOT *slot = Extension;
    NTSTATUS status = STATUS_SUCCESS;
    BOOLEAN busTestIgnored = FALSE;
    KIRQL irql;
    KeAcquireSpinLock(&slot->RequestLock, &irql);
    {
        // Telemetry only: what sdport passed in, and whether it is still current.
        ULONG slotNo = MMC_DBG_SLOT, seq = slot->DbgCurSeq, ev = Events, er = Errors;
        ULONG isCur = slot->Current == Request, rst = (ULONG)slot->ResetStatus;
        TraceLoggingWrite(SunxiTrace,"DbgDpc",TraceLoggingUInt32(slotNo,"Slot"),TraceLoggingUInt32(seq,"Seq"),TraceLoggingHexUInt32(ev,"Events"),TraceLoggingHexUInt32(er,"Errors"),TraceLoggingUInt32(isCur,"IsCurrent"),TraceLoggingHexInt32(rst,"ResetStatus"));
    }
    if (slot->Current != Request || !NT_SUCCESS(slot->ResetStatus) || slot->BusyWait) {
        KeReleaseSpinLock(&slot->RequestLock, irql);
        return;
    }
    ULONG flags = (ULONG)InterlockedAnd64(&slot->InterruptResult, (LONG64)~MMC_INTERRUPT_BITS);
    DecodeInterrupt(slot, flags & 0xffffu, flags >> 16, &Events, &Errors);
    // eMMC BUSTEST_W (CMD19, write): the card sends no CRC status token, so the
    // host always flags a data CRC/end bit error. Like Linux mmc_send_bus_test,
    // ignore the write's data errors without killing pending completion IRQs;
    // sdport judges the width by CMD14's pattern. (SD's CMD19 is a read.)
    if (Request->Type == SdRequestTypeCommandWithTransfer &&
        Request->Command.Class != SdCommandClassApp &&
        Request->Command.Index == 19 &&
        Request->Command.TransferDirection == SdTransferDirectionWrite &&
        Errors && !(Errors & ~(SDPORT_ERROR_DATA_CRC_ERROR | SDPORT_ERROR_DATA_END_BIT_ERROR))) {
        TraceLoggingWrite(SunxiTrace,"DbgBusTestW",TraceLoggingHexUInt32(Errors,"IgnoredErrors"),TraceLoggingHexUInt32(Events,"Events"));
        busTestIgnored = TRUE;
        Errors = 0;
        Events &= ~SDPORT_EVENT_ERROR;
    }
    if (Errors) {
        if (MediaAbsent(slot)) status = STATUS_NO_MEDIA_IN_DEVICE;
        else if (Errors & (SDPORT_ERROR_CMD_TIMEOUT | SDPORT_ERROR_DATA_TIMEOUT)) status = STATUS_IO_TIMEOUT;
        else if (Errors & (SDPORT_ERROR_CMD_CRC_ERROR | SDPORT_ERROR_DATA_CRC_ERROR)) status = STATUS_CRC_ERROR;
        else status = STATUS_IO_DEVICE_ERROR;
    }
    if (NT_SUCCESS(status) && Request->Type == SdRequestTypeCommandWithTransfer && !slot->Dma) {
        if (Events & (SDPORT_EVENT_BUFFER_FULL | SDPORT_EVENT_BUFFER_EMPTY | SDPORT_EVENT_CARD_RW_END)) {
            MovePio(slot, &Request->Command, (Events & SDPORT_EVENT_CARD_RW_END) != 0);
            if (slot->DataOffset == Request->Command.Length) {
                InterlockedAnd(&slot->RequestInterrupts, (LONG)~(ULONG)(IntRxRequest | IntTxRequest));
                MmcApplyInterrupts(slot);
            } else if (Events & SDPORT_EVENT_CARD_RW_END) {
                status = STATUS_DEVICE_DATA_ERROR;
            }
        }
    }
    Request->RequiredEvents &= ~Events;
    if (NT_SUCCESS(status) && Request->RequiredEvents) {
        KeReleaseSpinLock(&slot->RequestLock, irql);
        return;
    }
    if (NT_SUCCESS(status) && slot->BusyResponse && (MmcRead(slot, SmStatus) & StatusCardBusy)) {
        // Short inline spin first: most eMMC single/multi-block writes release
        // DAT0 within tens of microseconds once the internal SRAM buffer absorbs
        // the payload, avoiding any timer wakeup latency.
        for (ULONG u = 0; u < MMC_BUSY_SPIN_US / 5u; ++u) {
            KeStallExecutionProcessor(5);
            if (!(MmcRead(slot, SmStatus) & StatusCardBusy) || MediaAbsent(slot)) break;
        }
        if (MediaAbsent(slot)) {
            status = STATUS_NO_MEDIA_IN_DEVICE;
        } else if (MmcRead(slot, SmStatus) & StatusCardBusy) {
            // Card still busy: cancel the coarse deadline timer and poll DAT0
            // via the high-resolution EX_TIMER (250 us) until RequestDeadline.
            ULONG seq = slot->DbgCurSeq, idx = Request->Command.Index;
            slot->BusyWait = TRUE;
            slot->BusyStart = KeQueryInterruptTime();
            InterlockedExchange(&slot->RequestInterrupts, 0);
            MmcApplyInterrupts(slot);
            MmcWrite(slot, SmIdie, 0);
            KeCancelTimer(&slot->RequestTimer);
            if (slot->BusyTimer) {
                ExSetTimer(slot->BusyTimer, -MMC_BUSY_POLL, 0, NULL);
            } else {
                LARGE_INTEGER due;
                due.QuadPart = -MMC_BUSY_POLL;
                KeSetTimer(&slot->RequestTimer, due, &slot->RequestTimerDpc);
            }
            TraceLoggingWrite(SunxiTrace,"DbgBusyWait",TraceLoggingUInt32(seq,"Seq"),TraceLoggingUInt32(idx,"Idx"));
            KeReleaseSpinLock(&slot->RequestLock, irql);
            return;
        }
    }
    ULONG resp0 = MmcRead(slot, SmResponse);
    if (NT_SUCCESS(status) && busTestIgnored && !slot->Dma) {
        MmcWrite(slot, SmGctrl, MmcRead(slot, SmGctrl) | GctrlFifoReset);
        if (!NT_SUCCESS(SunxiPoll32(&slot->Mmio, SmGctrl, GctrlFifoReset, 0, 10000)))
            slot->RecoveryRequired = TRUE;
    }
    if (!NT_SUCCESS(status))
        TraceBusState(slot, MAXULONG, Request->Command.Index, slot->DbgCurSeq, status);
    if (!NT_SUCCESS(status) && (slot->Dma || Request->Type == SdRequestTypeCommandWithTransfer ||
        (Errors & SDPORT_GENERIC_IO_ERROR) || (MmcRead(slot, SmCommand) & CmdStart)))
        RecoverController(slot);
    {
        ULONG slotNo = MMC_DBG_SLOT, seq = slot->DbgCurSeq, evs = Events;
        TraceLoggingWrite(SunxiTrace,"DbgDone",TraceLoggingHexInt32(status,"Status"),TraceLoggingHexUInt32(Errors,"Errors"),TraceLoggingHexUInt32(resp0,"R0"),TraceLoggingUInt32(Request->Command.Index,"Idx"),
            TraceLoggingUInt32(seq,"Seq"),TraceLoggingUInt32(slotNo,"Slot"),TraceLoggingHexUInt32(evs,"Events"));
    }
    if (NT_SUCCESS(status) && (Request->Command.Index == 51 || Request->Command.Index == 6) &&
        Request->Command.TransferDirection == SdTransferDirectionRead && Request->Command.DataBuffer &&
        Request->Command.Length) {
        // SD SCR (ACMD51) is only eight bytes.
        TraceLoggingWrite(SunxiTrace,"DbgData",
            TraceLoggingBinary(Request->Command.DataBuffer, min(Request->Command.Length, 16u), "D"));
    }
    TakeRequest(slot, status);
    KeReleaseSpinLock(&slot->RequestLock, irql);
    SdPortCompleteRequest(Request, status);
}

static VOID ToggleEvents(_In_ PVOID Extension, _In_ ULONG Events, _In_ BOOLEAN Enable)
{
    MMC_SLOT *slot = Extension;
    ULONG mask = 0;
    if (slot->Sdio && (Events & SDPORT_EVENT_CARD_INTERRUPT)) mask |= IntSdio;
    if (slot->NativeCardDetect && (Events & SDPORT_EVENT_CARD_CHANGE)) mask |= MMC_INT_CARD;
    if (Enable) InterlockedOr(&slot->AsyncInterrupts, (LONG)mask);
    else InterlockedAnd(&slot->AsyncInterrupts, (LONG)~mask);
    MmcApplyInterrupts(slot);
    if (MMC_DBG_OK()) {
        ULONG slotNo = MMC_DBG_SLOT, ev = Events, en = Enable, m = mask;
        ULONG async = (ULONG)InterlockedOr(&slot->AsyncInterrupts, 0);
        TraceLoggingWrite(SunxiTrace,"DbgToggle",TraceLoggingUInt32(slotNo,"Slot"),TraceLoggingHexUInt32(ev,"Events"),TraceLoggingUInt32(en,"Enable"),TraceLoggingHexUInt32(m,"Mask"),TraceLoggingHexUInt32(async,"Async"));
    }
}

static VOID ClearEvents(_In_ PVOID Extension, _In_ ULONG Events)
{
    MMC_SLOT *slot = Extension;
    ULONG mask = 0;
    if (Events & SDPORT_EVENT_CARD_INTERRUPT) mask |= IntSdio;
    if (Events & SDPORT_EVENT_CARD_CHANGE) mask |= MMC_INT_CARD;
    if (Events & SDPORT_EVENT_CARD_RESPONSE) mask |= IntCommandDone | IntVoltageDone;
    if (Events & SDPORT_EVENT_CARD_RW_END) mask |= IntDataDone | IntAutoDone;
    if (Events & SDPORT_EVENT_BUFFER_FULL) mask |= IntRxRequest;
    if (Events & SDPORT_EVENT_BUFFER_EMPTY) mask |= IntTxRequest;
    if (Events & SDPORT_EVENT_ERROR) mask |= MMC_INT_ERROR;
    if (mask) MmcWrite(slot, SmRint,mask);
    if (Events & (SDPORT_EVENT_ERROR | SDPORT_EVENT_DMA_COMPLETE)) MmcWrite(slot, SmIdst,0x337);
    if (MMC_DBG_OK()) {
        ULONG slotNo = MMC_DBG_SLOT, ev = Events, m = mask;
        TraceLoggingWrite(SunxiTrace,"DbgClear",TraceLoggingUInt32(slotNo,"Slot"),TraceLoggingHexUInt32(ev,"Events"),TraceLoggingHexUInt32(m,"Mask"));
    }
}
