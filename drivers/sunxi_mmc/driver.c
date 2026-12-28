/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "smhc.h"

DRIVER_INITIALIZE DriverEntry;
static SDPORT_GET_SLOT_COUNT GetSlotCount;
static SDPORT_INITIALIZE Initialize;
static SDPORT_CLEANUP Cleanup;
static SDPORT_GET_SLOT_CAPABILITIES GetCapabilities;
static SDPORT_GET_CARD_DETECT_STATE MmcCardPresent;
static SDPORT_GET_WRITE_PROTECT_STATE WriteProtected;
static SDPORT_ISSUE_REQUEST IssueRequest;
static SDPORT_GET_RESPONSE GetResponse;
static SDPORT_INTERRUPT Interrupt;
static SDPORT_REQUEST_DPC RequestDpc;
static SDPORT_TOGGLE_EVENTS ToggleEvents;
static SDPORT_CLEAR_EVENTS ClearEvents;
static SDPORT_ISSUE_BUS_OPERATION BusOperation;
static KDEFERRED_ROUTINE RequestTimerDpc;
static EXT_CALLBACK BusyTimerCallback;
static VOID StopRequests(MMC_SLOT *Slot);
static VOID InvalidateInterruptResult(MMC_SLOT *Slot);

static DRIVER_UNLOAD MmcUnload;
static PDRIVER_UNLOAD SdPortUnload;

static NTSTATUS GetSlotCount(_In_ PSD_MINIPORT Miniport, _Out_ PUCHAR Count)
{
    *Count = 0;
    if (Miniport->ConfigurationInfo.BusType != SdBusTypeAcpi) {
        TraceLoggingWrite(SunxiTrace,"DbgSlotCount",TraceLoggingUInt32((ULONG)Miniport->ConfigurationInfo.BusType,"BusType"),TraceLoggingUInt32(0,"Count"),TraceLoggingHexInt32(STATUS_NOT_SUPPORTED,"Status"));
        return STATUS_NOT_SUPPORTED;
    }
    *Count = 1;
    TraceLoggingWrite(SunxiTrace,"DbgSlotCount",TraceLoggingUInt32((ULONG)Miniport->ConfigurationInfo.BusType,"BusType"),TraceLoggingUInt32(1,"Count"),TraceLoggingHexInt32(STATUS_SUCCESS,"Status"));
    return STATUS_SUCCESS;
}

static VOID MmcUnload(_In_ PDRIVER_OBJECT Driver)
{
    if (SdPortUnload) SdPortUnload(Driver);
    SunxiLogUnregister();
}

static PDRIVER_DISPATCH SdPortPnp;

// sdport takes the first memory and interrupt descriptors as the slot. With
// an external card detect (_DSD) it also gets the card-detect GpioInt (the
// second interrupt) and GpioIo (the first GPIO IO connection): sdport keeps
// that interrupt live in D0 only when it has the GpioIo, and reads the pin as
// active low. For an active-high detector the firmware's GpioIo vendor data
// has the pin controller report the pin inverted. Every other connection
// goes.
static ULONG StripConnections(_Inout_opt_ PCM_RESOURCE_LIST List, BOOLEAN KeepCardDetect)
{
    ULONG removed = 0;
    if (!List) return 0;
    PUCHAR src = (PUCHAR)List->List;
    PUCHAR dst = src;
    for (ULONG i = 0; i < List->Count; i++) {
        PCM_FULL_RESOURCE_DESCRIPTOR srcFull = (PCM_FULL_RESOURCE_DESCRIPTOR)src;
        PCM_PARTIAL_RESOURCE_LIST srcPart = &srcFull->PartialResourceList;
        ULONG origCount = srcPart->Count;
        PUCHAR nextSrc = (PUCHAR)(srcPart->PartialDescriptors + origCount);
        PCM_FULL_RESOURCE_DESCRIPTOR dstFull = (PCM_FULL_RESOURCE_DESCRIPTOR)dst;
        if (dst != src) {
            RtlMoveMemory(dstFull, srcFull,
                FIELD_OFFSET(CM_FULL_RESOURCE_DESCRIPTOR, PartialResourceList) +
                FIELD_OFFSET(CM_PARTIAL_RESOURCE_LIST, PartialDescriptors));
        }
        PCM_PARTIAL_RESOURCE_LIST dstPart = &dstFull->PartialResourceList;
        ULONG kept = 0, interrupts = 0, gpioIo = 0;
        for (ULONG j = 0; j < origCount; j++) {
            CM_PARTIAL_RESOURCE_DESCRIPTOR desc = srcPart->PartialDescriptors[j];
            TraceLoggingWrite(SunxiTrace,"DbgRes",TraceLoggingUInt32(desc.Type,"Type"));
            UCHAR type = desc.Type;
            BOOLEAN keepIo = FALSE;
            if (type == CmResourceTypeInterrupt) interrupts++;
            if (type == CmResourceTypeConnection &&
                desc.u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_GPIO &&
                desc.u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_GPIO_IO)
                keepIo = KeepCardDetect && ++gpioIo == 1;
            if ((type == CmResourceTypeInterrupt && interrupts > (KeepCardDetect ? 2u : 1u)) ||
                (type == CmResourceTypeConnection && !keepIo)) {
                removed++;
                continue;
            }
            dstPart->PartialDescriptors[kept++] = desc;
        }
        dstPart->Count = kept;
        dst = (PUCHAR)(dstPart->PartialDescriptors + kept);
        src = nextSrc;
    }
    return removed;
}

static NTSTATUS MmcPnp(_In_ PDEVICE_OBJECT Device, _Inout_ PIRP Irp)
{
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    if (stack->MinorFunction == IRP_MN_START_DEVICE &&
        (stack->Parameters.StartDevice.AllocatedResources ||
         stack->Parameters.StartDevice.AllocatedResourcesTranslated)) {
        PDEVICE_OBJECT pdo = IoGetDeviceAttachmentBaseRef(Device);
        BOOLEAN keep = MmcHasExternalCardDetect(pdo);
        ObDereferenceObject(pdo);
        TraceLoggingWrite(SunxiTrace,"MmcCardDetectGpio",TraceLoggingBoolean(keep,"Kept"));
        StripConnections(stack->Parameters.StartDevice.AllocatedResources,keep);
        StripConnections(stack->Parameters.StartDevice.AllocatedResourcesTranslated,keep);
    }
    return SdPortPnp(Device, Irp);
}

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT Driver, _In_ PUNICODE_STRING RegistryPath)
{
    SDPORT_INITIALIZATION_DATA init = {0};
    NTSTATUS status = SunxiLogRegister();
    if (!NT_SUCCESS(status)) return status;
    init.StructureSize = sizeof(init);
    init.PrivateExtensionSize = sizeof(MMC_SLOT);
    init.GetSlotCount = GetSlotCount;
    init.Initialize = Initialize;
    init.Cleanup = Cleanup;
    init.GetSlotCapabilities = GetCapabilities;
    init.GetCardDetectState = MmcCardPresent;
    init.GetWriteProtectState = WriteProtected;
    init.IssueRequest = IssueRequest;
    init.GetResponse = GetResponse;
    init.Interrupt = Interrupt;
    init.RequestDpc = RequestDpc;
    init.ToggleEvents = ToggleEvents;
    init.ClearEvents = ClearEvents;
    init.IssueBusOperation = BusOperation;
    status = SdPortInitialize(Driver, RegistryPath, &init);
    if (!NT_SUCCESS(status)) {
        SunxiLogUnregister();
        return status;
    }
    SdPortPnp = Driver->MajorFunction[IRP_MJ_PNP];
    Driver->MajorFunction[IRP_MJ_PNP] = MmcPnp;
    SdPortUnload = Driver->DriverUnload;
    Driver->DriverUnload = MmcUnload;
    return STATUS_SUCCESS;
}

VOID MmcApplyInterrupts(MMC_SLOT *Slot)
{
    for (;;) {
        ULONG mask = (ULONG)(InterlockedOr(&Slot->AsyncInterrupts, 0) |
            InterlockedOr(&Slot->RequestInterrupts, 0));
        MmcWrite(Slot, SmImask, mask);
        KeMemoryBarrier();
        ULONG after = (ULONG)(InterlockedOr(&Slot->AsyncInterrupts, 0) |
            InterlockedOr(&Slot->RequestInterrupts, 0));
        if (after == mask) break;
    }
}

static NTSTATUS ResetController(MMC_SLOT *slot, ULONG bits)
{
    NTSTATUS status = STATUS_SUCCESS;
    MmcWrite(slot, SmIdie, 0);
    MmcWrite(slot, SmDmac, 0);
    InterlockedExchange(&slot->RequestInterrupts, 0);
    slot->TransferDone = FALSE;
    slot->VoltageArmed = FALSE;
    slot->Dma = FALSE;
    MmcApplyInterrupts(slot);
    InvalidateInterruptResult(slot);
    MmcWrite(slot, SmGctrl, (MmcRead(slot, SmGctrl) & ~GctrlDma) | bits);
    NTSTATUS step = SunxiPoll32(&slot->Mmio, SmGctrl, bits, 0, 10000);
    if (!NT_SUCCESS(step) && NT_SUCCESS(status)) status = step;
    if (bits & (GctrlSoftReset | GctrlDmaReset)) {
        MmcWrite(slot, SmDmac, DmacReset);
        step = SunxiPoll32(&slot->Mmio, SmDmac, DmacReset, 0, 10000);
        if (!NT_SUCCESS(step) && NT_SUCCESS(status)) status = step;
    }
    MmcWrite(slot, SmRint, MAXULONG & ~(ULONG)(IntSdio | MMC_INT_CARD));
    MmcWrite(slot, SmIdst, 0x337);
    if (bits & GctrlSoftReset) {
        slot->Speed = SdBusSpeedNormal;
        slot->Tuned = FALSE;
        slot->TuningFallback = FALSE;
        slot->HsFallback = FALSE;
        slot->ActualHz = 0;
        slot->RequestedHz = 0;
        if (MmcRead(slot, SmClock) & (ClockEnable | ClockMaskData0)) {
            MmcWrite(slot, SmClock, MmcRead(slot, SmClock) & ~(ClockEnable | ClockMaskData0));
            (void)MmcUpdateClock(slot, FALSE);
        }
        MmcWrite(slot, SmTimeout, MAXULONG);
        MmcWrite(slot, SmFifoTrigger, slot->Variant->FifoTrigger);
        MmcWrite(slot, SmGctrl, GctrlInterrupt | GctrlAhb);
        MmcWrite(slot, SmWidth, 0);
        if (slot->Variant->HasCalibration && slot->Variant->NewTiming) {
            MmcWrite(slot, SmSampleDelay, MmcRead(slot, SmSampleDelay) & ~BIT32(7));
            MmcWrite(slot, SmThreshold, MmcRead(slot, SmThreshold) & ~0x0fff0001UL);
        }
        if (slot->Variant->NewTiming) {
            MmcWrite(slot, SmTiming, MmcRead(slot, SmTiming) | TimingNew);
        }
    }
    MmcApplyInterrupts(slot);
    return status;
}

typedef struct {
    ULONG Flags, Bytes, Buffer, Next;
} IDMA_DESCRIPTOR;
C_ASSERT(sizeof(IDMA_DESCRIPTOR) == 16);

/* One outstanding request per slot. SDPORT owns the payload mapping.
 * The hardware chain needs an independently sized common buffer because
 * a single SG element can require many native descriptors. */
static NTSTATUS AllocateDescriptors(MMC_SLOT *slot)
{
    ULONG limit = slot->Variant->DescriptorLimit;
    if (!limit || (limit & 3u)) return STATUS_DEVICE_CONFIGURATION_ERROR;
    // A misaligned payload can span one extra page. Each boundary
    // between SG elements can cost at most one additional descriptor.
    ULONG pages = BYTES_TO_PAGES(MMC_MAX_DATA) + 1u;
    ULONG entries = pages + (MMC_MAX_DATA - 1u) / limit;
    ULONG bytes = entries * (ULONG)sizeof(IDMA_DESCRIPTOR);
    DEVICE_DESCRIPTION desc = {0};
    ULONG registers = 0;
    desc.Version = DEVICE_DESCRIPTION_VERSION2;
    desc.InterfaceType = PNPBus;
    desc.Master = TRUE;
    desc.Dma32BitAddresses = TRUE;
    desc.MaximumLength = bytes + sizeof(IDMA_DESCRIPTOR) - 1u;
    PDMA_ADAPTER adapter = IoGetDmaAdapter(slot->Pdo, &desc, &registers);
    if (!adapter) return STATUS_DEVICE_CONFIGURATION_ERROR;
    NTSTATUS status = SunxiDmaAllocate(adapter,bytes,sizeof(IDMA_DESCRIPTOR),32,&slot->Descriptors);
    if (!NT_SUCCESS(status)) adapter->DmaOperations->PutDmaAdapter(adapter);
    TraceLoggingWrite(SunxiTrace,"MmcDescriptorPool",
        TraceLoggingUInt32(entries,"Entries"),TraceLoggingUInt32(bytes,"Bytes"),
        TraceLoggingUInt32(limit,"MaxChunk"),TraceLoggingNTStatus(status,"Status"));
    return status;
}

static VOID FreeDescriptors(MMC_SLOT *slot)
{
    PDMA_ADAPTER adapter = slot->Descriptors.Adapter;
    if (adapter) {
        SunxiDmaFree(&slot->Descriptors);
        adapter->DmaOperations->PutDmaAdapter(adapter);
    }
}

static NTSTATUS Initialize(_In_ PVOID Extension, _In_ PHYSICAL_ADDRESS PhysicalBase,
    _In_ PVOID VirtualBase, _In_ ULONG Length, _In_ BOOLEAN Crashdump)
{
    MMC_SLOT *slot = Extension;
    PSDPORT_SLOT_EXTENSION port = CONTAINING_RECORD(Extension, SDPORT_SLOT_EXTENSION, PrivateExtension);
    NTSTATUS status;
    UNREFERENCED_PARAMETER(PhysicalBase);
    TraceLoggingWrite(SunxiTrace,"DbgInitEnter",TraceLoggingUInt32(MMC_DBG_SLOT,"Slot"),TraceLoggingUInt32((ULONG)Crashdump,"Crashdump"),TraceLoggingUInt32(VirtualBase != NULL,"HasVa"),TraceLoggingUInt32(Length,"Length"),TraceLoggingUInt32(port->Miniport != NULL,"HasMiniport"));
    if (Crashdump || !VirtualBase || Length < SmVersion + sizeof(ULONG) ||
        !port->Miniport || !port->Miniport->ConfigurationInfo.DeviceObject) return STATUS_NOT_SUPPORTED;
    RtlZeroMemory(slot, sizeof(*slot));
    KeInitializeSpinLock(&slot->RequestLock);
    KeInitializeTimer(&slot->RequestTimer);
    KeInitializeDpc(&slot->RequestTimerDpc, RequestTimerDpc, NULL);
    slot->BusyTimer = ExAllocateTimer(BusyTimerCallback, slot, EX_TIMER_HIGH_RESOLUTION);
    slot->Mmio.Base = VirtualBase;
    slot->Mmio.Length = Length;
    slot->Pdo = IoGetDeviceAttachmentBaseRef(port->Miniport->ConfigurationInfo.DeviceObject);
    status = slot->Pdo ? MmcReadFirmware(slot) : STATUS_NO_SUCH_DEVICE;
    if (NT_SUCCESS(status)) status = AllocateDescriptors(slot);
    if (NT_SUCCESS(status)) status = ResetController(slot, GctrlSoftReset | GctrlFifoReset | GctrlDmaReset);

    TraceLoggingWrite(SunxiTrace,"DbgStatus",TraceLoggingHexUInt32(MmcRead(slot, SmStatus),"Status"));
    if (!NT_SUCCESS(status)) {
        FreeDescriptors(slot);
        if (slot->BusyTimer) {
            ExDeleteTimer(slot->BusyTimer, TRUE, TRUE, NULL);
            slot->BusyTimer = NULL;
        }
        if (slot->Pdo) {
            ObDereferenceObject(slot->Pdo);
            slot->Pdo = NULL;
        }
    }
    TraceLoggingWrite(SunxiTrace,"DbgInit",TraceLoggingUInt32(MMC_DBG_SLOT,"Slot"),TraceLoggingHexInt32(status,"Status"),TraceLoggingUInt32(slot->InputHz,"InputHz"),TraceLoggingUInt32(slot->MaxHz,"MaxHz"),TraceLoggingUInt32(slot->BusWidth,"BusWidth"));
    return status;
}

static VOID Cleanup(_In_ PSD_MINIPORT Miniport)
{
    TraceLoggingWrite(SunxiTrace,"DbgCleanup",TraceLoggingUInt32(MMC_DBG_SLOT,"Slot"),TraceLoggingUInt32(Miniport->SlotCount,"SlotCount"));
    if (!Miniport->SlotCount || !Miniport->SlotExtensionList[0]) return;
    MMC_SLOT *slot = (MMC_SLOT *)Miniport->SlotExtensionList[0]->PrivateExtension;
    if (slot->Pdo) {
        StopRequests(slot);
        FreeDescriptors(slot);
        MmcReleaseCardDetect(slot);
        ObDereferenceObject(slot->Pdo);
        slot->Pdo = NULL;
    } else {
        MmcReleaseCardDetect(slot);
    }
}

static VOID GetCapabilities(_In_ PVOID Extension, _Out_ PSDPORT_CAPABILITIES caps)
{
    const MMC_SLOT *slot = Extension;
    RtlZeroMemory(caps, sizeof(*caps));
    caps->SpecVersion = 2;
    caps->MaximumOutstandingRequests = 1;
    caps->MaximumBlockSize = MMC_MAX_BLOCK_SIZE;
    caps->MaximumBlockCount = MMC_MAX_BLOCKS;
    caps->BaseClockFrequencyKhz = slot->InputHz / (slot->Variant->NewTiming ? 2000 : 1000);
    caps->DmaDescriptorSize = sizeof(IDMA_DESCRIPTOR);
    caps->AlignmentRequirement = 3;
    caps->PioTransferMaxThreshold = 64;
    caps->Flags.UsePioForRead = TRUE;
    caps->Flags.UsePioForWrite = TRUE;
    caps->Supported.ScatterGatherDma = TRUE;
    // sdport offers 32-bit or 64-bit DMA addressing. Request the 32-bit
    // contract even on controllers with shifted 34-bit descriptor addresses.
    caps->Supported.BusWidth8Bit = slot->BusWidth == 8;
    caps->Supported.Voltage33V = TRUE;
    caps->Supported.Voltage30V = TRUE;
    caps->Supported.Voltage18V = slot->EmmcDdr52 || slot->EmmcHs200;
    caps->Supported.HighSpeed = slot->HighSpeed;
    caps->Supported.AutoCmd12 = TRUE;
    caps->Supported.SignalingVoltage18V = slot->UhsSdr50 || slot->UhsSdr104 || slot->UhsDdr50 ||
        slot->EmmcDdr52 || slot->EmmcHs200;
    caps->Supported.SDR50 = slot->UhsSdr50;
    caps->Supported.SDR104 = slot->UhsSdr104;
    caps->Supported.DDR50 = slot->UhsDdr50 || slot->EmmcDdr52;
    caps->Supported.HS200 = slot->EmmcHs200;
    caps->Supported.DriverTypeB = TRUE;
    caps->Supported.TuningForSDR50 = slot->UhsSdr50;
    caps->Supported.SoftwareTuning = slot->UhsSdr50 || slot->UhsSdr104 || slot->EmmcHs200;
    {
        // Telemetry only. Bit-fields are copied into plain locals for logging.
        ULONG supportedRaw, flagsRaw;
        ULONG sg = caps->Supported.ScatterGatherDma, a64 = caps->Supported.Address64Bit;
        ULONG w8 = caps->Supported.BusWidth8Bit, hs = caps->Supported.HighSpeed;
        ULONG s18 = caps->Supported.SignalingVoltage18V, sdr50 = caps->Supported.SDR50;
        ULONG ddr50 = caps->Supported.DDR50, sdr104 = caps->Supported.SDR104;
        ULONG hs200 = caps->Supported.HS200, hs400 = caps->Supported.HS400;
        ULONG acmd12 = caps->Supported.AutoCmd12, acmd23 = caps->Supported.AutoCmd23;
        ULONG v18 = caps->Supported.Voltage18V, v30 = caps->Supported.Voltage30V, v33 = caps->Supported.Voltage33V;
        ULONG swtune = caps->Supported.SoftwareTuning, savectx = caps->Supported.SaveContext;
        ULONG pioR = caps->Flags.UsePioForRead, pioW = caps->Flags.UsePioForWrite;
        ULONG spec = caps->SpecVersion, outst = caps->MaximumOutstandingRequests;
        ULONG maxBlk = caps->MaximumBlockSize, maxCnt = caps->MaximumBlockCount;
        ULONG baseKhz = caps->BaseClockFrequencyKhz, tuneSec = caps->TuningTimerCountInSeconds;
        ULONG dmaDesc = caps->DmaDescriptorSize, align = caps->AlignmentRequirement;
        ULONG pioMax = caps->PioTransferMaxThreshold;
        ULONG slotNo = MMC_DBG_SLOT, st = (ULONG)STATUS_SUCCESS;
        ULONG inputHz = slot->InputHz, maxHz = slot->MaxHz, nonRem = slot->NonRemovable;
        ULONG busW = slot->BusWidth, slotHs = slot->HighSpeed;
        RtlCopyMemory(&supportedRaw, &caps->Supported, sizeof(supportedRaw));
        RtlCopyMemory(&flagsRaw, &caps->Flags, sizeof(flagsRaw));
        TraceLoggingWrite(SunxiTrace,"DbgCaps",
            TraceLoggingUInt32(slotNo,"Slot"),TraceLoggingHexInt32(st,"Status"),
            TraceLoggingUInt32(spec,"SpecVersion"),TraceLoggingUInt32(outst,"MaxOutstanding"),
            TraceLoggingUInt32(maxBlk,"MaxBlockSize"),TraceLoggingUInt32(maxCnt,"MaxBlockCount"),
            TraceLoggingUInt32(baseKhz,"BaseClockKhz"),TraceLoggingUInt32(tuneSec,"TuningTimerSec"),
            TraceLoggingUInt32(dmaDesc,"DmaDescriptorSize"),TraceLoggingUInt32(align,"AlignmentReq"),
            TraceLoggingUInt32(pioMax,"PioMaxThreshold"),
            TraceLoggingHexUInt32(supportedRaw,"SupportedRaw"),TraceLoggingHexUInt32(flagsRaw,"FlagsRaw"),
            TraceLoggingUInt32(sg,"SgDma"),TraceLoggingUInt32(a64,"Addr64"),
            TraceLoggingUInt32(w8,"Width8"),TraceLoggingUInt32(hs,"HighSpeed"),
            TraceLoggingUInt32(s18,"Sig18V"),TraceLoggingUInt32(sdr50,"SDR50"),
            TraceLoggingUInt32(ddr50,"DDR50"),TraceLoggingUInt32(sdr104,"SDR104"),
            TraceLoggingUInt32(hs200,"HS200"),TraceLoggingUInt32(hs400,"HS400"),
            TraceLoggingUInt32(acmd12,"AutoCmd12"),TraceLoggingUInt32(acmd23,"AutoCmd23"),
            TraceLoggingUInt32(v18,"V18"),TraceLoggingUInt32(v30,"V30"),TraceLoggingUInt32(v33,"V33"),
            TraceLoggingUInt32(swtune,"SwTuning"),TraceLoggingUInt32(savectx,"SaveContext"),
            TraceLoggingUInt32(pioR,"PioRead"),TraceLoggingUInt32(pioW,"PioWrite"),
            TraceLoggingUInt32(inputHz,"SlotInputHz"),TraceLoggingUInt32(maxHz,"SlotMaxHz"),
            TraceLoggingUInt32(busW,"SlotBusWidth"),TraceLoggingUInt32(slotHs,"SlotHighSpeed"),
            TraceLoggingUInt32(nonRem,"SlotNonRemovable"));
    }
}

static VOID NoteCardPresence(MMC_SLOT *slot, BOOLEAN present)
{
    KIRQL irql;
    KeAcquireSpinLock(&slot->RequestLock, &irql);
    if (!present && slot->CdPresent && !slot->Stopping) {
        // The timer DPC owns recovery and completion. Never call
        // the passive GPIO provider from a request or timer DPC.
        slot->TransferDone = FALSE;
        slot->Tuned = FALSE;
        slot->TuningFallback = FALSE;
        slot->HsFallback = FALSE;
        slot->CardAt18 = FALSE;          // no contact, no power
        slot->VoltageArmed = FALSE;
        if (slot->Current && NT_SUCCESS(slot->ResetStatus)) {
            slot->ResetStatus = STATUS_NO_MEDIA_IN_DEVICE;
            KeCancelTimer(&slot->RequestTimer);
            if (slot->BusyTimer) ExCancelTimer(slot->BusyTimer, NULL);
            KeInsertQueueDpc(&slot->RequestTimerDpc, NULL, NULL);
        }
    }
    slot->CdPresent = present;
    KeReleaseSpinLock(&slot->RequestLock, irql);
}

static BOOLEAN MmcCardPresent(_In_ PVOID Extension)
{
    MMC_SLOT *slot = Extension;
    if (slot->NonRemovable) {
        if (MMC_DBG_OK()) {
            ULONG slotNo = MMC_DBG_SLOT, present = TRUE, nonRem = TRUE, native = slot->NativeCardDetect;
            TraceLoggingWrite(SunxiTrace,"DbgCdState",TraceLoggingUInt32(slotNo,"Slot"),TraceLoggingUInt32(present,"Present"),TraceLoggingUInt32(nonRem,"NonRemovable"),TraceLoggingUInt32(native,"NativeCd"));
        }
        return TRUE;
    }
    BOOLEAN p;
    if (slot->CdPath[0]) {
        // sdport's card-detect worker runs at PASSIVE_LEVEL; elsewhere keep the last level.
        if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
            BOOLEAN present = FALSE;
            NTSTATUS status = MmcReadCardDetect(slot,&present);
            TraceLoggingWrite(SunxiTrace,"MmcCardDetectRead",TraceLoggingNTStatus(status,"Status"),TraceLoggingBoolean(present,"Present"));
            if (NT_SUCCESS(status)) NoteCardPresence(slot, present);
        }
        return slot->CdPresent;
    }
    // A slot without any card detect (broken-cd) always counts as occupied.
    // DAT3 is no substitute: it carries data once the card uses four bits.
    p = !slot->NativeCardDetect || (MmcRead(slot, SmStatus) & StatusCardPresent) != 0;
    if (slot->NativeCardDetect && KeGetCurrentIrql() <= DISPATCH_LEVEL)
        NoteCardPresence(slot, p);
    TraceLoggingWrite(SunxiTrace,"DbgCd",TraceLoggingUInt32(p,"Present"));
    if (MMC_DBG_OK()) {
        ULONG slotNo = MMC_DBG_SLOT, present = p, nonRem = FALSE, native = slot->NativeCardDetect;
        TraceLoggingWrite(SunxiTrace,"DbgCdState",TraceLoggingUInt32(slotNo,"Slot"),TraceLoggingUInt32(present,"Present"),TraceLoggingUInt32(nonRem,"NonRemovable"),TraceLoggingUInt32(native,"NativeCd"));
    }
    return p;
}

static BOOLEAN MediaAbsent(MMC_SLOT *slot)
{
    if (slot->CdPath[0]) return !slot->CdPresent;
    return !slot->NonRemovable && slot->NativeCardDetect &&
        (MmcRead(slot, SmStatus) & StatusCardPresent) == 0;
}

static BOOLEAN WriteProtected(_In_ PVOID Extension)
{
    UNREFERENCED_PARAMETER(Extension);
    if (MMC_DBG_OK()) {
        ULONG slotNo = MMC_DBG_SLOT, wp = FALSE;
        TraceLoggingWrite(SunxiTrace,"DbgWp",TraceLoggingUInt32(slotNo,"Slot"),TraceLoggingUInt32(wp,"WriteProtected"));
    }
    return FALSE;
}

NTSTATUS MmcUpdateClock(MMC_SLOT *slot, BOOLEAN VoltageSwitch)
{
    ULONG control = MmcRead(slot, SmClock);
    if (slot->Variant->MaskData0) MmcWrite(slot, SmClock, control | ClockMaskData0);
    MmcWrite(slot, SmCommand, CmdStart | CmdUpdateClock | CmdWaitData | (VoltageSwitch ? CmdVoltage : 0));
    NTSTATUS status = SunxiPoll32(&slot->Mmio, SmCommand, CmdStart, 0, 50000);
    ULONG errors = MmcRead(slot, SmRint) & (ULONG)IntHardwareLock;
    if (errors) MmcWrite(slot, SmRint, errors);
    if (slot->Variant->MaskData0) MmcWrite(slot, SmClock, control);
    return errors ? STATUS_IO_DEVICE_ERROR : status;
}

#include "uhs.inc"

NTSTATUS MmcClock(MMC_SLOT *slot, ULONG hertz)
{
    ULONG control = MmcRead(slot, SmClock) & ~(ClockEnable | ClockDivider | ClockMaskData0);
    ULONG base = slot->InputHz / (slot->Variant->NewTiming ? 2u : 1u);
    ULONG divisor = 0;
    if (hertz) {
        hertz = min(hertz, slot->MaxHz);
        // Only apply SpeedLimit clamp when an explicit bus speed (>= High) was
        // selected or removable SD fell back to 3.3V HS; Windows sdbus may set
        // eMMC clock (52/200 MHz) while slot->Speed is still SdBusSpeedNormal.
        if (MmcUhsCapable(slot) && (slot->HsFallback || slot->Speed >= SdBusSpeedHigh))
            hertz = min(hertz, SpeedLimit(slot->Speed));
        if (base > hertz) {
            divisor = (ULONG)(((ULONGLONG)base + 2ULL*hertz - 1) / (2ULL*hertz));
            if (divisor > ClockDivider) return STATUS_NOT_SUPPORTED;
        }
        // SMHC new timing DDR mode requires at least one divider stage (CLKCR.DIV >= 1).
        if (slot->Speed == SdBusSpeedDDR50 && divisor == 0) {
            divisor = 1;
        }
    }
    MmcWrite(slot, SmClock, control);
    NTSTATUS status = MmcUpdateClock(slot, FALSE);
    if (!NT_SUCCESS(status)) return status;
    if (hertz == 0) {
        slot->ActualHz = 0;
        return STATUS_SUCCESS;
    }
    if (slot->Variant->HasCalibration && slot->Variant->NewTiming) {
        ULONG actual = divisor ? base / (2 * divisor) : base;
        if (slot->ActualHz != actual) slot->Tuned = FALSE;
        slot->ActualHz = actual;
        ApplyTiming(slot, actual);
    }
    MmcWrite(slot, SmClock, control | divisor | ClockEnable);
    return MmcUpdateClock(slot, FALSE);
}

static NTSTATUS RecoverController(MMC_SLOT *slot)
{
    ULONG clock = MmcRead(slot, SmClock) & ~ClockMaskData0;
    ULONG width = MmcRead(slot, SmWidth);
    SDPORT_BUS_SPEED speed = slot->Speed;
    BOOLEAN tuned = slot->Tuned;
    BOOLEAN tuningFallback = slot->TuningFallback;
    BOOLEAN hsFallback = slot->HsFallback;
    ULONG actualHz = slot->ActualHz;
    ULONG requestedHz = slot->RequestedHz;
    NTSTATUS status = ResetController(slot, GctrlSoftReset | GctrlFifoReset | GctrlDmaReset);
    if (NT_SUCCESS(status)) {
        MmcWrite(slot, SmWidth, width);
        slot->Speed = speed;
        slot->TuningFallback = tuningFallback;
        slot->HsFallback = hsFallback;
        slot->ActualHz = actualHz;
        slot->RequestedHz = requestedHz;
        if (slot->Variant->HasCalibration && slot->Variant->NewTiming && (clock & ClockEnable)) {
            slot->Tuned = tuned;
            ApplyTiming(slot, slot->ActualHz);
        }
        MmcWrite(slot, SmClock, clock);
        status = MmcUpdateClock(slot, FALSE);
    }
    slot->RecoveryRequired = !NT_SUCCESS(status);
    return status;
}

static NTSTATUS BusOperationImpl(_In_ PVOID Extension, _In_ PSDPORT_BUS_OPERATION Op)
{
    MMC_SLOT *slot = Extension;
    switch (Op->Type) {
    case SdResetHw:
        return STATUS_NOT_SUPPORTED;
    case SdResetHost: {
        KIRQL irql;
        KeAcquireSpinLock(&slot->RequestLock, &irql);
        ULONG bits = GctrlFifoReset | GctrlDmaReset;
        NTSTATUS status;
        if (Op->Parameters.ResetType == SdResetTypeAll)
            status = ResetController(slot, bits | GctrlSoftReset);
        else if (slot->Current || slot->RecoveryRequired)
            status = RecoverController(slot);
        else
            status = ResetController(slot, bits);
        slot->RecoveryRequired = !NT_SUCCESS(status);
        if (slot->Current) {
            if (NT_SUCCESS(slot->ResetStatus))
                slot->ResetStatus = NT_SUCCESS(status) ? STATUS_CANCELLED : status;
            KeCancelTimer(&slot->RequestTimer);
            if (slot->BusyTimer) ExCancelTimer(slot->BusyTimer, NULL);
            KeInsertQueueDpc(&slot->RequestTimerDpc, NULL, NULL);
        }
        KeReleaseSpinLock(&slot->RequestLock, irql);
        return status;
    }
    case SdSetClock:
        if (Op->Parameters.FrequencyKhz > MAXULONG / 1000) return STATUS_INVALID_PARAMETER;
        // sdport asks for 0 when an error ended its first look at the card
        // before it had worked out the clock. It then starts the card with
        // that 0 and never sets another one; it turns the card off with
        // SdSetPower. Use what the selected bus speed allows.
        slot->RequestedHz = Op->Parameters.FrequencyKhz ? Op->Parameters.FrequencyKhz * 1000 :
            SpeedLimit(slot->Speed);
        return MmcClock(slot, slot->RequestedHz);
    case SdSetVoltage:
        return Op->Parameters.Voltage == SdBusVoltage33 ||
            Op->Parameters.Voltage == SdBusVoltage30 ||
            ((slot->EmmcDdr52 || slot->EmmcHs200) && Op->Parameters.Voltage == SdBusVoltage18) ||
            Op->Parameters.Voltage == SdBusVoltageOff ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
    case SdSetPower:
        if (Op->Parameters.PowerEnabled) return STATUS_SUCCESS;
        slot->Tuned = FALSE;
        slot->TuningFallback = FALSE;
        slot->HsFallback = FALSE;
        slot->VoltageArmed = FALSE;
        slot->Speed = SdBusSpeedNormal;
        slot->RequestedHz = 0;
        slot->ActualHz = 0;
        return MmcClock(slot, 0);
    case SdSetBusWidth:
        if ((ULONG)Op->Parameters.BusWidth > slot->BusWidth) return STATUS_NOT_SUPPORTED;
        switch (Op->Parameters.BusWidth) {
        case SdBusWidth1Bit: MmcWrite(slot, SmWidth, 0); return STATUS_SUCCESS;
        case SdBusWidth4Bit: MmcWrite(slot, SmWidth, 1); return STATUS_SUCCESS;
        case SdBusWidth8Bit: MmcWrite(slot, SmWidth, 2); return STATUS_SUCCESS;
        default: return STATUS_INVALID_PARAMETER;
        }
    case SdSetBusSpeed:
        return SetSpeed(slot, Op->Parameters.BusSpeed);
    case SdExecuteTuning:
        return TuneSd(slot);
    case SdSetSignalingVoltage:
        if (Op->Parameters.SignalingVoltage == SdSignalingVoltage33) return MmcPowerVoltage(slot, FALSE);
        if (Op->Parameters.SignalingVoltage == SdSignalingVoltage18) return MmcPowerVoltage(slot, TRUE);
        return STATUS_INVALID_PARAMETER;
    case SdSetPresetValue:
        return Op->Parameters.PresetValueEnabled ? STATUS_NOT_SUPPORTED : STATUS_SUCCESS;
    case SdSetDriverType:
        return Op->Parameters.DriverType == SdDriverTypeB ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
    default:
        return STATUS_NOT_SUPPORTED;
    }
}

// Use the programmed divider, including when a request was clamped to HS.
// InputHz is the firmware clock handoff, not a frequency measurement.
static ULONG ReportedBusHz(ULONG inputHz, BOOLEAN newTiming, ULONG clock)
{
    if (!(clock & ClockEnable)) return 0;
    ULONG base = newTiming ? inputHz / 2u : inputHz;
    ULONG divider = clock & ClockDivider;
    return divider ? base / (2u * divider) : base;
}

static VOID TraceBusState(MMC_SLOT *slot, ULONG op, ULONG cmd, ULONG seq, NTSTATUS status)
{
    if (!MMC_DBG_OK() || !TraceLoggingProviderEnabled(SunxiTrace, 0, 0)) return;
    ULONG clock = MmcRead(slot, SmClock);
    ULONG width = MmcRead(slot, SmWidth) & 3u;
    ULONG gctrl = MmcRead(slot, SmGctrl);
    TraceLoggingWrite(SunxiTrace, "MmcBusState",
        TraceLoggingUInt32(op, "BusOp"), TraceLoggingUInt32(cmd, "CmdIdx"),
        TraceLoggingUInt32(seq, "Seq"), TraceLoggingHexInt32(status, "Status"),
        TraceLoggingUInt32(slot->InputHz, "InputHz"), TraceLoggingUInt32(slot->RequestedHz, "RequestedHz"),
        TraceLoggingHexUInt32(clock, "ClockControl"),
        TraceLoggingUInt32(ReportedBusHz(slot->InputHz, slot->Variant->NewTiming, clock), "BusHz"),
        TraceLoggingUInt32(width == 0 ? 1u : width == 1 ? 4u : width == 2 ? 8u : 0u, "WidthBits"),
        TraceLoggingUInt32((gctrl & GctrlDdr) != 0, "Ddr"),
        TraceLoggingUInt32((ULONG)slot->Speed, "Speed"),
        TraceLoggingUInt32(slot->AtIo18, "AtIo18"), TraceLoggingUInt32(slot->VoltageUnknown, "VoltageUnknown"),
        TraceLoggingUInt32(slot->Tuned, "Tuned"), TraceLoggingUInt32(slot->HsFallback, "HsFallback"));
}

static NTSTATUS BusOperation(_In_ PVOID Extension, _In_ PSDPORT_BUS_OPERATION Op)
{
    NTSTATUS s = BusOperationImpl(Extension, Op);
    if (MMC_DBG_OK()) {
        // Telemetry only. Param is the union member selected by Type:
        // ResetType / FrequencyKhz / Voltage / PowerEnabled / BusWidth /
        // BusSpeed / SignalingVoltage / DriveStrength / DriverType /
        // PresetValueEnabled / BlockGapIntEnabled.
        ULONG slotNo = MMC_DBG_SLOT, param = 0, type = (ULONG)Op->Type;
        switch (Op->Type) {
        case SdResetHost: param = (ULONG)Op->Parameters.ResetType; break;
        case SdSetClock: param = Op->Parameters.FrequencyKhz; break;
        case SdSetVoltage: param = (ULONG)Op->Parameters.Voltage; break;
        case SdSetPower: param = Op->Parameters.PowerEnabled; break;
        case SdSetBusWidth: param = (ULONG)Op->Parameters.BusWidth; break;
        case SdSetBusSpeed: param = (ULONG)Op->Parameters.BusSpeed; break;
        case SdSetSignalingVoltage: param = (ULONG)Op->Parameters.SignalingVoltage; break;
        case SdSetDriveStrength: param = Op->Parameters.DriveStrength; break;
        case SdSetDriverType: param = (ULONG)Op->Parameters.DriverType; break;
        case SdSetPresetValue: param = Op->Parameters.PresetValueEnabled; break;
        case SdSetBlockGapInterrupt: param = Op->Parameters.BlockGapIntEnabled; break;
        default: break;
        }
        TraceLoggingWrite(SunxiTrace,"DbgBusOp",TraceLoggingUInt32(type,"Type"),TraceLoggingHexInt32(s,"Status"),TraceLoggingUInt32(slotNo,"Slot"),TraceLoggingUInt32(param,"Param"));
        if (Op->Type == SdSetClock || Op->Type == SdSetBusWidth || Op->Type == SdSetBusSpeed ||
            Op->Type == SdSetSignalingVoltage || Op->Type == SdExecuteTuning)
            TraceBusState(Extension, type, MAXULONG, 0, s);
    }
    return s;
}
// sdport callbacks for the command, data and interrupt path.
#include "requests.inc"
