/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Allwinner MIPI-CSI Windows AVStream Camera Minidriver (SUNXI\VIN_AVSTREAM).
 * Exposes KSCATEGORY_VIDEO_CAMERA / KSCATEGORY_CAPTURE NV12
 * (1080p30 / 1080p60 / 720p30 / 4K30) to Windows FrameServer, Camera App,
 * and Media Foundation via zero-copy RAW10 ring borrows from sunxi_vin_camera.sys,
 * NEON-safe multi-core strip ISP dispatch, and async coalesced 3A I2C updates.
 */
#include <ntddk.h>
#include <windef.h>
#include <initguid.h>
#include <ks.h>
#include <ksmedia.h>
#include "cam_avs_internal.h"

/* FOURCC('N','V','1','2') = 0x3231564E */
#define FOURCC_NV12             0x3231564Eu
static const GUID g_SubtypeNv12 = {
    0x3231564Eu, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u }
};
static const GUID g_GuidNull = { 0u, 0u, 0u, { 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u } };

/* ---- Async coalescing 3A I2C workitem ---- */

static IO_WORKITEM_ROUTINE_EX AvsAeWorkItemRoutine;

static VOID AvsAeWorkItemRoutine(
    _In_ PVOID IoObject,
    _In_opt_ PVOID Context,
    _In_ PIO_WORKITEM IoWorkItem)
{
    UNREFERENCED_PARAMETER(IoObject);
    UNREFERENCED_PARAMETER(IoWorkItem);
    AVS_DEVICE_CTX *d = (AVS_DEVICE_CTX *)Context;
    if (!d) return;

    for (;;) {
        ULONG expLines = 0u, gain16 = 16u;
        BOOLEAN haveWork = FALSE;
        KIRQL irql;
        KeAcquireSpinLock(&d->CtrlLock, &irql);
        if (!d->AeWorkShutdown && d->AeWorkPending) {
            /* Always snapshot both controls together. A delayed auto update
             * must not overwrite a newer manual exposure or gain setting. */
            expLines = d->Ae.ExpLines;
            gain16 = d->Ae.Gain16;
            d->AeWorkPending = FALSE;
            haveWork = TRUE;
        } else {
            d->AeWorkRunning = FALSE;
            KeSetEvent(&d->AeWorkIdleEvent, IO_NO_INCREMENT, FALSE);
        }
        KeReleaseSpinLock(&d->CtrlLock, irql);

        if (!haveWork) break;
        if (d->HaveCam && d->Cam.SetExposureGain) {
            NTSTATUS status = d->Cam.SetExposureGain(d->Cam.Header.Context, expLines, gain16);
            KeAcquireSpinLock(&d->CtrlLock, &irql);
            d->AeRetry = !NT_SUCCESS(status);
            KeReleaseSpinLock(&d->CtrlLock, irql);
        }
    }
}

VOID AvsQueueExposureGain(_Inout_ AVS_DEVICE_CTX *Dev)
{
    if (!Dev || !Dev->HaveCam || !Dev->Cam.SetExposureGain || !Dev->AeWorkItem) return;

    BOOLEAN shouldQueue = FALSE;
    KIRQL irql;
    KeAcquireSpinLock(&Dev->CtrlLock, &irql);
    if (!Dev->AeWorkShutdown && Dev->AeStreaming) {
        Dev->AeWorkPending = TRUE;
        if (!Dev->AeWorkRunning) {
            Dev->AeWorkRunning = TRUE;
            KeClearEvent(&Dev->AeWorkIdleEvent);
            shouldQueue = TRUE;
        }
    }
    KeReleaseSpinLock(&Dev->CtrlLock, irql);

    if (shouldQueue) {
        IoQueueWorkItemEx(Dev->AeWorkItem, AvsAeWorkItemRoutine, DelayedWorkQueue, Dev);
    }
}

static VOID AvsDrainAeWork(_Inout_ AVS_DEVICE_CTX *Dev, _In_ BOOLEAN AllowRearm)
{
    if (!Dev) return;
    KIRQL irql;
    KeAcquireSpinLock(&Dev->CtrlLock, &irql);
    Dev->AeWorkShutdown = TRUE;
    Dev->AeWorkPending = FALSE;
    KeReleaseSpinLock(&Dev->CtrlLock, irql);

    KeWaitForSingleObject(&Dev->AeWorkIdleEvent, Executive, KernelMode, FALSE, NULL);

    if (AllowRearm) {
        KeAcquireSpinLock(&Dev->CtrlLock, &irql);
        Dev->AeWorkShutdown = FALSE;
        KeReleaseSpinLock(&Dev->CtrlLock, irql);
    }
}

/* ---- Parent kernel interface query ---- */

static NTSTATUS QueryParentCameraInterface(
    _In_ PDEVICE_OBJECT LowerDev,
    _In_ USHORT Version,
    _Out_ SUNXI_CAMERA_KERNEL_INTERFACE *OutIface)
{
    RtlZeroMemory(OutIface, sizeof(*OutIface));
    if (!LowerDev) return STATUS_NO_SUCH_DEVICE;

    KEVENT done;
    IO_STATUS_BLOCK iosb;
    KeInitializeEvent(&done, NotificationEvent, FALSE);
    PIRP irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, LowerDev, NULL, 0, NULL, &done, &iosb);
    if (!irp) return STATUS_INSUFFICIENT_RESOURCES;

    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    PIO_STACK_LOCATION sl = IoGetNextIrpStackLocation(irp);
    sl->MinorFunction = IRP_MN_QUERY_INTERFACE;
    sl->Parameters.QueryInterface.InterfaceType = &GUID_SUNXI_CAMERA_KERNEL_INTERFACE;
    sl->Parameters.QueryInterface.Size = Version >= 4u ? (USHORT)sizeof(*OutIface)
        : Version == 3u ? (USHORT)FIELD_OFFSET(SUNXI_CAMERA_KERNEL_INTERFACE, RegisterFrameReady)
        : (USHORT)FIELD_OFFSET(SUNXI_CAMERA_KERNEL_INTERFACE, SetWhiteBalance);
    sl->Parameters.QueryInterface.Version = Version;
    sl->Parameters.QueryInterface.Interface = (PINTERFACE)OutIface;
    sl->Parameters.QueryInterface.InterfaceSpecificData = NULL;

    NTSTATUS status = IoCallDriver(LowerDev, irp);
    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, NULL);
        status = iosb.Status;
    }
    if (NT_SUCCESS(status) &&
        (!OutIface->StartStream || !OutIface->StopStream ||
         !OutIface->AcquireFrame || !OutIface->ReleaseFrame)) {
        if (OutIface->Header.InterfaceDereference) {
            OutIface->Header.InterfaceDereference(OutIface->Header.Context);
        }
        RtlZeroMemory(OutIface, sizeof(*OutIface));
        status = STATUS_NOT_SUPPORTED;
    }
    return status;
}

/* ---- NEON-safe ISP work-stealing execution & persistent multi-core worker pool ---- */

static BOOLEAN AvsRunIspChunksSafe(
    _Inout_ AVS_ISP_JOB *Job,
    _Out_ SUNXI_ISP_STATS *ThreadStatsOut)
{
    RtlZeroMemory(ThreadStatsOut, sizeof(*ThreadStatsOut));
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }
    KFLOATING_SAVE fpSave;
    if (!NT_SUCCESS(KeSaveFloatingPointState(&fpSave))) {
        return FALSE;
    }

    BOOLEAN ok = TRUE;
    BOOLEAN haveStats = FALSE;
    const LONG step = (LONG)Job->ChunkH;
    for (;;) {
        const LONG y0 = InterlockedExchangeAdd(&Job->NextBandY, step);
        if (y0 < 0 || (uint32_t)y0 >= Job->DstH) {
            break;
        }
        uint32_t y1 = (uint32_t)y0 + Job->ChunkH;
        if (y1 > Job->DstH) {
            y1 = Job->DstH;
        }
        SUNXI_ISP_STATS chunkStats;
        if (!SunxiIspBayer10ToNv12Band(
                Job->SrcRaw, Job->SrcW, Job->SrcH, Job->SrcStrideBytes,
                Job->DstY, Job->DstUv, Job->DstW, Job->DstH,
                Job->DstStrideY, Job->DstStrideUv,
                (uint32_t)y0, y1, &Job->Params, &chunkStats)) {
            ok = FALSE;
            break;
        }
        if (!haveStats) {
            *ThreadStatsOut = chunkStats;
            haveStats = TRUE;
        } else {
            SUNXI_ISP_STATS pair[2];
            pair[0] = *ThreadStatsOut;
            pair[1] = chunkStats;
            SunxiIspMergeStats(ThreadStatsOut, pair, 2u);
        }
    }

    KeRestoreFloatingPointState(&fpSave);
    return ok;
}

static KSTART_ROUTINE AvsIspWorkerThread;

static VOID AvsIspWorkerThread(_In_ PVOID Context)
{
    AVS_ISP_WORKER *w = (AVS_ISP_WORKER *)Context;
    AVS_PIN_CTX *p = w->Pin;
    for (;;) {
        KeWaitForSingleObject(&w->StartEvent, Executive, KernelMode, FALSE, NULL);
        if (InterlockedCompareExchange(&w->StopFlag, 0, 0) != 0) {
            break;
        }
        w->Ok = AvsRunIspChunksSafe(&p->IspJob, &w->Stats);
        KeSetEvent(&w->DoneEvent, IO_NO_INCREMENT, FALSE);
    }
    /* Also complete the startup failure path if the creator could not
     * obtain a thread object. IoCreateSystemThread holds the device
     * object until this routine has returned. */
    KeSetEvent(&w->DoneEvent, IO_NO_INCREMENT, FALSE);
}

static VOID AvsStartIspWorkers(_Inout_ AVS_PIN_CTX *p)
{
    p->WorkerCount = 0u;
    if (p->OutHeight < AVS_MIN_MT_HEIGHT) return;

    const ULONG cpus = KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS);
    ULONG want = (cpus > 1u) ? (cpus - 1u) : 0u;
    if (want > AVS_MAX_WORKERS) want = AVS_MAX_WORKERS;

    for (ULONG i = 0u; i < want; ++i) {
        AVS_ISP_WORKER *w = &p->Workers[p->WorkerCount];
        RtlZeroMemory(w, sizeof(*w));
        w->Pin = p;
        KeInitializeEvent(&w->StartEvent, SynchronizationEvent, FALSE);
        KeInitializeEvent(&w->DoneEvent, SynchronizationEvent, FALSE);

        HANDLE hThread = NULL;
        NTSTATUS st = IoCreateSystemThread(
            p->Dev->KsDevice->FunctionalDeviceObject, &hThread, SYNCHRONIZE,
            NULL, NULL, NULL, AvsIspWorkerThread, w);
        if (!NT_SUCCESS(st)) break;

        PVOID obj = NULL;
        st = ObReferenceObjectByHandle(hThread, SYNCHRONIZE, *PsThreadType, KernelMode, &obj, NULL);
        if (NT_SUCCESS(st) && obj) {
            w->ThreadObj = (PKTHREAD)obj;
            ++p->WorkerCount;
        } else {
            /* The unregistered worker still holds w in the pin context. */
            InterlockedExchange(&w->StopFlag, 1);
            KeSetEvent(&w->StartEvent, IO_NO_INCREMENT, FALSE);
            KeWaitForSingleObject(&w->DoneEvent, Executive, KernelMode, FALSE, NULL);
            ZwClose(hThread);
            break;
        }
        ZwClose(hThread);
    }
}

static VOID AvsStopIspWorkers(_Inout_ AVS_PIN_CTX *p)
{
    for (ULONG i = 0u; i < p->WorkerCount; ++i) {
        InterlockedExchange(&p->Workers[i].StopFlag, 1);
        KeSetEvent(&p->Workers[i].StartEvent, IO_NO_INCREMENT, FALSE);
    }
    for (ULONG i = 0u; i < p->WorkerCount; ++i) {
        if (p->Workers[i].ThreadObj) {
            KeWaitForSingleObject(p->Workers[i].ThreadObj, Executive, KernelMode, FALSE, NULL);
            ObDereferenceObject(p->Workers[i].ThreadObj);
            p->Workers[i].ThreadObj = NULL;
        }
    }
    p->WorkerCount = 0u;
}

static BOOLEAN AvsProcessIspFrame(
    _Inout_ AVS_PIN_CTX *p,
    _In_ const uint8_t *SrcRaw,
    _In_ uint32_t SrcStrideBytes,
    _Out_ uint8_t *DstY,
    _Out_ uint8_t *DstUv,
    _In_ const SUNXI_ISP_PARAMS *Params,
    _Out_ SUNXI_ISP_STATS *MergedStats)
{
    RtlZeroMemory(MergedStats, sizeof(*MergedStats));
    p->IspJob.SrcRaw = SrcRaw;
    p->IspJob.SrcW = p->RawWidth;
    p->IspJob.SrcH = p->RawHeight;
    p->IspJob.SrcStrideBytes = SrcStrideBytes;
    p->IspJob.DstY = DstY;
    p->IspJob.DstUv = DstUv;
    p->IspJob.DstW = p->OutWidth;
    p->IspJob.DstH = p->OutHeight;
    p->IspJob.DstStrideY = p->OutWidth;
    p->IspJob.DstStrideUv = p->OutWidth;
    p->IspJob.Params = *Params;
    if (p->IspJob.Params.RawShift == 0xFFFFFFFFu) {
        p->IspJob.Params.RawShift = SunxiIspDetectRawShift(
            SrcRaw, p->RawWidth, p->RawHeight, SrcStrideBytes);
    }

    if (p->WorkerCount == 0u || p->OutHeight < AVS_MIN_MT_HEIGHT) {
        p->IspJob.ChunkH = p->OutHeight;
        p->IspJob.NextBandY = 0;
        return AvsRunIspChunksSafe(&p->IspJob, MergedStats);
    }

    p->IspJob.ChunkH = (p->OutHeight >= 2160u) ? 64u : 32u;
    p->IspJob.NextBandY = 0;
    KeMemoryBarrier();

    for (ULONG i = 0u; i < p->WorkerCount; ++i) {
        KeSetEvent(&p->Workers[i].StartEvent, IO_NO_INCREMENT, FALSE);
    }

    SUNXI_ISP_STATS threadStats[AVS_MAX_BANDS];
    BOOLEAN allOk = AvsRunIspChunksSafe(&p->IspJob, &threadStats[0]);

    for (ULONG i = 0u; i < p->WorkerCount; ++i) {
        KeWaitForSingleObject(&p->Workers[i].DoneEvent, Executive, KernelMode, FALSE, NULL);
        threadStats[i + 1u] = p->Workers[i].Stats;
        if (!p->Workers[i].Ok) allOk = FALSE;
    }

    SunxiIspMergeStats(MergedStats, threadStats, 1u + p->WorkerCount);
    return allOk;
}

/* ---- Helpers ---- */

static LONGLONG AvsQpcDeltaTo100ns(_In_ ULONGLONG DeltaQpc, _In_ LONGLONG QpcFreq)
{
    if (QpcFreq <= 0) return 0LL;
    const ULONGLONG freq = (ULONGLONG)QpcFreq;
    const ULONGLONG secs = DeltaQpc / freq;
    const ULONGLONG rem = DeltaQpc % freq;
    return (LONGLONG)(secs * 10000000ULL + (rem * 10000000ULL) / freq);
}

static BOOLEAN AvsApplyVideoFormat(
    _Inout_ AVS_PIN_CTX *p,
    _In_ const KS_DATAFORMAT_VIDEOINFOHEADER *Fmt)
{
    const LONG w = Fmt->VideoInfoHeader.bmiHeader.biWidth;
    const LONG h = (Fmt->VideoInfoHeader.bmiHeader.biHeight < 0)
        ? -Fmt->VideoInfoHeader.bmiHeader.biHeight
        : Fmt->VideoInfoHeader.bmiHeader.biHeight;
    const LONGLONG avgTime = Fmt->VideoInfoHeader.AvgTimePerFrame;

    if (w == 1920 && h == 1080) {
        const BOOLEAN is60 = (avgTime > 0 && avgTime <= 200000LL);
        p->OutWidth = 1920u;
        p->OutHeight = 1080u;
        p->RawWidth = 1920u;
        p->RawHeight = 1080u;
        p->TargetFps = is60 ? 60u : 30u;
        p->FrameDuration = is60 ? AVS_FRAME_TIME_60FPS : AVS_FRAME_TIME_30FPS;
    } else if (w == 1280 && h == 720) {
        p->OutWidth = 1280u;
        p->OutHeight = 720u;
        p->RawWidth = 1920u;
        p->RawHeight = 1080u;
        p->TargetFps = 30u;
        p->FrameDuration = AVS_FRAME_TIME_30FPS;
    } else if (w == 3840 && h == 2160) {
        p->OutWidth = 3840u;
        p->OutHeight = 2160u;
        p->RawWidth = 3840u;
        p->RawHeight = 2160u;
        p->TargetFps = 30u;
        p->FrameDuration = AVS_FRAME_TIME_30FPS;
    } else {
        return FALSE;
    }
    p->FrameBytes = (p->OutWidth * p->OutHeight * 3u) / 2u;
    return TRUE;
}

/* ---- Pin-centric PASSIVE_LEVEL frame processing ---- */

static VOID AvsFrameReady(_In_ PVOID NotifyContext)
{
    /* Queue PASSIVE_LEVEL processing. Never run the ISP in the VIN DPC. */
    KsPinAttemptProcessing((PKSPIN)NotifyContext, TRUE);
}

static NTSTATUS AvsPinProcess(_In_ PKSPIN Pin)
{
    AVS_PIN_CTX *p = (AVS_PIN_CTX *)Pin->Context;
    if (!p || !p->Dev || !p->Running) return STATUS_PENDING;
    if (!ExAcquireRundownProtection(&p->ProcessRundown)) return STATUS_PENDING;

    AVS_DEVICE_CTX *d = p->Dev;
    PKSSTREAM_POINTER sp = KsPinGetLeadingEdgeStreamPointer(Pin, KSSTREAM_POINTER_STATE_LOCKED);
    if (!sp) {
        ExReleaseRundownProtection(&p->ProcessRundown);
        return STATUS_PENDING;
    }

    PUCHAR dstY = (sp->OffsetOut.Data && sp->OffsetOut.Remaining >= p->FrameBytes)
        ? (PUCHAR)sp->OffsetOut.Data
        : ((sp->StreamHeader && sp->StreamHeader->Data && sp->StreamHeader->FrameExtent >= p->FrameBytes)
            ? (PUCHAR)sp->StreamHeader->Data : NULL);
    if (!dstY || !sp->StreamHeader) {
        KsStreamPointerUnlock(sp, TRUE);
        ExReleaseRundownProtection(&p->ProcessRundown);
        return STATUS_SUCCESS;
    }

    BOOLEAN haveRaw = FALSE;
    BOOLEAN ispOk = FALSE;
    ULONG slotIdx = 0xFFFFFFFFu, rawStride = 0u, bytesUsed = 0u, seq = 0u, driverDrops = 0u;
    PVOID rawPtr = NULL;
    ULONGLONG qpc = 0ULL;

    if (d->HaveCam && d->Caps.HasSensor && d->Cam.AcquireFrame && d->Cam.ReleaseFrame) {
        NTSTATUS st = d->Cam.AcquireFrame(
            d->Cam.Header.Context, p->NotifyOnFrame ? 0u : 200u,
            &slotIdx, &rawPtr, &rawStride, &bytesUsed, &seq, &qpc, &driverDrops);
        if (!NT_SUCCESS(st) && p->NotifyOnFrame) {
            /* Leave this output pending. Waiting here holds the KS queue
             * across multiple frame periods and delays completed IRPs. */
            KsStreamPointerUnlock(sp, FALSE);
            ExReleaseRundownProtection(&p->ProcessRundown);
            return STATUS_PENDING;
        }
        if (NT_SUCCESS(st)) {
            const ULONG minStride = p->UseHwIsp ? p->OutWidth : (p->RawWidth * 2u);
            const ULONGLONG rows = p->UseHwIsp ? (p->OutHeight + p->OutHeight / 2u) : p->RawHeight;
            const ULONGLONG minBytes = (ULONGLONG)rawStride * rows;
            if (rawPtr && rawStride >= minStride && bytesUsed >= minBytes) {
                haveRaw = TRUE;
            } else {
                d->Cam.ReleaseFrame(d->Cam.Header.Context, slotIdx);
                slotIdx = 0xFFFFFFFFu;
            }
        }
    } else {
        LARGE_INTEGER sleepInterval;
        sleepInterval.QuadPart = -p->FrameDuration;
        KeDelayExecutionThread(KernelMode, FALSE, &sleepInterval);
    }

    PUCHAR dstUv = dstY + ((SIZE_T)p->OutWidth * p->OutHeight);
    if (haveRaw) {
        SUNXI_ISP_STATS stats;
        KIRQL irql;
        SUNXI_ISP_PARAMS ispLocal;
        KeAcquireSpinLock(&d->CtrlLock, &irql);
        d->Isp.AnalogGain16 = d->Ae.Gain16;
        ispLocal = d->Isp;
        KeReleaseSpinLock(&d->CtrlLock, irql);

        if (p->UseHwIsp) {
            /* Meter unadjusted input. Otherwise the exposure loop would
             * cancel brightness and AWB would see user saturation changes. */
            const uint8_t *srcY = (const uint8_t *)rawPtr;
            const uint8_t *srcUv = srcY + (SIZE_T)rawStride * p->OutHeight;
            const BOOLEAN settled = d->Cam.SetWhiteBalance(d->Cam.Header.Context,
                ispLocal.GainR, ispLocal.GainG, ispLocal.GainB);
            SunxiIspMeterNv12(srcY, srcUv, p->OutWidth, p->OutHeight, rawStride, rawStride,
                              settled ? &ispLocal : NULL, &stats);

            const BOOLEAN adjust = ispLocal.Brightness || ispLocal.Contrast != 100u || ispLocal.Saturation != 100u;
            KFLOATING_SAVE fpSave;
            const BOOLEAN simd = adjust && KeGetCurrentIrql() == PASSIVE_LEVEL &&
                NT_SUCCESS(KeSaveFloatingPointState(&fpSave));
            ispOk = SunxiIspCopyNv12(dstY, p->FrameBytes, srcY, bytesUsed, p->OutWidth, p->OutHeight,
                                     rawStride, &ispLocal, simd);
            if (simd) KeRestoreFloatingPointState(&fpSave);
        } else {
            ispOk = AvsProcessIspFrame(
                p, (const uint8_t *)rawPtr, rawStride, dstY, dstUv, &ispLocal, &stats);
        }
        d->Cam.ReleaseFrame(d->Cam.Header.Context, slotIdx);

        if (ispOk) {
            bool updateSensor = false;
            KeAcquireSpinLock(&d->CtrlLock, &irql);
            updateSensor = SunxiIsp3aStep(&d->Ae, &stats, &d->Isp, NULL, NULL) || d->AeRetry;
            d->Isp.AnalogGain16 = d->Ae.Gain16;
            KeReleaseSpinLock(&d->CtrlLock, irql);

            if (updateSensor) {
                AvsQueueExposureGain(d);
            }
        }
    }

    if (!haveRaw || !ispOk) {
        SunxiIspGenerateTestPatternNv12(dstY, dstUv, p->OutWidth, p->OutHeight,
                                        p->OutWidth, p->OutWidth, p->FrameIndex);
    }

    /* Hardware ISR TimestampQpc -> absolute 100 ns QPC PresentationTime (FrameServer timebase) */
    LONGLONG pts = 0LL;
    if (haveRaw && qpc != 0ULL && p->QpcFreq.QuadPart > 0) {
        pts = AvsQpcDeltaTo100ns(qpc, p->QpcFreq.QuadPart);
        if (p->FrameIndex > 0u && pts <= p->LastPts) pts = p->LastPts + 1LL;
    } else if (p->QpcFreq.QuadPart > 0) {
        LARGE_INTEGER nowQpc = KeQueryPerformanceCounter(NULL);
        pts = AvsQpcDeltaTo100ns((ULONGLONG)nowQpc.QuadPart, p->QpcFreq.QuadPart);
        if (p->FrameIndex > 0u && pts <= p->LastPts) pts = p->LastPts + 1LL;
    } else {
        pts = (LONGLONG)p->FrameIndex * p->FrameDuration;
    }
    p->LastPts = pts;

    /* Real DropCount from sequence gaps + hardware/ring FramesDropped */
    ULONGLONG dropCount = p->TotalSeqDrops;
    if (haveRaw) {
        if (p->HaveLastSequence && seq > p->LastSequence + 1u) {
            p->TotalSeqDrops += (ULONGLONG)(seq - p->LastSequence - 1u);
        }
        p->LastSequence = seq;
        p->HaveLastSequence = TRUE;
        if (!p->HaveBaseDriverDrops) {
            p->BaseDriverDrops = driverDrops;
            p->HaveBaseDriverDrops = TRUE;
        }
        const ULONGLONG drvDelta = (driverDrops >= p->BaseDriverDrops)
            ? (ULONGLONG)(driverDrops - p->BaseDriverDrops) : 0ULL;
        dropCount = (drvDelta > p->TotalSeqDrops) ? drvDelta : p->TotalSeqDrops;
    }

    sp->StreamHeader->DataUsed = p->FrameBytes;
    sp->StreamHeader->Duration = p->FrameDuration;
    sp->StreamHeader->PresentationTime.Time = pts;
    sp->StreamHeader->PresentationTime.Numerator = 1;
    sp->StreamHeader->PresentationTime.Denominator = 1;
    sp->StreamHeader->OptionsFlags =
        KSSTREAM_HEADER_OPTIONSF_TIMEVALID |
        KSSTREAM_HEADER_OPTIONSF_DURATIONVALID |
        KSSTREAM_HEADER_OPTIONSF_SPLICEPOINT;
    if (sp->StreamHeader->Size >= sizeof(KSSTREAM_HEADER) + sizeof(KS_FRAME_INFO)) {
        PKS_FRAME_INFO fi = (PKS_FRAME_INFO)(sp->StreamHeader + 1);
        fi->ExtendedHeaderSize = sizeof(KS_FRAME_INFO);
        fi->DropCount = (LONGLONG)dropCount;
        fi->PictureNumber = (LONGLONG)p->FrameIndex + 1LL + fi->DropCount;
        /* IMX214 emits a complete progressive frame. FRAME is zero, so
         * FRAME alone gets translated to MFSampleExtension_Interlaced=1
         * by the KS proxy, contradicting the negotiated progressive type. */
        fi->dwFrameFlags = KS_VIDEO_FLAG_FRAME | KS_VIDEO_FLAG_WEAVE;
        sp->StreamHeader->OptionsFlags |= KSSTREAM_HEADER_OPTIONSF_FRAMEINFO;
    }
    ++p->FrameIndex;

    /* DataUsed is already set above; eject stream pointer without double-adding OutUsed. */
    KsStreamPointerUnlock(sp, TRUE);
    ExReleaseRundownProtection(&p->ProcessRundown);
    return STATUS_SUCCESS;
}

/* ---- Pin dispatch callbacks ---- */

static NTSTATUS AvsPinCreate(_In_ PKSPIN Pin, _In_ PIRP Irp)
{
    UNREFERENCED_PARAMETER(Irp);
    PKSDEVICE ksDev = KsPinGetDevice(Pin);
    AVS_DEVICE_CTX *dev = (AVS_DEVICE_CTX *)ksDev->Context;
    if (!dev) return STATUS_DEVICE_NOT_READY;

    AVS_PIN_CTX *ctx = (AVS_PIN_CTX *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*ctx), AVS_TAG);
    if (!ctx) return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Dev = dev;
    ctx->Pin = Pin;
    ctx->OutWidth = 1920u;
    ctx->OutHeight = 1080u;
    ctx->RawWidth = 1920u;
    ctx->RawHeight = 1080u;
    ctx->TargetFps = 30u;
    ctx->FrameDuration = AVS_FRAME_TIME_30FPS;
    ctx->FrameBytes = (1920u * 1080u * 3u) / 2u;
    (VOID)KeQueryPerformanceCounter(&ctx->QpcFreq);
    ExInitializeRundownProtection(&ctx->ProcessRundown);
    ExWaitForRundownProtectionRelease(&ctx->ProcessRundown);
    ctx->ProcessRundownArmed = FALSE;

    if (Pin->ConnectionFormat &&
        Pin->ConnectionFormat->FormatSize >= sizeof(KS_DATAFORMAT_VIDEOINFOHEADER)) {
        (VOID)AvsApplyVideoFormat(ctx, (const KS_DATAFORMAT_VIDEOINFOHEADER *)Pin->ConnectionFormat);
    }

    Pin->StreamHeaderSize = sizeof(KSSTREAM_HEADER) + sizeof(KS_FRAME_INFO);
    Pin->Context = ctx;
    return STATUS_SUCCESS;
}

static VOID AvsStopPinStream(_Inout_ AVS_PIN_CTX *p)
{
    if (!p->Running) return;
    p->Running = FALSE;

    /* Prevent new async 3A workitems, halt camera DMA (wakes AcquireFrame), then join workers. */
    if (p->Dev) {
        KIRQL irql;
        KeAcquireSpinLock(&p->Dev->CtrlLock, &irql);
        p->Dev->AeWorkShutdown = TRUE;
        p->Dev->AeStreaming = FALSE;
        p->Dev->AeWorkPending = FALSE;
        KeReleaseSpinLock(&p->Dev->CtrlLock, irql);

        if (p->Dev->HaveCam && p->Dev->Caps.HasSensor) {
            p->Dev->Cam.StopStream(p->Dev->Cam.Header.Context);
        }
    }

    if (p->ProcessRundownArmed) {
        ExWaitForRundownProtectionRelease(&p->ProcessRundown);
        p->ProcessRundownArmed = FALSE;
    }

    AvsStopIspWorkers(p);
    if (p->Dev) {
        AvsDrainAeWork(p->Dev, TRUE);
    }
}

static NTSTATUS AvsPinClose(_In_ PKSPIN Pin, _In_ PIRP Irp)
{
    UNREFERENCED_PARAMETER(Irp);
    AVS_PIN_CTX *p = (AVS_PIN_CTX *)Pin->Context;
    if (p) {
        AvsStopPinStream(p);
        ExFreePoolWithTag(p, AVS_TAG);
        Pin->Context = NULL;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AvsPinSetDataFormat(
    _In_ PKSPIN Pin,
    _In_opt_ PKSDATAFORMAT OldFormat,
    _In_opt_ PKSMULTIPLE_ITEM OldAttributeList,
    _In_ const KSDATARANGE *DataRange,
    _In_opt_ const KSATTRIBUTE_LIST *AttributeRange)
{
    UNREFERENCED_PARAMETER(OldFormat);
    UNREFERENCED_PARAMETER(OldAttributeList);
    UNREFERENCED_PARAMETER(DataRange);
    UNREFERENCED_PARAMETER(AttributeRange);

    if (!Pin->ConnectionFormat ||
        Pin->ConnectionFormat->FormatSize < sizeof(KS_DATAFORMAT_VIDEOINFOHEADER)) {
        return STATUS_NO_MATCH;
    }
    const KS_DATAFORMAT_VIDEOINFOHEADER *fmt = (const KS_DATAFORMAT_VIDEOINFOHEADER *)Pin->ConnectionFormat;
    AVS_PIN_CTX *p = (AVS_PIN_CTX *)Pin->Context;
    if (p) {
        return AvsApplyVideoFormat(p, fmt) ? STATUS_SUCCESS : STATUS_NO_MATCH;
    }
    const LONG w = fmt->VideoInfoHeader.bmiHeader.biWidth;
    const LONG h = (fmt->VideoInfoHeader.bmiHeader.biHeight < 0)
        ? -fmt->VideoInfoHeader.bmiHeader.biHeight : fmt->VideoInfoHeader.bmiHeader.biHeight;
    return ((w == 1920 && h == 1080) || (w == 1280 && h == 720) || (w == 3840 && h == 2160))
        ? STATUS_SUCCESS : STATUS_NO_MATCH;
}

static NTSTATUS AvsPinSetDeviceState(_In_ PKSPIN Pin, _In_ KSSTATE ToState, _In_ KSSTATE FromState)
{
    UNREFERENCED_PARAMETER(FromState);
    AVS_PIN_CTX *p = (AVS_PIN_CTX *)Pin->Context;
    if (!p || !p->Dev) return STATUS_DEVICE_NOT_READY;
    AVS_DEVICE_CTX *d = p->Dev;

    if (ToState == KSSTATE_RUN && !p->Running) {
        p->FrameIndex = 0u;
        p->BaseQpc = 0ULL; p->HaveBaseQpc = FALSE; p->LastPts = 0LL;
        p->LastSequence = 0u; p->HaveLastSequence = FALSE;
        p->TotalSeqDrops = 0ULL; p->BaseDriverDrops = 0u; p->HaveBaseDriverDrops = FALSE;
        (VOID)KeQueryPerformanceCounter(&p->QpcFreq);

        ULONG vts = (d->Caps.NativeVts > 16u) ? d->Caps.NativeVts : 2128u;
        ULONG lineTimeNs = (d->Caps.NativeLineTimeNs > 0u) ? d->Caps.NativeLineTimeNs : 15650u;
        p->UseHwIsp = FALSE;

        if (d->HaveCam && d->Cam.QueryCaps) {
            d->Cam.QueryCaps(d->Cam.Header.Context, &d->Caps);
        }

        if (d->HaveCam && d->Caps.HasSensor) {
            SUNXI_CAMERA_MODE_INFO modeInfo;
            if (d->Cam.QueryModeInfo &&
                NT_SUCCESS(d->Cam.QueryModeInfo(
                    d->Cam.Header.Context, p->RawWidth, p->RawHeight, p->TargetFps, &modeInfo))) {
                if (modeInfo.Vts > 16u) vts = modeInfo.Vts;
                if (modeInfo.LineTimeNs > 0u) lineTimeNs = modeInfo.LineTimeNs;
                /* Preserve the negotiated media type, but describe the
                 * actual duration of each frame (notably 4K at 20.41 Hz). */
                if (modeInfo.Vts > 16u && modeInfo.LineTimeNs > 0u)
                    p->FrameDuration = ((LONGLONG)vts * lineTimeNs + 50) / 100;
            }
            NTSTATUS st = STATUS_NOT_SUPPORTED;
            if (d->Caps.HwIspEnabled && d->Cam.StartStreamEx && d->Cam.SetWhiteBalance) {
                st = d->Cam.StartStreamEx(
                    d->Cam.Header.Context, p->OutWidth, p->OutHeight, p->TargetFps, AVS_FMT_NV12);
                if (NT_SUCCESS(st)) {
                    p->UseHwIsp = TRUE;
                }
            }
            if (!p->UseHwIsp) {
                st = d->Cam.StartStreamEx
                    ? d->Cam.StartStreamEx(d->Cam.Header.Context, p->RawWidth, p->RawHeight, p->TargetFps, AVS_FMT_RAW10)
                    : d->Cam.StartStream(d->Cam.Header.Context, p->RawWidth, p->RawHeight, AVS_FMT_RAW10);
                if (!NT_SUCCESS(st)) return st;
            }
        }

        /* Reset 3A for new sensor mode while preserving user KS control overrides. */
        BOOLEAN queueManual = FALSE;
        KIRQL irql;
        KeAcquireSpinLock(&d->CtrlLock, &irql);
        const bool manExp = d->Ae.ManualExposure;
        const bool manGain = d->Ae.ManualGain;
        const bool manWb = d->Ae.ManualWb;
        const uint32_t savedGain = d->Ae.Gain16;
        const uint32_t savedPowerHz = d->Ae.PowerLineHz;
        const uint32_t savedKelvin = d->Ae.WbKelvin;
        const uint32_t savedGr = d->Isp.GainR, savedGg = d->Isp.GainG, savedGb = d->Isp.GainB;
        const int32_t savedBright = d->Isp.Brightness;
        const uint32_t savedContrast = d->Isp.Contrast;
        const uint32_t savedSat = d->Isp.Saturation;

        SunxiIspDefaultParams(&d->Isp);
        d->Isp.Brightness = savedBright;
        d->Isp.Contrast = savedContrast;
        d->Isp.Saturation = savedSat;
        if (manWb) {
            d->Isp.GainR = savedGr;
            d->Isp.GainG = savedGg;
            d->Isp.GainB = savedGb;
        }

        SunxiIsp3aInit(&d->Ae, vts, vts - 10u, 16u);
        SunxiIsp3aSetMode(&d->Ae, vts, lineTimeNs);
        d->Ae.PowerLineHz = savedPowerHz;
        if (p->UseHwIsp && !manWb) {
            d->Isp.GainR = d->Ae.AwbGainR;
            d->Isp.GainG = d->Ae.AwbGainG;
            d->Isp.GainB = d->Ae.AwbGainB;
        }
        if (savedKelvin >= 2800u && savedKelvin <= 7500u) d->Ae.WbKelvin = savedKelvin;
        d->Ae.ManualExposure = manExp;
        d->Ae.ManualGain = manGain;
        d->Ae.ManualWb = manWb;
        if (manExp) {
            d->Ae.ExpLines = SunxiIspExposureLines(d->ManualExposureEv, &d->Ae);
        }
        if (manGain) {
            d->Ae.Gain16 = (savedGain > d->Ae.MaxGain16) ? d->Ae.MaxGain16 :
                           ((savedGain < d->Ae.MinGain16) ? d->Ae.MinGain16 : savedGain);
        }
        if (manWb) {
            d->Ae.AwbGainR = savedGr;
            d->Ae.AwbGainG = savedGg;
            d->Ae.AwbGainB = savedGb;
        }
        d->Isp.AnalogGain16 = d->Ae.Gain16;
        queueManual = manExp || manGain;
        d->AeRetry = FALSE;
        d->AeStreaming = TRUE;
        KeReleaseSpinLock(&d->CtrlLock, irql);

        if (!p->UseHwIsp) {
            AvsStartIspWorkers(p);
        }
        p->NotifyOnFrame = d->HaveCam && d->Caps.HasSensor && d->Cam.RegisterFrameReady &&
            NT_SUCCESS(d->Cam.RegisterFrameReady(d->Cam.Header.Context, AvsFrameReady, Pin));
        ExReInitializeRundownProtection(&p->ProcessRundown);
        p->ProcessRundownArmed = TRUE;
        p->Running = TRUE;
        if (queueManual) {
            AvsQueueExposureGain(d);
        }
    } else if (ToState != KSSTATE_RUN && p->Running) {
        AvsStopPinStream(p);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AvsPinIntersect(
    _In_ PVOID Context,
    _In_ PIRP Irp,
    _In_ PKSP_PIN PinInstance,
    _In_ PKSDATARANGE CallerDataRange,
    _In_ PKSDATARANGE DescriptorDataRange,
    _In_ ULONG BufferSize,
    _Out_writes_bytes_opt_(BufferSize) PVOID Data,
    _Out_ PULONG DataSize)
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Irp);
    UNREFERENCED_PARAMETER(PinInstance);

    if (DescriptorDataRange->FormatSize < sizeof(KS_DATARANGE_VIDEO)) {
        return STATUS_NO_MATCH;
    }
    const KS_DATARANGE_VIDEO *vr = (const KS_DATARANGE_VIDEO *)DescriptorDataRange;

    if (CallerDataRange && CallerDataRange->FormatSize >= sizeof(KS_DATARANGE_VIDEO)) {
        const KS_DATARANGE_VIDEO *cr = (const KS_DATARANGE_VIDEO *)CallerDataRange;
        if (!RtlEqualMemory(&CallerDataRange->SubFormat, &g_GuidNull, sizeof(GUID)) &&
            !RtlEqualMemory(&CallerDataRange->SubFormat, &g_SubtypeNv12, sizeof(GUID))) {
            return STATUS_NO_MATCH;
        }
        const LONG cw = cr->VideoInfoHeader.bmiHeader.biWidth;
        const LONG ch = (cr->VideoInfoHeader.bmiHeader.biHeight < 0)
            ? -cr->VideoInfoHeader.bmiHeader.biHeight : cr->VideoInfoHeader.bmiHeader.biHeight;
        if (cw != 0 && ch != 0 &&
            (cw != vr->VideoInfoHeader.bmiHeader.biWidth || ch != vr->VideoInfoHeader.bmiHeader.biHeight)) {
            return STATUS_NO_MATCH;
        }
        if (cr->ConfigCaps.MinFrameInterval > 0 && cr->ConfigCaps.MaxFrameInterval > 0) {
            if (vr->ConfigCaps.MaxFrameInterval < cr->ConfigCaps.MinFrameInterval ||
                vr->ConfigCaps.MinFrameInterval > cr->ConfigCaps.MaxFrameInterval) {
                return STATUS_NO_MATCH;
            }
        }
    }

    const ULONG needed = sizeof(KS_DATAFORMAT_VIDEOINFOHEADER);
    *DataSize = needed;
    if (BufferSize == 0u) return STATUS_BUFFER_OVERFLOW;
    if (BufferSize < needed) return STATUS_BUFFER_TOO_SMALL;

    KS_DATAFORMAT_VIDEOINFOHEADER *out = (KS_DATAFORMAT_VIDEOINFOHEADER *)Data;
    RtlZeroMemory(out, needed);
    out->DataFormat = vr->DataRange;
    out->DataFormat.FormatSize = needed;
    out->DataFormat.SampleSize = vr->VideoInfoHeader.bmiHeader.biSizeImage;
    out->VideoInfoHeader = vr->VideoInfoHeader;
    return STATUS_SUCCESS;
}

/* ---- AVStream Descriptors ---- */

#define MAKE_NV12_RANGE(name, w, h, fps, frameTime) \
static const KS_DATARANGE_VIDEO name = { \
    { sizeof(KS_DATARANGE_VIDEO), 0u, ((w) * (h) * 3u) / 2u, 0u, \
      { STATIC_KSDATAFORMAT_TYPE_VIDEO }, \
      { 0x3231564Eu, 0x0000u, 0x0010u, { 0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u } }, \
      { STATIC_KSDATAFORMAT_SPECIFIER_VIDEOINFO } }, \
    TRUE, TRUE, 0u, 0u, \
    { { STATIC_KSDATAFORMAT_SPECIFIER_VIDEOINFO }, KS_AnalogVideo_None, \
      { (w), (h) }, { (w), (h) }, { (w), (h) }, 1u, 1u, 1u, 1u, \
      { (w), (h) }, { (w), (h) }, 1u, 1u, 1u, 1u, 1u, 1u, \
      (frameTime), (frameTime), \
      (ULONG)(((ULONGLONG)(w) * (h) * 12ULL) * (ULONGLONG)(fps)), \
      (ULONG)(((ULONGLONG)(w) * (h) * 12ULL) * (ULONGLONG)(fps)) }, \
    { { 0, 0, (w), (h) }, { 0, 0, (w), (h) }, \
      (ULONG)(((ULONGLONG)(w) * (h) * 12ULL) * (ULONGLONG)(fps)), 0u, (frameTime), \
      { sizeof(KS_BITMAPINFOHEADER), (w), (h), 1u, 12u, FOURCC_NV12, ((w) * (h) * 3u) / 2u, 0, 0, 0u, 0u } } \
}

MAKE_NV12_RANGE(g_Range1080p30, 1920, 1080, 30, AVS_FRAME_TIME_30FPS);
MAKE_NV12_RANGE(g_Range1080p60, 1920, 1080, 60, AVS_FRAME_TIME_60FPS);
MAKE_NV12_RANGE(g_Range720p30,  1280,  720, 30, AVS_FRAME_TIME_30FPS);
MAKE_NV12_RANGE(g_Range4k30,    3840, 2160, 30, AVS_FRAME_TIME_30FPS);

static const PKSDATARANGE g_PinDataRanges[] = {
    (PKSDATARANGE)&g_Range1080p30,
    (PKSDATARANGE)&g_Range1080p60,
    (PKSDATARANGE)&g_Range720p30,
    (PKSDATARANGE)&g_Range4k30
};

static const KSPIN_DISPATCH g_PinDispatch = {
    AvsPinCreate, AvsPinClose, AvsPinProcess, NULL, AvsPinSetDataFormat, AvsPinSetDeviceState,
    NULL, NULL, NULL, NULL
};

static DECLARE_SIMPLE_FRAMING_EX(
    g_PinFraming,
    STATIC_KSMEMORY_TYPE_KERNEL_NONPAGED,
    KSALLOCATOR_REQUIREMENTF_SYSTEM_MEMORY | KSALLOCATOR_REQUIREMENTF_PREFERENCES_ONLY,
    4u,
    FILE_64_BYTE_ALIGNMENT,
    (1280u * 720u * 3u) / 2u,
    (3840u * 2160u * 3u) / 2u);

static const GUID g_KsNameFilter = { STATIC_KSNAME_Filter };
static const GUID g_PinNameVideoCapture = { STATIC_PINNAME_VIDEO_CAPTURE };

static const KSPIN_DESCRIPTOR_EX g_PinDescriptors[] = {
    {
        &g_PinDispatch,
        NULL,
        {
            0u, NULL, 0u, NULL,
            RTL_NUMBER_OF(g_PinDataRanges), g_PinDataRanges,
            KSPIN_DATAFLOW_OUT,
            KSPIN_COMMUNICATION_BOTH,
            &g_PinNameVideoCapture,
            &g_PinNameVideoCapture,
            0u
        },
        KSPIN_FLAG_PROCESS_IN_RUN_STATE_ONLY |
        KSPIN_FLAG_FIXED_FORMAT,
        1u, 0u,
        &g_PinFraming,
        AvsPinIntersect
    }
};

DEFINE_KSAUTOMATION_TABLE(g_FilterAutomation) {
    DEFINE_KSAUTOMATION_PROPERTIES(g_AvsFilterPropSets),
    DEFINE_KSAUTOMATION_METHODS_NULL,
    DEFINE_KSAUTOMATION_EVENTS_NULL
};

static const GUID g_FilterCategories[] = {
    STATIC_KSCATEGORY_VIDEO_CAMERA,
    STATIC_KSCATEGORY_CAPTURE,
    STATIC_KSCATEGORY_VIDEO
};

static const KSFILTER_DESCRIPTOR g_FilterDescriptor = {
    NULL,
    &g_FilterAutomation,
    KSFILTER_DESCRIPTOR_VERSION,
    0u,
    &g_KsNameFilter,
    DEFINE_KSFILTER_PIN_DESCRIPTORS(g_PinDescriptors),
    DEFINE_KSFILTER_CATEGORIES(g_FilterCategories),
    0u, sizeof(KSNODE_DESCRIPTOR), NULL,
    0u, NULL,
    NULL
};

static const KSFILTER_DESCRIPTOR *g_FilterDescriptors[] = {
    &g_FilterDescriptor
};

/* ---- Device dispatch ---- */

static NTSTATUS AvsDeviceAdd(_In_ PKSDEVICE Device)
{
    AVS_DEVICE_CTX *d = (AVS_DEVICE_CTX *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*d), AVS_TAG);
    if (!d) return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(d, sizeof(*d));
    d->KsDevice = Device;
    d->ManualExposureEv = -5;
    KeInitializeSpinLock(&d->CtrlLock);
    KeInitializeEvent(&d->AeWorkIdleEvent, NotificationEvent, TRUE);
    d->AeWorkItem = IoAllocateWorkItem(Device->FunctionalDeviceObject);
    if (!d->AeWorkItem) {
        ExFreePoolWithTag(d, AVS_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    SunxiIspDefaultParams(&d->Isp);
    SunxiIsp3aInit(&d->Ae, 2128u, 1000u, 16u);
    SunxiIsp3aSetMode(&d->Ae, 2128u, 15650u);
    Device->Context = d;
    return STATUS_SUCCESS;
}

static NTSTATUS AvsDeviceStart(
    _In_ PKSDEVICE Device,
    _In_ PIRP Irp,
    _In_opt_ PCM_RESOURCE_LIST TranslatedResources,
    _In_opt_ PCM_RESOURCE_LIST UntranslatedResources)
{
    UNREFERENCED_PARAMETER(Irp);
    UNREFERENCED_PARAMETER(TranslatedResources);
    UNREFERENCED_PARAMETER(UntranslatedResources);

    AVS_DEVICE_CTX *d = (AVS_DEVICE_CTX *)Device->Context;
    if (!d) return STATUS_DEVICE_NOT_READY;

    KIRQL irql;
    KeAcquireSpinLock(&d->CtrlLock, &irql);
    d->AeWorkShutdown = FALSE;
    KeReleaseSpinLock(&d->CtrlLock, irql);

    NTSTATUS st = QueryParentCameraInterface(Device->NextDeviceObject, SUNXI_CAMERA_KERNEL_INTERFACE_VERSION, &d->Cam);
    if (st == STATUS_NOT_SUPPORTED || st == STATUS_INVALID_PARAMETER || st == STATUS_BUFFER_TOO_SMALL) {
        st = QueryParentCameraInterface(Device->NextDeviceObject, 3u, &d->Cam);
    }
    if (st == STATUS_NOT_SUPPORTED || st == STATUS_INVALID_PARAMETER || st == STATUS_BUFFER_TOO_SMALL) {
        /* A V2 parent cannot update ISP gains. Keep its RAW10 path usable
         * while PnP replaces both drivers during an online upgrade. */
        st = QueryParentCameraInterface(Device->NextDeviceObject, 2u, &d->Cam);
    }
    if (NT_SUCCESS(st)) {
        d->HaveCam = TRUE;
        if (d->Cam.QueryCaps) {
            d->Cam.QueryCaps(d->Cam.Header.Context, &d->Caps);
            if (d->Caps.NativeVts > 16u) {
                const ULONG lineNs = d->Caps.NativeLineTimeNs ? d->Caps.NativeLineTimeNs : 15650u;
                SunxiIsp3aInit(&d->Ae, d->Caps.NativeVts, 1000u, 16u);
                SunxiIsp3aSetMode(&d->Ae, d->Caps.NativeVts, lineNs);
            }
        }
    }
    return STATUS_SUCCESS;
}

static VOID AvsDeviceStop(_In_ PKSDEVICE Device, _In_ PIRP Irp)
{
    UNREFERENCED_PARAMETER(Irp);
    AVS_DEVICE_CTX *d = (AVS_DEVICE_CTX *)Device->Context;
    if (!d) return;
    AvsDrainAeWork(d, FALSE);
    if (d->HaveCam) {
        if (d->AeStreaming) d->Cam.StopStream(d->Cam.Header.Context);
        if (d->Cam.Header.InterfaceDereference) {
            d->Cam.Header.InterfaceDereference(d->Cam.Header.Context);
        }
        RtlZeroMemory(&d->Cam, sizeof(d->Cam));
        d->HaveCam = FALSE;
    }
}

static VOID AvsDeviceRemove(_In_ PKSDEVICE Device, _In_ PIRP Irp)
{
    AvsDeviceStop(Device, Irp);
    AVS_DEVICE_CTX *d = (AVS_DEVICE_CTX *)Device->Context;
    if (d) {
        if (d->AeWorkItem) {
            IoFreeWorkItem(d->AeWorkItem);
            d->AeWorkItem = NULL;
        }
        ExFreePoolWithTag(d, AVS_TAG);
        Device->Context = NULL;
    }
}

static const KSDEVICE_DISPATCH g_DeviceDispatch = {
    .Add = AvsDeviceAdd,
    .Start = AvsDeviceStart,
    .Stop = AvsDeviceStop,
    .Remove = AvsDeviceRemove
};

static const KSDEVICE_DESCRIPTOR g_DeviceDescriptor = {
    &g_DeviceDispatch,
    RTL_NUMBER_OF(g_FilterDescriptors),
    g_FilterDescriptors,
    KSDEVICE_DESCRIPTOR_VERSION
};

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    return KsInitializeDriver(DriverObject, RegistryPath, &g_DeviceDescriptor);
}
