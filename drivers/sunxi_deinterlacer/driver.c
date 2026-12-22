/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sunxi_deinterlacer: KMDF driver of the A733 de-interlacer (DI 3.x) at ACPI\RADXA940.
 *
 * Firmware (edk2-sunxi AcpiDtDxe, PcdSunxiDeinterlacer) releases the DI reset, opens
 * its bus gate and clocks it at 300 MHz; the DE_SYS power domain it sits in
 * is the display engine's and stays on. This driver therefore has no clock,
 * reset or power control, like sunxi_g2d. It maps the registers, takes the
 * finish interrupt, holds per-stream history (motion-flag buffers, TNR
 * gain, VOF line buffers), and runs one job at a time:
 *   - GUID_SUNXI_DEINTERLACER_INTERFACE (sunxi_deinterlacer_interface.h): the kernel interface
 *     for sunxi_gpu, frames named by device address;
 *   - IOCTL_SUNXI_DEINTERLACER_* (sunxi_deinterlacer_ioctl.h): copy-in test path.
 * IOMMU: when sunxi_iommu is there (Parameters\UseIommu not 0), master 9
 * (DI) translates and physical addresses are mapped at themselves per job,
 * as sunxi_g2d does for master 10. DI sits in DE_SYS, which is powered
 * whenever Windows runs the display, so its micro TLB registers are safe to
 * touch (instance 1, as G2D and VE_DEC).
 */
#include <ntddk.h>
#include <initguid.h>
#include <wdf.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "deinterlacer_hw.h"
#include "deinterlacer_validate.h"
#include "sunxi_deinterlacer_ioctl.h"
#include "sunxi_deinterlacer_interface.h"
#include "../sunxi_iommu/sunxi_iommu_interface.h"

/* sunxi_iommu_interface.h names it from 2026-12-13 on; a tree with an older header still builds. */
#ifndef SUNXI_IOMMU_MASTER_DI
#define SUNXI_IOMMU_MASTER_DI 9u
#endif

#define DI_JOB_TIMEOUT_MS   1000LL
#define DI_DMA_MAX_BYTES    (16u * 1024u * 1024u)
#define DI_POOL_TAG         'iDxS'

C_ASSERT(sizeof(SUNXI_DEINTERLACER_HW_STATS) == 24u * sizeof(ULONG));

typedef struct _DI_STREAM {
    LIST_ENTRY Link;
    ULONG_PTR Id;
    ULONG Width;
    ULONG Height;
    WDFCOMMONBUFFER MdBuf[2];
    PVOID MdVa[2];
    ULONGLONG MdPa[2];
    ULONGLONG MdBytes;
    ULONG MdPitch;
    ULONG MdDir;            /* MdBuf[MdDir] holds the flags of the last job */
    ULONGLONG Sequence;     /* jobs since the history started */
    ULONGLONG Total;
    ULONG CfgMode;          /* configuration the history belongs to */
    ULONG CfgFlags;
    ULONG TnrLevel;
    ULONG TnrGain;
    BOOLEAN HaveStats;
    BOOLEAN VofValid;
    uint32_t VofSel;
    SUNXI_DEINTERLACER_HW_STATS LastStats;
    uint32_t Vof[SUNXI_DEINTERLACER_VOF_BUF_BYTES / 4u];
} DI_STREAM;

typedef struct _DI_DEVICE {
    WDFDEVICE Device;
    WDFINTERRUPT Interrupt;
    WDFDMAENABLER DmaEnabler;
    PUCHAR Regs;
    SIZE_T RegBytes;
    ULONG IpVersion;
    ULONG Functions;
    KMUTEX JobLock;         /* the engine, the stream list, the IOMMU state */
    KEVENT DoneEvent;
    volatile LONG Finished;
    volatile LONG LastStatus;
    volatile LONG JobsCompleted;
    volatile LONG Timeouts;
    BOOLEAN HardwareActive;
    BOOLEAN Faulted;
    LIST_ENTRY Streams;
    ULONG_PTR NextStreamId;
    DI_STREAM *Loaded;      /* stream whose fixed settings (and VOF buffers) are in the engine */

    SUNXI_IOMMU_INTERFACE Iommu;
    PFILE_OBJECT IommuFile;
    BOOLEAN IommuTried;
    BOOLEAN Translating;
} DI_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DI_DEVICE, DiDev)

typedef struct _DI_FILE {
    ULONG_PTR Stream;
} DI_FILE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DI_FILE, DiFile)

/* ---- register access ------------------------------------------------------------- */

static uint32_t DiRead32(void *ctx, uint32_t off)
{
    DI_DEVICE *d = (DI_DEVICE *)ctx;
    if (!d || !d->Regs || (SIZE_T)off + 4u > d->RegBytes) return 0u;
    return READ_REGISTER_ULONG((volatile ULONG *)(d->Regs + off));
}

static void DiWrite32(void *ctx, uint32_t off, uint32_t val)
{
    DI_DEVICE *d = (DI_DEVICE *)ctx;
    if (!d || !d->Regs || (SIZE_T)off + 4u > d->RegBytes) return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(d->Regs + off), val);
}

static void DiStall(void *ctx, uint32_t us)
{
    UNREFERENCED_PARAMETER(ctx);
    KeStallExecutionProcessor(us);
}

static SUNXI_DEINTERLACER_HW_IO MakeIo(DI_DEVICE *d)
{
    SUNXI_DEINTERLACER_HW_IO io = { d, DiRead32, DiWrite32, DiStall };
    return io;
}

/* ---- interrupt --------------------------------------------------------------------- */

static EVT_WDF_INTERRUPT_ISR DiIsr;
static EVT_WDF_INTERRUPT_DPC DiDpc;

static BOOLEAN DiIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);
    DI_DEVICE *d = DiDev(WdfInterruptGetDevice(Interrupt));
    if (!d || !d->Regs) return FALSE;

    SUNXI_DEINTERLACER_HW_IO io = MakeIo(d);
    const uint32_t raw = DiRead32(d, SUNXI_DEINTERLACER_STATUS);
    if (SunxiDeinterlacerHwAckIrq(&io) == 0u) return FALSE;
    InterlockedExchange(&d->LastStatus, (LONG)raw);
    InterlockedExchange(&d->Finished, 1);
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

static VOID DiDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    UNREFERENCED_PARAMETER(Interrupt);
    DI_DEVICE *d = DiDev(AssociatedObject);
    if (d) KeSetEvent(&d->DoneEvent, IO_NO_INCREMENT, FALSE);
}

/* Job lock held, job started. */
static NTSTATUS DiWaitLocked(DI_DEVICE *d)
{
    LARGE_INTEGER timeout;
    timeout.QuadPart = -10000LL * DI_JOB_TIMEOUT_MS;
    const NTSTATUS st = KeWaitForSingleObject(&d->DoneEvent, Executive, KernelMode, FALSE, &timeout);
    if (st == STATUS_TIMEOUT || InterlockedCompareExchange(&d->Finished, 0, 0) == 0) {
        const LONG n = InterlockedIncrement(&d->Timeouts);
        SUNXI_DEINTERLACER_HW_IO io = MakeIo(d);
        const ULONG status = DiRead32(d, SUNXI_DEINTERLACER_STATUS);
        SunxiDeinterlacerHwQuiesce(&io);          /* the reset clears every setting: reload the next stream */
        d->Loaded = NULL;
        TraceLoggingWrite(SunxiTrace, "SunxiDeinterlacerTimeout", TraceLoggingHexUInt32(status, "Status"),
            TraceLoggingLong(n, "Timeouts"));
        return STATUS_IO_TIMEOUT;
    }
    InterlockedIncrement(&d->JobsCompleted);
    return STATUS_SUCCESS;
}

/* ---- IOMMU (as sunxi_g2d, master 9) -------------------------------------------------- */

static ULONG DiReadParameter(PCWSTR valueName, ULONG fallback)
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

/* Passive, job lock held. Finds sunxi_iommu's interface once per start. */
static VOID DiFindIommuLocked(DI_DEVICE *d)
{
    if (d->IommuTried) return;
    d->IommuTried = TRUE;
    if (DiReadParameter(L"UseIommu", 1u) == 0u) return;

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
        /* The engine is idle here; a sunxi_iommu that left the hardware off answers STATUS_DEVICE_NOT_READY. */
        status = iface.SetTranslation(iface.Header.Context, SUNXI_IOMMU_MASTER_DI, FALSE);
    } else if (NT_SUCCESS(status)) {
        status = STATUS_NOT_SUPPORTED;
    }
    if (!NT_SUCCESS(status)) {
        if (iface.Header.InterfaceDereference) iface.Header.InterfaceDereference(iface.Header.Context);
        ObDereferenceObject(file);
        TraceLoggingWrite(SunxiTrace, "SunxiDeinterlacerIommu", TraceLoggingString("not used", "State"),
            TraceLoggingNTStatus(status, "Status"));
        return;
    }
    d->Iommu = iface;
    d->IommuFile = file;
    TraceLoggingWrite(SunxiTrace, "SunxiDeinterlacerIommu", TraceLoggingString("found", "State"));
}

/* Passive, engine quiet. */
static VOID DiDropIommu(DI_DEVICE *d)
{
    if (d->Translating && d->Iommu.SetTranslation) {
        (void)d->Iommu.SetTranslation(d->Iommu.Header.Context, SUNXI_IOMMU_MASTER_DI, FALSE);
    }
    d->Translating = FALSE;
    if (d->Iommu.Header.InterfaceDereference) d->Iommu.Header.InterfaceDereference(d->Iommu.Header.Context);
    if (d->IommuFile) ObDereferenceObject(d->IommuFile);
    d->IommuFile = NULL;
    RtlZeroMemory(&d->Iommu, sizeof(d->Iommu));
    d->IommuTried = FALSE;
}

/*
 * Job lock held, engine idle. Readies the address spaces of one job:
 * without the IOMMU only physical DRAM addresses; with it, translation on
 * and every physical range mapped at itself.
 */
static NTSTATUS DiPrepareAddressesLocked(DI_DEVICE *d, const SUNXI_DEINTERLACER_RANGE *r, ULONG n)
{
    BOOLEAN anyIova = FALSE;
    DiFindIommuLocked(d);
    for (ULONG i = 0u; i < n; ++i) {
        if (r[i].Bytes != 0u && r[i].Start < SUNXI_IOMMU_IDENTITY_BASE) anyIova = TRUE;
    }
    if (!d->Iommu.MapIdentity) return anyIova ? STATUS_NOT_SUPPORTED : STATUS_SUCCESS;
    for (ULONG i = 0u; i < n; ++i) {
        if (r[i].Bytes == 0u || r[i].Start < SUNXI_IOMMU_IDENTITY_BASE) continue;
        if (!NT_SUCCESS(d->Iommu.MapIdentity(d->Iommu.Header.Context, r[i].Start, r[i].Bytes))) {
            return STATUS_NOT_SUPPORTED;
        }
    }
    if (!d->Translating) {
        if (!NT_SUCCESS(d->Iommu.SetTranslation(d->Iommu.Header.Context, SUNXI_IOMMU_MASTER_DI, TRUE))) {
            return anyIova ? STATUS_NOT_SUPPORTED : STATUS_SUCCESS;
        }
        d->Translating = TRUE;
        TraceLoggingWrite(SunxiTrace, "SunxiDeinterlacerIommu", TraceLoggingString("translating", "State"));
    }
    return STATUS_SUCCESS;
}

/* ---- streams ------------------------------------------------------------------------- */

static DI_STREAM *DiFindStreamLocked(DI_DEVICE *d, ULONG_PTR id)
{
    for (PLIST_ENTRY e = d->Streams.Flink; e != &d->Streams; e = e->Flink) {
        DI_STREAM *s = CONTAINING_RECORD(e, DI_STREAM, Link);
        if (s->Id == id) return s;
    }
    return NULL;
}

static VOID DiFreeStreamLocked(DI_DEVICE *d, DI_STREAM *s)
{
    RemoveEntryList(&s->Link);
    if (d->Loaded == s) d->Loaded = NULL;
    for (ULONG i = 0u; i < 2u; ++i) {
        if (s->MdBuf[i]) WdfObjectDelete(s->MdBuf[i]);
        s->MdBuf[i] = NULL;
    }
    ExFreePoolWithTag(s, DI_POOL_TAG);
}

static BOOLEAN DiSizeOk(ULONG w, ULONG h)
{
    return w >= SUNXI_DEINTERLACER_MIN_WIDTH && w <= SUNXI_DEINTERLACER_MAX_WIDTH && h >= SUNXI_DEINTERLACER_MIN_HEIGHT &&
           h <= SUNXI_DEINTERLACER_MAX_HEIGHT && (w % SUNXI_DEINTERLACER_SIZE_ALIGN) == 0u && (h % SUNXI_DEINTERLACER_SIZE_ALIGN) == 0u;
}

/* JobLock is held. A failed upgrade to TNR-only must leave both old
 * buffers and the stream's previous motion history intact. */
static NTSTATUS DiEnsureMotionLocked(DI_DEVICE *d, DI_STREAM *s, ULONG mode)
{
    const ULONGLONG bytes = SunxiDeinterlacerHwMdBytes(s->Width, s->Height, mode);
    if (s->MdBytes >= bytes) return STATUS_SUCCESS;
    WDFCOMMONBUFFER fresh[2] = { NULL, NULL };
    for (ULONG i = 0; i < 2; ++i) {
        NTSTATUS status = WdfCommonBufferCreate(d->DmaEnabler, (size_t)bytes, WDF_NO_OBJECT_ATTRIBUTES, &fresh[i]);
        if (!NT_SUCCESS(status)) {
            if (i) WdfObjectDelete(fresh[0]);
            TraceLoggingWrite(SunxiTrace, "SunxiDeinterlacerMdFailed",
                TraceLoggingULong(s->Width, "Width"), TraceLoggingULong(s->Height, "Height"),
                TraceLoggingULong(mode, "Mode"), TraceLoggingUInt64(bytes, "BytesPerBuffer"),
                TraceLoggingULong(i, "Index"), TraceLoggingNTStatus(status, "Status"));
            return status;
        }
    }
    for (ULONG i = 0; i < 2; ++i) {
        if (s->MdBuf[i]) WdfObjectDelete(s->MdBuf[i]);
        s->MdBuf[i] = fresh[i];
        s->MdVa[i] = WdfCommonBufferGetAlignedVirtualAddress(fresh[i]);
        s->MdPa[i] = (ULONGLONG)WdfCommonBufferGetAlignedLogicalAddress(fresh[i]).QuadPart;
    }
    s->MdBytes = bytes;
    s->Sequence = 0;  /* DiProcessInternal clears both buffers before use. */
    TraceLoggingWrite(SunxiTrace, "SunxiDeinterlacerMdAllocated", TraceLoggingULong(mode, "Mode"),
        TraceLoggingULong(s->Width, "Width"), TraceLoggingULong(s->Height, "Height"),
        TraceLoggingUInt64(bytes, "BytesPerBuffer"));
    return STATUS_SUCCESS;
}

static NTSTATUS DiOpenStreamInternal(DI_DEVICE *d, ULONG width, ULONG height, ULONG_PTR *id)
{
    if (!DiSizeOk(width, height)) return STATUS_INVALID_PARAMETER;
    DI_STREAM *s = (DI_STREAM *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(DI_STREAM), DI_POOL_TAG);
    if (!s) return STATUS_INSUFFICIENT_RESOURCES;
    s->Width = width;
    s->Height = height;
    s->MdPitch = SunxiDeinterlacerHwMdPitch(width);

    KeWaitForSingleObject(&d->JobLock, Executive, KernelMode, FALSE, NULL);
    NTSTATUS status = (d->HardwareActive && d->DmaEnabler) ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
    if (!NT_SUCCESS(status)) {
        KeReleaseMutex(&d->JobLock, FALSE);
        ExFreePoolWithTag(s, DI_POOL_TAG);
        TraceLoggingWrite(SunxiTrace, "SunxiDeinterlacerStream", TraceLoggingString("open failed", "State"),
            TraceLoggingULong(width, "Width"), TraceLoggingULong(height, "Height"),
            TraceLoggingNTStatus(status, "Status"));
        return status;
    }
    s->Id = ++d->NextStreamId;
    InsertTailList(&d->Streams, &s->Link);
    *id = s->Id;
    KeReleaseMutex(&d->JobLock, FALSE);
    TraceLoggingWrite(SunxiTrace, "SunxiDeinterlacerStream", TraceLoggingString("open", "State"),
        TraceLoggingULong(width, "Width"), TraceLoggingULong(height, "Height"));
    return STATUS_SUCCESS;
}

static VOID DiCloseStreamInternal(DI_DEVICE *d, ULONG_PTR id)
{
    KeWaitForSingleObject(&d->JobLock, Executive, KernelMode, FALSE, NULL);
    DI_STREAM *s = DiFindStreamLocked(d, id);
    if (s) DiFreeStreamLocked(d, s);
    KeReleaseMutex(&d->JobLock, FALSE);
}

static ULONG DiCollectRanges(const SUNXI_DEINTERLACER_PROCESS_DESC *desc, const DI_STREAM *s, BOOLEAN md, SUNXI_DEINTERLACER_RANGE *r)
{
    const SUNXI_DEINTERLACER_SURFACE *all[6] = { &desc->Previous, &desc->Current, &desc->Next,
                                       &desc->Output[0], &desc->Output[1], &desc->TnrOutput };
    ULONG n = 0u;
    for (ULONG i = 0u; i < 6u; ++i) {
        if (all[i]->Format == SunxiDeinterlacerFmtNone) continue;
        n += SunxiDeinterlacerSurfaceRanges(all[i], desc->Width, desc->Height, &r[n]);
    }
    if (md) {
        r[n].Start = s->MdPa[0];
        r[n++].Bytes = s->MdBytes;
        r[n].Start = s->MdPa[1];
        r[n++].Bytes = s->MdBytes;
    }
    return n;
}

#define DI_HISTORY_FLAGS (SUNXI_DEINTERLACER_FLAG_TWO_OUTPUTS | SUNXI_DEINTERLACER_FLAG_TNR | SUNXI_DEINTERLACER_FLAG_TNR_FIXED | SUNXI_DEINTERLACER_FLAG_FILM_MODE)

static NTSTATUS DiProcessInternal(DI_DEVICE *d, ULONG_PTR id, const SUNXI_DEINTERLACER_PROCESS_DESC *desc,
                                  SUNXI_DEINTERLACER_PROCESS_RESULT *res)
{
    KeWaitForSingleObject(&d->JobLock, Executive, KernelMode, FALSE, NULL);
    NTSTATUS status = STATUS_SUCCESS;
    DI_STREAM *s = NULL;

    if (!d->HardwareActive || d->Faulted || !d->Regs) {
        status = STATUS_DEVICE_NOT_READY;
        goto out;
    }
    s = DiFindStreamLocked(d, id);
    if (!s) {
        status = STATUS_INVALID_HANDLE;
        goto out;
    }
    res->Check = SunxiDeinterlacerValidate(desc);
    if (res->Check == SunxiDeinterlacerCheckOk && (desc->Width != s->Width || desc->Height != s->Height)) {
        res->Check = SunxiDeinterlacerCheckDimensions;
    }
    if (res->Check != SunxiDeinterlacerCheckOk) goto out;

    const uint32_t mode = SunxiDeinterlacerHwModeOf(desc);
    const BOOLEAN md = SunxiDeinterlacerHwMdBytes(s->Width, s->Height, mode) != 0;
    if (md) {
        status = DiEnsureMotionLocked(d, s, mode);
        if (!NT_SUCCESS(status)) goto out;
    }
    const ULONG cfg = desc->Flags & DI_HISTORY_FLAGS;
    const BOOLEAN tnr = (desc->Flags & SUNXI_DEINTERLACER_FLAG_TNR) != 0u || mode == SunxiDeinterlacerHwTnrOnly;
    uint32_t low, high;
    SunxiDeinterlacerHwTnrBounds(desc->TnrLevel, &low, &high);

    /* A new configuration, or the caller says so: the history starts again. */
    if ((desc->Flags & SUNXI_DEINTERLACER_FLAG_RESET_HISTORY) || s->Sequence == 0u || s->CfgMode != mode ||
        s->CfgFlags != cfg || s->TnrLevel != desc->TnrLevel) {
        if (md) {
            for (ULONG i = 0u; i < 2u; ++i) RtlZeroMemory(s->MdVa[i], (SIZE_T)s->MdBytes);
        }
        s->MdDir = 0u;
        s->Sequence = 0u;
        s->HaveStats = FALSE;
        s->VofValid = FALSE;
        s->CfgMode = mode;
        s->CfgFlags = cfg;
        s->TnrLevel = desc->TnrLevel;
        s->TnrGain = high;
        if (d->Loaded == s) d->Loaded = NULL;
    }

    /* TNR strength: the level's upper bound fixed, or the adaptive gain from the last job [A:1802-1860]. */
    uint32_t strength = 0u;
    if (tnr) {
        if (desc->Flags & SUNXI_DEINTERLACER_FLAG_TNR_FIXED) {
            strength = high;
        } else {
            if (s->HaveStats) s->TnrGain = SunxiDeinterlacerHwTnrNextGain(&s->LastStats, s->TnrGain, s->Width, s->Height, s->TnrLevel);
            strength = s->TnrGain;
        }
    }

    SUNXI_DEINTERLACER_HW_JOB job;
    SunxiDeinterlacerBuildJob(desc, s->MdPa[s->MdDir], s->MdPa[s->MdDir ^ 1u], s->MdPitch, strength, &job);

    SUNXI_DEINTERLACER_RANGE ranges[6u * 3u + 2u];
    const ULONG n = DiCollectRanges(desc, s, md, ranges);
    status = DiPrepareAddressesLocked(d, ranges, n);
    if (!NT_SUCCESS(status)) goto out;

    SUNXI_DEINTERLACER_HW_IO io = MakeIo(d);
    if (d->Loaded != s) {
        /* Another stream ran (or none): its VOF line buffers out, ours back in [C:840-863]. */
        DI_STREAM *prev = d->Loaded;
        if (prev && prev->CfgMode == SunxiDeinterlacerHwMotion2 && prev->Sequence != 0u) {
            SunxiDeinterlacerHwSaveVof(&io, prev->Vof, &prev->VofSel);
            prev->VofValid = TRUE;
        }
        SunxiDeinterlacerHwApplyFixed(&io, &job);
        if (s->VofValid && mode == SunxiDeinterlacerHwMotion2) SunxiDeinterlacerHwRestoreVof(&io, s->Vof, s->VofSel);
        d->Loaded = s;
    }
    SunxiDeinterlacerHwApplyJob(&io, &job);

    InterlockedExchange(&d->Finished, 0);
    InterlockedExchange(&d->LastStatus, 0);
    KeClearEvent(&d->DoneEvent);
    LARGE_INTEGER frequency;
    const LARGE_INTEGER t0 = KeQueryPerformanceCounter(&frequency);
    KeMemoryBarrier();
    SunxiDeinterlacerHwStart(&io);
    status = DiWaitLocked(d);
    const LARGE_INTEGER t1 = KeQueryPerformanceCounter(NULL);
    res->IrqStatus = (ULONG)InterlockedCompareExchange(&d->LastStatus, 0, 0);
    res->ElapsedUs = (ULONG)((t1.QuadPart - t0.QuadPart) * 1000000LL / frequency.QuadPart);
    if (!NT_SUCCESS(status)) {
        s->Sequence = 0u;           /* the flags it left are not to be trusted */
        goto out;
    }
    SunxiDeinterlacerHwReadStats(&io, &s->LastStats);
    s->HaveStats = TRUE;
    s->MdDir ^= 1u;
    s->Sequence++;
    s->Total++;
    res->TnrGain = strength;
    res->Sequence = s->Sequence;
    res->Stats = s->LastStats;
    if (s->Total <= 4u || (s->Total & 1023u) == 0u) {
        TraceLoggingWrite(SunxiTrace, "SunxiDeinterlacerJob", TraceLoggingULong(mode, "Mode"),
            TraceLoggingHexUInt32(desc->Flags, "Flags"), TraceLoggingULong(desc->Width, "Width"),
            TraceLoggingULong(desc->Height, "Height"), TraceLoggingULong(res->ElapsedUs, "Us"),
            TraceLoggingUInt64(s->Total, "Jobs"), TraceLoggingBoolean(d->Translating, "Iommu"));
    }

out:
    KeReleaseMutex(&d->JobLock, FALSE);
    return status;
}

/* ---- kernel interface --------------------------------------------------------------- */

static NTSTATUS DiIfQueryCaps(_In_ PVOID Context, _Out_ SUNXI_DEINTERLACER_CAPS *Caps)
{
    DI_DEVICE *d = (DI_DEVICE *)Context;
    if (!d || !Caps) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Caps, sizeof(*Caps));
    if (!d->HardwareActive || d->Faulted) return STATUS_DEVICE_NOT_READY;
    Caps->Size = sizeof(*Caps);
    Caps->Version = SUNXI_DEINTERLACER_INTERFACE_VERSION;
    Caps->IpVersion = d->IpVersion;
    Caps->Functions = d->Functions;
    Caps->MinWidth = SUNXI_DEINTERLACER_MIN_WIDTH;
    Caps->MinHeight = SUNXI_DEINTERLACER_MIN_HEIGHT;
    Caps->MaxWidth = SUNXI_DEINTERLACER_MAX_WIDTH;
    Caps->MaxHeight = SUNXI_DEINTERLACER_MAX_HEIGHT;
    Caps->SizeAlign = SUNXI_DEINTERLACER_SIZE_ALIGN;
    Caps->Modes = (1u << SunxiDeinterlacerModeWeave) | (1u << SunxiDeinterlacerModeBob) | (1u << SunxiDeinterlacerModeMotion) | (1u << SunxiDeinterlacerModeTnrOnly);
    Caps->Formats = (1u << SunxiDeinterlacerFmtNv12) | (1u << SunxiDeinterlacerFmtNv21) | (1u << SunxiDeinterlacerFmtYuv420p) | (1u << SunxiDeinterlacerFmtYuv422p);
    Caps->Flags = SUNXI_DEINTERLACER_CAP_TNR | SUNXI_DEINTERLACER_CAP_FILM_STATS;
    KeWaitForSingleObject(&d->JobLock, Executive, KernelMode, FALSE, NULL);
    DiFindIommuLocked(d);
    if (d->Iommu.MapIdentity) Caps->Flags |= SUNXI_DEINTERLACER_CAP_IOVA;
    KeReleaseMutex(&d->JobLock, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS DiIfOpenStream(_In_ PVOID Context, _In_ const SUNXI_DEINTERLACER_STREAM_DESC *Desc, _Out_ ULONG_PTR *Stream)
{
    DI_DEVICE *d = (DI_DEVICE *)Context;
    if (Stream) *Stream = 0u;
    if (!d || !Desc || !Stream || Desc->Size != sizeof(*Desc) || Desc->Flags != 0u) return STATUS_INVALID_PARAMETER;
    return DiOpenStreamInternal(d, Desc->Width, Desc->Height, Stream);
}

static VOID DiIfCloseStream(_In_ PVOID Context, _In_ ULONG_PTR Stream)
{
    DI_DEVICE *d = (DI_DEVICE *)Context;
    if (d && Stream) DiCloseStreamInternal(d, Stream);
}

static NTSTATUS DiIfProcess(_In_ PVOID Context, _In_ ULONG_PTR Stream, _In_ const SUNXI_DEINTERLACER_PROCESS_DESC *Desc,
                            _Out_ SUNXI_DEINTERLACER_PROCESS_RESULT *Result)
{
    DI_DEVICE *d = (DI_DEVICE *)Context;
    if (!d || !Desc || !Result || Result->Size != sizeof(*Result)) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Result, sizeof(*Result));
    Result->Size = sizeof(*Result);
    return DiProcessInternal(d, Stream, Desc, Result);
}

/* ---- test IOCTLs ------------------------------------------------------------------------ */

static ULONGLONG DiPackedBytes(ULONG format, ULONG w, ULONG h)
{
    switch (format) {
    case SunxiDeinterlacerFmtNv12:
    case SunxiDeinterlacerFmtNv21:
    case SunxiDeinterlacerFmtYuv420p:
        return (ULONGLONG)w * h * 3u / 2u;
    case SunxiDeinterlacerFmtYuv422p:
        return (ULONGLONG)w * h * 2u;
    default:
        return 0u;
    }
}

/* A tightly packed frame at pa (see sunxi_deinterlacer_ioctl.h). */
static VOID DiPackedSurface(ULONG format, ULONG w, ULONG h, ULONGLONG pa, SUNXI_DEINTERLACER_SURFACE *s)
{
    RtlZeroMemory(s, sizeof(*s));
    s->Format = format;
    s->Plane[0].Addr = pa;
    s->Plane[0].Pitch = w;
    s->Plane[0].Bytes = (ULONGLONG)w * h;
    s->Plane[1].Addr = pa + (ULONGLONG)w * h;
    if (format == SunxiDeinterlacerFmtNv12 || format == SunxiDeinterlacerFmtNv21) {
        s->Plane[1].Pitch = w;
        s->Plane[1].Bytes = (ULONGLONG)w * h / 2u;
    } else {
        const ULONG rows = (format == SunxiDeinterlacerFmtYuv422p) ? h : h / 2u;
        s->Plane[1].Pitch = w / 2u;
        s->Plane[1].Bytes = (ULONGLONG)(w / 2u) * rows;
        s->Plane[2].Addr = s->Plane[1].Addr + s->Plane[1].Bytes;
        s->Plane[2].Pitch = w / 2u;
        s->Plane[2].Bytes = s->Plane[1].Bytes;
    }
}

enum { DiSurfPrev, DiSurfCur, DiSurfNext, DiSurfOut0, DiSurfOut1, DiSurfTnr, DiSurfCount };

static NTSTATUS DiIoctlProcess(DI_DEVICE *d, WDFREQUEST Request, size_t inLen, size_t outLen, SIZE_T *info)
{
    SUNXI_DEINTERLACER_IOCTL_PROCESS *req = NULL;
    NTSTATUS status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
    if (!NT_SUCCESS(status)) return status;

    const ULONG w = req->Width, h = req->Height;
    if (!DiSizeOk(w, h) || (w % 16u) != 0u || req->Reserved) return STATUS_INVALID_PARAMETER;

    BOOLEAN present[DiSurfCount] = { 0 };
    ULONG fmt[DiSurfCount];
    const BOOLEAN motion = (req->Mode == SunxiDeinterlacerModeMotion);
    const BOOLEAN two = motion && (req->Flags & SUNXI_DEINTERLACER_FLAG_TWO_OUTPUTS);
    present[DiSurfPrev] = motion || req->Mode == SunxiDeinterlacerModeTnrOnly;
    present[DiSurfCur] = TRUE;
    present[DiSurfNext] = two;
    present[DiSurfOut0] = req->Mode != SunxiDeinterlacerModeTnrOnly;
    present[DiSurfOut1] = two;
    present[DiSurfTnr] = req->Mode == SunxiDeinterlacerModeTnrOnly || (req->Flags & SUNXI_DEINTERLACER_FLAG_TNR);
    fmt[DiSurfPrev] = fmt[DiSurfCur] = fmt[DiSurfNext] = req->InFormat;
    fmt[DiSurfOut0] = fmt[DiSurfOut1] = req->OutFormat;
    fmt[DiSurfTnr] = req->TnrFormat;

    ULONGLONG bytes[DiSurfCount] = { 0 }, inTotal = 0u, outTotal = 0u;
    for (ULONG i = 0u; i < DiSurfCount; ++i) {
        if (!present[i]) continue;
        bytes[i] = DiPackedBytes(fmt[i], w, h);
        if (bytes[i] == 0u) return STATUS_INVALID_PARAMETER;
        if (i <= DiSurfNext) inTotal += bytes[i]; else outTotal += bytes[i];
    }
    if (sizeof(*req) + inTotal > inLen || sizeof(SUNXI_DEINTERLACER_IOCTL_RESULT) + outTotal > outLen) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    PUCHAR outBuf = NULL;
    status = WdfRequestRetrieveOutputBuffer(Request, (size_t)(sizeof(SUNXI_DEINTERLACER_IOCTL_RESULT) + outTotal), (PVOID *)&outBuf, NULL);
    if (!NT_SUCCESS(status)) return status;

    /* Stream of this handle, at this size. */
    DI_FILE *f = DiFile(WdfRequestGetFileObject(Request));
    KeWaitForSingleObject(&d->JobLock, Executive, KernelMode, FALSE, NULL);
    DI_STREAM *s = f->Stream ? DiFindStreamLocked(d, f->Stream) : NULL;
    const BOOLEAN reopen = !s || s->Width != w || s->Height != h;
    KeReleaseMutex(&d->JobLock, FALSE);
    if (reopen) {
        if (f->Stream) DiCloseStreamInternal(d, f->Stream);
        f->Stream = 0u;
        status = DiOpenStreamInternal(d, w, h, &f->Stream);
        if (!NT_SUCCESS(status)) return status;
    }

    /* Staging: one common buffer per frame, for this call only. */
    WDFCOMMONBUFFER buf[DiSurfCount] = { 0 };
    PUCHAR va[DiSurfCount] = { 0 };
    SUNXI_DEINTERLACER_PROCESS_DESC desc;
    RtlZeroMemory(&desc, sizeof(desc));
    desc.Size = sizeof(desc);
    desc.Mode = req->Mode;
    desc.Flags = req->Flags;
    desc.Width = w;
    desc.Height = h;
    desc.TnrLevel = req->TnrLevel;
    desc.WeavePhase[0] = req->WeavePhase[0];
    desc.WeavePhase[1] = req->WeavePhase[1];
    SUNXI_DEINTERLACER_SURFACE *surf[DiSurfCount] = { &desc.Previous, &desc.Current, &desc.Next,
                                            &desc.Output[0], &desc.Output[1], &desc.TnrOutput };
    const UCHAR *src = (const UCHAR *)(req + 1);
    for (ULONG i = 0u; i < DiSurfCount && NT_SUCCESS(status); ++i) {
        if (!present[i]) continue;
        status = WdfCommonBufferCreate(d->DmaEnabler, (size_t)bytes[i], WDF_NO_OBJECT_ATTRIBUTES, &buf[i]);
        if (!NT_SUCCESS(status)) {
            buf[i] = NULL;
            break;
        }
        va[i] = (PUCHAR)WdfCommonBufferGetAlignedVirtualAddress(buf[i]);
        DiPackedSurface(fmt[i], w, h, (ULONGLONG)WdfCommonBufferGetAlignedLogicalAddress(buf[i]).QuadPart, surf[i]);
        if (i <= DiSurfNext) {
            RtlCopyMemory(va[i], src, (SIZE_T)bytes[i]);
            src += bytes[i];
        } else {
            RtlFillMemory(va[i], (SIZE_T)bytes[i], 0xA5);   /* untouched output bytes show up */
        }
    }

    SUNXI_DEINTERLACER_IOCTL_RESULT *r = (SUNXI_DEINTERLACER_IOCTL_RESULT *)outBuf;
    RtlZeroMemory(r, sizeof(*r));
    if (NT_SUCCESS(status)) {
        SUNXI_DEINTERLACER_PROCESS_RESULT res;
        RtlZeroMemory(&res, sizeof(res));
        res.Size = sizeof(res);
        KeMemoryBarrier();
        r->Status = DiProcessInternal(d, f->Stream, &desc, &res);
        r->Check = res.Check;
        r->IrqStatus = res.IrqStatus;
        r->TnrGain = res.TnrGain;
        r->ElapsedUs = res.ElapsedUs;
        r->Sequence = res.Sequence;
        RtlCopyMemory(r->Stats, &res.Stats, sizeof(r->Stats));
        PUCHAR dst = outBuf + sizeof(*r);
        KeMemoryBarrier();
        for (ULONG i = DiSurfOut0; i < DiSurfCount; ++i) {
            if (!present[i]) continue;
            RtlCopyMemory(dst, va[i], (SIZE_T)bytes[i]);
            dst += bytes[i];
        }
        *info = (SIZE_T)(sizeof(*r) + outTotal);
    }
    for (ULONG i = 0u; i < DiSurfCount; ++i) {
        if (buf[i]) WdfObjectDelete(buf[i]);
    }
    return status;
}

static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL DiIoDeviceControl;
static VOID DiIoDeviceControl(_In_ WDFQUEUE Queue, _In_ WDFREQUEST Request, _In_ size_t OutputBufferLength,
                              _In_ size_t InputBufferLength, _In_ ULONG IoControlCode)
{
    DI_DEVICE *d = DiDev(WdfIoQueueGetDevice(Queue));
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    SIZE_T info = 0u;

    if (!d || !d->HardwareActive || d->Faulted) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }
    switch (IoControlCode) {
    case IOCTL_SUNXI_DEINTERLACER_QUERY: {
        SUNXI_DEINTERLACER_QUERY_OUT *out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status)) break;
        SUNXI_DEINTERLACER_CAPS caps;
        status = DiIfQueryCaps(d, &caps);
        if (!NT_SUCCESS(status)) break;
        RtlZeroMemory(out, sizeof(*out));
        out->InterfaceVersion = caps.Version;
        out->IpVersion = caps.IpVersion;
        out->Functions = caps.Functions;
        out->CapFlags = caps.Flags;
        out->MaxWidth = caps.MaxWidth;
        out->MaxHeight = caps.MaxHeight;
        out->JobsCompleted = (ULONG)InterlockedCompareExchange(&d->JobsCompleted, 0, 0);
        out->Timeouts = (ULONG)InterlockedCompareExchange(&d->Timeouts, 0, 0);
        info = sizeof(*out);
        break;
    }
    case IOCTL_SUNXI_DEINTERLACER_PROCESS:
        status = DiIoctlProcess(d, Request, InputBufferLength, OutputBufferLength, &info);
        break;
    default:
        break;
    }
    WdfRequestCompleteWithInformation(Request, status, info);
}

static EVT_WDF_FILE_CLEANUP DiFileCleanup;
static VOID DiFileCleanup(_In_ WDFFILEOBJECT FileObject)
{
    DI_FILE *f = DiFile(FileObject);
    DI_DEVICE *d = DiDev(WdfFileObjectGetDevice(FileObject));
    if (f && d && f->Stream) DiCloseStreamInternal(d, f->Stream);
    if (f) f->Stream = 0u;
}

/* ---- PnP / power ---------------------------------------------------------------------- */

static EVT_WDF_DEVICE_PREPARE_HARDWARE DiPrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE DiRelease;
static EVT_WDF_DEVICE_D0_EXIT DiD0Exit;

static NTSTATUS DiPrepare(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Raw);
    DI_DEVICE *d = DiDev(Device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR mem = SunxiResource(Translated, CmResourceTypeMemory, 0, 0);
    if (!mem || mem->u.Memory.Length < SUNXI_DEINTERLACER_MIN_MMIO_BYTES) return STATUS_DEVICE_CONFIGURATION_ERROR;

    d->Regs = (PUCHAR)MmMapIoSpaceEx(mem->u.Memory.Start, mem->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
    if (!d->Regs) return STATUS_INSUFFICIENT_RESOURCES;
    d->RegBytes = mem->u.Memory.Length;

    WDF_DMA_ENABLER_CONFIG dmaCfg;
    WDF_DMA_ENABLER_CONFIG_INIT(&dmaCfg, WdfDmaProfilePacket, DI_DMA_MAX_BYTES);
    NTSTATUS status = WdfDmaEnablerCreate(Device, &dmaCfg, WDF_NO_OBJECT_ATTRIBUTES, &d->DmaEnabler);
    if (!NT_SUCCESS(status)) {
        d->DmaEnabler = NULL;
        MmUnmapIoSpace(d->Regs, d->RegBytes);
        d->Regs = NULL;
        return status;
    }

    SUNXI_DEINTERLACER_HW_IO io = MakeIo(d);
    SunxiDeinterlacerHwQuiesce(&io);
    d->IpVersion = SunxiDeinterlacerHwReadVersion(&io);
    d->Functions = SunxiDeinterlacerHwReadFunctions(&io);
    d->Loaded = NULL;
    d->HardwareActive = TRUE;
    d->Faulted = FALSE;
    TraceLoggingWrite(SunxiTrace, "SunxiDeinterlacerStart", TraceLoggingHexUInt32(d->IpVersion, "IpVersion"),
        TraceLoggingHexUInt32(d->Functions, "Functions"), TraceLoggingUInt64((ULONGLONG)mem->u.Memory.Start.QuadPart, "Base"),
        TraceLoggingULong(mem->u.Memory.Length, "Bytes"));
    return STATUS_SUCCESS;
}

static NTSTATUS DiRelease(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Translated);
    DI_DEVICE *d = DiDev(Device);
    KeWaitForSingleObject(&d->JobLock, Executive, KernelMode, FALSE, NULL);
    d->HardwareActive = FALSE;
    while (!IsListEmpty(&d->Streams)) {
        DiFreeStreamLocked(d, CONTAINING_RECORD(d->Streams.Flink, DI_STREAM, Link));
    }
    if (d->Regs) {
        SUNXI_DEINTERLACER_HW_IO io = MakeIo(d);
        SunxiDeinterlacerHwQuiesce(&io);
        MmUnmapIoSpace(d->Regs, d->RegBytes);
        d->Regs = NULL;
    }
    DiDropIommu(d);             /* the engine is quiet: back to physical addresses */
    if (d->DmaEnabler) {
        WdfObjectDelete(d->DmaEnabler);
        d->DmaEnabler = NULL;
    }
    d->Loaded = NULL;
    KeReleaseMutex(&d->JobLock, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS DiD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Target)
{
    UNREFERENCED_PARAMETER(Target);
    DI_DEVICE *d = DiDev(Device);
    if (d && d->Regs) {
        KeWaitForSingleObject(&d->JobLock, Executive, KernelMode, FALSE, NULL);
        SUNXI_DEINTERLACER_HW_IO io = MakeIo(d);
        SunxiDeinterlacerHwQuiesce(&io);
        d->Loaded = NULL;
        KeReleaseMutex(&d->JobLock, FALSE);
    }
    return STATUS_SUCCESS;
}

static EVT_WDF_DRIVER_DEVICE_ADD DiAdd;
static EVT_WDF_DRIVER_UNLOAD DiUnload;

static NTSTATUS DiAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT Init)
{
    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = DiPrepare;
    pnp.EvtDeviceReleaseHardware = DiRelease;
    pnp.EvtDeviceD0Exit = DiD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_FILEOBJECT_CONFIG fcfg;
    WDF_FILEOBJECT_CONFIG_INIT(&fcfg, WDF_NO_EVENT_CALLBACK, WDF_NO_EVENT_CALLBACK, DiFileCleanup);
    WDF_OBJECT_ATTRIBUTES fattr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&fattr, DI_FILE);
    /* Cleanup closes a stream and waits for the engine's mutex. */
    fattr.ExecutionLevel = WdfExecutionLevelPassive;
    WdfDeviceInitSetFileObjectConfig(Init, &fcfg, &fattr);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, DI_DEVICE);
    WDFDEVICE device = NULL;
    NTSTATUS status = WdfDeviceCreate(&Init, &attr, &device);
    if (!NT_SUCCESS(status)) return status;

    DI_DEVICE *d = DiDev(device);
    RtlZeroMemory(d, sizeof(*d));
    d->Device = device;
    KeInitializeMutex(&d->JobLock, 0);
    KeInitializeEvent(&d->DoneEvent, SynchronizationEvent, FALSE);
    InitializeListHead(&d->Streams);

    WDF_INTERRUPT_CONFIG icfg;
    WDF_INTERRUPT_CONFIG_INIT(&icfg, DiIsr, DiDpc);
    status = WdfInterruptCreate(device, &icfg, WDF_NO_OBJECT_ATTRIBUTES, &d->Interrupt);
    if (!NT_SUCCESS(status)) return status;

    WDF_IO_QUEUE_CONFIG qcfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoDeviceControl = DiIoDeviceControl;
    /* Process allocates common buffers, queries the IOMMU, and waits for
     * completion. A sequential queue alone does not constrain its IRQL. */
    WDF_OBJECT_ATTRIBUTES qattr;
    WDF_OBJECT_ATTRIBUTES_INIT(&qattr);
    qattr.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfIoQueueCreate(device, &qcfg, &qattr, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) return status;

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_SUNXI_DEINTERLACER, NULL);
    if (!NT_SUCCESS(status)) return status;

    SUNXI_DEINTERLACER_INTERFACE iface;
    RtlZeroMemory(&iface, sizeof(iface));
    iface.Header.Size = sizeof(iface);
    iface.Header.Version = SUNXI_DEINTERLACER_INTERFACE_VERSION;
    iface.Header.Context = d;
    iface.Header.InterfaceReference = WdfDeviceInterfaceReferenceNoOp;
    iface.Header.InterfaceDereference = WdfDeviceInterfaceDereferenceNoOp;
    iface.QueryCaps = DiIfQueryCaps;
    iface.OpenStream = DiIfOpenStream;
    iface.CloseStream = DiIfCloseStream;
    iface.Process = DiIfProcess;
    WDF_QUERY_INTERFACE_CONFIG qiCfg;
    WDF_QUERY_INTERFACE_CONFIG_INIT(&qiCfg, (PINTERFACE)&iface, &GUID_SUNXI_DEINTERLACER_INTERFACE, NULL);
    status = WdfDeviceAddQueryInterface(device, &qiCfg);
    if (!NT_SUCCESS(status)) return status;

    /* sunxi_gpu finds providers by device interface arrival, then queries the same GUID. */
    return WdfDeviceCreateDeviceInterface(device, &GUID_SUNXI_DEINTERLACER_INTERFACE, NULL);
}

static VOID DiUnload(_In_ WDFDRIVER Driver)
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
    WDF_DRIVER_CONFIG_INIT(&cfg, DiAdd);
    cfg.EvtDriverUnload = DiUnload;
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) SunxiLogUnregister();
    return status;
}
