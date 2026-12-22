/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <initguid.h>
#include "g2d_internal.h"

static uint32_t G2dRead32(void *ctx, uint32_t off)
{
    G2D_DEVICE *d = (G2D_DEVICE *)ctx;
    if (!d || !d->Regs || off + 4u > d->RegBytes) return 0u;
    return READ_REGISTER_ULONG((volatile ULONG *)(d->Regs + off));
}

static void G2dWrite32(void *ctx, uint32_t off, uint32_t val)
{
    G2D_DEVICE *d = (G2D_DEVICE *)ctx;
    if (!d || !d->Regs || off + 4u > d->RegBytes) return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(d->Regs + off), val);
}

SUNXI_G2D_HW_IO MakeG2dIo(G2D_DEVICE *d)
{
    SUNXI_G2D_HW_IO io = { d, G2dRead32, G2dWrite32 };
    return io;
}

static EVT_WDF_INTERRUPT_ISR G2dIsr;
static EVT_WDF_INTERRUPT_DPC G2dDpc;

static BOOLEAN G2dIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);
    G2D_DEVICE *d = G2dDev(WdfInterruptGetDevice(Interrupt));
    if (!d || !d->Regs) return FALSE;

    SUNXI_G2D_HW_IO io = MakeG2dIo(d);
    uint32_t mask = SunxiG2dHwAckIrq(&io);
    if (mask == 0u) return FALSE;

    InterlockedOr(&d->CompletedMask, (LONG)mask);
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

static VOID G2dDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    UNREFERENCED_PARAMETER(Interrupt);
    G2D_DEVICE *d = G2dDev(AssociatedObject);
    if (d) {
        KeSetEvent(&d->DoneEvent, IO_NO_INCREMENT, FALSE);
    }
}

NTSTATUS G2dWaitCompletion(G2D_DEVICE *d, ULONG expectedBit)
{
    LARGE_INTEGER timeout;
    timeout.QuadPart = -10000LL * G2D_JOB_TIMEOUT_MS;
    NTSTATUS st = KeWaitForSingleObject(&d->DoneEvent, Executive, KernelMode, FALSE, &timeout);
    if (st == STATUS_TIMEOUT || (InterlockedCompareExchange(&d->CompletedMask, 0, 0) & (LONG)expectedBit) == 0) {
        InterlockedIncrement(&d->Timeouts);
        SUNXI_G2D_HW_IO io = MakeG2dIo(d);
        SunxiG2dHwResetAll(&io);
        return STATUS_IO_TIMEOUT;
    }
    InterlockedIncrement(&d->JobsCompleted);
    return STATUS_SUCCESS;
}

/* ---- IOMMU ------------------------------------------------------------------------- */

static ULONG G2dReadParameter(PCWSTR valueName, ULONG fallback)
{
    ULONG result = fallback;
    WDFKEY key = NULL;
    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        UNICODE_STRING name;
        RtlInitUnicodeString(&name, valueName);
        ULONG value = 0u;
        if (NT_SUCCESS(WdfRegistryQueryULong(key, &name, &value))) result = value;
        WdfRegistryClose(key);
    }
    return result;
}

/* Passive. Finds sunxi_iommu's interface once (its device object stays referenced until release). */
static VOID G2dFindIommu(G2D_DEVICE *d)
{
    if (d->IommuTried) return;
    d->IommuTried = TRUE;
    if (G2dReadParameter(L"UseIommu", 1u) == 0u) return;

    PWSTR list = NULL;
    NTSTATUS status = IoGetDeviceInterfaces(&GUID_SUNXI_IOMMU_INTERFACE, NULL, 0, &list);
    if (!NT_SUCCESS(status) || !list || !list[0]) {
        if (list) ExFreePool(list);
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
    SUNXI_IOMMU_INTERFACE iface;
    RtlZeroMemory(&iface, sizeof(iface));
    PIRP irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, top, NULL, 0, NULL, &done, &iosb);
    if (irp) {
        irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
        PIO_STACK_LOCATION sl = IoGetNextIrpStackLocation(irp);
        sl->MinorFunction = IRP_MN_QUERY_INTERFACE;
        sl->Parameters.QueryInterface.InterfaceType = &GUID_SUNXI_IOMMU_INTERFACE;
        sl->Parameters.QueryInterface.Size = sizeof(iface);
        sl->Parameters.QueryInterface.Version = SUNXI_IOMMU_INTERFACE_VERSION;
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
    if (NT_SUCCESS(status) && iface.MapIdentity && iface.SetTranslation) {
        /* A started sunxi_iommu that left the hardware off answers STATUS_DEVICE_NOT_READY. */
        status = iface.SetTranslation(iface.Header.Context, SUNXI_IOMMU_MASTER_G2D, FALSE);
    } else if (NT_SUCCESS(status)) {
        status = STATUS_NOT_SUPPORTED;
    }
    if (!NT_SUCCESS(status)) {
        ObDereferenceObject(file);
        TraceLoggingWrite(SunxiTrace, "SunxiG2dIommu", TraceLoggingString("not used", "State"),
            TraceLoggingNTStatus(status, "Status"));
        return;
    }
    d->Iommu = iface;
    d->IommuFile = file;
    TraceLoggingWrite(SunxiTrace, "SunxiG2dIommu", TraceLoggingString("found", "State"));
}

static VOID G2dDropIommu(G2D_DEVICE *d)
{
    if (d->Translating && d->Iommu.SetTranslation) {
        (void)d->Iommu.SetTranslation(d->Iommu.Header.Context, SUNXI_IOMMU_MASTER_G2D, FALSE);
    }
    d->Translating = FALSE;
    if (d->IommuFile) ObDereferenceObject(d->IommuFile);
    d->IommuFile = NULL;
    RtlZeroMemory(&d->Iommu, sizeof(d->Iommu));
    d->IommuTried = FALSE;
}

/* ---- Clock levels (sunxi_pep) -------------------------------------------------------- */

/* Passive, job lock held. Finds sunxi_pep's G2D clock interface once per start. */
static VOID G2dFindClock(G2D_DEVICE *d)
{
    if (d->ClockTried) return;
    d->ClockTried = TRUE;
    if (G2dReadParameter(L"ClockGovernor", 1u) == 0u) return;

    PWSTR list = NULL;
    NTSTATUS status = IoGetDeviceInterfaces(&GUID_SUNXI_G2D_CLOCK_INTERFACE, NULL, 0, &list);
    if (!NT_SUCCESS(status) || !list || !list[0]) {
        if (list) ExFreePool(list);
        TraceLoggingWrite(SunxiTrace, "SunxiG2dClock", TraceLoggingString("no PEP interface", "State"),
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
    SUNXI_G2D_CLOCK_INTERFACE iface;
    RtlZeroMemory(&iface, sizeof(iface));
    PIRP irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, top, NULL, 0, NULL, &done, &iosb);
    if (irp) {
        irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
        PIO_STACK_LOCATION sl = IoGetNextIrpStackLocation(irp);
        sl->MinorFunction = IRP_MN_QUERY_INTERFACE;
        sl->Parameters.QueryInterface.InterfaceType = &GUID_SUNXI_G2D_CLOCK_INTERFACE;
        sl->Parameters.QueryInterface.Size = sizeof(iface);
        sl->Parameters.QueryInterface.Version = SUNXI_G2D_CLOCK_INTERFACE_VERSION;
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
    if (NT_SUCCESS(status) && (!iface.SetLevel || iface.Levels == 0u || iface.Levels > SUNXI_G2D_CLOCK_LEVELS)) {
        if (iface.Header.InterfaceDereference) iface.Header.InterfaceDereference(iface.Header.Context);
        status = STATUS_NOT_SUPPORTED;
    }
    if (!NT_SUCCESS(status)) {
        ObDereferenceObject(file);
        TraceLoggingWrite(SunxiTrace, "SunxiG2dClock", TraceLoggingString("not used", "State"),
            TraceLoggingNTStatus(status, "Status"));
        return;
    }
    d->Clock = iface;
    d->ClockFile = file;
    d->ClockLevel = MAXULONG;
    TraceLoggingWrite(SunxiTrace, "SunxiG2dClock", TraceLoggingString("found", "State"),
        TraceLoggingULong(iface.Levels, "Levels"),
        TraceLoggingULong(iface.LevelHz[iface.Levels - 1u] / 1000000u, "TopMHz"));
}

/* Passive, job lock held, engine idle. */
static VOID G2dSetClockLocked(G2D_DEVICE *d, ULONG level)
{
    if (!d->Clock.SetLevel || level == d->ClockLevel) return;
    ULONG hz = 0u;
    NTSTATUS st = d->Clock.SetLevel(d->Clock.Header.Context, level, &hz);
    if (!NT_SUCCESS(st)) {
        TraceLoggingWrite(SunxiTrace, "SunxiG2dClock", TraceLoggingString("set failed", "State"),
            TraceLoggingULong(level, "Level"), TraceLoggingNTStatus(st, "Status"));
        return;
    }
    d->ClockLevel = level;
    d->ClockHz = hz;
    LONG n = InterlockedIncrement(&d->ClockChanges);
    if (n <= 16 || (n & 255) == 0) {
        TraceLoggingWrite(SunxiTrace, "SunxiG2dClock", TraceLoggingString("level", "State"),
            TraceLoggingULong(level, "Level"), TraceLoggingULong(hz / 1000000u, "MHz"),
            TraceLoggingLong(n, "Changes"));
    }
}

/* Passive, job lock held, engine idle: a job is about to start. */
static VOID G2dClockBusyLocked(G2D_DEVICE *d)
{
    G2dFindClock(d);
    if (!d->Clock.SetLevel) return;
    d->LastJob = KeQueryInterruptTime();
    G2dSetClockLocked(d, d->Clock.Levels - 1u);
    if (!d->ClockArmed && d->ClockTimer) {
        d->ClockArmed = TRUE;
        WdfTimerStart(d->ClockTimer, WDF_REL_TIMEOUT_IN_MS(G2D_CLOCK_IDLE_MS));
    }
}

static EVT_WDF_TIMER G2dClockTimer;
static VOID G2dClockTimer(_In_ WDFTIMER Timer)
{
    G2D_DEVICE *d = G2dDev(WdfTimerGetParentObject(Timer));
    KeWaitForSingleObject(&d->JobLock, Executive, KernelMode, FALSE, NULL);
    const ULONGLONG idle = KeQueryInterruptTime() - d->LastJob;
    const ULONGLONG limit = 10000ULL * G2D_CLOCK_IDLE_MS;
    if (!d->Clock.SetLevel) {
        d->ClockArmed = FALSE;
    } else if (idle >= limit) {
        G2dSetClockLocked(d, 0u);
        d->ClockArmed = FALSE;
    } else {
        WdfTimerStart(d->ClockTimer, -(LONGLONG)(limit - idle));
    }
    KeReleaseMutex(&d->JobLock, FALSE);
}

/* Passive, engine quiet. Back to the firmware's 300 MHz (level 1) and let go of the PEP. */
static VOID G2dDropClock(G2D_DEVICE *d)
{
    if (d->ClockTimer) (void)WdfTimerStop(d->ClockTimer, TRUE);
    KeWaitForSingleObject(&d->JobLock, Executive, KernelMode, FALSE, NULL);
    if (d->Clock.SetLevel && d->Clock.Levels > 1u) G2dSetClockLocked(d, 1u);
    if (d->Clock.Header.InterfaceDereference) d->Clock.Header.InterfaceDereference(d->Clock.Header.Context);
    if (d->ClockFile) ObDereferenceObject(d->ClockFile);
    d->ClockFile = NULL;
    RtlZeroMemory(&d->Clock, sizeof(d->Clock));
    d->ClockTried = FALSE;
    d->ClockArmed = FALSE;
    d->ClockLevel = MAXULONG;
    KeReleaseMutex(&d->JobLock, FALSE);
}

typedef struct {
    ULONGLONG Addr;
    ULONGLONG Bytes;
} G2D_RANGE;

static ULONGLONG G2dRows(ULONG pitch, ULONG rows) { return (ULONGLONG)pitch * rows; }

/*
 * Job lock held, engine idle. Readies the addresses of one job: true if
 * the engine may be started on them.
 */
static BOOLEAN G2dPrepareLocked(G2D_DEVICE *d, const G2D_RANGE *r, ULONG n)
{
    G2dClockBusyLocked(d);
    G2dFindIommu(d);
    BOOLEAN anyIova = FALSE;
    for (ULONG i = 0u; i < n; ++i) {
        if (r[i].Addr != 0u && r[i].Addr < SUNXI_IOMMU_IDENTITY_BASE) anyIova = TRUE;
    }
    if (!d->Iommu.MapIdentity) return !anyIova;
    for (ULONG i = 0u; i < n; ++i) {
        if (r[i].Addr == 0u || r[i].Bytes == 0u || r[i].Addr < SUNXI_IOMMU_IDENTITY_BASE) continue;
        if (!NT_SUCCESS(d->Iommu.MapIdentity(d->Iommu.Header.Context, r[i].Addr, r[i].Bytes))) return FALSE;
    }
    if (!d->Translating) {
        if (!NT_SUCCESS(d->Iommu.SetTranslation(d->Iommu.Header.Context, SUNXI_IOMMU_MASTER_G2D, TRUE))) {
            return !anyIova;
        }
        d->Translating = TRUE;
    }
    return TRUE;
}

BOOLEAN G2dStartFill(G2D_DEVICE *d, SUNXI_G2D_HW_IO *io, const SUNXI_G2D_FILL_DESC *x)
{
    const G2D_RANGE r[] = { { x->DstPhys, G2dRows(x->DstPitch, x->DstY + x->Height) } };
    return G2dPrepareLocked(d, r, 1u) && SunxiG2dHwStartFill(io, x);
}

BOOLEAN G2dStartBlit(G2D_DEVICE *d, SUNXI_G2D_HW_IO *io, const SUNXI_G2D_BLIT_DESC *x)
{
    const G2D_RANGE r[] = { { x->SrcPhys, G2dRows(x->SrcPitch, x->SrcY + x->Height) },
                            { x->DstPhys, G2dRows(x->DstPitch, x->DstY + x->Height) } };
    return G2dPrepareLocked(d, r, 2u) && SunxiG2dHwStartBlit(io, x);
}

BOOLEAN G2dStartRotate(G2D_DEVICE *d, SUNXI_G2D_HW_IO *io, const SUNXI_G2D_ROT_DESC *x)
{
    const ULONG side = x->SrcWidth > x->SrcHeight ? x->SrcWidth : x->SrcHeight;
    const G2D_RANGE r[] = { { x->SrcPhys, G2dRows(x->SrcPitch, x->SrcHeight) },
                            { x->DstPhys, G2dRows(x->DstPitch, side) } };
    return G2dPrepareLocked(d, r, 2u) && SunxiG2dHwStartRotate(io, x);
}

BOOLEAN G2dStartBlend(G2D_DEVICE *d, SUNXI_G2D_HW_IO *io, const SUNXI_G2D_BLEND_DESC *x)
{
    const G2D_RANGE r[] = { { x->SrcPhys, G2dRows(x->SrcPitch, x->Height) },
                            { x->BgPhys, G2dRows(x->BgPitch, x->Height) },
                            { x->DstPhys, G2dRows(x->DstPitch, x->Height) } };
    return G2dPrepareLocked(d, r, 3u) && SunxiG2dHwStartBlend(io, x);
}

BOOLEAN G2dStartScaleCsc(G2D_DEVICE *d, SUNXI_G2D_HW_IO *io, const SUNXI_G2D_SCALE_CSC_DESC *x)
{
    const G2D_RANGE r[] = { { x->SrcPhys0, G2dRows(x->SrcPitch0, x->SrcHeight) },
                            { x->SrcPhys1, G2dRows(x->SrcPitch1, x->SrcHeight) },
                            { x->DstPhys0, G2dRows(x->DstPitch0, x->DstHeight) },
                            { x->DstPhys1, G2dRows(x->DstPitch1, x->DstHeight) } };
    return G2dPrepareLocked(d, r, 4u) && SunxiG2dHwStartScaleCsc(io, x);
}

BOOLEAN G2dStartVideo(G2D_DEVICE *d, SUNXI_G2D_HW_IO *io, const SUNXI_G2D_VIDEO_DESC *x)
{
    G2D_RANGE r[6];
    const SUNXI_G2D_VIDEO_SURFACE *sf[2] = { &x->Src, &x->Dst };
    for (ULONG k = 0u; k < 2u; ++k) {
        for (ULONG i = 0u; i < 3u; ++i) {
            r[k * 3u + i].Addr = sf[k]->Phys[i];
            r[k * 3u + i].Bytes = G2dRows(sf[k]->Pitch[i], sf[k]->Height);
        }
    }
    return G2dPrepareLocked(d, r, 6u) && SunxiG2dHwStartVideo(io, x);
}

static EVT_WDF_DEVICE_PREPARE_HARDWARE G2dPrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE G2dRelease;

static NTSTATUS G2dPrepare(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Raw);
    G2D_DEVICE *d = G2dDev(Device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR mem = SunxiResource(Translated, CmResourceTypeMemory, 0, 0);
    if (!mem || mem->u.Memory.Length < SUNXI_G2D_MIN_MMIO_BYTES) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    d->Regs = (PUCHAR)MmMapIoSpaceEx(mem->u.Memory.Start, mem->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
    if (!d->Regs) return STATUS_INSUFFICIENT_RESOURCES;
    d->RegBytes = mem->u.Memory.Length;

    WDF_DMA_ENABLER_CONFIG dmaCfg;
    WDF_DMA_ENABLER_CONFIG_INIT(&dmaCfg, WdfDmaProfilePacket, G2D_DMA_POOL_BYTES);
    NTSTATUS status = WdfDmaEnablerCreate(Device, &dmaCfg, WDF_NO_OBJECT_ATTRIBUTES, &d->DmaEnabler);
    if (!NT_SUCCESS(status)) {
        MmUnmapIoSpace(d->Regs, d->RegBytes);
        d->Regs = NULL;
        return status;
    }
    /* The staging buffer comes with the first copy-in ioctl (G2dEnsureStaging). */
    d->DmaVa = NULL;
    d->DmaPa.QuadPart = 0;

    SUNXI_G2D_HW_IO io = MakeG2dIo(d);
    SunxiG2dHwResetAll(&io);
    d->IpVersion = SunxiG2dHwReadVersion(&io);
    d->HardwareActive = TRUE;
    d->Faulted = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS G2dRelease(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Translated);
    G2D_DEVICE *d = G2dDev(Device);
    d->HardwareActive = FALSE;
    if (d->Regs) {
        SUNXI_G2D_HW_IO io = MakeG2dIo(d);
        SunxiG2dHwQuiesce(&io);
        MmUnmapIoSpace(d->Regs, d->RegBytes);
        d->Regs = NULL;
    }
    G2dDropIommu(d);            /* the engine is quiet: back to physical addresses */
    G2dDropClock(d);            /* and to the firmware's clock */
    if (d->CommonBuf) { WdfObjectDelete(d->CommonBuf); d->CommonBuf = NULL; }
    if (d->DmaEnabler) { WdfObjectDelete(d->DmaEnabler); d->DmaEnabler = NULL; }
    d->DmaVa = NULL;
    return STATUS_SUCCESS;
}

/* --- Option B: Direct Kernel-Mode Zero-Copy Interface for sunxi_gpu --- */
static NTSTATUS G2dIfaceQueryCaps(_In_ PVOID Context, _Out_ SUNXI_G2D_CAPS *OutCaps)
{
    G2D_DEVICE *d = (G2D_DEVICE *)Context;
    if (!d || !OutCaps) return STATUS_INVALID_PARAMETER;
    if (!d->HardwareActive || d->Faulted) return STATUS_DEVICE_NOT_READY;
    RtlZeroMemory(OutCaps, sizeof(*OutCaps));
    OutCaps->Size = sizeof(*OutCaps);
    OutCaps->Version = SUNXI_G2D_INTERFACE_VERSION;
    OutCaps->IpVersion = d->IpVersion;
    OutCaps->MaxWidth = SUNXI_G2D_MAX_DIM;
    OutCaps->MaxHeight = SUNXI_G2D_MAX_DIM;
    OutCaps->MaxRotDim = SUNXI_G2D_MAX_ROT_DIM;
    OutCaps->Capabilities = SUNXI_G2D_CAP_FILL | SUNXI_G2D_CAP_BLIT | SUNXI_G2D_CAP_ROTATE |
                            SUNXI_G2D_CAP_BLEND | SUNXI_G2D_CAP_SCALE_CSC | SUNXI_G2D_CAP_VIDEO;
    return STATUS_SUCCESS;
}

static NTSTATUS G2dIfaceSubmitFillPhys(_In_ PVOID Context, _In_ const SUNXI_G2D_FILL_DESC *Desc)
{
    G2D_DEVICE *d = (G2D_DEVICE *)Context;
    if (!d || !Desc) return STATUS_INVALID_PARAMETER;
    if (!d->HardwareActive || d->Faulted) return STATUS_DEVICE_NOT_READY;

    KeWaitForSingleObject(&d->JobLock, Executive, KernelMode, FALSE, NULL);
    InterlockedExchange(&d->CompletedMask, 0);
    KeClearEvent(&d->DoneEvent);
    SUNXI_G2D_HW_IO io = MakeG2dIo(d);
    NTSTATUS st = G2dStartFill(d, &io, Desc) ? G2dWaitCompletion(d, 1u) : STATUS_INVALID_PARAMETER;
    KeReleaseMutex(&d->JobLock, FALSE);
    return st;
}

static NTSTATUS G2dIfaceSubmitBlitPhys(_In_ PVOID Context, _In_ const SUNXI_G2D_BLIT_DESC *Desc)
{
    G2D_DEVICE *d = (G2D_DEVICE *)Context;
    if (!d || !Desc) return STATUS_INVALID_PARAMETER;
    if (!d->HardwareActive || d->Faulted) return STATUS_DEVICE_NOT_READY;

    KeWaitForSingleObject(&d->JobLock, Executive, KernelMode, FALSE, NULL);
    InterlockedExchange(&d->CompletedMask, 0);
    KeClearEvent(&d->DoneEvent);
    SUNXI_G2D_HW_IO io = MakeG2dIo(d);
    NTSTATUS st = G2dStartBlit(d, &io, Desc) ? G2dWaitCompletion(d, 1u) : STATUS_INVALID_PARAMETER;
    KeReleaseMutex(&d->JobLock, FALSE);
    return st;
}

static NTSTATUS G2dIfaceSubmitRotatePhys(_In_ PVOID Context, _In_ const SUNXI_G2D_ROT_DESC *Desc)
{
    G2D_DEVICE *d = (G2D_DEVICE *)Context;
    if (!d || !Desc) return STATUS_INVALID_PARAMETER;
    if (!d->HardwareActive || d->Faulted) return STATUS_DEVICE_NOT_READY;

    KeWaitForSingleObject(&d->JobLock, Executive, KernelMode, FALSE, NULL);
    InterlockedExchange(&d->CompletedMask, 0);
    KeClearEvent(&d->DoneEvent);
    SUNXI_G2D_HW_IO io = MakeG2dIo(d);
    NTSTATUS st = G2dStartRotate(d, &io, Desc) ? G2dWaitCompletion(d, 2u) : STATUS_INVALID_PARAMETER;
    KeReleaseMutex(&d->JobLock, FALSE);
    return st;
}

static NTSTATUS G2dIfaceSubmitBlendPhys(_In_ PVOID Context, _In_ const SUNXI_G2D_BLEND_DESC *Desc)
{
    G2D_DEVICE *d = (G2D_DEVICE *)Context;
    if (!d || !Desc) return STATUS_INVALID_PARAMETER;
    if (!d->HardwareActive || d->Faulted) return STATUS_DEVICE_NOT_READY;

    KeWaitForSingleObject(&d->JobLock, Executive, KernelMode, FALSE, NULL);
    InterlockedExchange(&d->CompletedMask, 0);
    KeClearEvent(&d->DoneEvent);
    SUNXI_G2D_HW_IO io = MakeG2dIo(d);
    NTSTATUS st = G2dStartBlend(d, &io, Desc) ? G2dWaitCompletion(d, 1u) : STATUS_INVALID_PARAMETER;
    KeReleaseMutex(&d->JobLock, FALSE);
    return st;
}

static NTSTATUS G2dIfaceSubmitScaleCscPhys(_In_ PVOID Context, _In_ const SUNXI_G2D_SCALE_CSC_DESC *Desc)
{
    G2D_DEVICE *d = (G2D_DEVICE *)Context;
    if (!d || !Desc) return STATUS_INVALID_PARAMETER;
    if (!d->HardwareActive || d->Faulted) return STATUS_DEVICE_NOT_READY;

    KeWaitForSingleObject(&d->JobLock, Executive, KernelMode, FALSE, NULL);
    InterlockedExchange(&d->CompletedMask, 0);
    KeClearEvent(&d->DoneEvent);
    SUNXI_G2D_HW_IO io = MakeG2dIo(d);
    NTSTATUS st = G2dStartScaleCsc(d, &io, Desc) ? G2dWaitCompletion(d, 1u) : STATUS_INVALID_PARAMETER;
    KeReleaseMutex(&d->JobLock, FALSE);
    return st;
}

static NTSTATUS G2dIfaceSubmitVideoPhys(_In_ PVOID Context, _In_ const SUNXI_G2D_VIDEO_DESC *Desc)
{
    G2D_DEVICE *d = (G2D_DEVICE *)Context;
    if (!d || !Desc) return STATUS_INVALID_PARAMETER;
    if (!d->HardwareActive || d->Faulted) return STATUS_DEVICE_NOT_READY;

    KeWaitForSingleObject(&d->JobLock, Executive, KernelMode, FALSE, NULL);
    InterlockedExchange(&d->CompletedMask, 0);
    KeClearEvent(&d->DoneEvent);
    SUNXI_G2D_HW_IO io = MakeG2dIo(d);
    NTSTATUS st = G2dStartVideo(d, &io, Desc) ? G2dWaitCompletion(d, 1u) : STATUS_INVALID_PARAMETER;
    KeReleaseMutex(&d->JobLock, FALSE);
    return st;
}

static EVT_WDF_DEVICE_D0_EXIT G2dD0Exit;
static NTSTATUS G2dD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Target)
{
    UNREFERENCED_PARAMETER(Target);
    G2D_DEVICE *d = G2dDev(Device);
    if (d && d->Regs) {
        SUNXI_G2D_HW_IO io = MakeG2dIo(d);
        SunxiG2dHwQuiesce(&io);
    }
    return STATUS_SUCCESS;
}

static EVT_WDF_DRIVER_DEVICE_ADD G2dAdd;
static EVT_WDF_DRIVER_UNLOAD G2dUnload;

static NTSTATUS G2dAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT Init)
{
    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = G2dPrepare;
    pnp.EvtDeviceReleaseHardware = G2dRelease;
    pnp.EvtDeviceD0Exit = G2dD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, G2D_DEVICE);
    WDFDEVICE device = NULL;
    NTSTATUS status = WdfDeviceCreate(&Init, &attr, &device);
    if (!NT_SUCCESS(status)) return status;

    G2D_DEVICE *d = G2dDev(device);
    RtlZeroMemory(d, sizeof(*d));
    d->Device = device;
    KeInitializeMutex(&d->JobLock, 0);
    KeInitializeEvent(&d->DoneEvent, SynchronizationEvent, FALSE);
    d->ClockLevel = MAXULONG;

    /* The clock governor's idle timer: one-shot, at passive level (it takes the job lock). */
    WDF_TIMER_CONFIG tcfg;
    WDF_TIMER_CONFIG_INIT(&tcfg, G2dClockTimer);
    tcfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES tattr;
    WDF_OBJECT_ATTRIBUTES_INIT(&tattr);
    tattr.ParentObject = device;
    tattr.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&tcfg, &tattr, &d->ClockTimer);
    if (!NT_SUCCESS(status)) d->ClockTimer = NULL;   /* no governor: the clock stays at the top level once raised */

    WDF_INTERRUPT_CONFIG icfg;
    WDF_INTERRUPT_CONFIG_INIT(&icfg, G2dIsr, G2dDpc);
    status = WdfInterruptCreate(device, &icfg, WDF_NO_OBJECT_ATTRIBUTES, &d->Interrupt);
    if (!NT_SUCCESS(status)) return status;

    WDF_IO_QUEUE_CONFIG qcfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoDeviceControl = G2dIoDeviceControl;
    status = WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) return status;

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_SUNXI_G2D, NULL);
    if (!NT_SUCCESS(status)) return status;

    SUNXI_G2D_INTERFACE iface;
    RtlZeroMemory(&iface, sizeof(iface));
    iface.Header.Size = sizeof(iface);
    iface.Header.Version = SUNXI_G2D_INTERFACE_VERSION;
    iface.Header.Context = d;
    iface.Header.InterfaceReference = WdfDeviceInterfaceReferenceNoOp;
    iface.Header.InterfaceDereference = WdfDeviceInterfaceDereferenceNoOp;
    iface.QueryCaps = G2dIfaceQueryCaps;
    iface.SubmitFillPhys = G2dIfaceSubmitFillPhys;
    iface.SubmitBlitPhys = G2dIfaceSubmitBlitPhys;
    iface.SubmitRotatePhys = G2dIfaceSubmitRotatePhys;
    iface.SubmitBlendPhys = G2dIfaceSubmitBlendPhys;
    iface.SubmitScaleCscPhys = G2dIfaceSubmitScaleCscPhys;

    WDF_QUERY_INTERFACE_CONFIG qiCfg;
    WDF_QUERY_INTERFACE_CONFIG_INIT(&qiCfg, (PINTERFACE)&iface, &GUID_SUNXI_G2D_INTERFACE, NULL);
    status = WdfDeviceAddQueryInterface(device, &qiCfg);
    if (!NT_SUCCESS(status)) return status;

    /* Interface 2 = interface 1 + the video path, under its own GUID. */
    SUNXI_G2D_INTERFACE2 iface2;
    RtlZeroMemory(&iface2, sizeof(iface2));
    iface2.Header.Size = sizeof(iface2);
    iface2.Header.Version = SUNXI_G2D_INTERFACE2_VERSION;
    iface2.Header.Context = d;
    iface2.Header.InterfaceReference = WdfDeviceInterfaceReferenceNoOp;
    iface2.Header.InterfaceDereference = WdfDeviceInterfaceDereferenceNoOp;
    iface2.QueryCaps = G2dIfaceQueryCaps;
    iface2.SubmitFillPhys = G2dIfaceSubmitFillPhys;
    iface2.SubmitBlitPhys = G2dIfaceSubmitBlitPhys;
    iface2.SubmitRotatePhys = G2dIfaceSubmitRotatePhys;
    iface2.SubmitBlendPhys = G2dIfaceSubmitBlendPhys;
    iface2.SubmitScaleCscPhys = G2dIfaceSubmitScaleCscPhys;
    iface2.SubmitVideoPhys = G2dIfaceSubmitVideoPhys;
    WDF_QUERY_INTERFACE_CONFIG qiCfg2;
    WDF_QUERY_INTERFACE_CONFIG_INIT(&qiCfg2, (PINTERFACE)&iface2, &GUID_SUNXI_G2D_INTERFACE2, NULL);
    status = WdfDeviceAddQueryInterface(device, &qiCfg2);
    if (!NT_SUCCESS(status)) return status;

    return WdfDeviceCreateDeviceInterface(device, &GUID_SUNXI_G2D_INTERFACE, NULL);
}

static VOID G2dUnload(_In_ WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    SunxiLogUnregister();
}

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    NTSTATUS status = SunxiLogRegister();
    if (!NT_SUCCESS(status)) return status;

    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, G2dAdd);
    cfg.EvtDriverUnload = G2dUnload;
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) SunxiLogUnregister();
    return status;
}
