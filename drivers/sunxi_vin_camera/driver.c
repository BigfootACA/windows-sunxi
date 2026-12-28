/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <initguid.h>
#include <wdf.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "capture_bounds.h"
#include "vin_hw.h"
#include "cam_ring.h"
#include "cam_frames.h"
#include "cam_pipeline.h"
#include "cam_kernel_interface.h"

NTSTATUS CamCreateAvstreamChild(_In_ WDFDEVICE Parent, _In_ PVOID CamContext);

/* {C930F101-9300-4E12-8B93-557200000930} */
DEFINE_GUID(GUID_DEVINTERFACE_SUNXI_CAMERA,
    0xc930f101, 0x9300, 0x4e12, 0x8b, 0x93, 0x55, 0x72, 0x00, 0x00, 0x09, 0x30);

#define CAM_STOP_DRAIN_MS               250u            /* CAP_EN = 0 lets the writer finish its frame */

typedef struct _SUNXI_CAM_STREAM_REQ {
    ULONG Width;
    ULONG Height;
    ULONG StrideY;
    ULONG StrideC;
    ULONG Format;   /* SUNXI_VIN_FORMAT */
    ULONG FrameBytes;
    ULONG HFlip;
    ULONG VFlip;
} SUNXI_CAM_STREAM_REQ;

typedef struct _SUNXI_CAM_FRAME_HDR {
    ULONG Sequence;
    ULONG BytesUsed;
    ULONGLONG TimestampQpc;
    /* Followed immediately by BytesUsed pixel bytes */
} SUNXI_CAM_FRAME_HDR;

typedef struct _SUNXI_CAM_STATS_OUT {
    ULONG Streaming;
    ULONG FramesCaptured;
    ULONG FramesDropped;
    ULONG FifoOverflows;
    ULONG FrameBytes;
} SUNXI_CAM_STATS_OUT;

typedef struct _CAM_DEVICE {
    WDFDEVICE Device;
    WDFINTERRUPT Interrupt;         /* CSIC_DMA0 IRQ (index 0) */
    WDFINTERRUPT IspInterrupt;      /* optional ISP0 IRQ (index 1) */
    WDFINTERRUPT VippInterrupt;     /* optional VIPP0 IRQ (index 2) */
    CAM_MMIO Dma;                   /* CSIC_DMAn window (the writer) */
    CAM_PIPELINE Pipe;              /* CSIC_CCU/TOP, MIPI, CSI Parser, optional ISP0/VIPP0, IMX214 */
    ULONG DmaIndex;                 /* n of CSIC_DMAn, from the window's physical base */
    CAM_FRAME_MGR FrameMgr;         /* 4-slot IOMMU / contiguous DMA ring + optional ISP0 workspace */
    KMUTEX Lock;
    KEVENT DoneEvent;
    EX_RUNDOWN_REF FrameRundown;    /* guards borrowed zero-copy frame VA against StopStream/Free */
    BOOLEAN FrameRundownArmed;      /* Lock */
    volatile LONG BorrowedSlotMask; /* bitmask of slots currently borrowed via AcquireFrame */
    BOOLEAN DmaRunning;             /* SunxiVinHwStart since the last full stop (Lock) */
    /* Protected by IspInterrupt, independent of the DMA ring interrupt. */
    BOOLEAN StreamHwIsp;
    SUNXI_VIN_ISP600_ADDRS IspAddrs;
    SUNXI_ISP_WB_STATE IspWb;
    /* Under the interrupt lock (WdfInterruptAcquireLock; the ISR holds it): */
    BOOLEAN Streaming;
    PFN_SUNXI_CAM_FRAME_READY FrameReady;
    PVOID NotifyContext;
    CAM_RING Ring;
    ULONGLONG SlotTimestampQpc[CAM_RING_MAX_SLOTS];
    ULONG StreamFrameBytes;
    ULONG StreamStrideY;
    ULONG StreamLumaBytes;
    BOOLEAN StreamTwoPlanes;
    /* One CPU borrower at a time. Read at stop after draining FrameRundown. */
    ULONGLONG ReturnTicksMax;
    ULONGLONG ReturnTicksSum;
    ULONG ReturnedFrames;
    /* ISR -> DPC */
    volatile LONG FrameSignal;
    volatile LONG ErrorBits;
    volatile LONG FramesCaptured;
    volatile LONG FramesDropped;
    volatile LONG FifoOverflows;
    volatile LONG IspErrorBits;
    volatile LONG IspInter0;
    volatile LONG IspInter2;
    volatile LONG IspFrames;
    volatile LONG VippErrorBits;
} CAM_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CAM_DEVICE, CamDev)

static SUNXI_VIN_HW_IO MakeVinIo(_In_ CAM_DEVICE *d)
{
    return CamMakeIo(&d->Dma);
}

/*
 * Lock held, PASSIVE_LEVEL, device in D0. Turns the writer fully off. A running writer
 * first only loses CAP_EN, which lets it finish the frame it is in (TRM p.1052, CD); the
 * frame memory stays in use until CAP_STA drops (or CAM_STOP_DRAIN_MS passes).
 */
static VOID CamHwHalt(_Inout_ CAM_DEVICE *d)
{
    if (!d->Dma.Va) return;
    SUNXI_VIN_HW_IO io = MakeVinIo(d);
    if (d->DmaRunning) {
        SunxiVinHwStopCapture(&io);
        ULONG waited = 0u;
        LARGE_INTEGER ms;
        ms.QuadPart = -10000LL;
        while (SunxiVinHwCaptureBusy(&io) && waited < CAM_STOP_DRAIN_MS) {
            KeDelayExecutionThread(KernelMode, FALSE, &ms);
            ++waited;
        }
        if (waited >= CAM_STOP_DRAIN_MS) {
            TraceLoggingWrite(SunxiTrace, "SunxiCamDrainTimeout", TraceLoggingUInt32(waited, "WaitedMs"));
        }
    }
    SunxiVinHwStop(&io);
    d->DmaRunning = FALSE;
}

/*
 * Lock held, PASSIVE_LEVEL. Ends the stream, drains any in-flight zero-copy
 * AcquireFrame/ReleaseFrame holders via FrameRundown, and when powered stops
 * the writer. The frame ring stays mapped until CamFrameMgrFree.
 */
static VOID CamStopLocked(_Inout_ CAM_DEVICE *d, _In_ BOOLEAN Powered)
{
    if (d->Interrupt) {
        WdfInterruptAcquireLock(d->Interrupt);
        d->Streaming = FALSE;
        d->FrameReady = NULL;
        d->NotifyContext = NULL;
        WdfInterruptReleaseLock(d->Interrupt);
    } else {
        d->Streaming = FALSE;
    }
    if (d->IspInterrupt) {
        WdfInterruptAcquireLock(d->IspInterrupt);
        d->StreamHwIsp = FALSE;
        WdfInterruptReleaseLock(d->IspInterrupt);
    }

    /* Wake any waiter blocked in AcquireFrame / DequeueFrame, then drain borrowed VA holders. */
    KeSetEvent(&d->DoneEvent, IO_NO_INCREMENT, FALSE);
    if (d->FrameRundownArmed) {
        ExWaitForRundownProtectionRelease(&d->FrameRundown);
        d->FrameRundownArmed = FALSE;
        LARGE_INTEGER freq;
        (VOID)KeQueryPerformanceCounter(&freq);
        const ULONGLONG hz = (ULONGLONG)freq.QuadPart;
        const ULONG returned = d->ReturnedFrames;
        TraceLoggingWrite(SunxiTrace, "SunxiCamStreamEnd",
            TraceLoggingUInt32((ULONG)d->FramesCaptured, "Captured"),
            TraceLoggingUInt32(returned, "Returned"),
            TraceLoggingUInt32((ULONG)d->FramesDropped, "Dropped"),
            TraceLoggingUInt32((ULONG)d->FifoOverflows, "Fifo"),
            TraceLoggingUInt64(returned ? (d->ReturnTicksSum / returned) * 1000000ull / hz : 0u, "MeanReturnUs"),
            TraceLoggingUInt64(d->ReturnTicksMax * 1000000ull / hz, "MaxReturnUs"));
    }

    if (d->Interrupt) {
        WdfInterruptAcquireLock(d->Interrupt);
        (void)CamRingInit(&d->Ring, 1u);
        WdfInterruptReleaseLock(d->Interrupt);
    }

    if (Powered) CamHwHalt(d);
    CamPipelineStop(&d->Pipe, Powered);
}

static EVT_WDF_INTERRUPT_ISR CamIsr;
static EVT_WDF_INTERRUPT_DPC CamDpc;
static EVT_WDF_INTERRUPT_ISR CamIspIsr;
static EVT_WDF_INTERRUPT_DPC CamIspDpc;
static EVT_WDF_INTERRUPT_ISR CamVippIsr;
static EVT_WDF_INTERRUPT_DPC CamVippDpc;

/* DIRQL, interrupt lock held by the framework. */
static BOOLEAN CamIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);
    CAM_DEVICE *d = CamDev(WdfInterruptGetDevice(Interrupt));
    if (!d || !d->Dma.Va) return FALSE;
    SUNXI_VIN_HW_IO io = MakeVinIo(d);
    const uint32_t sta = SunxiVinHwAckIrq(&io);
    if (sta == 0u) return FALSE;

    BOOLEAN dpc = FALSE;
    if (sta & CSIC_DMA_INT_ERRORS) {
        InterlockedOr(&d->ErrorBits, (LONG)(sta & CSIC_DMA_INT_ERRORS));
        if (sta & (CSIC_DMA_INT_FIFO_OF | CSIC_DMA_INT_LI_OF | CSIC_DMA_INT_BUF_ADDR_UNDERFLOW |
                   CSIC_DMA_INT_BUF_ADDR_OVERFLOW)) {
            InterlockedIncrement(&d->FifoOverflows);
        }
        if (sta & CSIC_DMA_INT_FRM_LOST) InterlockedIncrement(&d->FramesDropped);
        dpc = TRUE;
    }

    if (d->Streaming) {
        const uint32_t droppedBefore = d->Ring.Dropped;
        /* Both pending: the end of one frame and the start of the next, so FD first. */
        if ((sta & CSIC_DMA_INT_FD) && CamRingOnFrameDone(&d->Ring)) {
            d->SlotTimestampQpc[d->Ring.Ready] = (ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart;
            InterlockedIncrement(&d->FramesCaptured);
            InterlockedExchange(&d->FrameSignal, 1);
            dpc = TRUE;
        }
        if (sta & CSIC_DMA_INT_VS) {
            /* The registers were just latched for this frame: what is written now is for the next. */
            bool changed = false;
            const uint32_t next = CamRingOnVsync(&d->Ring, &changed);
            if (changed) {
                const uint64_t base = CamFrameMgrSlotDma(&d->FrameMgr, next);
                (void)SunxiVinHwSetBuffer(&io, base, d->StreamTwoPlanes ? base + d->StreamLumaBytes : 0u);
            }
        }
        if (d->Ring.Dropped != droppedBefore) {
            InterlockedAdd(&d->FramesDropped, (LONG)(d->Ring.Dropped - droppedBefore));
        }
    } else if (sta & (CSIC_DMA_INT_FD | CSIC_DMA_INT_CD)) {
        /* CAPTURE (one slot): no further frame may start into the slot about to be read. */
        SunxiVinHwStopCapture(&io);
        if (sta & CSIC_DMA_INT_FD) InterlockedIncrement(&d->FramesCaptured);
        InterlockedExchange(&d->FrameSignal, 1);
        dpc = TRUE;
    }
    if (dpc) WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

static VOID CamDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    CAM_DEVICE *d = CamDev(AssociatedObject);
    if (!d) return;
    const LONG errors = InterlockedExchange(&d->ErrorBits, 0);
    if (errors != 0) {
        TraceLoggingWrite(SunxiTrace, "SunxiCamDmaErrors", TraceLoggingHexUInt32((ULONG)errors, "IntSta"));
    }
    if (InterlockedExchange(&d->FrameSignal, 0) != 0) {
        KeSetEvent(&d->DoneEvent, IO_NO_INCREMENT, FALSE);
        /* Stop removes the callback under the interrupt lock, then drains
         * the rundown reference before the AVStream pin can be closed. */
        if (ExAcquireRundownProtection(&d->FrameRundown)) {
            WdfInterruptAcquireLock(Interrupt);
            PFN_SUNXI_CAM_FRAME_READY notify = d->FrameReady;
            PVOID context = d->NotifyContext;
            WdfInterruptReleaseLock(Interrupt);
            if (notify) notify(context);
            ExReleaseRundownProtection(&d->FrameRundown);
        }
    }
}

static BOOLEAN CamIspIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);
    CAM_DEVICE *d = CamDev(WdfInterruptGetDevice(Interrupt));
    if (!d || !d->Pipe.Isp0.Va) return FALSE;
    SUNXI_VIN_HW_IO ispIo = CamMakeIo(&d->Pipe.Isp0);
    uint32_t i0 = 0u, i1 = 0u, i2 = 0u;
    const uint32_t sta = SunxiIspAckIrq(&ispIo, &i0, &i1, &i2);
    if (sta == 0u) return FALSE;

    if (sta & ISP600_INT_PARA_SAVE) {
        InterlockedIncrement(&d->IspFrames);
    }
    if ((sta & ISP600_INT_PARA_LOAD) && d->StreamHwIsp) {
        const uint32_t index = SunxiIspAdvanceLoad(&d->IspWb);
        SunxiIspRearmParaLoad(&ispIo, d->IspAddrs.LoadWords[index], ISP600_AHB_GAMMA_UPDATE);
    }
    if (sta & ISP600_INT_ERRORS) {
        InterlockedOr(&d->IspErrorBits, (LONG)(sta & ISP600_INT_ERRORS));
        if (i0) InterlockedOr(&d->IspInter0, (LONG)i0);
        if (i2) InterlockedOr(&d->IspInter2, (LONG)i2);
        WdfInterruptQueueDpcForIsr(Interrupt);
    }
    return TRUE;
}

static VOID CamIspDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    UNREFERENCED_PARAMETER(Interrupt);
    CAM_DEVICE *d = CamDev(AssociatedObject);
    if (!d) return;
    const LONG err = InterlockedExchange(&d->IspErrorBits, 0);
    const LONG i0 = InterlockedExchange(&d->IspInter0, 0);
    const LONG i2 = InterlockedExchange(&d->IspInter2, 0);
    if (err != 0) {
        TraceLoggingWrite(SunxiTrace, "SunxiCamIspErrors",
            TraceLoggingHexUInt32((ULONG)err, "IntSta"),
            TraceLoggingHexUInt32((ULONG)i0, "Inter0"),
            TraceLoggingHexUInt32((ULONG)i2, "Inter2"));
    }
}

static BOOLEAN CamVippIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);
    CAM_DEVICE *d = CamDev(WdfInterruptGetDevice(Interrupt));
    if (!d || !d->Pipe.Vipp0.Va) return FALSE;
    SUNXI_VIN_HW_IO vippIo = CamMakeIo(&d->Pipe.Vipp0);
    const uint32_t sta = SunxiVippAckIrq(&vippIo);
    if (sta == 0u) return FALSE;

    if (sta & VIPP200_INT_CHN0_ERRORS) {
        InterlockedOr(&d->VippErrorBits, (LONG)(sta & VIPP200_INT_CHN0_ERRORS));
        WdfInterruptQueueDpcForIsr(Interrupt);
    }
    return TRUE;
}

static VOID CamVippDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    UNREFERENCED_PARAMETER(Interrupt);
    CAM_DEVICE *d = CamDev(AssociatedObject);
    if (!d) return;
    const LONG err = InterlockedExchange(&d->VippErrorBits, 0);
    if (err != 0) {
        TraceLoggingWrite(SunxiTrace, "SunxiCamVippErrors",
            TraceLoggingHexUInt32((ULONG)err, "IntSta"));
    }
}

static NTSTATUS CamStartStreamInternal(
    _In_ CAM_DEVICE *d, _In_ ULONG Width, _In_ ULONG Height, _In_ ULONG Fps,
    _In_ ULONG StrideY, _In_ ULONG StrideC, _In_ ULONG Format,
    _In_ ULONG FrameBytes, _In_ BOOLEAN HFlip, _In_ BOOLEAN VFlip);

NTSTATUS CamInternalStartStream(_In_ PVOID Context, _In_ ULONG Width, _In_ ULONG Height, _In_ ULONG Format);
NTSTATUS CamInternalStartStreamEx(_In_ PVOID Context, _In_ ULONG Width, _In_ ULONG Height, _In_ ULONG Fps, _In_ ULONG Format);
VOID CamInternalStopStream(_In_ PVOID Context);
NTSTATUS CamInternalAcquireFrame(
    _In_ PVOID Context, _In_ ULONG TimeoutMs,
    _Out_ PULONG SlotIndexOut, _Out_ PVOID *RawPtrOut, _Out_ PULONG RawStrideBytesOut,
    _Out_ PULONG BytesUsedOut, _Out_ PULONG SequenceOut, _Out_ PULONGLONG TimestampQpcOut,
    _Out_ PULONG DroppedCountOut);
VOID CamInternalReleaseFrame(_In_ PVOID Context, _In_ ULONG SlotIndex);
NTSTATUS CamInternalDequeueFrame(
    _In_ PVOID Context, _In_ ULONG TimeoutMs,
    _Out_writes_bytes_(BufferBytes) PVOID OutBuffer, _In_ ULONG BufferBytes,
    _Out_ PULONG SequenceOut, _Out_ PULONGLONG TimestampQpcOut, _Out_ PULONG BytesUsedOut);
NTSTATUS CamInternalSetExposureGain(_In_ PVOID Context, _In_ ULONG ExposureLines, _In_ ULONG Gain16);
VOID CamInternalQueryCaps(_In_ PVOID Context, _Out_ SUNXI_CAMERA_CAPS *CapsOut);
NTSTATUS CamInternalQueryModeInfo(
    _In_ PVOID Context, _In_ ULONG Width, _In_ ULONG Height, _In_ ULONG Fps,
    _Out_ SUNXI_CAMERA_MODE_INFO *ModeOut);

static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL CamIoControl;

static VOID CamIoControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(InputBufferLength);
    CAM_DEVICE *d = CamDev(WdfIoQueueGetDevice(Queue));
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    SIZE_T info = 0u;

    if (!d || !d->Dma.Va) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }

    SUNXI_VIN_HW_IO io = MakeVinIo(d);

    switch (IoControlCode) {
    case IOCTL_SUNXI_CAM_QUERY_STATS: {
        SUNXI_CAM_STATS_OUT *out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (NT_SUCCESS(status)) {
            out->Streaming = d->Streaming ? 1u : 0u;
            out->FramesCaptured = (ULONG)InterlockedCompareExchange(&d->FramesCaptured, 0, 0);
            out->FramesDropped = (ULONG)InterlockedCompareExchange(&d->FramesDropped, 0, 0);
            out->FifoOverflows = (ULONG)InterlockedCompareExchange(&d->FifoOverflows, 0, 0);
            out->FrameBytes = d->StreamFrameBytes;
            info = sizeof(*out);
        }
        break;
    }

    case IOCTL_SUNXI_CAM_DIAG: {
        SUNXI_CAM_DIAG_OUT *out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (NT_SUCCESS(status)) {
            KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
            CamPipelineReadDiag(&d->Pipe, &d->Dma, d->DmaIndex, d->FrameMgr.Frames.Translating, out);
            KeReleaseMutex(&d->Lock, FALSE);
            info = sizeof(*out);
        }
        break;
    }

    case IOCTL_SUNXI_CAM_SENSOR_CTRL: {
        SUNXI_CAM_SENSOR_CTRL_REQ *req = NULL;
        SUNXI_CAM_SENSOR_CTRL_OUT *out = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(status)) {
            KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
            if (req->Op == 0u) {
                status = Imx214SetExposureGain(&d->Pipe.Sensor, req->Param1, req->Param2);
            } else if (req->Op == 1u) {
                status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
                if (NT_SUCCESS(status)) {
                    UCHAR val = 0u;
                    status = Imx214ReadReg(&d->Pipe.Sensor, (USHORT)req->Param1, &val);
                    if (NT_SUCCESS(status)) {
                        out->Value = val;
                        info = sizeof(*out);
                    }
                }
            } else if (req->Op == 2u) {
                status = Imx214WriteReg(&d->Pipe.Sensor, (USHORT)req->Param1, (UCHAR)req->Param2);
            } else {
                status = STATUS_INVALID_PARAMETER;
            }
            KeReleaseMutex(&d->Lock, FALSE);
        }
        break;
    }

    case IOCTL_SUNXI_CAM_START_STREAM: {
        SUNXI_CAM_STREAM_REQ *req = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (!NT_SUCCESS(status)) break;
        uint64_t lumaBytes = 0u, spanBytes = 0u;
        SUNXI_VIN_FORMAT_INFO fmtInfo;
        if (req->FrameBytes == 0u || req->FrameBytes > CAM_MAX_FRAME_BYTES ||
            !SunxiVinFormatInfo((SUNXI_VIN_FORMAT)req->Format, &fmtInfo) ||
            !CameraStreamSpan(req->Format, req->Width, req->Height, req->StrideY, req->StrideC, &lumaBytes, &spanBytes) ||
            spanBytes > CAM_MAX_FRAME_BYTES ||
            (fmtInfo.TwoPlanes && (lumaBytes & ((1u << CSIC_DMA_ADDR_SHIFT) - 1u)) != 0u)) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        status = CamStartStreamInternal(d, req->Width, req->Height, 30u, req->StrideY, req->StrideC,
                                        req->Format, req->FrameBytes, req->HFlip != 0u, req->VFlip != 0u);
        break;
    }

    case IOCTL_SUNXI_CAM_STOP_STREAM: {
        CamInternalStopStream(d);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SUNXI_CAM_DEQUEUE_FRAME: {
        if (!d->Streaming || OutputBufferLength < sizeof(SUNXI_CAM_FRAME_HDR) + d->StreamFrameBytes) {
            status = d->Streaming ? STATUS_BUFFER_TOO_SMALL : STATUS_DEVICE_NOT_READY;
            break;
        }
        SUNXI_CAM_FRAME_HDR *out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out) + d->StreamFrameBytes, (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status)) break;
        ULONG seq = 0u, bytes = 0u;
        ULONGLONG ts = 0ULL;
        status = CamInternalDequeueFrame(d, 500u, out + 1, d->StreamFrameBytes, &seq, &ts, &bytes);
        if (NT_SUCCESS(status)) {
            out->Sequence = seq;
            out->BytesUsed = bytes;
            out->TimestampQpc = ts;
            info = sizeof(*out) + bytes;
        }
        break;
    }

    case IOCTL_SUNXI_CAM_CAPTURE: {
        CAMERA_LAYOUT *req = NULL;
        PVOID outBuf = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(status)) {
            uint64_t required = 0ULL;
            if (!CameraValidatePacked(req, &required) || req->bytes_per_pixel != 2u || req->stride > 0xFFFFu ||
                required > CAM_MAX_FRAME_BYTES || required > OutputBufferLength) {
                status = STATUS_INVALID_PARAMETER;
            } else {
                status = WdfRequestRetrieveOutputBuffer(Request, (SIZE_T)required, &outBuf, NULL);
            }
            if (NT_SUCCESS(status)) {
                KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
                CamStopLocked(d, TRUE);
                status = CamFrameMgrAlloc(&d->FrameMgr, (ULONG)required, 1u);
                if (!NT_SUCCESS(status)) {
                    KeReleaseMutex(&d->Lock, FALSE);
                    break;
                }
                SUNXI_VIN_CFG cfg;
                cfg.Width = req->roi_width;
                cfg.Height = req->roi_height;
                cfg.RoiX = req->roi_x;
                cfg.RoiY = req->roi_y;
                cfg.StrideY = req->stride;
                cfg.StrideC = req->stride;
                cfg.Format = SunxiVinFmtYuyv;
                cfg.HFlip = FALSE;
                cfg.VFlip = FALSE;
                if (!SunxiVinHwConfigure(&io, &cfg) || !SunxiVinHwSetBuffer(&io, CamFrameMgrSlotDma(&d->FrameMgr, 0u), 0ULL)) {
                    SunxiVinHwStop(&io);
                    status = STATUS_INVALID_PARAMETER;
                } else {
                    (VOID)CamPipelineStartFront(&d->Pipe, d->DmaIndex, req->roi_width, req->roi_height, SunxiVinFmtYuyv, FALSE);
                    KeClearEvent(&d->DoneEvent);
                    d->DmaRunning = TRUE;
                    SunxiVinHwStart(&io, FALSE);
                    (VOID)CamPipelineStartSensor(&d->Pipe, req->roi_width, req->roi_height);

                    LARGE_INTEGER to;
                    to.QuadPart = -10000LL * 1000LL;
                    NTSTATUS wst = KeWaitForSingleObject(&d->DoneEvent, Executive, KernelMode, FALSE, &to);
                    CamHwHalt(d);
                    CamPipelineStop(&d->Pipe, TRUE);
                    if (wst == STATUS_TIMEOUT) {
                        status = STATUS_IO_TIMEOUT;
                    } else {
                        CamFrameMgrSlotForCpu(&d->FrameMgr, 0u, (SIZE_T)required);
                        RtlCopyMemory(outBuf, CamFrameMgrSlotVa(&d->FrameMgr, 0u), (SIZE_T)required);
                        info = (SIZE_T)required;
                        status = STATUS_SUCCESS;
                    }
                }
                CamFrameMgrFree(&d->FrameMgr, TRUE);
                KeReleaseMutex(&d->Lock, FALSE);
            }
        }
        break;
    }

    default:
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, info);
}

static EVT_WDF_DEVICE_PREPARE_HARDWARE CamPrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE CamRelease;
static EVT_WDF_DEVICE_D0_ENTRY CamD0Entry;
static EVT_WDF_DEVICE_D0_EXIT CamD0Exit;

static NTSTATUS CamCreateIrq(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST Raw,
    _In_ WDFCMRESLIST Translated,
    _In_ ULONG Index,
    _In_ PFN_WDF_INTERRUPT_ISR Isr,
    _In_ PFN_WDF_INTERRUPT_DPC Dpc,
    _Out_ WDFINTERRUPT *OutIrq)
{
    *OutIrq = NULL;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR irqR = SunxiResource(Raw, CmResourceTypeInterrupt, 0, Index);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR irqT = SunxiResource(Translated, CmResourceTypeInterrupt, 0, Index);
    if (!irqR || !irqT) return STATUS_NOT_FOUND;

    WDF_INTERRUPT_CONFIG icfg;
    WDF_INTERRUPT_CONFIG_INIT(&icfg, Isr, Dpc);
    icfg.InterruptRaw = irqR;
    icfg.InterruptTranslated = irqT;
    return WdfInterruptCreate(Device, &icfg, WDF_NO_OBJECT_ATTRIBUTES, OutIrq);
}

static NTSTATUS CamPrepare(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    CAM_DEVICE *d = CamDev(Device);
    NTSTATUS status = CamPipelinePrepare(Device, Raw, Translated, &d->Pipe, &d->Dma, &d->DmaIndex);
    if (!NT_SUCCESS(status)) return status;

    status = CamCreateIrq(Device, Raw, Translated, 0u, CamIsr, CamDpc, &d->Interrupt);
    if (!NT_SUCCESS(status)) {
        CamPipelineRelease(&d->Pipe, &d->Dma);
        return status;
    }

    if (d->Pipe.Isp0.Va) {
        NTSTATUS ist = CamCreateIrq(Device, Raw, Translated, 1u, CamIspIsr, CamIspDpc, &d->IspInterrupt);
        TraceLoggingWrite(SunxiTrace, "SunxiCamIspIrq", TraceLoggingNTStatus(ist, "Status"));
    }
    if (d->Pipe.Vipp0.Va) {
        NTSTATUS vst = CamCreateIrq(Device, Raw, Translated, 2u, CamVippIsr, CamVippDpc, &d->VippInterrupt);
        TraceLoggingWrite(SunxiTrace, "SunxiCamVippIrq", TraceLoggingNTStatus(vst, "Status"));
    }

    WDF_DMA_ENABLER_CONFIG dmaCfg;
    WDF_DMA_ENABLER_CONFIG_INIT(&dmaCfg, WdfDmaProfilePacket, CAM_DMA_TOTAL_BYTES);
    status = WdfDmaEnablerCreate(Device, &dmaCfg, WDF_NO_OBJECT_ATTRIBUTES, &d->FrameMgr.DmaEnabler);
    if (!NT_SUCCESS(status)) {
        if (d->VippInterrupt) { WdfObjectDelete(d->VippInterrupt); d->VippInterrupt = NULL; }
        if (d->IspInterrupt) { WdfObjectDelete(d->IspInterrupt); d->IspInterrupt = NULL; }
        if (d->Interrupt) { WdfObjectDelete(d->Interrupt); d->Interrupt = NULL; }
        CamPipelineRelease(&d->Pipe, &d->Dma);
        return status;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS CamD0Entry(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Previous)
{
    UNREFERENCED_PARAMETER(Previous);
    CAM_DEVICE *d = CamDev(Device);
    KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
    if (d->Dma.Va) {
        SUNXI_VIN_HW_IO io = MakeVinIo(d);
        SunxiVinHwStop(&io);
    }
    d->DmaRunning = FALSE;
    if (d->Pipe.Sensor.I2c) {
        USHORT chipId = 0u;
        NTSTATUS pst = Imx214Probe(&d->Pipe.Sensor, &chipId);
        TraceLoggingWrite(SunxiTrace, "SunxiCamSensorProbe",
            TraceLoggingHexUInt16(chipId, "ChipId"),
            TraceLoggingNTStatus(pst, "Status"));
    }
    CamPipelineProbeIsp(&d->Pipe);
    KeReleaseMutex(&d->Lock, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS CamD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Target)
{
    UNREFERENCED_PARAMETER(Target);
    CAM_DEVICE *d = CamDev(Device);
    KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
    CamStopLocked(d, TRUE);
    CamFrameMgrFree(&d->FrameMgr, TRUE);
    CamFrameMgrFreeIspWorkspace(&d->FrameMgr, TRUE);
    KeReleaseMutex(&d->Lock, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS CamRelease(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Translated);
    CAM_DEVICE *d = CamDev(Device);
    KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
    CamStopLocked(d, FALSE);
    CamFrameMgrFree(&d->FrameMgr, FALSE);
    CamFrameMgrFreeIspWorkspace(&d->FrameMgr, FALSE);
    KeReleaseMutex(&d->Lock, FALSE);
    CamFrameMgrDropIommu(&d->FrameMgr);
    if (d->VippInterrupt) { WdfObjectDelete(d->VippInterrupt); d->VippInterrupt = NULL; }
    if (d->IspInterrupt) { WdfObjectDelete(d->IspInterrupt); d->IspInterrupt = NULL; }
    if (d->Interrupt) { WdfObjectDelete(d->Interrupt); d->Interrupt = NULL; }
    CamPipelineRelease(&d->Pipe, &d->Dma);
    if (d->FrameMgr.DmaEnabler) {
        WdfObjectDelete(d->FrameMgr.DmaEnabler);
        d->FrameMgr.DmaEnabler = NULL;
    }
    return STATUS_SUCCESS;
}

/* ---- Kernel-mode stream interface for sunxi_cam_avstream.sys (SUNXI\VIN_AVSTREAM) ---- */

static NTSTATUS CamStartStreamInternal(
    _In_ CAM_DEVICE *d, _In_ ULONG Width, _In_ ULONG Height, _In_ ULONG Fps,
    _In_ ULONG StrideY, _In_ ULONG StrideC, _In_ ULONG Format,
    _In_ ULONG FrameBytes, _In_ BOOLEAN HFlip, _In_ BOOLEAN VFlip)
{
    if (!d || !d->Dma.Va) return STATUS_DEVICE_NOT_READY;
    SUNXI_VIN_FORMAT_INFO fmtInfo;
    if (!SunxiVinFormatInfo((SUNXI_VIN_FORMAT)Format, &fmtInfo)) return STATUS_INVALID_PARAMETER;
    uint64_t lumaBytes = 0u, spanBytes = 0u;
    if (!CameraStreamSpan(Format, Width, Height, StrideY, StrideC, &lumaBytes, &spanBytes) ||
        spanBytes == 0u || spanBytes > CAM_MAX_FRAME_BYTES) {
        return STATUS_INVALID_PARAMETER;
    }
    const ULONG allocBytes = (FrameBytes > (ULONG)spanBytes) ? FrameBytes : (ULONG)spanBytes;

    const BOOLEAN useHwIsp =
        ((SUNXI_VIN_FORMAT)Format == SunxiVinFmtNv12) &&
        (d->Pipe.Isp0.Va != NULL) && (d->Pipe.Vipp0.Va != NULL) && (d->IspInterrupt != NULL) &&
        (CamReadParameter(L"UseHwIsp", 0u) != 0u);
    const ULONG sensorW = (useHwIsp && Width == 1280u && Height == 720u) ? 1920u : Width;
    const ULONG sensorH = (useHwIsp && Width == 1280u && Height == 720u) ? 1080u : Height;

    /* Reject an unsuitable NV12 request before touching DMA. AVStream can
     * then explicitly start RAW10 and preserve the entire field of view.
     * A direct RAW route cannot generate NV12 from the IMX214. */
    if (((SUNXI_VIN_FORMAT)Format == SunxiVinFmtNv12 && d->Pipe.Sensor.I2c && !useHwIsp) ||
        (useHwIsp && !SunxiIspFitsOnline(&d->Pipe.IspVer, sensorW, sensorH))) {
        return STATUS_NOT_SUPPORTED;
    }

    SUNXI_VIN_HW_IO io = MakeVinIo(d);
    KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
    CamStopLocked(d, TRUE);
    CamFrameMgrFreeIspWorkspace(&d->FrameMgr, TRUE);

    NTSTATUS status = CamFrameMgrAllocEx(&d->FrameMgr, allocBytes, CAM_RING_BUFFERS, useHwIsp);
    if (!NT_SUCCESS(status)) {
        KeReleaseMutex(&d->Lock, FALSE);
        return status;
    }

    SUNXI_VIN_ISP600_ADDRS ispAddrs;
    RtlZeroMemory(&ispAddrs, sizeof(ispAddrs));
    if (useHwIsp) {
        status = CamPipelinePrepareIspBuffers(&d->FrameMgr, sensorW, sensorH, Width, Height, &ispAddrs);
        if (!NT_SUCCESS(status)) {
            CamFrameMgrFree(&d->FrameMgr, TRUE);
            KeReleaseMutex(&d->Lock, FALSE);
            return status;
        }
    }

    SUNXI_VIN_CFG cfg = {
        Width, Height, 0u, 0u, StrideY, StrideC, (SUNXI_VIN_FORMAT)Format,
        HFlip ? true : false, VFlip ? true : false
    };
    const uint64_t slot0 = CamFrameMgrSlotDma(&d->FrameMgr, 0u);
    if (!SunxiVinHwConfigure(&io, &cfg) ||
        !SunxiVinHwSetBuffer(&io, slot0, fmtInfo.TwoPlanes ? slot0 + lumaBytes : 0u)) {
        SunxiVinHwStop(&io);
        CamFrameMgrFreeIspWorkspace(&d->FrameMgr, TRUE);
        CamFrameMgrFree(&d->FrameMgr, TRUE);
        status = STATUS_INVALID_PARAMETER;
    } else {
        if (useHwIsp) {
            InterlockedExchange(&d->IspErrorBits, 0);
            InterlockedExchange(&d->IspInter0, 0);
            InterlockedExchange(&d->IspInter2, 0);
            InterlockedExchange(&d->IspFrames, 0);
            InterlockedExchange(&d->VippErrorBits, 0);
            status = CamPipelineStartFrontIsp0(&d->Pipe, d->DmaIndex, &ispAddrs, CamFrameMgrVippLoadDma(&d->FrameMgr));
        } else {
            status = CamPipelineStartFront(&d->Pipe, d->DmaIndex, Width, Height, Format, TRUE);
        }
        if (!NT_SUCCESS(status)) {
            SunxiVinHwStop(&io);
            CamFrameMgrFreeIspWorkspace(&d->FrameMgr, TRUE);
            CamFrameMgrFree(&d->FrameMgr, TRUE);
            KeReleaseMutex(&d->Lock, FALSE);
            return status;
        }

        InterlockedExchange(&d->FramesCaptured, 0);
        InterlockedExchange(&d->FramesDropped, 0);
        InterlockedExchange(&d->FifoOverflows, 0);
        InterlockedExchange(&d->BorrowedSlotMask, 0);

        d->ReturnTicksMax = 0u;
        d->ReturnTicksSum = 0u;
        d->ReturnedFrames = 0u;
        ExReInitializeRundownProtection(&d->FrameRundown);
        d->FrameRundownArmed = TRUE;

        WdfInterruptAcquireLock(d->Interrupt);
        (void)CamRingInit(&d->Ring, d->FrameMgr.Frames.Slots);
        d->StreamFrameBytes = FrameBytes ? FrameBytes : (ULONG)spanBytes;
        d->StreamStrideY = StrideY;
        d->StreamLumaBytes = (ULONG)lumaBytes;
        d->StreamTwoPlanes = fmtInfo.TwoPlanes;
        d->Streaming = TRUE;
        WdfInterruptReleaseLock(d->Interrupt);

        if (useHwIsp) {
            WdfInterruptAcquireLock(d->IspInterrupt);
            d->IspAddrs = ispAddrs;
            RtlZeroMemory(&d->IspWb, sizeof(d->IspWb));
            d->StreamHwIsp = TRUE;
            WdfInterruptReleaseLock(d->IspInterrupt);
        }
        KeClearEvent(&d->DoneEvent);
        d->DmaRunning = TRUE;
        SunxiVinHwStart(&io, TRUE);
        if (useHwIsp) {
            /* BSP vin.c ONLINE order: MIPI -> ISP0 -> VIPP0 -> DMA0 -> CSI Parser -> Sensor. */
            CamPipelineStartCsiParser(&d->Pipe, sensorW, sensorH, TRUE);
        }
        if (d->Pipe.Sensor.I2c) {
            status = Imx214StartStreamEx(&d->Pipe.Sensor, sensorW, sensorH, Fps);
            TraceLoggingWrite(SunxiTrace, "SunxiCamSensorStart",
                TraceLoggingUInt32(sensorW, "Width"),
                TraceLoggingUInt32(sensorH, "Height"),
                TraceLoggingUInt32(Fps, "Fps"),
                TraceLoggingBoolean(useHwIsp, "HwIsp"),
                TraceLoggingNTStatus(status, "Status"));
        } else {
            status = STATUS_SUCCESS;
        }
        if (!NT_SUCCESS(status)) {
            CamStopLocked(d, TRUE);
            CamFrameMgrFree(&d->FrameMgr, TRUE);
            CamFrameMgrFreeIspWorkspace(&d->FrameMgr, TRUE);
        }
    }
    KeReleaseMutex(&d->Lock, FALSE);
    return status;
}

NTSTATUS CamInternalStartStreamEx(
    _In_ PVOID Context, _In_ ULONG Width, _In_ ULONG Height, _In_ ULONG Fps, _In_ ULONG Format)
{
    SUNXI_VIN_FORMAT_INFO fmtInfo;
    if (!SunxiVinFormatInfo((SUNXI_VIN_FORMAT)Format, &fmtInfo)) return STATUS_INVALID_PARAMETER;
    const ULONG strideY = Width * fmtInfo.BytesPerPixelY;
    const ULONG strideC = fmtInfo.TwoPlanes ? Width : 0u;
    uint64_t lumaBytes = 0u, spanBytes = 0u;
    if (!CameraStreamSpan(Format, Width, Height, strideY, strideC, &lumaBytes, &spanBytes)) {
        return STATUS_INVALID_PARAMETER;
    }
    return CamStartStreamInternal((CAM_DEVICE *)Context, Width, Height, Fps, strideY, strideC,
                                  Format, (ULONG)spanBytes, FALSE, FALSE);
}

NTSTATUS CamInternalStartStream(_In_ PVOID Context, _In_ ULONG Width, _In_ ULONG Height, _In_ ULONG Format)
{
    return CamInternalStartStreamEx(Context, Width, Height, 30u, Format);
}

VOID CamInternalStopStream(_In_ PVOID Context)
{
    CAM_DEVICE *d = (CAM_DEVICE *)Context;
    if (!d) return;
    KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
    CamStopLocked(d, TRUE);
    CamFrameMgrFree(&d->FrameMgr, TRUE);
    CamFrameMgrFreeIspWorkspace(&d->FrameMgr, TRUE);
    KeReleaseMutex(&d->Lock, FALSE);
}

NTSTATUS CamInternalAcquireFrame(
    _In_ PVOID Context, _In_ ULONG TimeoutMs,
    _Out_ PULONG SlotIndexOut, _Out_ PVOID *RawPtrOut, _Out_ PULONG RawStrideBytesOut,
    _Out_ PULONG BytesUsedOut, _Out_ PULONG SequenceOut, _Out_ PULONGLONG TimestampQpcOut,
    _Out_ PULONG DroppedCountOut)
{
    CAM_DEVICE *d = (CAM_DEVICE *)Context;
    *SlotIndexOut = CAM_RING_NONE;
    *RawPtrOut = NULL;
    *RawStrideBytesOut = 0u;
    *BytesUsedOut = 0u;
    *SequenceOut = 0u;
    *TimestampQpcOut = 0ULL;
    *DroppedCountOut = 0u;

    if (!d) return STATUS_DEVICE_NOT_READY;
    if (!ExAcquireRundownProtection(&d->FrameRundown)) return STATUS_DEVICE_NOT_READY;

    uint32_t idx = 0u, seq = 0u;
    ULONG bytes = 0u, stride = 0u, dropped = 0u;
    ULONGLONG ts = 0ULL;
    BOOLEAN have = FALSE;
    const ULONGLONG deadline = KeQueryInterruptTime() + 10000ULL * TimeoutMs;

    for (;;) {
        WdfInterruptAcquireLock(d->Interrupt);
        if (d->Streaming && CamRingTake(&d->Ring, &idx, &seq)) {
            ts = d->SlotTimestampQpc[idx];
            bytes = d->StreamFrameBytes;
            stride = d->StreamStrideY;
            dropped = (ULONG)InterlockedCompareExchange(&d->FramesDropped, 0, 0);
            have = TRUE;
        }
        WdfInterruptReleaseLock(d->Interrupt);
        const ULONGLONG now = KeQueryInterruptTime();
        if (have || !d->Streaming || now >= deadline) break;
        LARGE_INTEGER to;
        to.QuadPart = -(LONGLONG)(deadline - now);
        (void)KeWaitForSingleObject(&d->DoneEvent, Executive, KernelMode, FALSE, &to);
    }

    if (!have) {
        const BOOLEAN stillStreaming = d->Streaming;
        ExReleaseRundownProtection(&d->FrameRundown);
        return stillStreaming ? STATUS_IO_TIMEOUT : STATUS_DEVICE_NOT_READY;
    }

    if (d->FrameMgr.Frames.Kind == CamFramesNone ||
        idx >= d->FrameMgr.Frames.Slots ||
        bytes > d->FrameMgr.Frames.SlotBytes) {
        WdfInterruptAcquireLock(d->Interrupt);
        (void)CamRingReleaseCpu(&d->Ring, idx);
        WdfInterruptReleaseLock(d->Interrupt);
        ExReleaseRundownProtection(&d->FrameRundown);
        return STATUS_DEVICE_NOT_READY;
    }

    /* Invalidate cache lines (DC CIVAC) for zero-copy direct read from kernel VA. */
    CamFrameMgrSlotForCpu(&d->FrameMgr, idx, bytes);
    InterlockedOr(&d->BorrowedSlotMask, (LONG)(1u << idx));

    *SlotIndexOut = idx;
    *RawPtrOut = CamFrameMgrSlotVa(&d->FrameMgr, idx);
    *RawStrideBytesOut = stride;
    *BytesUsedOut = bytes;
    *SequenceOut = seq;
    *TimestampQpcOut = ts;
    *DroppedCountOut = dropped;
    return STATUS_SUCCESS;
}

VOID CamInternalReleaseFrame(_In_ PVOID Context, _In_ ULONG SlotIndex)
{
    CAM_DEVICE *d = (CAM_DEVICE *)Context;
    if (!d || SlotIndex >= CAM_RING_MAX_SLOTS) return;
    const LONG bit = (LONG)(1u << SlotIndex);
    const LONG prev = InterlockedAnd(&d->BorrowedSlotMask, ~bit);
    if ((prev & bit) == 0) return;

    /* Measure from DMA completion through CPU processing, before the slot
     * can be recycled. Summarize once at stop, without a per-frame log. */
    const ULONGLONG elapsed = (ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart -
                              d->SlotTimestampQpc[SlotIndex];
    if (elapsed > d->ReturnTicksMax) d->ReturnTicksMax = elapsed;
    d->ReturnTicksSum += elapsed;
    ++d->ReturnedFrames;

    WdfInterruptAcquireLock(d->Interrupt);
    (void)CamRingReleaseCpu(&d->Ring, SlotIndex);
    WdfInterruptReleaseLock(d->Interrupt);
    ExReleaseRundownProtection(&d->FrameRundown);
}

NTSTATUS CamInternalDequeueFrame(
    _In_ PVOID Context, _In_ ULONG TimeoutMs,
    _Out_writes_bytes_(BufferBytes) PVOID OutBuffer, _In_ ULONG BufferBytes,
    _Out_ PULONG SequenceOut, _Out_ PULONGLONG TimestampQpcOut, _Out_ PULONG BytesUsedOut)
{
    *SequenceOut = 0u;
    *TimestampQpcOut = 0ULL;
    *BytesUsedOut = 0u;

    ULONG slotIdx = CAM_RING_NONE, rawStride = 0u, bytes = 0u, seq = 0u, dropped = 0u;
    PVOID rawPtr = NULL;
    ULONGLONG ts = 0ULL;
    NTSTATUS status = CamInternalAcquireFrame(
        Context, TimeoutMs, &slotIdx, &rawPtr, &rawStride, &bytes, &seq, &ts, &dropped);
    if (!NT_SUCCESS(status)) return status;

    if (bytes <= BufferBytes && rawPtr != NULL) {
        RtlCopyMemory(OutBuffer, rawPtr, bytes);
        *SequenceOut = seq;
        *TimestampQpcOut = ts;
        *BytesUsedOut = bytes;
    } else {
        status = STATUS_BUFFER_TOO_SMALL;
    }
    CamInternalReleaseFrame(Context, slotIdx);
    return status;
}

NTSTATUS CamInternalSetExposureGain(_In_ PVOID Context, _In_ ULONG ExposureLines, _In_ ULONG Gain16)
{
    CAM_DEVICE *d = (CAM_DEVICE *)Context;
    if (!d) return STATUS_DEVICE_NOT_READY;
    KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
    NTSTATUS st = Imx214SetExposureGain(&d->Pipe.Sensor, ExposureLines, Gain16);
    KeReleaseMutex(&d->Lock, FALSE);
    return st;
}

NTSTATUS CamInternalRegisterFrameReady(
    _In_ PVOID Context, _In_ PFN_SUNXI_CAM_FRAME_READY Notify, _In_ PVOID NotifyContext)
{
    CAM_DEVICE *d = (CAM_DEVICE *)Context;
    if (!d || !d->Interrupt || !Notify || !NotifyContext) return STATUS_INVALID_PARAMETER;
    NTSTATUS status = STATUS_DEVICE_NOT_READY;
    WdfInterruptAcquireLock(d->Interrupt);
    if (d->Streaming && !d->FrameReady) {
        d->FrameReady = Notify;
        d->NotifyContext = NotifyContext;
        status = STATUS_SUCCESS;
    }
    WdfInterruptReleaseLock(d->Interrupt);
    return status;
}

BOOLEAN CamInternalSetWhiteBalance(_In_ PVOID Context, _In_ ULONG Red, _In_ ULONG Green, _In_ ULONG Blue)
{
    CAM_DEVICE *d = (CAM_DEVICE *)Context;
    if (!d || !d->IspInterrupt) return FALSE;

    /* The caller holds a frame borrow. Stop waits for that borrow under
     * d->Lock, so only take the ISP interrupt lock here. */
    BOOLEAN settled = FALSE;
    WdfInterruptAcquireLock(d->IspInterrupt);
    CAM_ISP_WORKSPACE *ws = &d->FrameMgr.IspWs;
    if (d->StreamHwIsp && ws->Va && ws->Bytes >= VIN_ISP600_WORKSPACE_BYTES) {
        uint32_t *changed = SunxiIspStageWb(&d->IspWb, ws->Va, ws->Bytes, Red, Green, Blue);
        if (changed) {
            if (ws->Kind == CamFramesIommu) CamCacheCleanInvalidate(changed, 2u * sizeof(*changed));
            KeMemoryBarrier();
        }
        settled = !d->IspWb.Pending && !d->IspWb.SettleLoads;
    }
    WdfInterruptReleaseLock(d->IspInterrupt);
    return settled;
}

VOID CamInternalQueryCaps(_In_ PVOID Context, _Out_ SUNXI_CAMERA_CAPS *CapsOut)
{
    CAM_DEVICE *d = (CAM_DEVICE *)Context;
    RtlZeroMemory(CapsOut, sizeof(*CapsOut));
    if (!d) return;
    CapsOut->SensorChipId = d->Pipe.Sensor.ChipId;
    CapsOut->HasSensor = (d->Pipe.Sensor.I2c != NULL) ? 1u : 0u;
    CapsOut->NativeWidth = 1920u;
    CapsOut->NativeHeight = 1080u;
    CapsOut->NativeVts = 2128u;
    CapsOut->NativeLineTimeNs = 15650u;
    CapsOut->HwIspAvailable = (d->Pipe.Isp0.Va && d->Pipe.Vipp0.Va && d->IspInterrupt) ? 1u : 0u;
    CapsOut->HwIspEnabled = (CapsOut->HwIspAvailable && CamReadParameter(L"UseHwIsp", 0u) != 0u) ? 1u : 0u;
}

NTSTATUS CamInternalQueryModeInfo(
    _In_ PVOID Context, _In_ ULONG Width, _In_ ULONG Height, _In_ ULONG Fps,
    _Out_ SUNXI_CAMERA_MODE_INFO *ModeOut)
{
    UNREFERENCED_PARAMETER(Context);
    if (!ModeOut) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(ModeOut, sizeof(*ModeOut));
    IMX214_MODE_TIMING timing;
    if (!Imx214GetModeTiming(Width, Height, Fps, &timing)) {
        return STATUS_NOT_SUPPORTED;
    }
    ModeOut->Width = timing.Width;
    ModeOut->Height = timing.Height;
    ModeOut->Fps = timing.Fps;
    ModeOut->Vts = timing.Vts;
    ModeOut->Hts = timing.Hts;
    ModeOut->LineTimeNs = timing.LineTimeNs;
    ModeOut->RawStrideBytes = timing.Width * 2u;
    ModeOut->FrameBytes = timing.Width * timing.Height * 2u;
    return STATUS_SUCCESS;
}

static EVT_WDF_DRIVER_DEVICE_ADD CamAdd;
static EVT_WDF_DRIVER_UNLOAD CamUnload;

static NTSTATUS CamAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT Init)
{
    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = CamPrepare;
    pnp.EvtDeviceReleaseHardware = CamRelease;
    pnp.EvtDeviceD0Entry = CamD0Entry;
    pnp.EvtDeviceD0Exit = CamD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, CAM_DEVICE);
    WDFDEVICE device = NULL;
    NTSTATUS status = WdfDeviceCreate(&Init, &attr, &device);
    if (!NT_SUCCESS(status)) return status;

    CAM_DEVICE *d = CamDev(device);
    RtlZeroMemory(d, sizeof(*d));
    d->Device = device;
    KeInitializeMutex(&d->Lock, 0);
    KeInitializeEvent(&d->DoneEvent, SynchronizationEvent, FALSE);
    ExInitializeRundownProtection(&d->FrameRundown);
    ExWaitForRundownProtectionRelease(&d->FrameRundown);
    d->FrameRundownArmed = FALSE;
    (void)CamRingInit(&d->Ring, 1u);

    WDF_IO_QUEUE_CONFIG qcfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoDeviceControl = CamIoControl;
    WDF_OBJECT_ATTRIBUTES qattr;
    WDF_OBJECT_ATTRIBUTES_INIT(&qattr);
    qattr.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfIoQueueCreate(device, &qcfg, &qattr, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) return status;

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_SUNXI_CAMERA, NULL);
    if (!NT_SUCCESS(status)) return status;
    (VOID)CamCreateAvstreamChild(device, d);
    return STATUS_SUCCESS;
}

static VOID CamUnload(_In_ WDFDRIVER Driver) { UNREFERENCED_PARAMETER(Driver); SunxiLogUnregister(); }

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    NTSTATUS status = SunxiLogRegister();
    if (!NT_SUCCESS(status)) return status;
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, CamAdd);
    cfg.EvtDriverUnload = CamUnload;
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) SunxiLogUnregister();
    return status;
}
