/* SPDX-License-Identifier: GPL-2.0-or-later */
/* A733 MCDM. Serialized, kernel-owned VIP9000 transactions in a private
 * PDMODE address space. The linear VidMm segment excludes all MMU and NN pages. */
#include <ntddk.h>
#ifdef _KERNEL_MODE
#include <initguid.h>
#endif
#include "npu_internal.h"

/* ---------- Hardware MMIO callbacks ---------- */

static uint32_t NpuRead32(void *ctx, uint32_t off)
{
    NPU_ADAPTER *a = (NPU_ADAPTER *)ctx;
    if (!a || a->Removed || !a->Regs || (off & 3u) || (SIZE_T)off + 4u > a->RegBytes) return 0u;
    return READ_REGISTER_ULONG((volatile ULONG *)(a->Regs + off));
}

static void NpuWrite32(void *ctx, uint32_t off, uint32_t val)
{
    NPU_ADAPTER *a = (NPU_ADAPTER *)ctx;
    if (!a || a->Removed || !a->Regs || (off & 3u) || (SIZE_T)off + 4u > a->RegBytes) return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(a->Regs + off), val);
}

static void NpuDelayUs(void *ctx, uint32_t us)
{
    UNREFERENCED_PARAMETER(ctx);
    KeStallExecutionProcessor(us);
}

SUNXI_NPU_HW_IO MakeNpuIo(NPU_ADAPTER *a)
{
    SUNXI_NPU_HW_IO io = { a, NpuRead32, NpuWrite32, NpuDelayUs };
    return io;
}

BOOLEAN NpuReady(NPU_ADAPTER *a)
{
    return a && a->Started && !a->Removed && !a->Faulted;
}

#include "npu_clock.inl"
#include "npu_thermal.inl"

static BOOLEAN NpuReadProperty(SUNXI_DSD dsd, PCSTR name, ULONGLONG *value)
{
    SUNXI_ARG arg;
    return NT_SUCCESS(SunxiProperty(dsd, name, &arg)) && NT_SUCCESS(SunxiInteger(arg, value));
}

// Firmware owns the supply, clock tree and bus resets. Verify its handoff
// before mapping registers. The CID is the customer ID at offset 0x30.
static NTSTATUS NpuCheckHandoff(PDEVICE_OBJECT pdo, ULONG *cid, ULONG *hz)
{
    static const SUNXI_VARIANT variants[] = { { "allwinner,npu", NULL } };
    const SUNXI_VARIANT *match;
    SUNXI_DSD dsd;
    SUNXI_ARG arg;
    PCSTR soc;
    ULONGLONG owned, customer, cores, rate;
    NTSTATUS st = SunxiEvaluateDsd(pdo, &dsd);
    if (!NT_SUCCESS(st)) return st;
    st = STATUS_DEVICE_CONFIGURATION_ERROR;
    if (NT_SUCCESS(SunxiCheckInterface(dsd)) &&
        NT_SUCCESS(SunxiMatchCompatible(dsd, variants, ARRAYSIZE(variants), &match)) &&
        NT_SUCCESS(SunxiProperty(dsd, "sunxi,soc", &arg)) &&
        NT_SUCCESS(SunxiString(arg, &soc)) && *soc &&
        NpuReadProperty(dsd, "sunxi,npu-owned", &owned) && owned == 1 &&
        NpuReadProperty(dsd, "sunxi,npu-cid", &customer) && customer && customer < MAXULONG &&
        NpuReadProperty(dsd, "sunxi,npu-core-count", &cores) && cores == 1 &&
        NpuReadProperty(dsd, "sunxi,input-clock-hz", &rate) && rate && rate <= MAXULONG) {
        *cid = (ULONG)customer;
        *hz = (ULONG)rate;
        st = STATUS_SUCCESS;
    }
    ExFreePool(dsd);
    return st;
}

static NTSTATUS NpuAllocateBuffer(NPU_ADAPTER *a)
{
    DEVICE_DESCRIPTION desc = {0};
    ULONG mapRegisters;
    desc.Version = DEVICE_DESCRIPTION_VERSION2;
    desc.InterfaceType = PNPBus;
    desc.Master = TRUE;
    desc.Dma32BitAddresses = TRUE;
    desc.MaximumLength = NPU_BUFFER_BYTES;
    a->Dma = IoGetDmaAdapter(a->Pdo, &desc, &mapRegisters);
    if (!a->Dma) return STATUS_DEVICE_CONFIGURATION_ERROR;

    a->Buffer = a->Dma->DmaOperations->AllocateCommonBuffer(
        a->Dma, NPU_BUFFER_BYTES, &a->BusAddress, FALSE);
    if (!a->Buffer) return STATUS_INSUFFICIENT_RESOURCES;
    if (a->BusAddress.QuadPart <= 0 || (a->BusAddress.LowPart & (PAGE_SIZE - 1)) ||
        a->BusAddress.QuadPart > 0x100000000LL - NPU_BUFFER_BYTES) {
        return STATUS_CONFLICTING_ADDRESSES;
    }
    // A DMA common buffer can be contiguous only on the bus. VidMm may
    // expose the segment to the CPU only after checking each backing page.
    PUCHAR segment = (PUCHAR)a->Buffer + VIP_ARENA_BYTES;
    a->CpuSegment = MmGetPhysicalAddress(segment);
    a->VidMmVa = Vip83Identity(&a->ChipInfo) && a->CpuSegment.QuadPart > 0;
    for (ULONG i = PAGE_SIZE; a->VidMmVa && i < NPU_SEGMENT_BYTES; i += PAGE_SIZE) {
        if (MmGetPhysicalAddress(segment + i).QuadPart != a->CpuSegment.QuadPart + i)
            a->VidMmVa = FALSE;
    }
    RtlZeroMemory(a->Buffer, NPU_BUFFER_BYTES);
    return STATUS_SUCCESS;
}

static void NpuReleaseResources(NPU_ADAPTER *a)
{
#ifdef _KERNEL_MODE
    NpuFreeGraphImages(a);
#endif
    if (a->Regs) {
        MmUnmapIoSpace(a->Regs, a->RegBytes);
        a->Regs = NULL;
        a->RegBytes = 0;
    }
#ifdef _KERNEL_MODE
    if (a->LargeImage) {
        ExFreePoolWithTag(a->LargeImage,NPU_POOL_TAG);
        a->LargeImage = NULL;
    }
    a->LargeResume = FALSE;
    if (a->LargeGraph) {
        NpuFreeLargeMap(a,a->LargeGraph);
        a->LargeGraph = NULL;
        a->LargeGeneration = 0;
        a->Memory.BlockBytes = a->Memory.BlockCount = a->Memory.TableBytes = 0;
    }
#endif
    if (a->BankCoeffCache) {
        ExFreePoolWithTag(a->BankCoeffCache, NPU_POOL_TAG);
        a->BankCoeffCache = NULL;
    }
    if (a->Graph) {
#ifdef _KERNEL_MODE
        if (a->GraphCached) {
            MmFreeContiguousMemorySpecifyCache(a->Graph, VIP_NBG_GRAPH_BYTES, MmCached);
        } else
#endif
        {
            a->Dma->DmaOperations->FreeCommonBuffer(a->Dma, VIP_NBG_GRAPH_BYTES, a->GraphAddress,
                                                     a->Graph, FALSE);
        }
        a->Graph = NULL;
        a->GraphCached = FALSE;
        a->GraphAddress.QuadPart = 0;
    }
    if (a->Buffer) {
        a->Dma->DmaOperations->FreeCommonBuffer(a->Dma, NPU_BUFFER_BYTES,
            a->BusAddress, a->Buffer, FALSE);
        a->Buffer = NULL;
        a->BusAddress.QuadPart = 0;
    }
    if (a->Dma) {
        a->Dma->DmaOperations->PutDmaAdapter(a->Dma);
        a->Dma = NULL;
    }
}

static NTSTATUS NpuSetupMmu(NPU_ADAPTER *a, const SUNXI_NPU_HW_IO *io);

ULONG NpuCapabilities(NPU_ADAPTER *a)
{
    // UMDRIVERPRIVATE can precede CreateDevice and its D0 transition.
    // An EP caches this answer for the entire lifetime of the device.
    // Submission still requires NpuReady and a runtime power reference.
    if (!a || !a->Online || a->Removed || a->Faulted) return 0;
    ULONG caps = SUNXI_NPU_CAP_FE_PING | SUNXI_NPU_CAP_HEALTH | SUNXI_NPU_CAP_MEMORY;
    if (a->V83) caps |= SUNXI_NPU_CAP_CONV3X3_MULTI | SUNXI_NPU_CAP_PW_INT16_MULTI | SUNXI_NPU_CAP_LARGE_3X3 | SUNXI_NPU_CAP_POINTWISE_BANK | SUNXI_NPU_CAP_FILTER_BANK_DYN | SUNXI_NPU_CAP_FILTER_BANK_LARGE | SUNXI_NPU_CAP_NBG_LARGE | SUNXI_NPU_CAP_BANK_INPUTS | SUNXI_NPU_CAP_FILTER_BANK | SUNXI_NPU_CAP_CLOCK_STATUS | SUNXI_NPU_CAP_CLOCK_TRACE |
         SUNXI_NPU_CAP_V83_GPUVA | SUNXI_NPU_CAP_NBG_GRAPH | SUNXI_NPU_CAP_NBG_TENSORS |
        SUNXI_NPU_CAP_NBG_REUSE |
        SUNXI_NPU_CAP_WIDE | SUNXI_NPU_CAP_QCONV3 | SUNXI_NPU_CAP_WINML_ORT_EP |
        SUNXI_NPU_CAP_TILE_BATCH | SUNXI_NPU_CAP_COMPACT_TILES;
    if (a->VidMmVa) caps |= SUNXI_NPU_CAP_MCDM_GPUVA | SUNXI_NPU_CAP_DML_METACOMMAND;
    if (a->VidMmVa && a->V83) caps |= SUNXI_NPU_CAP_GPUVA_TILES | SUNXI_NPU_CAP_ORDERED_COPY | SUNXI_NPU_CAP_ORDERED_FILL;
    return caps;
}

static NTSTATUS APIENTRY NpuDdiAddDevice(PDEVICE_OBJECT pdo, PVOID *context)
{
    if (!pdo || !context) return STATUS_INVALID_PARAMETER;
    NPU_ADAPTER *a = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*a), NPU_POOL_TAG);
    if (!a) return STATUS_INSUFFICIENT_RESOURCES;
    a->Pdo = pdo;
    KeInitializeMutex(&a->HwLock, 0);
    KeInitializeSpinLock(&a->Clock.Lock);
    NpuThermalInit(a);
    KeInitializeEvent(&a->IrqEvent, SynchronizationEvent, FALSE);
    *context = a;
    return STATUS_SUCCESS;
}

BOOLEAN NpuAllIdle(NPU_ADAPTER *a, const SUNXI_NPU_HW_IO *io)
{
    return Vip83Identity(&a->ChipInfo) ? Vip83Idle(io) : SunxiNpuHwIsIdle(io);
}

static NTSTATUS NpuStartDevice(PVOID context, PDXGK_START_INFO start,
    PDXGKRNL_INTERFACE dxgk, PULONG sources, PULONG children)
{
    UNREFERENCED_PARAMETER(start);
    NPU_ADAPTER *a = context;
    if (!a || !dxgk || !sources || !children || !dxgk->DxgkCbGetDeviceInformation ||
        !dxgk->DxgkCbSynchronizeExecution || !dxgk->DxgkCbNotifyInterrupt ||
        !dxgk->DxgkCbQueueDpc || !dxgk->DxgkCbNotifyDpc) return STATUS_INVALID_PARAMETER;
    *sources = *children = 0;
    if (a->Removed || a->Regs) return STATUS_INVALID_DEVICE_STATE;

    DXGK_DEVICE_INFO info = {0};
    NTSTATUS st = dxgk->DxgkCbGetDeviceInformation(dxgk->DeviceHandle, &info);
    if (!NT_SUCCESS(st)) return st;
    PCM_RESOURCE_LIST rl = info.TranslatedResourceList;
    if (!rl || rl->Count != 1) return STATUS_DEVICE_CONFIGURATION_ERROR;
    PCM_PARTIAL_RESOURCE_LIST list = &rl->List[0].PartialResourceList;
    if (list->Count != 2) return STATUS_DEVICE_CONFIGURATION_ERROR;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR mem = &list->PartialDescriptors[0];
    PCM_PARTIAL_RESOURCE_DESCRIPTOR irq = &list->PartialDescriptors[1];
    // The translated IRQ is a Windows vector. GSIV 97 belongs to the raw _CRS.
    if (mem->Type != CmResourceTypeMemory || mem->u.Memory.Start.QuadPart != 0x03600000 ||
        mem->u.Memory.Length != SUNXI_NPU_MIN_MMIO_BYTES ||
        (mem->Flags & (CM_RESOURCE_MEMORY_READ_ONLY | CM_RESOURCE_MEMORY_WRITE_ONLY)) ||
        irq->Type != CmResourceTypeInterrupt || irq->ShareDisposition != CmResourceShareDeviceExclusive ||
        (irq->Flags & (CM_RESOURCE_INTERRUPT_LATCHED | CM_RESOURCE_INTERRUPT_MESSAGE))) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    ULONG cid = 0;
    st = NpuCheckHandoff(a->Pdo, &cid, &a->HandoffHz);
    TraceLoggingWrite(SunxiTrace, "NpuHandoff", TraceLoggingNTStatus(st, "Status"),
                      TraceLoggingUInt32(cid, "Cid"), TraceLoggingUInt32(a->HandoffHz, "HandoffHz"));
    if (!NT_SUCCESS(st)) return st;

    a->Dxgk = *dxgk;
    a->HighestSystemAddress = info.HighestPhysicalAddress;
    a->Regs = MmMapIoSpaceEx(mem->u.Memory.Start, mem->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
    if (!a->Regs) return STATUS_INSUFFICIENT_RESOURCES;
    a->RegBytes = mem->u.Memory.Length;
    SUNXI_NPU_HW_IO io = MakeNpuIo(a);
    SunxiNpuHwProbe(&io, &a->ChipInfo);
    TraceLoggingWrite(SunxiTrace, "NpuProbe", TraceLoggingUInt32(a->ChipInfo.ChipId, "Id"),
                      TraceLoggingUInt32(a->ChipInfo.ChipRev, "Rev"),
                      TraceLoggingUInt32(io.Read32(io.Context, VIP_REG_HI_IDLE), "Idle"));
    if (!SunxiNpuHwMatches(&a->ChipInfo, cid) || !NpuAllIdle(a, &io)) {
        NpuReleaseResources(a);
        return STATUS_DEVICE_NOT_READY;
    }

    st = NpuAllocateBuffer(a);
    TraceLoggingWrite(SunxiTrace, "NpuBuffer", TraceLoggingNTStatus(st, "Status"),
                      TraceLoggingBoolean(a->VidMmVa, "Va"));
    if (NT_SUCCESS(st) && !SunxiNpuHwSoftReset(&io)) st = STATUS_IO_DEVICE_ERROR;
    TraceLoggingWrite(SunxiTrace, "NpuReset", TraceLoggingNTStatus(st, "Status"));
    if (NT_SUCCESS(st)) st = NpuSetupMmu(a, &io);
    if (!NT_SUCCESS(st)) {
        NpuReleaseResources(a);
        return st;
    }
    a->PacketActive = a->PreemptPending = FALSE;
    a->LastCompletedFence = a->LastSubmittedFence = 0;
#ifdef SUNXI_NPU_BOARD_VERIFY
    a->DualPassVerify = TRUE;
#else
    a->DualPassVerify = FALSE;
    {
        HANDLE key = NULL;
        if (NT_SUCCESS(IoOpenDeviceRegistryKey(a->Pdo, PLUGPLAY_REGKEY_DRIVER, KEY_QUERY_VALUE, &key))) {
            UNICODE_STRING valName;
            RtlInitUnicodeString(&valName, L"DualPassVerify");
            UCHAR infoBuf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
            ULONG retLen = 0;
            if (NT_SUCCESS(ZwQueryValueKey(key, &valName, KeyValuePartialInformation,
                                           infoBuf, sizeof(infoBuf), &retLen))) {
                const KEY_VALUE_PARTIAL_INFORMATION *kv = (const KEY_VALUE_PARTIAL_INFORMATION *)infoBuf;
                if (kv->Type == REG_DWORD && kv->DataLength == sizeof(ULONG) && *(const ULONG *)kv->Data != 0)
                    a->DualPassVerify = TRUE;
            }
            ZwClose(key);
        }
    }
#endif
    NpuClockStart(a);
    InterlockedExchange(&a->Faulted, 0);
    InterlockedExchange(&a->Started, 1);
    InterlockedExchange(&a->Online, 1);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY NpuDdiStartDevice(PVOID context, PDXGK_START_INFO start,
    PDXGKRNL_INTERFACE dxgk, PULONG sources, PULONG children)
{
    NTSTATUS st = NpuStartDevice(context, start, dxgk, sources, children);
    TraceLoggingWrite(SunxiTrace, "NpuStart", TraceLoggingNTStatus(st, "Status"));
    return st;
}

// Serialize interrupt ownership changes with the ISR. DPCs may be coalesced
// with scheduler notifications, so a DPC alone never establishes completion.
static BOOLEAN NpuDisarm(PVOID ctx)
{
    NPU_ADAPTER *a = ctx;
    if (!a->Removed) NpuWrite32(a, VIP_REG_INTR_ENBL, 0);
    InterlockedExchange(&a->PendingMask, 0);
    return TRUE;
}

NTSTATUS NpuSynchronize(NPU_ADAPTER *a, PKSYNCHRONIZE_ROUTINE routine, PVOID ctx)
{
    BOOLEAN done = FALSE;
    NTSTATUS st = a->Dxgk.DxgkCbSynchronizeExecution(
        a->Dxgk.DeviceHandle, routine, ctx, 0, &done);
    if (!NT_SUCCESS(st)) return st;
    return done ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}

static BOOLEAN NpuArmTransaction(PVOID ctx)
{
    NPU_ADAPTER *a = ctx;
    if (!NpuReady(a)) return FALSE;
    SUNXI_NPU_HW_IO io = MakeNpuIo(a);
    if (!NpuAllIdle(a, &io)) return FALSE;
    (void)SunxiNpuHwAckIrq(&io);
    ULONG mask = 1u << a->NextEventId;
    InterlockedExchange(&a->LastIrqStatus, 0);
    InterlockedExchange(&a->PendingMask, (LONG)mask);
#ifdef SUNXI_NPU_BOARD_VERIFY
    if (a->TestDropCompletion) mask = 0; // Leave device fault IRQs enabled.
#endif
    NpuWrite32(a, VIP_REG_INTR_ENBL, mask | NPU_FAULT_BITS);
    if (!SunxiNpuHwSubmitCmdBuf(&io, a->CommandAddress, a->CommandBytes)) {
        NpuDisarm(a);
        return FALSE;
    }
    a->DmaOutstanding = TRUE;
    return TRUE;
}

static BOOLEAN APIENTRY NpuDdiInterruptRoutine(PVOID context, ULONG message)
{
    NPU_ADAPTER *a = context;
    if (!NpuReady(a) || message || !a->PendingMask) return FALSE;
    SUNXI_NPU_HW_IO io = MakeNpuIo(a);
    ULONG irq = SunxiNpuHwAckIrq(&io);
    if (!irq) return FALSE;
    if (irq & ((ULONG)a->PendingMask | NPU_FAULT_BITS)) {
        InterlockedExchange(&a->LastIrqStatus, (LONG)irq);
        NpuDisarm(a);
        a->Dxgk.DxgkCbQueueDpc(a->Dxgk.DeviceHandle);
    }
    return TRUE;
}

static VOID APIENTRY NpuDdiDpcRoutine(PVOID context)
{
    NPU_ADAPTER *a = context;
    if (a->LastIrqStatus && !a->PendingMask) {
        KeSetEvent(&a->IrqEvent, IO_NO_INCREMENT, FALSE);
    }
    a->Dxgk.DxgkCbNotifyDpc(a->Dxgk.DeviceHandle);
}

// Save the fault before reset clears the registers. The sole writer holds
// HwLock. TDR debug collection cannot wait for that mutex.
void NpuCaptureFault(NPU_ADAPTER *a, const SUNXI_NPU_HW_IO *io, ULONG irq)
{
    SUNXI_NPU_FAULT_DIAG diag = {0};
    SunxiNpuHwReadFaultDiag(io, &diag);
    diag.IrqStatus = irq;
    if (irq & VIP_INTR_AXI_BUS_ERROR) InterlockedIncrement64(&a->AxiFaults);
    if (irq & VIP_INTR_MMU_EXCEPTION) InterlockedIncrement64(&a->MmuFaults);
    InterlockedIncrement(&a->SnapshotGeneration);
    a->Snapshot = diag;
    InterlockedIncrement(&a->SnapshotGeneration);
}

BOOLEAN NpuReadSnapshot(NPU_ADAPTER *a, SUNXI_NPU_FAULT_DIAG *diag)
{
    LONG generation = InterlockedCompareExchange(&a->SnapshotGeneration, 0, 0);
    if (!generation || (generation & 1)) return FALSE;
    *diag = a->Snapshot;
    return generation == InterlockedCompareExchange(&a->SnapshotGeneration, 0, 0);
}

// HwLock serializes command, descriptor and result ownership through retire.
NTSTATUS NpuSubmitPrepared(NPU_ADAPTER *a, BOOLEAN init, const SUNXI_QCONV_WIDE *conv,
                           UCHAR poison, ULONG id, uint32_t *status)
{
    *status = 0;
    if (!a->CommandBytes) return STATUS_INVALID_PARAMETER;
    KeMemoryBarrier();
    InterlockedExchange(&a->LastIrqStatus, 0);
    KeClearEvent(&a->IrqEvent);
#ifdef SUNXI_NPU_BOARD_VERIFY
    a->TestDropCompletion = a->TestCase == 1u && !init && poison == 0x5au;
#endif
    NTSTATUS st = NpuSynchronize(a, NpuArmTransaction, a);
#ifdef SUNXI_NPU_BOARD_VERIFY
    a->TestDropCompletion = FALSE;
#endif
    if (!NT_SUCCESS(st)) return st;
    a->NextEventId = (id + 1u) % 30u;
    InterlockedIncrement64(&a->JobsSubmitted);
    // Poll briefly for fast hardware transactions (~50-250 us) to avoid
    // scheduler sleep/wakeup and core-migration overhead before blocking.
    LARGE_INTEGER freq = {0};
    const LONGLONG t0 = KeQueryPerformanceCounter(&freq).QuadPart;
    const LONGLONG spinLimit = t0 + (freq.QuadPart * 300LL) / 1000000LL;
    while (NpuReady(a) && InterlockedCompareExchange(&a->PendingMask, 0, 0) != 0) {
        if (KeQueryPerformanceCounter(NULL).QuadPart >= spinLimit) break;
        YieldProcessor();
    }
    LARGE_INTEGER timeout;
    ULONGLONG deadline = KeQueryInterruptTime() + 10000ULL * NPU_JOB_TIMEOUT_MS;
    st = STATUS_SUCCESS;
    // A delayed DPC from the preceding ping can wake this wait. Only the
    // current ISR clears PendingMask and publishes its status.
    while (st == STATUS_SUCCESS && NpuReady(a) && InterlockedCompareExchange(&a->PendingMask, 0, 0) != 0) {
        ULONGLONG now = KeQueryInterruptTime();
        if (now >= deadline) {
            st = STATUS_TIMEOUT;
            break;
        }
        timeout.QuadPart = -(LONGLONG)(deadline - now);
        st = KeWaitForSingleObject(&a->IrqEvent, Executive, KernelMode, FALSE, &timeout);
    }
    NTSTATUS disarm = NpuSynchronize(a, NpuDisarm, a);
    ULONG irq = (ULONG)InterlockedExchange(&a->LastIrqStatus, 0);
    a->LastPingIrq = irq;
    *status = irq;
    SUNXI_NPU_HW_IO io = MakeNpuIo(a);
    if (st == STATUS_SUCCESS && NT_SUCCESS(disarm) && NpuReady(a) &&
        SunxiNpuHwEventComplete(id, irq)) {
        // EVENT can precede both END and the last tensor writes. Poll briefly,
        // then yield at PASSIVE_LEVEL instead of spinning for the full drain.
        const ULONGLONG drainDeadline = KeQueryInterruptTime() + 50000ULL;
        LARGE_INTEGER pause;
        pause.QuadPart = -1000LL;
        for (unsigned i = 0; NpuReady(a); ++i) {
            if (NpuAllIdle(a, &io)) {
                KeMemoryBarrier();
                a->DmaOutstanding = FALSE;
                InterlockedIncrement64(&a->JobsCompleted);
                return STATUS_SUCCESS;
            }
            if (KeQueryInterruptTime() >= drainDeadline) break;
            if (i < 50u) KeStallExecutionProcessor(1);
            else (void)KeDelayExecutionThread(KernelMode, FALSE, &pause);
        }
    }
    InterlockedExchange(&a->Faulted, 1);
    InterlockedIncrement64(&a->FaultCount);
    a->NnInitialized = FALSE;
    a->PwVerified = FALSE;
    a->Coefficients.Count = 0;
    RtlZeroMemory(a->VerifiedDepths, sizeof(a->VerifiedDepths));
    if (!a->Removed) {
        NpuCaptureFault(a, &io, irq);
#ifdef _KERNEL_MODE
        TraceLoggingWrite(SunxiTrace, "NpuTransactionFailed",
            TraceLoggingNTStatus(st, "Wait"),
            TraceLoggingNTStatus(disarm, "Disarm"),
            TraceLoggingUInt32(id, "Event"),
            TraceLoggingHexUInt32(irq, "Interrupt"),
            TraceLoggingHexUInt32(io.Read32(io.Context, VIP_REG_HI_IDLE), "Idle"),
            TraceLoggingHexUInt32(a->Snapshot.FeStatus, "Fe"),
            TraceLoggingHexUInt32(a->Snapshot.AxiStatus, "Axi"),
            TraceLoggingHexUInt32(a->Snapshot.MmuStatus, "Mmu"),
            TraceLoggingUInt32(conv ? conv->Width : 0, "Width"),
            TraceLoggingUInt32(conv ? conv->Height : 0, "Height"),
            TraceLoggingUInt32(conv ? SUNXI_QCONV_CHANNELS(conv) : 0, "Depth"),
            TraceLoggingUInt32(poison, "Prefill"),
            TraceLoggingBoolean(init, "Init"));
#endif
        SunxiNpuHwQuiesce(&io);
    }
    return st == STATUS_TIMEOUT ? STATUS_IO_TIMEOUT : STATUS_IO_DEVICE_ERROR;
}

NTSTATUS NpuRunTransaction(NPU_ADAPTER *a, BOOLEAN init, const SUNXI_QCONV_WIDE *conv, UCHAR poison,
    uint32_t *eventId, uint32_t *status)
{
    ULONG id = a->NextEventId;
    *eventId = id;
    *status = 0;
    PUCHAR cmd = (PUCHAR)a->Buffer + VIP_CMD_OFFSET;
    a->CommandAddress = a->V83 ? VIP_CMD_VA : a->BusAddress.LowPart + VIP_CMD_OFFSET;
    if (init) {
        a->CommandBytes = Vip83PrepareInit(a->Buffer, id);
    } else if (conv) {
        if (!a->V83) return STATUS_NOT_SUPPORTED;
        a->CommandBytes = Vip83PrepareCached(a->Buffer, conv, id, poison, &a->Coefficients);
    } else {
        a->CommandBytes = SunxiNpuHwBuildPingCmdBuf((uint32_t *)cmd, PAGE_SIZE / 4u, id);
    }
    return NpuSubmitPrepared(a, init, conv, poison, id, status);
}

// Only submit after PnP has armed the interrupt path. Never infer successful
// initialization from an initially idle FE or an unrelated DPC.
NTSTATUS NpuExecute(NPU_ADAPTER *a, const SUNXI_QCONV_WIDE *conv, UCHAR poison,
    uint32_t *eventId, uint32_t *status)
{
    *eventId = *status = 0;
    if (!NpuReady(a) || a->DmaOutstanding) return STATUS_DEVICE_NOT_READY;
    {
        NTSTATUS tst = NpuThermalGate(a);
        if (!NT_SUCCESS(tst)) return tst;
    }
    if (a->V83 && !a->NnInitialized) {
        uint32_t initId, initIrq;
        NTSTATUS st = NpuRunTransaction(a, TRUE, NULL, 0, &initId, &initIrq);
        if (!NT_SUCCESS(st)) return st;
        a->NnInitialized = TRUE;
    }
    if (!NpuReady(a)) return STATUS_DEVICE_NOT_READY;
    return NpuRunTransaction(a, FALSE, conv, poison, eventId, status);
}

// Validate real NN execution after each reset. Two different input patterns
// and two asymmetric taps distinguish stale output, transposition and a ping.
NTSTATUS NpuVerifyConv(NPU_ADAPTER *a, unsigned depth)
{
    SUNXI_QCONV_WIDE *test = &a->VerifyTile;
    RtlZeroMemory(test, sizeof(*test));
    if (!depth || depth > SUNXI_WIDE_CHANNELS) return STATUS_INVALID_PARAMETER;
    unsigned side = 8;
    while (side > 3 && side * side * depth > SUNXI_QCONV_MAX_INPUT) --side;
    const unsigned plane = side * side;
    if (plane > sizeof(test->Input) / depth) return STATUS_INVALID_PARAMETER;
    const unsigned last = depth - 1;
    const unsigned base = last * plane;
    test->Width = test->Height = side;
    test->ExtraChannels = (UCHAR)(depth - 1);
    test->ScaleBits = 0x3f800000u;
    test->InputZero = test->FilterZero = test->OutputZero = 128;
    for (unsigned pass = 0; pass < 2; ++pass) {
        RtlFillMemory(test->Filter, sizeof(test->Filter), 128);
        unsigned tap = pass ? 7 : 1;
        test->Filter[last * 9 + tap] = 129;
        for (unsigned i = 0; i < plane; ++i) {
            const unsigned index = base + i;
            if (index >= sizeof(test->Input)) return STATUS_INVALID_PARAMETER;
            test->Input[index] = (UCHAR)(pass ? 190 - i : 50 + i);
        }
        unsigned correction = 0;
        if (depth >= 2) {
            // The first pair contributes +200 and -196 or -188. Requantizing the
            // planes separately saturates both and fails this known answer.
            test->Filter[4] = 130;
            test->Filter[13] = 126;
            RtlFillMemory(test->Input, plane, 228);
            RtlFillMemory(test->Input + plane, plane, pass ? 222 : 226);
            correction = pass ? 12 : 4;
            for (unsigned c = 2; c < last; ++c) {
                test->Filter[9 * c + 4] = 129;
                RtlFillMemory(test->Input + plane * c, plane, (c & 1u) ? 127 : 129);
                correction = (c & 1u) ? correction - 1 : correction + 1;
            }
        }
        uint32_t eventId, irq;
        NTSTATUS st = NpuExecute(a, test, 0xcc, &eventId, &irq);
        if (!NT_SUCCESS(st)) return st;
        KeMemoryBarrier();
        const volatile UCHAR *out = (PUCHAR)a->Buffer + VIP_OUT_OFFSET;
        for (unsigned y = 0; y < side - 2; ++y) {
            for (unsigned x = 0; x < side - 2; ++x) {
                const unsigned index = base + (y + tap / 3) * side + x + tap % 3;
                if (index >= sizeof(test->Input)) return STATUS_INVALID_PARAMETER;
                if (out[y * (side - 2) + x] != test->Input[index] + correction) {
                    InterlockedIncrement64(&a->FaultCount);
                    return STATUS_DEVICE_DATA_ERROR;
                }
            }
        }
    }
    a->VerifiedDepths[(depth - 1) / 32] |= 1u << ((depth - 1) % 32);
    return STATUS_SUCCESS;
}

NTSTATUS NpuQConv(NPU_ADAPTER *a, SUNXI_NPU_ESCAPE_WIDE *job,
                  SUNXI_NPU_ESCAPE_BATCH *batch, UINT packetBytes)
{
    job->BytesWritten = job->Sequence = 0;
    if (!a->V83) return STATUS_NOT_SUPPORTED;
    if (!NpuReady(a) || a->DmaOutstanding) return STATUS_DEVICE_NOT_READY;
    {
        NTSTATUS tst = NpuThermalGate(a);
        if (!NT_SUCCESS(tst)) return tst;
    }
    ULONG bytes = Vip83OutputBytes(&job->Conv);
    if (!bytes) return STATUS_INVALID_PARAMETER;
    if (batch && (packetBytes != SunxiBatchPacketBytes(batch->Count) ||
                  batch->Count > SunxiBatchLimit(&job->Conv))) return STATUS_INVALID_PARAMETER;
    NTSTATUS st;
    if (!a->NnInitialized ||
        !(a->VerifiedDepths[job->Conv.ExtraChannels / 32] & (1u << (job->Conv.ExtraChannels % 32)))) {
        st = NpuVerifyConv(a, SUNXI_QCONV_CHANNELS(&job->Conv));
        if (!NT_SUCCESS(st)) return st;
    }

    // Check every tile against an independent second writeback before
    // publishing a single completion. Never retry a partially submitted batch.
    const volatile UCHAR *result = (PUCHAR)a->Buffer + VIP_OUT_OFFSET;
    const unsigned passes = a->DualPassVerify ? 2u : 1u;
    for (unsigned pass = 0; pass < passes; ++pass) {
        const UCHAR poison = a->DualPassVerify ? (pass ? 0x5a : 0xa5) : 0xa5;
        if (batch) {
            if (!NpuReady(a) || a->DmaOutstanding) return STATUS_DEVICE_NOT_READY;
    {
        NTSTATUS tst = NpuThermalGate(a);
        if (!NT_SUCCESS(tst)) return tst;
    }
            job->EventId = a->NextEventId;
            a->CommandAddress = VIP_CMD_VA;
            a->CommandBytes = Vip83PrepareBatch(a->Buffer, batch, packetBytes, job->EventId,
                                               poison, &a->Coefficients);
            st = NpuSubmitPrepared(a, FALSE, &job->Conv, poison, job->EventId, &job->IrqStatus);
        } else {
            st = NpuExecute(a, &job->Conv, poison, &job->EventId, &job->IrqStatus);
        }
        if (!NT_SUCCESS(st)) return st;
        KeMemoryBarrier();
        BOOLEAN matched = TRUE;
        if (batch) {
            matched = Vip83ReadBatch(a->Buffer, batch, packetBytes, pass != 0);
        } else {
            matched = Vip83ReadResult(result,job->Output,bytes,pass != 0);
        }
        if (!matched) {
            a->Coefficients.Count = 0;
            RtlZeroMemory(a->VerifiedDepths, sizeof(a->VerifiedDepths));
            InterlockedIncrement64(&a->FaultCount);
            return STATUS_DEVICE_DATA_ERROR;
        }
    }
    if (++a->Sequence == 0) ++a->Sequence;
    job->Sequence = a->Sequence;
    job->BytesWritten = batch ? bytes * batch->Count : bytes;
    return STATUS_SUCCESS;
}

#include "npu_power.inl"

static NTSTATUS APIENTRY NpuDdiStopDevice(PVOID context)
{
    NPU_ADAPTER *a = context;
    KeWaitForSingleObject(&a->HwLock, Executive, KernelMode, FALSE, NULL);
    NTSTATUS st = STATUS_SUCCESS;
    InterlockedExchange(&a->Online, 0);
    (void)NpuClockHold(a,TRUE);
    if (!a->Removed && (a->Started || a->DmaOutstanding)) st = NpuPowerDown(a);
    if (NT_SUCCESS(st)) {
        InterlockedExchange(&a->Started, 0);
        InterlockedExchange(&a->Clock.Registered,0);
        (void)NpuClockHold(a,FALSE);
        NpuClockStop(a);
        NpuThermalClose(a);
        NpuReleaseResources(a);
    } else {
        InterlockedExchange(&a->Faulted, 1);
    }
    KeReleaseMutex(&a->HwLock, FALSE);
    return st;
}

static NTSTATUS APIENTRY NpuDdiRemoveDevice(PVOID context)
{
    NPU_ADAPTER *a = context;
    if (a) {
        if (a->Regs) {
            NTSTATUS st = NpuDdiStopDevice(a);
            if (!NT_SUCCESS(st)) return st;
        }
        ExFreePoolWithTag(a, NPU_POOL_TAG);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY NpuDdiResetDevice(PVOID context)
{
    NPU_ADAPTER *a = context;
    if (!a || !a->Regs || !a->Started || a->Removed) return STATUS_DEVICE_NOT_READY;
    InterlockedExchange(&a->Faulted, 1);
    InterlockedExchange(&a->PendingMask, 0);
    SUNXI_NPU_HW_IO io = MakeNpuIo(a);
    SunxiNpuHwQuiesce(&io);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY NpuDdiSetPowerState(PVOID context, ULONG uid,
    DEVICE_POWER_STATE power, POWER_ACTION action)
{
    UNREFERENCED_PARAMETER(uid);
    UNREFERENCED_PARAMETER(action);
    NPU_ADAPTER *a = context;
    if (!a || power < PowerDeviceD0 || power > PowerDeviceD3) return STATUS_INVALID_PARAMETER;
    KeWaitForSingleObject(&a->HwLock, Executive, KernelMode, FALSE, NULL);
    (void)NpuClockHold(a,TRUE);
    const LONG wasStarted = a->Started;
    NTSTATUS st = NpuChangePower(a, power == PowerDeviceD0);
    if (NT_SUCCESS(st) && !a->Removed && a->Started != wasStarted) {
        KIRQL irql;
        KeAcquireSpinLock(&a->Clock.Lock,&irql);
        if (a->Started) ++a->Clock.ResumeCount;
        else {
            ++a->Clock.SuspendCount;
            a->Clock.RequestedIdle = TRUE;
            a->Clock.IdlePending = FALSE;
#ifdef _KERNEL_MODE
            if (a->Clock.TimerInit) KeCancelTimer(&a->Clock.IdleTimer);
            // NpuPowerDown has disarmed interrupts and quiesced DMA.
            // Started is already clear, so the normal release path cannot
            // check VIP idleness or retire the busy vote taken above.
            if (a->Clock.Enabled && a->Clock.Busy && !a->Clock.Fixed &&
                !a->PendingMask && !a->DmaOutstanding)
                NpuClockReportLocked(&a->Clock,FALSE);
#endif
        }
        KeReleaseSpinLock(&a->Clock.Lock,irql);
    }
    NTSTATUS release = NpuClockHold(a,FALSE);
    if (NT_SUCCESS(st)) st = release;
#ifdef _KERNEL_MODE
    TraceLoggingWrite(SunxiTrace, "NpuPower", TraceLoggingUInt32((ULONG)power, "DState"),
                      TraceLoggingUInt32(a->HandoffHz, "HandoffHz"),
                      TraceLoggingUInt32(a->Clock.CurrentHz, "ClockHz"),
                      TraceLoggingBoolean(a->Clock.Busy, "Busy"),
                      TraceLoggingUInt64(a->Clock.Errors, "ClockErrors"),
                      TraceLoggingBoolean(a->DmaOutstanding, "DmaOutstanding"),
                      TraceLoggingNTStatus(st, "Status"));
#endif
    KeReleaseMutex(&a->HwLock, FALSE);
    return st;
}

static NTSTATUS APIENTRY NpuDdiNotifySurpriseRemoval(PVOID context,
    DXGK_SURPRISE_REMOVAL_TYPE type)
{
    UNREFERENCED_PARAMETER(type);
    NPU_ADAPTER *a = context;
    InterlockedExchange(&a->Removed, 1);
    InterlockedExchange(&a->Started, 0);
    InterlockedExchange(&a->PendingMask, 0);
    KeSetEvent(&a->IrqEvent, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

static VOID APIENTRY NpuDdiUnload(VOID)
{
    SunxiLogUnregister();
}

/* ---------- DriverEntry ---------- */

/* Required in the initialization table even for a compute-only adapter.
 * This device has no display source or legacy video requests. */
static NTSTATUS APIENTRY NpuDdiDispatchIoRequest(PVOID context, ULONG source,
                                                 PVIDEO_REQUEST_PACKET request)
{
    UNREFERENCED_PARAMETER(context);
    UNREFERENCED_PARAMETER(source);
    UNREFERENCED_PARAMETER(request);
    return STATUS_NOT_SUPPORTED;
}

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath)
{
    if (!DriverObject || !RegistryPath) return STATUS_INVALID_PARAMETER;

    (void)SunxiLogRegister();

    DRIVER_INITIALIZATION_DATA init;
    RtlZeroMemory(&init, sizeof(init));
    init.Version = NPU_DDI_VERSION;

    /* Core PnP / Power / Interrupt */
    init.DxgkDdiAddDevice = NpuDdiAddDevice;
    init.DxgkDdiStartDevice = NpuDdiStartDevice;
    init.DxgkDdiStopDevice = NpuDdiStopDevice;
    init.DxgkDdiRemoveDevice = NpuDdiRemoveDevice;
    init.DxgkDdiDispatchIoRequest = NpuDdiDispatchIoRequest;
    init.DxgkDdiResetDevice = NpuDdiResetDevice;
    init.DxgkDdiUnload = NpuDdiUnload;
    init.DxgkDdiSetPowerState = NpuDdiSetPowerState;
    init.DxgkDdiNotifySurpriseRemoval = NpuDdiNotifySurpriseRemoval;
    init.DxgkDdiInterruptRoutine = NpuDdiInterruptRoutine;
    init.DxgkDdiDpcRoutine = NpuDdiDpcRoutine;

    init.DxgkDdiQueryChildRelations = NpuDdiQueryChildRelations;
    init.DxgkDdiQueryChildStatus = NpuDdiQueryChildStatus;
    init.DxgkDdiQueryDeviceDescriptor = NpuDdiQueryDeviceDescriptor;
    init.DxgkDdiFormatHistoryBuffer = NpuDdiFormatHistoryBuffer;
    init.DxgkDdiSetStablePowerState = NpuDdiSetStablePowerState;
    init.DxgkDdiSetPowerComponentFState = NpuDdiSetPowerComponentFState;
    init.DxgkDdiPowerRuntimeControlRequest = NpuDdiPowerRuntimeControlRequest;
    init.DxgkDdiSetVirtualMachineData = NpuDdiSetVirtualMachineData;

    /* Adapter Info & Node Metadata */
    init.DxgkDdiQueryAdapterInfo = NpuDdiQueryAdapterInfo;
    init.DxgkDdiGetNodeMetadata = NpuDdiGetNodeMetadata;

    /* Device / Context / Allocation */
    init.DxgkDdiCreateDevice = NpuDdiCreateDevice;
    init.DxgkDdiDestroyDevice = NpuDdiDestroyDevice;
    init.DxgkDdiCreateContext = NpuDdiCreateContext;
    init.DxgkDdiDestroyContext = NpuDdiDestroyContext;
    init.DxgkDdiGetStandardAllocationDriverData = NpuDdiGetStandardAllocationDriverData;
    init.DxgkDdiCreateAllocation = NpuDdiCreateAllocation;
    init.DxgkDdiDestroyAllocation = NpuDdiDestroyAllocation;
    init.DxgkDdiDescribeAllocation = NpuDdiDescribeAllocation;
    init.DxgkDdiOpenAllocation = NpuDdiOpenAllocation;
    init.DxgkDdiCloseAllocation = NpuDdiCloseAllocation;

    init.DxgkDdiCreateProcess = NpuDdiCreateProcess;
    init.DxgkDdiDestroyProcess = NpuDdiDestroyProcess;
    init.DxgkDdiGetRootPageTableSize = NpuDdiGetRootPageTableSize;
    init.DxgkDdiSetRootPageTable = NpuDdiSetRootPageTable;
    init.DxgkDdiSubmitCommandVirtual = NpuDdiSubmitCommandVirtual;

    /* CPU paging and legacy ordering packets. */
    init.DxgkDdiRender = NpuDdiRender;
    init.DxgkDdiPatch = NpuDdiPatch;
    init.DxgkDdiBuildPagingBuffer = NpuDdiBuildPagingBuffer;

    /* Command Submission, Fence, Clock, TDR & Escape */
    init.DxgkDdiSubmitCommand = NpuDdiSubmitCommand;
    init.DxgkDdiPreemptCommand = NpuDdiPreemptCommand;
    init.DxgkDdiCalibrateGpuClock = NpuDdiCalibrateGpuClock;
    init.DxgkDdiResetFromTimeout = NpuDdiResetFromTimeout;
    init.DxgkDdiRestartFromTimeout = NpuDdiRestartFromTimeout;
    init.DxgkDdiQueryDependentEngineGroup = NpuDdiQueryDependentEngineGroup;
    init.DxgkDdiQueryEngineStatus = NpuDdiQueryEngineStatus;
    init.DxgkDdiResetEngine = NpuDdiResetEngine;
    init.DxgkDdiCollectDbgInfo = NpuDdiCollectDbgInfo;
    init.DxgkDdiEscape = NpuDdiEscape;

    NTSTATUS st = DxgkInitialize(DriverObject, RegistryPath, &init);
    if (!NT_SUCCESS(st)) {
        SunxiLogUnregister();
    }
    return st;
}
