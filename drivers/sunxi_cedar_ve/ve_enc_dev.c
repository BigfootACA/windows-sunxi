/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * VE2, the H.264 encoder of the A733 (ACPI\RADXA901, \_SB.VE02), in
 * sunxi_cedar_ve. VeAdd (driver.c) hands the device here when its hardware
 * ID is RADXA901. The firmware has powered VE_ENC, clocked it and released
 * its reset before it published the device (AcpiDtDxe SunxiVe2.c); this
 * file only talks to the window (top +0x800, ISP +0xA00, AVC +0xB00).
 *
 * Applications fill mapped NV12 or supply buffered frames. Only
 * driver-owned common buffers are programmed into the register layer.
 */
#include "ve_enc_internal.h"

uint32_t EncRead32(void *ctx, uint32_t off)
{
    VE_ENC_DEVICE *d = (VE_ENC_DEVICE *)ctx;
    if (!d || !d->Regs || (SIZE_T)off + 4u > d->RegBytes) return 0u;
    return READ_REGISTER_ULONG((volatile ULONG *)(d->Regs + off));
}

void EncWrite32(void *ctx, uint32_t off, uint32_t val)
{
    VE_ENC_DEVICE *d = (VE_ENC_DEVICE *)ctx;
    if (!d || !d->Regs || (SIZE_T)off + 4u > d->RegBytes) return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(d->Regs + off), val);
}

SUNXI_VE_HW_IO EncIo(VE_ENC_DEVICE *d)
{
    SUNXI_VE_HW_IO io = { d, EncRead32, EncWrite32 };
    return io;
}

/* Only report workload and idle boundaries. The PEP owns every clock
 * decision and all clock resources. No provider means firmware defaults. */
static EVT_WDF_TIMER EncIdleTimer;
static EVT_WDF_DEVICE_D0_EXIT EncExitD0;
/* Each PEP binding owns its file and its engine-specific interface. */
VOID VeOpenPep(const GUID *type, SUNXI_VE_CLOCK_INTERFACE *result, PFILE_OBJECT *owner)
{
    PWSTR list = NULL;
    NTSTATUS status = IoGetDeviceInterfaces(type, NULL, 0, &list);
    if (!NT_SUCCESS(status) || !list || !list[0]) {
        if (list) ExFreePool(list);
        TraceLoggingWrite(SunxiTrace, "CedarVePep", TraceLoggingString("no PEP interface", "State"),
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
    SUNXI_VE_CLOCK_INTERFACE iface;
    RtlZeroMemory(&iface, sizeof(iface));
    PIRP irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, top, NULL, 0, NULL, &done, &iosb);
    if (irp) {
        irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
        PIO_STACK_LOCATION sl = IoGetNextIrpStackLocation(irp);
        sl->MinorFunction = IRP_MN_QUERY_INTERFACE;
        sl->Parameters.QueryInterface.InterfaceType = type;
        sl->Parameters.QueryInterface.Size = sizeof(iface);
        sl->Parameters.QueryInterface.Version = SUNXI_VE_CLOCK_VERSION;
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
    if (!NT_SUCCESS(status) || !iface.Report || !iface.Header.InterfaceDereference) {
        if (NT_SUCCESS(status) && iface.Header.InterfaceDereference)
            iface.Header.InterfaceDereference(iface.Header.Context);
        ObDereferenceObject(file);
        return;
    }
    *owner = file;
    *result = iface;
}

static VOID EncFindPep(VE_ENC_DEVICE *d)
{
    if (d->PepFile || !d->IdleTimer || KeQueryInterruptTime() < d->RetryAt) return;
    d->RetryAt = KeQueryInterruptTime() + 10000000ull;
    VeOpenPep(&GUID_SUNXI_VE_CLOCK_INTERFACE,&d->Pep,&d->PepFile);
}

VOID EncReport(VE_ENC_DEVICE *d, SUNXI_VE_CLOCK_EVENT event, ULONG w, ULONG h, ULONG us)
{
    if (event == VeClockBegin || event == VeClockQuery) EncFindPep(d);
    if (!d->Pep.Report) return;
    if (!NT_SUCCESS(d->Pep.Report(d->Pep.Header.Context, event, w, h, us, &d->Clock))) {
        d->Clock.Enabled = FALSE;
        d->Clock.CurrentMHz = 0;
    }
}

static VOID EncClockEnd(VE_ENC_DEVICE *d, NTSTATUS result, ULONG elapsedUs)
{
    if (d->Quarantined || !d->PepFile) return;
    if (!NT_SUCCESS(result)) {
        d->PendingIdle = FALSE;
        EncReport(d, VeClockIdle, 0, 0, 0);
        return;
    }
    EncReport(d, VeClockDone, 0, 0, elapsedUs);
    if (d->Clock.Enabled && d->Clock.IdleMs) {
        d->LastDone = KeQueryInterruptTime();
        d->PendingIdle = TRUE;
        WdfTimerStart(d->IdleTimer, WDF_REL_TIMEOUT_IN_MS(d->Clock.IdleMs));
    }
}

static VOID EncIdleTimer(WDFTIMER timer)
{
    VE_ENC_DEVICE *d = VeEncDev(WdfTimerGetParentObject(timer));
    WdfWaitLockAcquire(d->MapLock, NULL);
    if (d->PendingIdle && !d->Running && !d->Quarantined) {
        const ULONGLONG idle = KeQueryInterruptTime() - d->LastDone;
        const ULONGLONG delay = 10000ull * d->Clock.IdleMs;
        if (idle >= delay) {
            d->PendingIdle = FALSE;
            EncReport(d, VeClockIdle, 0, 0, 0);
        } else WdfTimerStart(timer, -(LONGLONG)(delay - idle));
    }
    WdfWaitLockRelease(d->MapLock);
}

/* Only the idle VE2 port may be switched. Keep the translation and
 * backing pages pinned after a timeout until hardware release. */
NTSTATUS EncStopTranslation(VE_ENC_DEVICE *d)
{
    if (!d->Translated) return STATUS_SUCCESS;
    NTSTATUS status = d->Iommu.SetTranslation(d->Iommu.Header.Context, SUNXI_IOMMU_MASTER_VE_ENC, FALSE);
    if (NT_SUCCESS(status)) d->Translated = FALSE;
    else d->Quarantined = TRUE;
    return status;
}

static NTSTATUS EncExitD0(WDFDEVICE device, WDF_POWER_DEVICE_STATE target)
{
    UNREFERENCED_PARAMETER(target);
    VE_ENC_DEVICE *d = VeEncDev(device);
    WdfWaitLockAcquire(d->MapLock, NULL);
    d->PendingIdle = FALSE;
    EncDropSpare(d, "power");
    /* The next picture translates again, before it submits any IOVA. */
    if (d->IommuFile && (d->Running || d->Quarantined || !NT_SUCCESS(EncStopTranslation(d))))
        d->ScatterStopped = TRUE;
    if (d->PepFile) {
        if (!d->Quarantined) EncReport(d, VeClockIdle, 0, 0, 0);
        d->Pep.Header.InterfaceDereference(d->Pep.Header.Context);
        ObDereferenceObject(d->PepFile);
        RtlZeroMemory(&d->Pep, sizeof(d->Pep));
        RtlZeroMemory(&d->Clock, sizeof(d->Clock));
        d->PepFile = NULL;
    }
    d->RetryAt = 0;
    WdfWaitLockRelease(d->MapLock);
    if (d->IdleTimer) WdfTimerStop(d->IdleTimer, TRUE);
    return STATUS_SUCCESS;
}

/* ---- interrupt -------------------------------------------------------------- */

static EVT_WDF_INTERRUPT_ISR EncIsr;
static EVT_WDF_INTERRUPT_DPC EncDpc;

static BOOLEAN EncIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);
    VE_ENC_DEVICE *d = VeEncDev(WdfInterruptGetDevice(Interrupt));
    if (!d || !d->Regs) return FALSE;
    SUNXI_VE_HW_IO io = EncIo(d);
    const uint32_t st = SunxiVeEncAckIrq(&io);
    if (st == 0u) return FALSE;
    if (!d->Running) return TRUE;
    EncWrite32(d, SUNXI_VE_AVC_INT_CTRL, 0u);
    InterlockedOr(&d->IrqStatus, (LONG)st);
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

static VOID EncDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    VE_ENC_DEVICE *d = VeEncDev(AssociatedObject);
    /* A DPC queued just before a timeout can run during the next request.
     * Only signal a request whose own ISR has already latched status. */
    if (d && d->Running && d->IrqStatus) KeSetEvent(&d->DoneEvent, IO_NO_INCREMENT, FALSE);
    UNREFERENCED_PARAMETER(Interrupt);
}

/* ---- IOCTL dispatch --------------------------------------------------------- */

/* The GPU driver pins the caller's linear NV12 BO across this synchronous
 * internal request. Only the process holding the bitstream map can use it. */
/* MapLock held. A normal mapping has one ID per bank. A queued
 * mapping reserves a disjoint range of 4 KiB starts in each bank. */
static BOOLEAN EncOutputLocation(const ENC_MAPPING *map, ULONGLONG id, BOOLEAN *alt, ULONG *offset)
{
    C_ASSERT(PAGE_SIZE == SUNXI_VE_ENC_QUEUE_PAGE);
    for (ULONG i = 0; i < 2; ++i) {
        if (!map->Id[i] || id < map->Id[i]) continue;
        const ULONGLONG page = id - map->Id[i];
        if (page > (map->Queued ? SUNXI_VE_ENC_QUEUE_PAGES : 0u)) continue;
        *alt = i != 0;
        *offset = (ULONG)page * SUNXI_VE_ENC_QUEUE_PAGE;
        return TRUE;
    }
    return FALSE;
}

static EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL EncGpuControl;
static VOID EncGpuControl(WDFQUEUE queue, WDFREQUEST request, size_t outLen, size_t inLen, ULONG code)
{
    VE_ENC_DEVICE *d = VeEncDev(WdfIoQueueGetDevice(queue));
    const BOOLEAN iova = code == IOCTL_SUNXI_VE_INPUT_GPU_IOVA;
    const size_t expected = iova ? sizeof(SUNXI_VE_GPU_IOVA_INPUT) : sizeof(SUNXI_VE_GPU_INPUT);
    if ((!iova && code != IOCTL_SUNXI_VE_INPUT_GPU) || WdfRequestGetRequestorMode(request) != KernelMode ||
        inLen != expected || outLen != sizeof(SUNXI_VE_GPU_RESULT)) {
        WdfRequestComplete(request,STATUS_INVALID_DEVICE_REQUEST);
        return;
    }
    SUNXI_VE_GPU_INPUT *input;
    SUNXI_VE_GPU_RESULT *result = NULL;
    NTSTATUS st = WdfRequestRetrieveInputBuffer(request,expected,(PVOID *)&input,NULL);
    if (NT_SUCCESS(st)) st = WdfRequestRetrieveOutputBuffer(request,sizeof(*result),(PVOID *)&result,NULL);
    if (!NT_SUCCESS(st)) { WdfRequestComplete(request,st); return; }
    const SUNXI_VE_GPU_INPUT gpu = *input;
    const PVOID provider = iova ? ((const SUNXI_VE_GPU_IOVA_INPUT *)input)->IommuContext : NULL;
    const ULONGLONG limit = iova ? SUNXI_IOMMU_IOVA_LIMIT : SUNXI_IOMMU_IDENTITY_LIMIT;
    if (!gpu.Owner || !gpu.MappingId || gpu.Source >= limit ||
        gpu.Source < (iova ? SUNXI_IOMMU_IOVA_BASE : SUNXI_IOMMU_IDENTITY_BASE) ||
        gpu.Width < 16u || gpu.Width > SUNXI_VE_ENC_MAX_WIDTH ||
        gpu.Height < 16u || gpu.Height > SUNXI_VE_ENC_MAX_HEIGHT ||
        gpu.Stride < gpu.Width || gpu.Stride > SUNXI_VE_ENC_MAX_STRIDE ||
        ((gpu.Width | gpu.Height | gpu.Stride | gpu.Source) & 15u) ||
        gpu.Bytes != gpu.Stride * (gpu.Height + gpu.Height / 2u) || gpu.Source + gpu.Bytes > limit ||
        (gpu.Flags & ~SUNXI_VE_ENC_FRAME_FLAGS)) {
        WdfRequestComplete(request,STATUS_INVALID_PARAMETER);
        return;
    }
    WdfWaitLockAcquire(d->MapLock,NULL);
    const ENC_MAPPING *map = &d->Mapping;
    BOOLEAN alt = FALSE;
    ULONG streamOffset = 0;
    if (map->Process != gpu.Owner || !map->File ||
        Align(map->Width,16u) != gpu.Width || Align(map->Height,16u) != gpu.Height ||
        !EncOutputLocation(map,gpu.MappingId,&alt,&streamOffset)) {
        st = STATUS_INVALID_HANDLE;
    } else if (map->Queued && (!map->OutputOnly || map->JpegOnly ||
               (gpu.Flags & (SUNXI_VE_ENC_GOP_START | SUNXI_VE_ENC_P_FRAME)))) {
        st = STATUS_INVALID_PARAMETER;
    } else if (iova && (!map->OutputOnly || !provider || !d->IommuFile ||
                        provider != d->Iommu.Header.Context || d->ScatterStopped)) {
        st = STATUS_DEVICE_NOT_READY;
    } else if (map->JpegQuality && (!map->OutputOnly || gpu.Flags || gpu.Qp)) {
        st = STATUS_INVALID_PARAMETER;
    } else {
        SUNXI_VE_ENC_TEST_IDR_IN in = {0};
        SUNXI_VE_ENC_TEST_IDR_OUT out = {0};
        /* The GPU pins a padded texture. The media type fixes the visible
         * picture, including SPS cropping and the permitted GOP range. */
        in.Width = map->Width;
        in.Height = map->Height;
        in.Qp = map->JpegQuality ? map->JpegQuality : gpu.Qp;
        in.Cabac = map->JpegQuality ? 0u : 1u;
        const ULONG frameFlags = map->JpegQuality ? SUNXI_VE_ENC_JPEG :
                                 gpu.Flags | (map->Hevc ? SUNXI_VE_ENC_HEVC : 0u);
        st = EncPicture(d,map->File,frameFlags,&in,NULL,gpu.Stride,gpu.Bytes,
                        (gpu.Flags & SUNXI_VE_ENC_NV12_HIGH_PROFILE) != 0,TRUE,alt,
                        &out,NULL,0,gpu.Source,iova,streamOffset);
        if (out.ElapsedUs || st == STATUS_IO_DEVICE_ERROR || st == STATUS_IO_TIMEOUT)
            EncClockEnd(d,st,out.ElapsedUs);
        if (NT_SUCCESS(st)) {
            result->Bytes = out.BitstreamBytes;
            result->Headers = out.HeaderBytes;
        }
        TraceLoggingWrite(SunxiTrace,"CedarVeGpuInput",
            TraceLoggingBoolean(iova,"SourceIova"),
            TraceLoggingUInt32(alt ? 1u : 0u,"Bank"),TraceLoggingUInt32(streamOffset,"StreamOffset"),
            TraceLoggingUInt32(in.Width,"Width"),TraceLoggingUInt32(in.Height,"Height"),
            TraceLoggingBoolean(map->OutputOnly,"OutputOnly"),
            TraceLoggingUInt32(map->JpegQuality,"JpegQuality"),
            TraceLoggingUInt32(gpu.Width,"TextureWidth"),TraceLoggingUInt32(gpu.Height,"TextureHeight"),
            TraceLoggingUInt32(gpu.Stride,"Pitch"),TraceLoggingUInt32(out.BitstreamBytes,"Bytes"),
            TraceLoggingNTStatus(st,"Status"));
    }
    WdfWaitLockRelease(d->MapLock);
    WdfRequestCompleteWithInformation(request,st,NT_SUCCESS(st) ? sizeof(*result) : 0);
}

static VOID EncIoDeviceControl(_In_ WDFQUEUE Queue, _In_ WDFREQUEST Request, _In_ size_t OutLen,
                               _In_ size_t InLen, _In_ ULONG Code)
{
    VE_ENC_DEVICE *d = VeEncDev(WdfIoQueueGetDevice(Queue));
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    WdfWaitLockAcquire(d->MapLock, NULL);
    switch (Code) {
    case IOCTL_SUNXI_VE_ENC_JPEG_QUALITY: {
        SUNXI_VE_ENC_JPEG_QUALITY_IN *q=NULL;
        ENC_MAPPING *m=&d->Mapping;
        C_ASSERT(sizeof(*q)==16);
        if (InLen!=sizeof(*q) || OutLen || WdfRequestGetRequestorMode(Request)!=UserMode) {
            status=STATUS_INVALID_PARAMETER;
            break;
        }
        status=WdfRequestRetrieveInputBuffer(Request,sizeof(*q),(PVOID *)&q,NULL);
        if (!NT_SUCCESS(status)) break;
        if (!q->Quality || q->Quality>100u || q->Reserved) {
            status=STATUS_INVALID_PARAMETER;
            break;
        }
        if (!m->Process || !m->File || m->File!=WdfRequestGetFileObject(Request) ||
            m->Process!=IoGetRequestorProcess(WdfRequestWdmGetIrp(Request)) ||
            !q->MappingId || q->MappingId!=m->Id[0] ||
            !m->OutputOnly || !m->JpegOnly || !m->JpegQuality) {
            status=STATUS_INVALID_HANDLE;
            break;
        }
        /* EncGpuControl holds the same MapLock until the picture completes. */
        m->JpegQuality=q->Quality;
        status=STATUS_SUCCESS;
        break;
    }
    case IOCTL_SUNXI_VE_ENC_RATE: {
        WDFFILEOBJECT file=WdfRequestGetFileObject(Request);
        SUNXI_VE_ENC_RATE_IN *r=NULL;
        if (!file || InLen!=sizeof(*r)) { status=STATUS_INVALID_PARAMETER; break; }
        status=WdfRequestRetrieveInputBuffer(Request,sizeof(*r),(PVOID *)&r,NULL);
        if (!NT_SUCCESS(status)) break;
        VE_ENC_RATE next={0};
        if (r->BitsPerSecond
                ? !VeRateInit(&next,r->BitsPerSecond,r->FrameRateNum,r->FrameRateDen)
                : (r->FrameRateNum || r->FrameRateDen) && !VeRateTiming(&next,r->FrameRateNum,r->FrameRateDen)) {
            status=STATUS_INVALID_PARAMETER;
            break;
        }
        *EncFileRate(file)=next;
        if (d->ReferenceFile==file) d->ReferenceFile=NULL;
        break;
    }
    case IOCTL_SUNXI_VE_ENC_QUERY_CLOCK: {
        SUNXI_VE_ENC_CLOCK_OUT *c = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*c), (PVOID *)&c, NULL);
        if (!NT_SUCCESS(status)) break;
        EncReport(d, VeClockQuery, 0, 0, 0);
        C_ASSERT(sizeof(*c) == sizeof(d->Clock));
        RtlCopyMemory(c, &d->Clock, sizeof(*c));
        info = sizeof(*c);
        break;
    }
    case IOCTL_SUNXI_VE_ENC_QUERY: {
        SUNXI_VE_ENC_QUERY_OUT *q = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*q), (PVOID *)&q, NULL);
        if (!NT_SUCCESS(status)) break;
        RtlZeroMemory(q, sizeof(*q));
        q->Abi = SUNXI_VE_ENC_IOCTL_ABI;
        q->IpVersion = EncRead32(d, ENC_IP_VERSION);
        q->Top0 = EncRead32(d, SUNXI_VE_ENC_TOP_CTRL);
        q->RegBytes = (ULONG)d->RegBytes;
        q->Encoded = (ULONG)d->Encoded;
        q->Faults = (ULONG)d->Faults;
        info = sizeof(*q);
        break;
    }
    case IOCTL_SUNXI_VE_ENC_DUMP_REGS: {
        ULONG *w = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, SUNXI_VE_ENC_DUMP_WORDS * sizeof(ULONG), (PVOID *)&w, NULL);
        if (!NT_SUCCESS(status)) break;
        if (d->Running) { status = STATUS_DEVICE_BUSY; break; }
        for (ULONG i = 0; i < SUNXI_VE_ENC_DUMP_WORDS; i++) {
            const ULONG off = SUNXI_VE_ENC_DUMP_BASE + i * 4u;

            /*
             * A read in +0x900..+0x9FF (the VCU block) hangs the whole SoC:
             * on 2026-12-15 the kd log ended at "dump: +900" with no break-in
             * possible. Nothing in the encoder path uses that block.
             */
            if (off >= SUNXI_VE_ENC_VCU && off < SUNXI_VE_ENC_ISP) { w[i] = 0xDEADDEADu; continue; }
            /* The put-bits data port has no read side effects known; still skip it. */
            w[i] = off == SUNXI_VE_AVC_PUTBITS_DATA ? 0u : EncRead32(d, off);
        }
        info = SUNXI_VE_ENC_DUMP_WORDS * sizeof(ULONG);
        break;
    }
    case IOCTL_SUNXI_VE_ENC_SUBMIT:
    case IOCTL_SUNXI_VE_ENC_TEST_IDR:
    case IOCTL_SUNXI_VE_ENC_APP_INPLACE:
    case IOCTL_SUNXI_VE_ENC_APP_NV12:
    case IOCTL_SUNXI_VE_ENC_ENCODE_NV12: {
        SUNXI_VE_ENC_TEST_IDR_IN req = { 0 };
        PUCHAR input = NULL, outBuf = NULL;
        size_t outBytes = 0;
        const UCHAR *pixels = NULL;
        ULONG pitch = 0, bytes = 0, flags = 0;
        BOOLEAN high = FALSE;
        const BOOLEAN inplace = Code == IOCTL_SUNXI_VE_ENC_APP_INPLACE;
        const BOOLEAN app = inplace || Code == IOCTL_SUNXI_VE_ENC_APP_NV12;
        const BOOLEAN raw = app || Code == IOCTL_SUNXI_VE_ENC_ENCODE_NV12;
        BOOLEAN alt = FALSE;
        const BOOLEAN mapped = Code == IOCTL_SUNXI_VE_ENC_SUBMIT;
        const size_t head = mapped ? sizeof(SUNXI_VE_ENC_SUBMIT_IN) :
                            raw ? sizeof(SUNXI_VE_ENC_NV12_IN) : sizeof(req);
        if (!mapped && d->Mapping.Process) { status = STATUS_DEVICE_BUSY; break; }
        status = WdfRequestRetrieveInputBuffer(Request, head, (PVOID *)&input, NULL);
        if (!NT_SUCCESS(status)) break;
        /* METHOD_BUFFERED shares input and output. Consume pixels before returning anything. */
        if (mapped) {
            const SUNXI_VE_ENC_SUBMIT_IN submit = *(const SUNXI_VE_ENC_SUBMIT_IN *)input;
            const ENC_MAPPING *m = &d->Mapping;
            if (m->OutputOnly || !m->Process || m->File != WdfRequestGetFileObject(Request) ||
                m->Process != IoGetRequestorProcess(WdfRequestWdmGetIrp(Request)) ||
                !submit.MappingId || (submit.MappingId != m->Id[0] && submit.MappingId != m->Id[1])) {
                status = STATUS_INVALID_HANDLE; break;
            }
            alt = submit.MappingId == m->Id[1];
            if (InLen != head || submit.Reserved ||
                (submit.Flags & ~(SUNXI_VE_ENC_FRAME_FLAGS | SUNXI_VE_ENC_SCAN_RESERVE | SUNXI_VE_ENC_JPEG)) ||
                ((submit.Flags & SUNXI_VE_ENC_SCAN_RESERVE) &&
                 !(submit.Flags & (SUNXI_VE_ENC_GOP_START | SUNXI_VE_ENC_P_FRAME)))) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            req.Width = m->Width;
            req.Height = m->Height;
            req.Qp = submit.Qp;
            req.Cabac = submit.Cabac;
            flags = submit.Flags;
            high = (submit.Flags & SUNXI_VE_ENC_NV12_HIGH_PROFILE) != 0;
        } else if (raw) {
            const SUNXI_VE_ENC_NV12_IN nv = *(const SUNXI_VE_ENC_NV12_IN *)input;
            const ULONG allowed = SUNXI_VE_ENC_FRAME_FLAGS | SUNXI_VE_ENC_JPEG;
            if ((nv.Flags & ~allowed) || (inplace ? InLen != head : nv.FrameBytes != InLen - head)) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            if (app && (nv.Stride != nv.Width || nv.Width > SUNXI_VE_ENC_MAX_WIDTH ||
                        nv.Height > SUNXI_VE_ENC_MAX_HEIGHT)) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            req.Width = nv.Width;
            req.Height = nv.Height;
            req.Qp = nv.Qp;
            req.Cabac = nv.Cabac;
            flags = nv.Flags;
            high = (nv.Flags & SUNXI_VE_ENC_NV12_HIGH_PROFILE) != 0;
            pitch = nv.Stride;
            bytes = nv.FrameBytes;
            if (inplace) {
                /* Only pixel bytes live in the MDL. Dimensions, count
                 * and flags always come from the captured descriptor. */
                const size_t maxImage = SUNXI_VE_ENC_MAX_WIDTH * SUNXI_VE_ENC_MAX_HEIGHT * 3u / 2u;
                if (OutLen < sizeof(SUNXI_VE_ENC_NV12_OUT) ||
                    OutLen - sizeof(SUNXI_VE_ENC_NV12_OUT) < bytes ||
                    OutLen - sizeof(SUNXI_VE_ENC_NV12_OUT) > maxImage) {
                    status = STATUS_INVALID_BUFFER_SIZE;
                    break;
                }
            } else pixels = input + head;
        } else req = *(const SUNXI_VE_ENC_TEST_IDR_IN *)input;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(SUNXI_VE_ENC_TEST_IDR_OUT), (PVOID *)&outBuf, &outBytes);
        if (!NT_SUCCESS(status)) break;
        if (inplace) {
            if (outBytes < sizeof(SUNXI_VE_ENC_NV12_OUT) + (size_t)bytes) {
                status = STATUS_INVALID_BUFFER_SIZE;
                break;
            }
            pixels = outBuf + sizeof(SUNXI_VE_ENC_NV12_OUT);
        }
        SUNXI_VE_ENC_TEST_IDR_OUT o;
        RtlZeroMemory(&o, sizeof(o));
        NTSTATUS run = EncPicture(d, WdfRequestGetFileObject(Request), flags, &req, pixels, pitch, bytes, high, mapped, alt, &o, outBuf + sizeof(o), outBytes - sizeof(o), 0, FALSE, 0);
        /* Nothing was submitted or returned yet, so the pixels are intact. */
        if (run == STATUS_INSUFFICIENT_RESOURCES && !mapped && !o.ElapsedUs &&
            !(flags & SUNXI_VE_ENC_P_FRAME) && EncOpenScatter(d))
            run = EncPicture(d, WdfRequestGetFileObject(Request), flags, &req, pixels, pitch, bytes, high, mapped, alt, &o, outBuf + sizeof(o), outBytes - sizeof(o), 0, FALSE, 0);
        if (o.ElapsedUs || run == STATUS_IO_DEVICE_ERROR || run == STATUS_IO_TIMEOUT)
            EncClockEnd(d, run, o.ElapsedUs);
        o.Status = run;
        if (app) {
            SUNXI_VE_ENC_NV12_OUT result = { 0 };
            result.Status = run;
            if (NT_SUCCESS(run)) {
                result.HeaderBytes = o.HeaderBytes;
                result.BitstreamBytes = o.BitstreamBytes;
            }
            RtlCopyMemory(outBuf,&result,sizeof(result));
        } else RtlCopyMemory(outBuf, &o, sizeof(o));
        TraceLoggingWrite(SunxiTrace, "CedarVeEncPicture",
            TraceLoggingUInt32(flags, "Flags"),
            TraceLoggingBoolean(inplace, "InPlace"),
            TraceLoggingBoolean((flags & SUNXI_VE_ENC_JPEG) != 0 || (req.Flags & SUNXI_VE_ENC_TEST_JPEG) != 0, "Jpeg"),
            TraceLoggingBoolean(mapped, "Mapped"),
            TraceLoggingUInt32(req.Width, "Width"), TraceLoggingUInt32(req.Height, "Height"),
            TraceLoggingNTStatus(run, "Status"), TraceLoggingHexUInt32(o.IrqStatus, "Irq"),
            TraceLoggingHexUInt32(o.AvcStatus, "AvcStatus"), TraceLoggingUInt32(o.LenBits, "LenBits"),
            TraceLoggingUInt32(o.ElapsedUs, "ElapsedUs"));
        status = STATUS_SUCCESS;                    /* the outcome is in Status */
        info = sizeof(o) + (mapped ? 0u : o.BitstreamBytes);
        break;
    }
    default:
        break;
    }
    WdfWaitLockRelease(d->MapLock);
    WdfRequestCompleteWithInformation(Request, status, info);
}

/* ---- PnP -------------------------------------------------------------------- */

static EVT_WDF_DEVICE_PREPARE_HARDWARE EncPrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE EncRelease;

static NTSTATUS EncPrepare(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    VE_ENC_DEVICE *d = VeEncDev(Device);
    UNREFERENCED_PARAMETER(Raw);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR mem = SunxiResource(Translated, CmResourceTypeMemory, 0, 0);
    if (!mem || mem->u.Memory.Length < ENC_MIN_MMIO_BYTES) return STATUS_DEVICE_CONFIGURATION_ERROR;

    d->Regs = (PUCHAR)MmMapIoSpaceEx(mem->u.Memory.Start, mem->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
    if (!d->Regs) return STATUS_INSUFFICIENT_RESOURCES;
    d->RegBytes = mem->u.Memory.Length;

    WDF_DMA_ENABLER_CONFIG dmaCfg;
    WDF_DMA_ENABLER_CONFIG_INIT(&dmaCfg, WdfDmaProfilePacket, ENC_DMA_MAX_BYTES);   /* 32-bit */
    NTSTATUS status = WdfDmaEnablerCreate(Device, &dmaCfg, WDF_NO_OBJECT_ATTRIBUTES, &d->DmaEnabler);
    if (!NT_SUCCESS(status)) {
        MmUnmapIoSpace(d->Regs, d->RegBytes);
        d->Regs = NULL;
        return status;
    }

    /* Interrupts off and status clear until a picture runs. */
    SUNXI_VE_HW_IO io = EncIo(d);
    SunxiVeEncResetTop(&io);   /* the BSP pulses TOP+4 once the clocks are on */
    EncWrite32(d, SUNXI_VE_AVC_INT_CTRL, 0u);
    (void)SunxiVeEncAckIrq(&io);
    TraceLoggingWrite(SunxiTrace, "CedarVeEncStart",
        TraceLoggingHexUInt32(EncRead32(d, ENC_IP_VERSION), "IpVersion"),
        TraceLoggingHexUInt32(EncRead32(d, SUNXI_VE_ENC_TOP_CTRL), "Top0"),
        TraceLoggingUInt64(d->RegBytes, "RegBytes"));
    return STATUS_SUCCESS;
}

static NTSTATUS EncRelease(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Translated);
    VE_ENC_DEVICE *d = VeEncDev(Device);
    WdfWaitLockAcquire(d->MapLock, NULL);
    EncUnmapLocked(d);
    EncCloseScatter(d);
    if (d->IommuFile) {
        /* Do not free pages still named by a translated master. */
        WdfWaitLockRelease(d->MapLock);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    if (d->Regs) {
        EncWrite32(d, SUNXI_VE_AVC_INT_CTRL, 0u);
        MmUnmapIoSpace(d->Regs, d->RegBytes);
        d->Regs = NULL;
    }
    EncFreeBuffers(d);
    EncDropSpare(d, "release");
    if (d->DmaEnabler) { WdfObjectDelete(d->DmaEnabler); d->DmaEnabler = NULL; }
    WdfWaitLockRelease(d->MapLock);
    return STATUS_SUCCESS;
}

NTSTATUS VeEncAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT Init)
{
    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDeviceD0Exit = EncExitD0;
    pnp.EvtDevicePrepareHardware = EncPrepare;
    pnp.EvtDeviceReleaseHardware = EncRelease;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_FILEOBJECT_CONFIG fileConfig;
    WDF_FILEOBJECT_CONFIG_INIT(&fileConfig, WDF_NO_EVENT_CALLBACK, WDF_NO_EVENT_CALLBACK, EncFileCleanup);
    WDF_OBJECT_ATTRIBUTES fileAttr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&fileAttr, VE_ENC_RATE);
    fileAttr.ExecutionLevel = WdfExecutionLevelPassive;
    fileAttr.SynchronizationScope = WdfSynchronizationScopeNone;
    WdfDeviceInitSetFileObjectConfig(Init, &fileConfig, &fileAttr);
    WdfDeviceInitSetIoInCallerContextCallback(Init, EncInCaller);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, VE_ENC_DEVICE);
    WDFDEVICE device = NULL;
    NTSTATUS status = WdfDeviceCreate(&Init, &attr, &device);
    if (!NT_SUCCESS(status)) return status;

    VE_ENC_DEVICE *d = VeEncDev(device);
    RtlZeroMemory(d, sizeof(*d));
    d->Device = device;
    RtlFillMemory(d->GuardPage, PAGE_SIZE, ENC_GUARD_FILL);
    KeInitializeEvent(&d->DoneEvent, NotificationEvent, FALSE);

    WDF_OBJECT_ATTRIBUTES lockAttr;
    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttr);
    lockAttr.ParentObject = device;
    status = WdfWaitLockCreate(&lockAttr, &d->MapLock);
    if (!NT_SUCCESS(status)) return status;
    WDF_TIMER_CONFIG timerConfig;
    WDF_TIMER_CONFIG_INIT(&timerConfig, EncIdleTimer);
    timerConfig.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES timerAttr;
    WDF_OBJECT_ATTRIBUTES_INIT(&timerAttr);
    timerAttr.ParentObject = device;
    timerAttr.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&timerConfig, &timerAttr, &d->IdleTimer);
    if (!NT_SUCCESS(status)) d->IdleTimer = NULL;
    WDF_TIMER_CONFIG_INIT(&timerConfig, EncPoolTimer);
    timerConfig.AutomaticSerialization = FALSE;
    status = WdfTimerCreate(&timerConfig, &timerAttr, &d->PoolTimer);
    if (!NT_SUCCESS(status)) d->PoolTimer = NULL;
    WDF_INTERRUPT_CONFIG icfg;
    WDF_INTERRUPT_CONFIG_INIT(&icfg, EncIsr, EncDpc);
    status = WdfInterruptCreate(device, &icfg, WDF_NO_OBJECT_ATTRIBUTES, &d->Interrupt);
    if (!NT_SUCCESS(status)) return status;

    WDF_IO_QUEUE_CONFIG qcfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoDeviceControl = EncIoDeviceControl;
    qcfg.EvtIoInternalDeviceControl = EncGpuControl;
    WDF_OBJECT_ATTRIBUTES queueAttr;
    WDF_OBJECT_ATTRIBUTES_INIT(&queueAttr);
    queueAttr.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfIoQueueCreate(device, &qcfg, &queueAttr, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) return status;

    return WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_SUNXI_CEDAR_VE_ENC, NULL);
}
