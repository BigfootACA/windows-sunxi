/* SPDX-License-Identifier: GPL-2.0-or-later */
// Report busy/idle transitions to PEP. The VIP internal ratio remains at
// its reset value. There is no local clock programming fallback.
#define NPU_SCALE_FULL 64u
#define NPU_CLOCK_IDLE_HYSTERESIS_100NS 500000LL /* 50 ms deferred idle */

static NTSTATUS NpuClockApply(NPU_ADAPTER *a);

#ifdef _KERNEL_MODE
static VOID NpuClockIdleDpc(PKDPC dpc, PVOID ctx, PVOID arg1, PVOID arg2)
{
    UNREFERENCED_PARAMETER(dpc);
    UNREFERENCED_PARAMETER(arg1);
    UNREFERENCED_PARAMETER(arg2);
    NPU_ADAPTER *a = (NPU_ADAPTER *)ctx;
    if (!a) return;
    KIRQL irql;
    KeAcquireSpinLock(&a->Clock.Lock, &irql);
    if (a->Clock.IdlePending && !a->Clock.Held) {
        a->Clock.IdlePending = FALSE;
        (void)NpuClockApply(a);
    }
    KeReleaseSpinLock(&a->Clock.Lock, irql);
}
#endif

static void NpuClockStart(NPU_ADAPTER *a)
{
    NPU_CLOCK_STATE *c = &a->Clock;
    c->RequestedIdle = TRUE;
    c->Held = c->Fixed = c->Stable = FALSE;
    c->IdlePending = FALSE;
    c->SawF1 = c->SawF0 = c->BusyIdle = c->Busy = FALSE;
    c->Enabled = FALSE;
    c->CurrentHz = a->HandoffHz;
    c->Scale = NPU_SCALE_FULL;
    InterlockedExchange(&c->Registered,0);
#ifdef _KERNEL_MODE
    if (!c->TimerInit) {
        KeInitializeTimer(&c->IdleTimer);
        KeInitializeDpc(&c->IdleDpc, NpuClockIdleDpc, a);
        c->TimerInit = TRUE;
    }
    if (!a->V83 || !a->HandoffHz || !a->Dxgk.DxgkCbSetPowerComponentActive ||
        !a->Dxgk.DxgkCbSetPowerComponentIdle) return;
    PWSTR list = NULL;
    NTSTATUS status = IoGetDeviceInterfaces(&GUID_SUNXI_NPU_CLOCK, NULL, 0, &list);
    if (!NT_SUCCESS(status) || !list || !list[0]) {
        if (list) ExFreePool(list);
        TraceLoggingWrite(SunxiTrace, "NpuPep", TraceLoggingString("no PEP interface", "State"),
            TraceLoggingNTStatus(status, "Status"));
        return;
    }
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, list);
    PFILE_OBJECT file = NULL;
    PDEVICE_OBJECT dev = NULL;
    status = IoGetDeviceObjectPointer(&name, FILE_READ_DATA, &file, &dev);
    ExFreePool(list);
    if (!NT_SUCCESS(status)) return;

    PDEVICE_OBJECT top = IoGetAttachedDeviceReference(dev);
    KEVENT done;
    IO_STATUS_BLOCK iosb;
    KeInitializeEvent(&done, NotificationEvent, FALSE);
    SUNXI_NPU_CLOCK_INTERFACE iface;
    RtlZeroMemory(&iface, sizeof(iface));
    PIRP irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, top, NULL, 0, NULL, &done, &iosb);
    if (irp) {
        irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
        PIO_STACK_LOCATION sl = IoGetNextIrpStackLocation(irp);
        sl->MinorFunction = IRP_MN_QUERY_INTERFACE;
        sl->Parameters.QueryInterface.InterfaceType = &GUID_SUNXI_NPU_CLOCK;
        sl->Parameters.QueryInterface.Size = sizeof(iface);
        sl->Parameters.QueryInterface.Version = SUNXI_NPU_CLOCK_VERSION;
        sl->Parameters.QueryInterface.Interface = (PINTERFACE)&iface;
        sl->Parameters.QueryInterface.InterfaceSpecificData = NULL;
        status = IoCallDriver(top, irp);
        if (status == STATUS_PENDING) {
            KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, NULL);
            status = iosb.Status;
        }
    } else {
        status = STATUS_INSUFFICIENT_RESOURCES;
    }
    ObDereferenceObject(top);

    if (!NT_SUCCESS(status) || !iface.Activity || !iface.Header.InterfaceDereference ||
        iface.BootHz != a->HandoffHz) {
        if (NT_SUCCESS(status) && iface.Header.InterfaceDereference)
            iface.Header.InterfaceDereference(iface.Header.Context);
        ObDereferenceObject(file);
        return;
    }
    c->Pep = iface;
    c->File = file;
    c->Enabled = TRUE;
#endif
}

static void NpuClockStop(NPU_ADAPTER *a)
{
#ifdef _KERNEL_MODE
    NPU_CLOCK_STATE *c = &a->Clock;
    if (!c->File) return;
    if (c->TimerInit) {
        KeCancelTimer(&c->IdleTimer);
        KeFlushQueuedDpcs();
    }
    KIRQL irql;
    KeAcquireSpinLock(&c->Lock,&irql);
    c->Enabled = FALSE;
    c->IdlePending = FALSE;
    if (!a->Removed && !a->DmaOutstanding && !a->PendingMask)
        (void)c->Pep.Activity(c->Pep.Header.Context,FALSE,&c->CurrentHz);
    KeReleaseSpinLock(&c->Lock,irql);
    c->Pep.Header.InterfaceDereference(c->Pep.Header.Context);
    ObDereferenceObject(c->File);
    c->File = NULL;
#else
    (void)a;
#endif
}

#ifdef _KERNEL_MODE
// Clock.Lock held. Only PEP changes the clock and its DRAM bandwidth vote.
// This helper must not access the VIP registers after a successful Dx.
static void NpuClockReportLocked(NPU_CLOCK_STATE *c, BOOLEAN busy)
{
    ULONG hz = 0;
    NTSTATUS st = c->Pep.Activity(c->Pep.Header.Context,busy,&hz);
    if (!NT_SUCCESS(st) || !hz) {
        ++c->Errors;
        c->Fixed = TRUE;
        return;
    }
    c->CurrentHz = hz;
    c->Busy = busy;
    ULONGLONG counter;
    const ULONGLONG now = KeQueryInterruptTimePrecise(&counter);
    if (!busy) {
        c->IdleStart = now;
        c->IdleScale = hz;
        ++c->IdleCount;
    } else {
        if (c->IdleStart) c->LastIdle100ns = now - c->IdleStart;
        c->IdleStart = 0;
        c->RestoreScale = hz;
        ++c->RestoreCount;
    }
}
#endif

static NTSTATUS NpuClockApply(NPU_ADAPTER *a)
{
#ifdef _KERNEL_MODE
    NPU_CLOCK_STATE *c = &a->Clock;
    if (!c->Enabled || !NpuReady(a) || a->TdrActive || c->Fixed) return STATUS_SUCCESS;
    const BOOLEAN busy = c->Held || c->Stable || c->IdlePending;
    if (busy == c->Busy) return STATUS_SUCCESS;
    SUNXI_NPU_HW_IO io = MakeNpuIo(a);
    if (a->PendingMask || a->DmaOutstanding || !Vip83Idle(&io)) {
        c->BusyIdle = TRUE;
        return STATUS_SUCCESS;
    }
    NpuClockReportLocked(c,busy);
#else
    (void)a;
#endif
    return STATUS_SUCCESS;
}

// All hardware submissions and D-state callbacks are serialized by HwLock.
// The extra flag protects them from F-state requests at DISPATCH_LEVEL.
NTSTATUS NpuClockHold(NPU_ADAPTER *a, BOOLEAN hold)
{
    if (!a->Clock.Enabled) return STATUS_SUCCESS;
    KIRQL irql;
    KeAcquireSpinLock(&a->Clock.Lock,&irql);
    a->Clock.Held = hold;
#ifdef _KERNEL_MODE
    if (hold) {
        if (a->Clock.IdlePending && a->Clock.TimerInit) KeCancelTimer(&a->Clock.IdleTimer);
        a->Clock.IdlePending = FALSE;
    } else if (a->Started && !a->Removed && a->Clock.TimerInit && !a->Clock.Stable) {
        a->Clock.IdlePending = TRUE;
        LARGE_INTEGER due;
        due.QuadPart = -NPU_CLOCK_IDLE_HYSTERESIS_100NS;
        KeSetTimer(&a->Clock.IdleTimer, due, &a->Clock.IdleDpc);
        KeReleaseSpinLock(&a->Clock.Lock,irql);
        return STATUS_SUCCESS;
    }
#endif
    NTSTATUS st = NpuClockApply(a);
    KeReleaseSpinLock(&a->Clock.Lock,irql);
    return st;
}

void NpuClockStable(NPU_ADAPTER *a, BOOLEAN enabled)
{
    KIRQL irql;
    KeAcquireSpinLock(&a->Clock.Lock,&irql);
    a->Clock.Stable = enabled;
    (void)NpuClockApply(a);
    KeReleaseSpinLock(&a->Clock.Lock,irql);
}

NTSTATUS NpuClockComponent(NPU_ADAPTER *a, const DXGKARG_QUERYADAPTERINFO *q)
{
    if (!a->Clock.Enabled || !q->pInputData || q->InputDataSize < sizeof(UINT) ||
        *(const UINT *)q->pInputData != 0) return STATUS_INVALID_PARAMETER;
    if (!q->pOutputData || q->OutputDataSize < sizeof(DXGK_POWER_RUNTIME_COMPONENT))
        return STATUS_BUFFER_TOO_SMALL;
    DXGK_POWER_RUNTIME_COMPONENT *component = q->pOutputData;
    static const GUID id = {0x576b0f42,0x4c6f,0x4bf1,{0xb3,0xdb,0x98,0x62,0x71,0x4e,0x3c,0x5b}};
    RtlZeroMemory(component,sizeof(*component));
    component->ComponentGuid = id;
    RtlCopyMemory(component->ComponentName,"VIP9000 NN",sizeof("VIP9000 NN"));
    component->ComponentMapping.ComponentType = DXGK_POWER_COMPONENT_ENGINE;
    component->ComponentMapping.EngineDesc.NodeIndex = 0;
    component->Flags.TransitionTo_F0_OnDx = 1;
    component->StateCount = 2;
    component->States[0].NominalPower = DXGK_FSTATE_UNKNOWN_POWER;
    component->States[1].NominalPower = DXGK_FSTATE_UNKNOWN_POWER;
    // Hold F0 across inter-layer CPU packing gaps (10 ms residency) to avoid
    // CCU/DMC clock thrashing between consecutive bank escapes.
    component->States[1].TransitionLatency = 1000ULL;
    component->States[1].ResidencyRequirement = 100000ULL;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY NpuDdiSetPowerComponentFState(HANDLE adapter, UINT component, UINT state)
{
    NPU_ADAPTER *a = adapter;
    if (!a || !a->Clock.Enabled || component || state > 1) return STATUS_INVALID_PARAMETER;
    KIRQL irql;
    KeAcquireSpinLock(&a->Clock.Lock,&irql);
    if (state) a->Clock.SawF1 = TRUE;
    else a->Clock.SawF0 = TRUE;
    a->Clock.RequestedIdle = state != 0;
    NTSTATUS st = NpuClockApply(a);
    KeReleaseSpinLock(&a->Clock.Lock,irql);
    return NT_SUCCESS(st) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

static NTSTATUS APIENTRY NpuDdiPowerRuntimeControlRequest(HANDLE adapter, LPCGUID code, PVOID input,
    SIZE_T inputSize, PVOID output, SIZE_T outputSize, PSIZE_T returned)
{
    UNREFERENCED_PARAMETER(input);
    UNREFERENCED_PARAMETER(inputSize);
    UNREFERENCED_PARAMETER(output);
    UNREFERENCED_PARAMETER(outputSize);
    NPU_ADAPTER *a = adapter;
    if (returned) *returned = 0;
    if (!a || !code) return STATUS_INVALID_PARAMETER;
    const BOOLEAN start = IsEqualGUID(code,&GUID_DXGKDDI_POWER_MANAGEMENT_STARTED);
    const BOOLEAN stop = IsEqualGUID(code,&GUID_DXGKDDI_POWER_MANAGEMENT_STOPPED);
    if (!start && !stop && !IsEqualGUID(code,&GUID_DXGKDDI_POWER_MANAGEMENT_PREPARE_TO_START))
        return STATUS_NOT_SUPPORTED;
    KIRQL irql;
    KeAcquireSpinLock(&a->Clock.Lock,&irql);
    InterlockedExchange(&a->Clock.Registered, start ? 1 : 0);
    if (!start) a->Clock.RequestedIdle = FALSE;
    NTSTATUS st = NpuClockApply(a);
    KeReleaseSpinLock(&a->Clock.Lock,irql);
    return st;
}

// This diagnostic only reads driver state. It never acquires an engine
// power reference, touches hardware or requests a wake-up.
NTSTATUS NpuClockSnapshot(NPU_ADAPTER *a, SUNXI_NPU_ESCAPE_CLOCK *p, UINT size)
{
    if ((size != sizeof(*p) && size != sizeof(SUNXI_NPU_ESCAPE_CLOCK_TRACE)) || p->Reserved)
        return STATUS_INVALID_PARAMETER;
    // Keep the caller's captured buffer outside the DISPATCH_LEVEL span.
    SUNXI_NPU_ESCAPE_CLOCK_TRACE trace = {0};
    trace.Status.Header = p->Header;
    KIRQL irql;
    KeAcquireSpinLock(&a->Clock.Lock,&irql);
    const NPU_CLOCK_STATE *c = &a->Clock;
    trace.Status.Flags = (c->Enabled ? SUNXI_NPU_CLOCK_PEP : 0u) |
        (c->Enabled ? SUNXI_NPU_CLOCK_ELIGIBLE : 0u) |
        (c->Registered ? SUNXI_NPU_CLOCK_REGISTERED : 0u) |
        (c->RequestedIdle ? SUNXI_NPU_CLOCK_IDLE_REQUEST : 0u) |
        (c->Stable ? SUNXI_NPU_CLOCK_STABLE : 0u) |
        (c->Fixed ? SUNXI_NPU_CLOCK_FIXED : 0u) |
        (c->Held ? SUNXI_NPU_CLOCK_HELD : 0u) |
        (c->SawF1 ? SUNXI_NPU_CLOCK_SAW_F1 : 0u) |
        (c->SawF0 ? SUNXI_NPU_CLOCK_SAW_F0 : 0u) |
        (c->BusyIdle ? SUNXI_NPU_CLOCK_BUSY_IDLE : 0u);
    trace.Status.HandoffHz = a->HandoffHz;
    trace.Status.Scale = c->Scale;
    trace.Status.IdleCount = c->IdleCount;
    trace.Status.RestoreCount = c->RestoreCount;
    trace.Status.Errors = c->Errors;
    trace.IdleScale = c->IdleScale;
    trace.RestoreScale = c->RestoreScale;
    trace.LastIdle100ns = c->LastIdle100ns;
    trace.SuspendCount = c->SuspendCount;
    trace.ResumeCount = c->ResumeCount;
    KeReleaseSpinLock(&a->Clock.Lock,irql);
    RtlCopyMemory(p,&trace,size);
    return STATUS_SUCCESS;
}
