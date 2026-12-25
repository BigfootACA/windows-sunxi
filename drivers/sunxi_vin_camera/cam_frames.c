/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <wdf.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "cam_frames.h"

#define CAM_IOMMU_PHYS_LIMIT            (1ull << 34)    /* page table entries hold 34-bit page addresses */
#define CAM_DMA_DRAIN_US                100u            /* after SunxiVinHwStop, before buffers go away */

ULONG CamReadParameter(_In_ PCWSTR ValueName, _In_ ULONG Fallback)
{
    ULONG result = Fallback;
    WDFKEY key = NULL;
    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        UNICODE_STRING name;
        RtlInitUnicodeString(&name, ValueName);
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
VOID CamCacheCleanInvalidate(_In_ const VOID *Va, _In_ SIZE_T Bytes)
{
#if defined(_ARM64_)
    /* CTR_EL0.DminLine: log2 of the smallest data cache line, in words. */
    const ULONG64 ctr = (ULONG64)_ReadStatusReg(ARM64_SYSREG(3, 3, 0, 0, 1));
    const SIZE_T line = (SIZE_T)4u << ((ctr >> 16) & 0xFu);
    ULONG_PTR p = (ULONG_PTR)Va & ~(ULONG_PTR)(line - 1u);
    const ULONG_PTR end = (ULONG_PTR)Va + Bytes;
    __dsb(_ARM64_BARRIER_SY);
    for (; p < end; p += line) __sys(ARM64_SYSINSTR(1, 3, 7, 14, 1), (__int64)p);    /* DC CIVAC */
    __dsb(_ARM64_BARRIER_SY);
#else
    UNREFERENCED_PARAMETER(Va);
    UNREFERENCED_PARAMETER(Bytes);
#endif
}

/*
 * Passive. Finds sunxi_iommu's interface (until found: at every DMA job, so
 * an IOMMU that starts after the camera is still picked up). Its device
 * object stays referenced through IommuFile until release.
 */
static VOID CamFindIommu(_Inout_ CAM_FRAME_MGR *Mgr)
{
    if (Mgr->IommuFile) return;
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
    Mgr->Iommu = iface;
    Mgr->IommuFile = file;
    TraceLoggingWrite(SunxiTrace, "SunxiCamIommu", TraceLoggingString("found", "State"));
}

VOID CamFrameMgrDropIommu(_Inout_ CAM_FRAME_MGR *Mgr)
{
    if (Mgr->IommuFile) ObDereferenceObject(Mgr->IommuFile);
    Mgr->IommuFile = NULL;
    RtlZeroMemory(&Mgr->Iommu, sizeof(Mgr->Iommu));
}

/*
 * Lock held, VIN DMA stopped (SunxiVinHwStop) and no borrowed frames in flight.
 * Frees the frame ring. Powered: device still in D0 so micro TLB may be written.
 */
VOID CamFrameMgrFree(_Inout_ CAM_FRAME_MGR *Mgr, _In_ BOOLEAN Powered)
{
    CAM_FRAMES *f = &Mgr->Frames;
    if (f->Kind == CamFramesNone) return;
    /* Writes still in flight when the DMA was disabled land before the pages go. */
    KeStallExecutionProcessor(CAM_DMA_DRAIN_US);
    if (f->Kind == CamFramesIommu) {
        /* Unmap first: a late write then faults in the IOMMU instead of hitting low physical space. */
        if (f->IovaPages && Mgr->Iommu.Unmap) Mgr->Iommu.Unmap(Mgr->Iommu.Header.Context, (ULONG)f->Dma, f->IovaPages);
        if (f->Translating) {
            if (Powered && Mgr->Iommu.SetTranslation) {
                (void)Mgr->Iommu.SetTranslation(Mgr->Iommu.Header.Context, SUNXI_IOMMU_MASTER_CSI, FALSE);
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

static NTSTATUS CamFramesAllocIommu(
    _Inout_ CAM_FRAME_MGR *Mgr,
    _In_ ULONG SlotBytes,
    _In_ ULONG Slots,
    _In_ ULONG ExtraBytes)
{
    CAM_FRAMES *f = &Mgr->Frames;
    if (!Mgr->IommuFile) return STATUS_NOT_SUPPORTED;
    const SIZE_T bytes = (SIZE_T)SlotBytes * Slots + (SIZE_T)ExtraBytes;

    f->Kind = CamFramesIommu;
    NTSTATUS status = Mgr->Iommu.SetTranslation(Mgr->Iommu.Header.Context, SUNXI_IOMMU_MASTER_CSI, TRUE);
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
        CamFrameMgrFree(Mgr, TRUE);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    const ULONG pages = (ULONG)(bytes >> PAGE_SHIFT);
    const PFN_NUMBER *pfn = MmGetMdlPfnArray(f->Mdl);
    for (ULONG i = 0u; i < pages; ++i) {
        if (((ULONGLONG)pfn[i] << PAGE_SHIFT) >= CAM_IOMMU_PHYS_LIMIT) {
            CamFrameMgrFree(Mgr, TRUE);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    f->Va = (PUCHAR)MmMapLockedPagesSpecifyCache(f->Mdl, KernelMode, MmCached, NULL, FALSE,
                                                 NormalPagePriority | MdlMappingNoExecute);
    if (!f->Va) {
        CamFrameMgrFree(Mgr, TRUE);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(f->Va, bytes);
    CamCacheCleanInvalidate(f->Va, bytes);

    ULONG iova = 0u;
    status = Mgr->Iommu.MapPages(Mgr->Iommu.Header.Context, pfn, pages, SUNXI_IOMMU_READ | SUNXI_IOMMU_WRITE, &iova);
    if (!NT_SUCCESS(status)) {
        CamFrameMgrFree(Mgr, TRUE);
        return status;
    }
    f->IovaPages = pages;
    f->Dma = iova;
    f->Slots = Slots;
    f->SlotBytes = SlotBytes;
    f->AuxOffsetBytes = ExtraBytes ? (SlotBytes * Slots) : 0u;
    return STATUS_SUCCESS;
}

static NTSTATUS CamFramesAllocContiguous(
    _Inout_ CAM_FRAME_MGR *Mgr,
    _In_ ULONG SlotBytes,
    _In_ ULONG Slots,
    _In_ ULONG ExtraBytes)
{
    CAM_FRAMES *f = &Mgr->Frames;
    const SIZE_T bytes = (SIZE_T)SlotBytes * Slots + (SIZE_T)ExtraBytes;
    WDFCOMMONBUFFER buf = NULL;
    const NTSTATUS status = WdfCommonBufferCreate(Mgr->DmaEnabler, bytes, WDF_NO_OBJECT_ATTRIBUTES, &buf);
    if (!NT_SUCCESS(status)) return status;
    f->Kind = CamFramesContiguous;
    f->Common = buf;
    f->Va = (PUCHAR)WdfCommonBufferGetAlignedVirtualAddress(buf);
    f->Dma = (ULONGLONG)WdfCommonBufferGetAlignedLogicalAddress(buf).QuadPart;
    f->Slots = Slots;
    f->SlotBytes = SlotBytes;
    f->AuxOffsetBytes = ExtraBytes ? (SlotBytes * Slots) : 0u;
    RtlZeroMemory(f->Va, bytes);
    return STATUS_SUCCESS;
}

NTSTATUS CamFrameMgrAllocEx(
    _Inout_ CAM_FRAME_MGR *Mgr,
    _In_ ULONG FrameBytes,
    _In_ ULONG Slots,
    _In_ BOOLEAN IncludeVippPage)
{
    CamFrameMgrFree(Mgr, TRUE);
    if (FrameBytes == 0u || FrameBytes > CAM_MAX_FRAME_BYTES || Slots == 0u || Slots > CAM_RING_BUFFERS) {
        return STATUS_INVALID_PARAMETER;
    }
    const ULONG slotBytes = (ULONG)ROUND_TO_PAGES(FrameBytes);
    const ULONG extraBytes = IncludeVippPage ? PAGE_SIZE : 0u;
    CamFindIommu(Mgr);
    NTSTATUS iommuStatus = STATUS_NOT_SUPPORTED;
    if (Mgr->IommuFile) iommuStatus = CamFramesAllocIommu(Mgr, slotBytes, Slots, extraBytes);
    NTSTATUS status = iommuStatus;
    if (!NT_SUCCESS(iommuStatus)) status = CamFramesAllocContiguous(Mgr, slotBytes, Slots, extraBytes);
    TraceLoggingWrite(SunxiTrace, "SunxiCamFrames",
        TraceLoggingString(NT_SUCCESS(status) ? (Mgr->Frames.Kind == CamFramesIommu ? "iommu" : "contiguous") : "none",
                           "Path"),
        TraceLoggingNTStatus(iommuStatus, "IommuStatus"),
        TraceLoggingNTStatus(status, "Status"),
        TraceLoggingHexUInt64(Mgr->Frames.Dma, "DmaAddress"),
        TraceLoggingUInt32(slotBytes, "SlotBytes"),
        TraceLoggingUInt32(Slots, "Slots"),
        TraceLoggingUInt32(extraBytes, "ExtraVippBytes"));
    return status;
}

NTSTATUS CamFrameMgrAlloc(_Inout_ CAM_FRAME_MGR *Mgr, _In_ ULONG FrameBytes, _In_ ULONG Slots)
{
    return CamFrameMgrAllocEx(Mgr, FrameBytes, Slots, FALSE);
}

VOID CamFrameMgrFreeIspWorkspace(_Inout_ CAM_FRAME_MGR *Mgr, _In_ BOOLEAN Powered)
{
    CAM_ISP_WORKSPACE *w = &Mgr->IspWs;
    if (w->Kind == CamFramesNone) return;
    KeStallExecutionProcessor(CAM_DMA_DRAIN_US);
    if (w->Kind == CamFramesIommu) {
        if (w->IovaPages && Mgr->Iommu.Unmap) {
            Mgr->Iommu.Unmap(Mgr->Iommu.Header.Context, (ULONG)w->Dma, w->IovaPages);
        }
        if (w->Translating && Powered && Mgr->Iommu.SetTranslation) {
            (void)Mgr->Iommu.SetTranslation(Mgr->Iommu.Header.Context, SUNXI_IOMMU_MASTER_ISP, FALSE);
        }
        if (w->Va) MmUnmapLockedPages(w->Va, w->Mdl);
        if (w->Mdl) {
            MmFreePagesFromMdl(w->Mdl);
            ExFreePool(w->Mdl);
        }
    } else if (w->Common) {
        WdfObjectDelete(w->Common);
    }
    RtlZeroMemory(w, sizeof(*w));
}

NTSTATUS CamFrameMgrAllocIspWorkspace(_Inout_ CAM_FRAME_MGR *Mgr, _In_ ULONG Bytes)
{
    CamFrameMgrFreeIspWorkspace(Mgr, TRUE);
    if (Bytes == 0u) return STATUS_INVALID_PARAMETER;
    const ULONG allocBytes = (ULONG)ROUND_TO_PAGES(Bytes);
    CAM_ISP_WORKSPACE *w = &Mgr->IspWs;
    NTSTATUS iommuStatus = STATUS_NOT_SUPPORTED;
    NTSTATUS status = STATUS_NOT_SUPPORTED;

    CamFindIommu(Mgr);
    if (Mgr->IommuFile) {
        w->Kind = CamFramesIommu;
        iommuStatus = Mgr->Iommu.SetTranslation(Mgr->Iommu.Header.Context, SUNXI_IOMMU_MASTER_ISP, TRUE);
        if (NT_SUCCESS(iommuStatus)) {
            w->Translating = TRUE;
            PHYSICAL_ADDRESS low, high, skip;
            low.QuadPart = 0;
            high.QuadPart = (LONGLONG)(CAM_IOMMU_PHYS_LIMIT - 1u);
            skip.QuadPart = 0;
            w->Mdl = MmAllocatePagesForMdlEx(low, high, skip, allocBytes, MmCached, MM_ALLOCATE_FULLY_REQUIRED);
            const ULONG pages = allocBytes >> PAGE_SHIFT;
            if (w->Mdl && MmGetMdlByteCount(w->Mdl) >= allocBytes) {
                const PFN_NUMBER *pfn = MmGetMdlPfnArray(w->Mdl);
                BOOLEAN physOk = TRUE;
                for (ULONG i = 0u; i < pages; ++i) {
                    if (((ULONGLONG)pfn[i] << PAGE_SHIFT) >= CAM_IOMMU_PHYS_LIMIT) {
                        physOk = FALSE;
                        break;
                    }
                }
                if (physOk) {
                    w->Va = (PUCHAR)MmMapLockedPagesSpecifyCache(
                        w->Mdl, KernelMode, MmCached, NULL, FALSE, NormalPagePriority | MdlMappingNoExecute);
                }
                if (w->Va) {
                    RtlZeroMemory(w->Va, allocBytes);
                    CamCacheCleanInvalidate(w->Va, allocBytes);
                    ULONG iova = 0u;
                    iommuStatus = Mgr->Iommu.MapPages(
                        Mgr->Iommu.Header.Context, pfn, pages, SUNXI_IOMMU_READ | SUNXI_IOMMU_WRITE, &iova);
                    if (NT_SUCCESS(iommuStatus)) {
                        w->IovaPages = pages;
                        w->Dma = iova;
                        w->Bytes = allocBytes;
                        status = STATUS_SUCCESS;
                    }
                }
            }
            if (!NT_SUCCESS(status)) {
                CamFrameMgrFreeIspWorkspace(Mgr, TRUE);
            }
        } else {
            RtlZeroMemory(w, sizeof(*w));
        }
    }

    if (!NT_SUCCESS(status)) {
        WDFCOMMONBUFFER buf = NULL;
        status = WdfCommonBufferCreate(Mgr->DmaEnabler, allocBytes, WDF_NO_OBJECT_ATTRIBUTES, &buf);
        if (NT_SUCCESS(status)) {
            w->Kind = CamFramesContiguous;
            w->Common = buf;
            w->Va = (PUCHAR)WdfCommonBufferGetAlignedVirtualAddress(buf);
            w->Dma = (ULONGLONG)WdfCommonBufferGetAlignedLogicalAddress(buf).QuadPart;
            w->Bytes = allocBytes;
            RtlZeroMemory(w->Va, allocBytes);
            KeMemoryBarrier();
        }
    }

    TraceLoggingWrite(SunxiTrace, "SunxiCamIspWorkspace",
        TraceLoggingString(NT_SUCCESS(status) ? (w->Kind == CamFramesIommu ? "iommu" : "contiguous") : "none",
                           "Path"),
        TraceLoggingNTStatus(iommuStatus, "IommuStatus"),
        TraceLoggingNTStatus(status, "Status"),
        TraceLoggingHexUInt64(w->Dma, "DmaAddress"),
        TraceLoggingUInt32(allocBytes, "Bytes"));
    return status;
}

VOID CamFrameMgrSlotForCpu(_In_ const CAM_FRAME_MGR *Mgr, _In_ ULONG Slot, _In_ SIZE_T Bytes)
{
    if (Mgr->Frames.Kind == CamFramesIommu) {
        CamCacheCleanInvalidate(CamFrameMgrSlotVa(Mgr, Slot), Bytes);
    }
    KeMemoryBarrier();
}
