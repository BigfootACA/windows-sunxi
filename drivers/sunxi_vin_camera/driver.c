/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <initguid.h>
#include <wdf.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "capture_bounds.h"
#include "vin_hw.h"
#include "cam_ring.h"
#include "../sunxi_iommu/sunxi_iommu_interface.h"

/*
 * Frame buffers (PLAN.md, "IOMMU"). They exist only while the VIN DMA has a
 * job: allocated at START_STREAM / CAPTURE for that stream's size, freed at
 * STOP_STREAM, after a CAPTURE, at D0Exit and at release.
 *
 *  - IOMMU path (sunxi_iommu present, Parameters\UseIommu != 0, default 1):
 *    scattered cached pages below 2^34 (what a page table entry can name),
 *    mapped at one IOVA range of the shared window; the VIN writer (IOMMU
 *    master CSI) is switched to translation for the life of the buffers.
 *    The CPU only reads the frames: they are cleaned + invalidated once
 *    after zeroing and invalidated (DC CIVAC on clean lines) before every
 *    copy out.
 *  - Contiguous path (no interface, UseIommu = 0, or any IOMMU step failed):
 *    one WDF common buffer (uncached, physical = logical addresses), the
 *    master left bypassed.
 *
 * Translation is switched only with the DMA stopped and while the device is
 * in D0 (VIN powered and clocked): on before the first SunxiVinHwStart of
 * the buffers, off after SunxiVinHwStop and the IOVA unmap, never later than
 * D0Exit. A micro TLB register access with PCK_VI off hangs the SoC.
 */

/* {C930F101-9300-4E12-8B93-557200000930} */
DEFINE_GUID(GUID_DEVINTERFACE_SUNXI_CAMERA,
    0xc930f101, 0x9300, 0x4e12, 0x8b, 0x93, 0x55, 0x72, 0x00, 0x00, 0x09, 0x30);

#define FILE_DEVICE_SUNXI_CAM           0x802Bu
#define IOCTL_SUNXI_CAM_CAPTURE         CTL_CODE(FILE_DEVICE_SUNXI_CAM, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_CAM_START_STREAM    CTL_CODE(FILE_DEVICE_SUNXI_CAM, 0x801, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_CAM_DEQUEUE_FRAME   CTL_CODE(FILE_DEVICE_SUNXI_CAM, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_SUNXI_CAM_STOP_STREAM     CTL_CODE(FILE_DEVICE_SUNXI_CAM, 0x803, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_CAM_QUERY_STATS     CTL_CODE(FILE_DEVICE_SUNXI_CAM, 0x804, METHOD_BUFFERED, FILE_READ_ACCESS)

#define CAM_MAX_FRAME_BYTES             (4u * 1024u * 1024u)
#define CAM_RING_BUFFERS                3u              /* cam_ring.h: the writer never gets the slot being copied */
#define CAM_DMA_TOTAL_BYTES             (CAM_RING_BUFFERS * CAM_MAX_FRAME_BYTES)
#define CAM_IOMMU_PHYS_LIMIT            (1ull << 34)    /* page table entries hold 34-bit page addresses */
#define CAM_DMA_DRAIN_US                100u            /* after SunxiVinHwStop, before buffers go away */
#define CAM_STOP_DRAIN_MS               250u            /* CAP_EN = 0 lets the writer finish its frame */

/*
 * Input route (docs/acpi-interface.md, A7Z Camera VIN): CAM1 = MIPI1 -> CSI1 = parser 1
 * channel 0 -> pass-through ISP1 channel 0 (CSIC_TOP p.900) -> this driver's DMA (p.915).
 */
#define CAM_ROUTE_PARSER                1u
#define CAM_ROUTE_PARSER_CH             0u
#define CAM_ROUTE_ISP                   1u
#define CAM_ROUTE_ISP_CH                0u

C_ASSERT(CAM_RING_BUFFERS <= CAM_RING_MAX_SLOTS);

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

typedef enum _CAM_FRAMES_KIND {
    CamFramesNone = 0,
    CamFramesIommu,             /* scattered cached pages at an IOVA */
    CamFramesContiguous         /* WDF common buffer, physical address */
} CAM_FRAMES_KIND;

/* The frame ring of the current DMA job. Changed only under Lock with the DMA stopped. */
typedef struct _CAM_FRAMES {
    CAM_FRAMES_KIND Kind;
    ULONG Slots;
    ULONG SlotBytes;            /* page multiple; slot i at Va / Dma + i * SlotBytes */
    PUCHAR Va;
    ULONGLONG Dma;              /* what the VIN DMA is given: IOVA or physical */
    PMDL Mdl;                   /* IOMMU path */
    ULONG IovaPages;
    BOOLEAN Translating;        /* master CSI switched to translation for these pages */
    WDFCOMMONBUFFER Common;     /* contiguous path */
} CAM_FRAMES;

typedef struct _CAM_MMIO {
    PUCHAR Va;
    SIZE_T Bytes;
} CAM_MMIO;

typedef struct _CAM_DEVICE {
    WDFDEVICE Device;
    WDFINTERRUPT Interrupt;
    WDFDMAENABLER DmaEnabler;
    CAM_MMIO Dma;                   /* CSIC_DMAn window (the writer), last memory resource */
    CAM_MMIO Top;                   /* CSIC_TOP window, first memory resource (input routing); may be absent */
    ULONG DmaIndex;                 /* n of CSIC_DMAn, from the window's physical base */
    CAM_FRAMES Frames;
    SUNXI_IOMMU_INTERFACE Iommu;    /* valid while IommuFile is held */
    PFILE_OBJECT IommuFile;
    KMUTEX Lock;
    KEVENT DoneEvent;
    BOOLEAN DmaRunning;             /* SunxiVinHwStart since the last full stop (Lock) */
    /* Under the interrupt lock (WdfInterruptAcquireLock; the ISR holds it): */
    BOOLEAN Streaming;
    CAM_RING Ring;
    ULONGLONG SlotTimestampQpc[CAM_RING_MAX_SLOTS];
    ULONG StreamFrameBytes;
    ULONG StreamLumaBytes;
    BOOLEAN StreamTwoPlanes;
    /* ISR -> DPC */
    volatile LONG FrameSignal;
    volatile LONG ErrorBits;
    volatile LONG FramesCaptured;
    volatile LONG FramesDropped;
    volatile LONG FifoOverflows;
} CAM_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CAM_DEVICE, CamDev)

static uint32_t CamRead32(void *ctx, uint32_t off)
{
    CAM_MMIO *m = (CAM_MMIO *)ctx;
    if (!m || !m->Va || off + 4u > m->Bytes) return 0u;
    return READ_REGISTER_ULONG((volatile ULONG *)(m->Va + off));
}

static void CamWrite32(void *ctx, uint32_t off, uint32_t val)
{
    CAM_MMIO *m = (CAM_MMIO *)ctx;
    if (!m || !m->Va || off + 4u > m->Bytes) return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(m->Va + off), val);
}

static SUNXI_VIN_HW_IO MakeVinIo(CAM_DEVICE *d)
{
    SUNXI_VIN_HW_IO io = { &d->Dma, CamRead32, CamWrite32 };
    return io;
}

static SUNXI_VIN_HW_IO MakeTopIo(CAM_DEVICE *d)
{
    SUNXI_VIN_HW_IO io = { &d->Top, CamRead32, CamWrite32 };
    return io;
}

/* ---- frame buffers --------------------------------------------------------------------- */

static ULONG CamReadParameter(PCWSTR valueName, ULONG fallback)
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

/*
 * Clean + invalidate [va, va + bytes) to the point of coherency (the VIN DMA
 * does not snoop). After the CPU zeroed a buffer, and before it reads what
 * the DMA wrote: the CPU never writes a frame afterwards, so the lines are
 * clean and nothing is written back over the DMA's data.
 */
static VOID CamCacheCleanInvalidate(const VOID *va, SIZE_T bytes)
{
#if defined(_ARM64_)
    /* CTR_EL0.DminLine: log2 of the smallest data cache line, in words. */
    const ULONG64 ctr = (ULONG64)_ReadStatusReg(ARM64_SYSREG(3, 3, 0, 0, 1));
    const SIZE_T line = (SIZE_T)4u << ((ctr >> 16) & 0xFu);
    ULONG_PTR p = (ULONG_PTR)va & ~(ULONG_PTR)(line - 1u);
    const ULONG_PTR end = (ULONG_PTR)va + bytes;
    __dsb(_ARM64_BARRIER_SY);
    for (; p < end; p += line) __sys(ARM64_SYSINSTR(1, 3, 7, 14, 1), (__int64)p);    /* DC CIVAC */
    __dsb(_ARM64_BARRIER_SY);
#else
    UNREFERENCED_PARAMETER(va);
    UNREFERENCED_PARAMETER(bytes);
#endif
}

/*
 * Passive. Finds sunxi_iommu's interface (until found: at every DMA job, so
 * an IOMMU that starts after the camera is still picked up). Its device
 * object stays referenced through IommuFile until release. Touches no IOMMU
 * register: whether master CSI can be translated is learnt from
 * SetTranslation when a job starts, with the VIN powered.
 */
static VOID CamFindIommu(CAM_DEVICE *d)
{
    if (d->IommuFile) return;
    if (CamReadParameter(L"UseIommu", 1u) == 0u) return;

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
    if (NT_SUCCESS(status) && (!iface.MapPages || !iface.Unmap || !iface.SetTranslation)) {
        status = STATUS_NOT_SUPPORTED;
    }
    if (!NT_SUCCESS(status)) {
        ObDereferenceObject(file);
        TraceLoggingWrite(SunxiTrace, "SunxiCamIommu", TraceLoggingString("not found", "State"),
            TraceLoggingNTStatus(status, "Status"));
        return;
    }
    d->Iommu = iface;
    d->IommuFile = file;
    TraceLoggingWrite(SunxiTrace, "SunxiCamIommu", TraceLoggingString("found", "State"));
}

static VOID CamDropIommu(CAM_DEVICE *d)
{
    if (d->IommuFile) ObDereferenceObject(d->IommuFile);
    d->IommuFile = NULL;
    RtlZeroMemory(&d->Iommu, sizeof(d->Iommu));
}

/*
 * Lock held, VIN DMA stopped (SunxiVinHwStop) and not streaming. Frees the
 * frame ring. powered: the device is still in D0, so master CSI's micro TLB
 * may be written; without power translation is not switched back (the
 * micro TLB register would hang the bus) and the mapping is only taken down.
 */
static VOID CamFramesFree(CAM_DEVICE *d, BOOLEAN powered)
{
    CAM_FRAMES *f = &d->Frames;
    if (f->Kind == CamFramesNone) return;
    /* Writes still in flight when the DMA was disabled land before the pages go. */
    KeStallExecutionProcessor(CAM_DMA_DRAIN_US);
    if (f->Kind == CamFramesIommu) {
        /* Unmap first: a late write then faults in the IOMMU instead of hitting the low physical space. */
        if (f->IovaPages && d->Iommu.Unmap) d->Iommu.Unmap(d->Iommu.Header.Context, (ULONG)f->Dma, f->IovaPages);
        if (f->Translating) {
            if (powered && d->Iommu.SetTranslation) {
                (void)d->Iommu.SetTranslation(d->Iommu.Header.Context, SUNXI_IOMMU_MASTER_CSI, FALSE);
            } else {
                TraceLoggingWrite(SunxiTrace, "SunxiCamIommuLeftTranslating",
                    TraceLoggingUInt32(SUNXI_IOMMU_MASTER_CSI, "Master"));
            }
        }
        if (f->Va) MmUnmapLockedPages(f->Va, f->Mdl);
        if (f->Mdl) {
            MmFreePagesFromMdl(f->Mdl);
            ExFreePool(f->Mdl);
        }
    } else if (f->Common) {
        WdfObjectDelete(f->Common);
    }
    RtlZeroMemory(f, sizeof(*f));
}

/* Lock held, DMA stopped, D0. Scattered pages at an IOVA, master CSI translating. */
static NTSTATUS CamFramesAllocIommu(CAM_DEVICE *d, ULONG slotBytes, ULONG slots)
{
    CAM_FRAMES *f = &d->Frames;
    if (!d->IommuFile) return STATUS_NOT_SUPPORTED;
    const SIZE_T bytes = (SIZE_T)slotBytes * slots;

    /*
     * Translation first: the DMA is idle, and a refusal (sunxi_iommu without
     * its Instance0 opt-in, STATUS_NOT_SUPPORTED, or older than it,
     * STATUS_INVALID_PARAMETER, refuses master CSI before touching anything;
     * an IOMMU left off answers STATUS_DEVICE_NOT_READY) costs no allocation.
     */
    f->Kind = CamFramesIommu;
    NTSTATUS status = d->Iommu.SetTranslation(d->Iommu.Header.Context, SUNXI_IOMMU_MASTER_CSI, TRUE);
    if (!NT_SUCCESS(status)) {
        RtlZeroMemory(f, sizeof(*f));
        return status;
    }
    f->Translating = TRUE;

    PHYSICAL_ADDRESS low, high, skip;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)(CAM_IOMMU_PHYS_LIMIT - 1u);
    skip.QuadPart = 0;
    f->Mdl = MmAllocatePagesForMdlEx(low, high, skip, bytes, MmCached, MM_ALLOCATE_FULLY_REQUIRED);
    if (!f->Mdl || MmGetMdlByteCount(f->Mdl) < bytes) {
        CamFramesFree(d, TRUE);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    const ULONG pages = (ULONG)(bytes >> PAGE_SHIFT);
    const PFN_NUMBER *pfn = MmGetMdlPfnArray(f->Mdl);
    for (ULONG i = 0u; i < pages; ++i) {
        if (((ULONGLONG)pfn[i] << PAGE_SHIFT) >= CAM_IOMMU_PHYS_LIMIT) {    /* the bound above, checked */
            CamFramesFree(d, TRUE);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    f->Va = (PUCHAR)MmMapLockedPagesSpecifyCache(f->Mdl, KernelMode, MmCached, NULL, FALSE,
                                                 NormalPagePriority | MdlMappingNoExecute);
    if (!f->Va) {
        CamFramesFree(d, TRUE);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(f->Va, bytes);
    CamCacheCleanInvalidate(f->Va, bytes);

    ULONG iova = 0u;
    status = d->Iommu.MapPages(d->Iommu.Header.Context, pfn, pages, SUNXI_IOMMU_READ | SUNXI_IOMMU_WRITE, &iova);
    if (!NT_SUCCESS(status)) {
        CamFramesFree(d, TRUE);
        return status;
    }
    f->IovaPages = pages;
    f->Dma = iova;
    f->Slots = slots;
    f->SlotBytes = slotBytes;
    return STATUS_SUCCESS;
}

/* Lock held, DMA stopped. One common buffer, master bypassed (physical addresses). */
static NTSTATUS CamFramesAllocContiguous(CAM_DEVICE *d, ULONG slotBytes, ULONG slots)
{
    CAM_FRAMES *f = &d->Frames;
    WDFCOMMONBUFFER buf = NULL;
    const NTSTATUS status = WdfCommonBufferCreate(d->DmaEnabler, (size_t)slotBytes * slots, WDF_NO_OBJECT_ATTRIBUTES,
                                                  &buf);
    if (!NT_SUCCESS(status)) return status;
    f->Kind = CamFramesContiguous;
    f->Common = buf;
    f->Va = (PUCHAR)WdfCommonBufferGetAlignedVirtualAddress(buf);
    f->Dma = (ULONGLONG)WdfCommonBufferGetAlignedLogicalAddress(buf).QuadPart;
    f->Slots = slots;
    f->SlotBytes = slotBytes;
    RtlZeroMemory(f->Va, (SIZE_T)slotBytes * slots);
    return STATUS_SUCCESS;
}

/*
 * Lock held, DMA stopped, not streaming, D0. A fresh ring of slots buffers of
 * at least frameBytes each: through the IOMMU when it can, else contiguous.
 */
static NTSTATUS CamFramesAlloc(CAM_DEVICE *d, ULONG frameBytes, ULONG slots)
{
    CamFramesFree(d, TRUE);
    if (frameBytes == 0u || frameBytes > CAM_MAX_FRAME_BYTES || slots == 0u || slots > CAM_RING_BUFFERS) {
        return STATUS_INVALID_PARAMETER;
    }
    const ULONG slotBytes = (ULONG)ROUND_TO_PAGES(frameBytes);
    CamFindIommu(d);
    NTSTATUS iommuStatus = STATUS_NOT_SUPPORTED;
    if (d->IommuFile) iommuStatus = CamFramesAllocIommu(d, slotBytes, slots);
    NTSTATUS status = iommuStatus;
    if (!NT_SUCCESS(iommuStatus)) status = CamFramesAllocContiguous(d, slotBytes, slots);
    TraceLoggingWrite(SunxiTrace, "SunxiCamFrames",
        TraceLoggingString(NT_SUCCESS(status) ? (d->Frames.Kind == CamFramesIommu ? "iommu" : "contiguous") : "none",
                           "Path"),
        TraceLoggingNTStatus(iommuStatus, "IommuStatus"),
        TraceLoggingNTStatus(status, "Status"),
        TraceLoggingHexUInt64(d->Frames.Dma, "DmaAddress"),
        TraceLoggingUInt32(slotBytes, "SlotBytes"),
        TraceLoggingUInt32(slots, "Slots"));
    return status;
}

static ULONGLONG CamSlotDma(const CAM_DEVICE *d, ULONG slot)
{
    return d->Frames.Dma + (ULONGLONG)slot * d->Frames.SlotBytes;
}

static PUCHAR CamSlotVa(const CAM_DEVICE *d, ULONG slot)
{
    return d->Frames.Va + (SIZE_T)slot * d->Frames.SlotBytes;
}

/* Before the CPU reads what the DMA wrote into a slot. */
static VOID CamSlotForCpu(const CAM_DEVICE *d, ULONG slot, SIZE_T bytes)
{
    if (d->Frames.Kind == CamFramesIommu) CamCacheCleanInvalidate(CamSlotVa(d, slot), bytes);
    KeMemoryBarrier();
}

/*
 * Lock held, PASSIVE_LEVEL, device in D0. Turns the writer fully off. A running writer
 * first only loses CAP_EN, which lets it finish the frame it is in (TRM p.1052, CD); the
 * frame memory stays in use until CAP_STA drops (or CAM_STOP_DRAIN_MS passes).
 */
static VOID CamHwHalt(CAM_DEVICE *d)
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
 * Lock held, PASSIVE_LEVEL. Ends the stream and, when powered (device in D0), stops the
 * writer; unpowered (release hardware, after D0Exit already halted it) no register is
 * touched. The frame ring stays until CamFramesFree.
 */
static VOID CamStopLocked(CAM_DEVICE *d, BOOLEAN powered)
{
    WdfInterruptAcquireLock(d->Interrupt);
    d->Streaming = FALSE;
    (void)CamRingInit(&d->Ring, 1u);    /* nothing Ready: DEQUEUE takes no slot */
    WdfInterruptReleaseLock(d->Interrupt);
    if (powered) CamHwHalt(d);
}

/* Lock held, D0. CSIC_TOP: our DMA takes parser 1 channel 0 through pass-through ISP1 channel 0. */
static VOID CamRouteInput(CAM_DEVICE *d)
{
    BOOLEAN routed = FALSE;
    if (d->Top.Va) {
        SUNXI_VIN_HW_IO top = MakeTopIo(d);
        routed = SunxiVinTopRoute(&top, d->DmaIndex, CAM_ROUTE_ISP, CAM_ROUTE_ISP_CH,
                                  CAM_ROUTE_PARSER, CAM_ROUTE_PARSER_CH) ? TRUE : FALSE;
    }
    TraceLoggingWrite(SunxiTrace, "SunxiCamRoute",
        TraceLoggingBoolean(routed, "Routed"),
        TraceLoggingUInt32(d->DmaIndex, "Dma"),
        TraceLoggingUInt32(CAM_ROUTE_PARSER, "Parser"));
}

static EVT_WDF_INTERRUPT_ISR CamIsr;
static EVT_WDF_INTERRUPT_DPC CamDpc;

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
                const uint64_t base = CamSlotDma(d, next);     /* IOVA or physical */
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
    UNREFERENCED_PARAMETER(Interrupt);
    CAM_DEVICE *d = CamDev(AssociatedObject);
    if (!d) return;
    const LONG errors = InterlockedExchange(&d->ErrorBits, 0);
    if (errors != 0) {
        TraceLoggingWrite(SunxiTrace, "SunxiCamDmaErrors", TraceLoggingHexUInt32((ULONG)errors, "IntSta"));
    }
    if (InterlockedExchange(&d->FrameSignal, 0) != 0) KeSetEvent(&d->DoneEvent, IO_NO_INCREMENT, FALSE);
}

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

    case IOCTL_SUNXI_CAM_START_STREAM: {
        SUNXI_CAM_STREAM_REQ *req = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (!NT_SUCCESS(status)) break;
        /* The DMA writes the whole span of the format (luma + NV12/NV21 chroma): every slot holds it. */
        uint64_t lumaBytes = 0u, spanBytes = 0u;
        SUNXI_VIN_FORMAT_INFO fmtInfo;
        if (req->FrameBytes == 0u || req->FrameBytes > CAM_MAX_FRAME_BYTES ||
            !SunxiVinFormatInfo((SUNXI_VIN_FORMAT)req->Format, &fmtInfo) ||
            !CameraStreamSpan(req->Format, req->Width, req->Height, req->StrideY, req->StrideC, &lumaBytes, &spanBytes) ||
            spanBytes > CAM_MAX_FRAME_BYTES ||
            (fmtInfo.TwoPlanes && (lumaBytes & ((1u << CSIC_DMA_ADDR_SHIFT) - 1u)) != 0u)) {   /* F1_BUFA is a word address */
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
        CamStopLocked(d, TRUE);     /* a running stream is replaced, never reprogrammed under the DMA */
        status = CamFramesAlloc(d, req->FrameBytes > (ULONG)spanBytes ? req->FrameBytes : (ULONG)spanBytes,
                                CAM_RING_BUFFERS);
        if (!NT_SUCCESS(status)) {
            KeReleaseMutex(&d->Lock, FALSE);
            break;
        }
        SUNXI_VIN_CFG cfg;
        cfg.Width = req->Width;
        cfg.Height = req->Height;
        cfg.RoiX = 0u;
        cfg.RoiY = 0u;
        cfg.StrideY = req->StrideY;
        cfg.StrideC = req->StrideC;
        cfg.Format = (SUNXI_VIN_FORMAT)req->Format;
        cfg.HFlip = (req->HFlip != 0u);
        cfg.VFlip = (req->VFlip != 0u);
        const uint64_t slot0 = CamSlotDma(d, 0u);
        if (!SunxiVinHwConfigure(&io, &cfg) ||
            !SunxiVinHwSetBuffer(&io, slot0, fmtInfo.TwoPlanes ? slot0 + lumaBytes : 0u)) {
            SunxiVinHwStop(&io);
            CamFramesFree(d, TRUE);
            status = STATUS_INVALID_PARAMETER;
        } else {
            CamRouteInput(d);
            WdfInterruptAcquireLock(d->Interrupt);
            (void)CamRingInit(&d->Ring, d->Frames.Slots);    /* slot 0 = the address just written */
            d->StreamFrameBytes = req->FrameBytes;
            d->StreamLumaBytes = (ULONG)lumaBytes;
            d->StreamTwoPlanes = fmtInfo.TwoPlanes;
            d->Streaming = TRUE;
            WdfInterruptReleaseLock(d->Interrupt);
            KeClearEvent(&d->DoneEvent);
            d->DmaRunning = TRUE;
            SunxiVinHwStart(&io, TRUE);
            status = STATUS_SUCCESS;
        }
        KeReleaseMutex(&d->Lock, FALSE);
        break;
    }

    case IOCTL_SUNXI_CAM_STOP_STREAM: {
        KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
        CamStopLocked(d, TRUE);
        CamFramesFree(d, TRUE);     /* unmapped at once: the IOVA window is shared */
        KeReleaseMutex(&d->Lock, FALSE);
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

        /*
         * Take the newest finished frame (it becomes the ring's Cpu slot, which the writer
         * is never given: cam_ring.h), copy it, give the slot back. Waits up to 500 ms.
         */
        uint32_t idx = 0u, seq = 0u;
        ULONG bytes = 0u;
        ULONGLONG ts = 0ULL;
        BOOLEAN have = FALSE;
        const ULONGLONG deadline = KeQueryInterruptTime() + 10000ULL * 500ULL;
        for (;;) {
            WdfInterruptAcquireLock(d->Interrupt);
            if (d->Streaming && CamRingTake(&d->Ring, &idx, &seq)) {
                ts = d->SlotTimestampQpc[idx];
                bytes = d->StreamFrameBytes;
                have = TRUE;
            }
            WdfInterruptReleaseLock(d->Interrupt);
            const ULONGLONG now = KeQueryInterruptTime();
            if (have || !d->Streaming || now >= deadline) break;
            LARGE_INTEGER to;
            to.QuadPart = -(LONGLONG)(deadline - now);
            (void)KeWaitForSingleObject(&d->DoneEvent, Executive, KernelMode, FALSE, &to);
        }
        /* The ring cannot go meanwhile: STOP_STREAM / CAPTURE come through this same sequential queue. */
        if (!have) {
            status = STATUS_IO_TIMEOUT;
        } else {
            if (d->Frames.Kind == CamFramesNone || idx >= d->Frames.Slots || bytes > d->Frames.SlotBytes) {
                status = STATUS_IO_TIMEOUT;
            } else {
                CamSlotForCpu(d, idx, bytes);
                out->Sequence = seq;
                out->BytesUsed = bytes;
                out->TimestampQpc = ts;
                RtlCopyMemory(out + 1, CamSlotVa(d, idx), bytes);
                info = sizeof(*out) + bytes;
                status = STATUS_SUCCESS;
            }
            WdfInterruptAcquireLock(d->Interrupt);
            CamRingRelease(&d->Ring, idx);
            WdfInterruptReleaseLock(d->Interrupt);
        }
        break;
    }

    case IOCTL_SUNXI_CAM_CAPTURE: {
        CAMERA_LAYOUT *req = NULL;
        PVOID outBuf = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(status)) {
            uint64_t required = 0ULL;
            /* YUYV (2 bytes per pixel) is what the writer is set to below: required then covers its span. */
            if (!CameraValidatePacked(req, &required) || req->bytes_per_pixel != 2u || req->stride > 0xFFFFu ||
                required > CAM_MAX_FRAME_BYTES || required > OutputBufferLength) {
                status = STATUS_INVALID_PARAMETER;
            } else {
                status = WdfRequestRetrieveOutputBuffer(Request, (SIZE_T)required, &outBuf, NULL);
            }
            if (NT_SUCCESS(status)) {
                KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
                CamStopLocked(d, TRUE);     /* a running stream ends here */
                status = CamFramesAlloc(d, (ULONG)required, 1u);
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
                if (!SunxiVinHwConfigure(&io, &cfg) || !SunxiVinHwSetBuffer(&io, CamSlotDma(d, 0u), 0ULL)) {
                    SunxiVinHwStop(&io);
                    status = STATUS_INVALID_PARAMETER;
                } else {
                    CamRouteInput(d);
                    KeClearEvent(&d->DoneEvent);
                    d->DmaRunning = TRUE;
                    SunxiVinHwStart(&io, FALSE);    /* the ISR drops CAP_EN at the first FD */

                    LARGE_INTEGER to;
                    to.QuadPart = -10000LL * 1000LL;
                    NTSTATUS wst = KeWaitForSingleObject(&d->DoneEvent, Executive, KernelMode, FALSE, &to);
                    CamHwHalt(d);                   /* the frame is complete before the CPU reads it */
                    if (wst == STATUS_TIMEOUT) {
                        status = STATUS_IO_TIMEOUT;
                    } else {
                        CamSlotForCpu(d, 0u, (SIZE_T)required);
                        RtlCopyMemory(outBuf, CamSlotVa(d, 0u), (SIZE_T)required);
                        info = (SIZE_T)required;
                        status = STATUS_SUCCESS;
                    }
                }
                CamFramesFree(d, TRUE);     /* one frame, then the IOVA range goes back */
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

static VOID CamUnmap(CAM_MMIO *m)
{
    if (m->Va) MmUnmapIoSpace(m->Va, m->Bytes);
    m->Va = NULL;
    m->Bytes = 0u;
}

static NTSTATUS CamMap(CAM_MMIO *m, PCM_PARTIAL_RESOURCE_DESCRIPTOR mem)
{
    m->Va = (PUCHAR)MmMapIoSpaceEx(mem->u.Memory.Start, mem->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
    if (!m->Va) return STATUS_INSUFFICIENT_RESOURCES;
    m->Bytes = mem->u.Memory.Length;
    return STATUS_SUCCESS;
}

/*
 * Memory resources in docs/acpi-interface.md order (A7Z Camera VIN): CSIC_TOP first, the
 * writer window (CSIC_DMAn) last. With a single resource it is the writer and no input
 * routing is done. No register is touched here: the VI domain may still be off (D0Entry).
 */
static NTSTATUS CamPrepare(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    CAM_DEVICE *d = CamDev(Device);
    ULONG count = 0u;
    while (SunxiResource(Translated, CmResourceTypeMemory, 0, count)) ++count;
    if (count == 0u) return STATUS_DEVICE_CONFIGURATION_ERROR;

    PCM_PARTIAL_RESOURCE_DESCRIPTOR dmaT = SunxiResource(Translated, CmResourceTypeMemory, 0, count - 1u);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR dmaR = SunxiResource(Raw, CmResourceTypeMemory, 0, count - 1u);
    uint32_t dmaIndex = 0u;
    if (!dmaT || !dmaR || dmaT->u.Memory.Length < CSIC_DMA_WINDOW_MIN ||
        !SunxiVinDmaIndexFromPhys((uint64_t)dmaR->u.Memory.Start.QuadPart, &dmaIndex)) {
        TraceLoggingWrite(SunxiTrace, "SunxiCamResources", TraceLoggingString("no CSIC_DMA window", "Error"),
            TraceLoggingUInt32(count, "MemoryResources"));
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    d->DmaIndex = dmaIndex;
    NTSTATUS status = CamMap(&d->Dma, dmaT);
    if (!NT_SUCCESS(status)) return status;

    if (count >= 2u) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR topT = SunxiResource(Translated, CmResourceTypeMemory, 0, 0);
        PCM_PARTIAL_RESOURCE_DESCRIPTOR topR = SunxiResource(Raw, CmResourceTypeMemory, 0, 0);
        if (topT && topR && (uint64_t)topR->u.Memory.Start.QuadPart == CSIC_TOP_PHYS &&
            topT->u.Memory.Length >= CSIC_TOP_WINDOW_MIN) {
            status = CamMap(&d->Top, topT);
            if (!NT_SUCCESS(status)) {
                CamUnmap(&d->Dma);
                return status;
            }
        }
    }
    TraceLoggingWrite(SunxiTrace, "SunxiCamResources",
        TraceLoggingUInt32(dmaIndex, "Dma"),
        TraceLoggingBoolean(d->Top.Va != NULL, "CsicTop"),
        TraceLoggingUInt32(count, "MemoryResources"));

    WDF_DMA_ENABLER_CONFIG dmaCfg;
    WDF_DMA_ENABLER_CONFIG_INIT(&dmaCfg, WdfDmaProfilePacket, CAM_DMA_TOTAL_BYTES);
    /* Only the contiguous fallback uses it; frame buffers are made per DMA job (CamFramesAlloc). */
    status = WdfDmaEnablerCreate(Device, &dmaCfg, WDF_NO_OBJECT_ATTRIBUTES, &d->DmaEnabler);
    if (!NT_SUCCESS(status)) {
        CamUnmap(&d->Top);
        CamUnmap(&d->Dma);
        return status;
    }
    return STATUS_SUCCESS;
}

/* Powered and clocked: put the writer in its stopped state (whatever firmware left running). */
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
    KeReleaseMutex(&d->Lock, FALSE);
    return STATUS_SUCCESS;
}

/*
 * Still in D0 here (VIN powered and clocked): the last point at which master
 * CSI's micro TLB may be switched back to bypass. The power-managed queue has
 * no request in flight (no EvtIoStop: the framework waits for them).
 */
static NTSTATUS CamD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Target)
{
    UNREFERENCED_PARAMETER(Target);
    CAM_DEVICE *d = CamDev(Device);
    KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
    CamStopLocked(d, TRUE);
    CamFramesFree(d, TRUE);
    KeReleaseMutex(&d->Lock, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS CamRelease(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Translated);
    CAM_DEVICE *d = CamDev(Device);
    KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
    CamStopLocked(d, FALSE);    /* D0Exit halted the writer; no VIN register without power */
    /* D0Exit freed the ring already; anything left is freed without touching the (maybe unpowered) micro TLB. */
    CamFramesFree(d, FALSE);
    KeReleaseMutex(&d->Lock, FALSE);
    CamDropIommu(d);
    CamUnmap(&d->Top);
    CamUnmap(&d->Dma);
    if (d->DmaEnabler) { WdfObjectDelete(d->DmaEnabler); d->DmaEnabler = NULL; }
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
    (void)CamRingInit(&d->Ring, 1u);

    WDF_INTERRUPT_CONFIG icfg;
    WDF_INTERRUPT_CONFIG_INIT(&icfg, CamIsr, CamDpc);
    status = WdfInterruptCreate(device, &icfg, WDF_NO_OBJECT_ATTRIBUTES, &d->Interrupt);
    if (!NT_SUCCESS(status)) return status;

    WDF_IO_QUEUE_CONFIG qcfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoDeviceControl = CamIoControl;
    /* CamIoControl waits (mutex, events, KeDelayExecutionThread) and allocates MDLs: PASSIVE_LEVEL. */
    WDF_OBJECT_ATTRIBUTES qattr;
    WDF_OBJECT_ATTRIBUTES_INIT(&qattr);
    qattr.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfIoQueueCreate(device, &qcfg, &qattr, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) return status;

    return WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_SUNXI_CAMERA, NULL);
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
