/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ve_internal.h"

/*
 * Bring-up IOCTLs and DMA buffer pool for sunxi_cedar_ve (ACPI\RADXA900):
 * decodes H.264 slices into frames owned by this driver for user-mode tests.
 */

#define VE_BITSTREAM_BYTES      (2u * 1024u * 1024u)
#define VE_BITSTREAM_TAIL       64u     /* zeros behind the NAL unit: the engine reads ahead */
#define VE_NEIGHBOR_ALIGN       0x4000u /* the engine wants the neighbour buffer 16 KiB aligned */
#define VE_PLANE_LUMA           0u
#define VE_PLANE_CHROMA         1u
#define VE_PLANE_MVCOL          2u

/*
 * The engine is not cache coherent, and common buffers come mapped
 * uncached: reading a 1920x1080 frame out of one took 31.7 ms (about
 * 100 MB/s). Frames therefore live in cached memory, and the CPU keeps the
 * cache out of the engine's way: clean + invalidate after it writes a frame
 * (CONFIGURE zeroes them) and before it reads one (READ_FRAME; the engine is
 * done with it then, and the lines are clean, so nothing goes back).
 */
static VOID VeCacheCleanInvalidate(const VOID *va, SIZE_T bytes)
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

static ULONG PageAlign(ULONG v)
{
    return (v + (PAGE_SIZE - 1u)) & ~(ULONG)(PAGE_SIZE - 1u);
}

static VOID VeBufFree(VE_DEVICE *d, VE_DMA_BUF *b)
{
    if (b->Buf) WdfObjectDelete(b->Buf);
    if (b->Cached) MmFreeContiguousMemory(b->Cached);
    if (b->Mdl) {
        if (b->IommuPages && d->Iommu.Unmap) d->Iommu.Unmap(d->Iommu.Header.Context, (ULONG)b->Pa, b->IommuPages);
        if (b->Va) MmUnmapLockedPages(b->Va, b->Mdl);
        MmFreePagesFromMdl(b->Mdl);
        ExFreePool(b->Mdl);
    }
    RtlZeroMemory(b, sizeof(*b));
}

/* Keeps b if it holds at least bytes (and is of the kind asked for), else replaces it. */
static NTSTATUS VeBufEnsureCached(VE_DEVICE *d, VE_DMA_BUF *b, ULONG bytes)
{
    if (b->Cached && b->Bytes >= bytes) return STATUS_SUCCESS;
    VeBufFree(d, b);
    PHYSICAL_ADDRESS low, high, boundary;
    low.QuadPart = 0;
    high.QuadPart = 0xFFFFFFFFLL;       /* 32-bit addresses: the engine has no register for more */
    boundary.QuadPart = 0;
    PVOID va = MmAllocateContiguousNodeMemory(bytes, low, high, boundary, PAGE_READWRITE, MM_ANY_NODE_OK);
    if (!va) return STATUS_INSUFFICIENT_RESOURCES;
    b->Cached = va;
    b->CacheOps = TRUE;
    b->Va = (PUCHAR)va;
    b->Pa = (ULONGLONG)MmGetPhysicalAddress(va).QuadPart;
    b->Bytes = bytes;
    return STATUS_SUCCESS;
}

static NTSTATUS VeBufEnsure(VE_DEVICE *d, VE_DMA_BUF *b, ULONG bytes)
{
    if (b->Buf && b->Bytes >= bytes) return STATUS_SUCCESS;
    VeBufFree(d, b);
    WDFCOMMONBUFFER buf = NULL;
    const NTSTATUS status = WdfCommonBufferCreate(d->DmaEnabler, bytes, WDF_NO_OBJECT_ATTRIBUTES, &buf);
    if (!NT_SUCCESS(status)) return status;
    b->Buf = buf;
    b->Va = (PUCHAR)WdfCommonBufferGetAlignedVirtualAddress(buf);
    b->Pa = (ULONGLONG)WdfCommonBufferGetAlignedLogicalAddress(buf).QuadPart;
    b->Bytes = bytes;
    return STATUS_SUCCESS;
}

/* Scattered cached pages, mapped at an IOVA: needs no contiguous memory at all. */
static NTSTATUS VeBufEnsureIommu(VE_DEVICE *d, VE_DMA_BUF *b, ULONG bytes)
{
    if (b->Mdl && b->Bytes >= bytes) return STATUS_SUCCESS;
    VeBufFree(d, b);
    PHYSICAL_ADDRESS low, high, skip;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)((1ull << 34) - 1u);  /* the IOMMU reaches 34-bit physical addresses */
    skip.QuadPart = 0;
    PMDL mdl = MmAllocatePagesForMdlEx(low, high, skip, bytes, MmCached, MM_ALLOCATE_FULLY_REQUIRED);
    if (!mdl) return STATUS_INSUFFICIENT_RESOURCES;
    if (MmGetMdlByteCount(mdl) < bytes) {
        MmFreePagesFromMdl(mdl);
        ExFreePool(mdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    b->Mdl = mdl;
    b->Bytes = bytes;
    b->CacheOps = TRUE;
    b->Va = (PUCHAR)MmMapLockedPagesSpecifyCache(mdl, KernelMode, MmCached, NULL, FALSE,
                                                 NormalPagePriority | MdlMappingNoExecute);
    if (!b->Va) {
        VeBufFree(d, b);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    const ULONG pages = (ULONG)ADDRESS_AND_SIZE_TO_SPAN_PAGES(0, bytes);
    ULONG iova = 0u;
    const NTSTATUS status = d->Iommu.MapPages(d->Iommu.Header.Context, MmGetMdlPfnArray(mdl), pages,
                                              SUNXI_IOMMU_READ | SUNXI_IOMMU_WRITE, &iova);
    if (!NT_SUCCESS(status)) {
        VeBufFree(d, b);
        return status;
    }
    b->IommuPages = pages;
    b->Pa = iova;
    return STATUS_SUCCESS;
}

static NTSTATUS VeBufEnsureKind(VE_DEVICE *d, VE_DMA_BUF *b, ULONG bytes, BOOLEAN cachedContiguous)
{
    if (d->UseIommu) {
        if (b->Buf || b->Cached) VeBufFree(d, b);
        return VeBufEnsureIommu(d, b, bytes);
    }
    if (b->Mdl || (b->Buf && cachedContiguous) || (b->Cached && !cachedContiguous)) VeBufFree(d, b);
    return cachedContiguous ? VeBufEnsureCached(d, b, bytes) : VeBufEnsure(d, b, bytes);
}

/* Lock held. Frees every bring-up buffer. */
VOID VeFreeBuffersLocked(VE_DEVICE *d)
{
    d->Configured = FALSE;
    d->Frames = 0u;
    d->Owner = NULL;
    VeTranslateLocked(d, FALSE);
    VeBufFree(d, &d->Bitstream);
    VeBufFree(d, &d->Work);
    for (ULONG i = 0u; i < SUNXI_VE_H264_MAX_FRAMES; ++i) {
        for (ULONG k = 0u; k < 3u; ++k) VeBufFree(d, &d->Frame[i][k]);
    }
}

static ULONG VeBytesHeld(const VE_DEVICE *d)
{
    ULONG total = d->Bitstream.Bytes + d->Work.Bytes;
    for (ULONG i = 0u; i < SUNXI_VE_H264_MAX_FRAMES; ++i) {
        for (ULONG k = 0u; k < 3u; ++k) total += d->Frame[i][k].Bytes;
    }
    return total;
}

/*
 * Lock held. Sets the buffers up for a stream: the bitstream, the work
 * memory and one buffer per frame. A frame buffer that cannot be had ends
 * the list there: c->Frames comes back lowered, and the caller decides
 * whether that is enough for its stream.
 */
static NTSTATUS VeConfigureLocked(VE_DEVICE *d, SUNXI_VE_H264_CONFIGURE *c)
{
    if (c->PicWidthInMbs == 0u || c->PicWidthInMbs > 256u ||
        c->PicHeightInMapUnits == 0u || c->PicHeightInMapUnits > 256u ||
        c->Frames == 0u || c->Frames > SUNXI_VE_H264_MAX_FRAMES) {
        return STATUS_INVALID_PARAMETER;
    }
    const ULONG rows = c->PicHeightInMapUnits * (c->FrameMbsOnly ? 1u : 2u);
    if (rows > 256u) return STATUS_INVALID_PARAMETER;
    d->Configured = FALSE;

    /*
     * Motion data sized for streams without direct_8x8_inference (the
     * larger case), so that a slice cannot ask for more than there is.
     */
    SUNXI_VE_H264_BUFFER_SIZES sz;
    SunxiVeHwH264BufferSizes(c->PicWidthInMbs, c->PicHeightInMapUnits, c->FrameMbsOnly != 0u, false, &sz);
    const ULONG lumaBytes = c->PicWidthInMbs * 16u * rows * 16u;

    /* The kind of memory is chosen once per configuration: all behind the IOMMU, or none. */
    const BOOLEAN useIommu = d->Iommu.MapPages != NULL;
    if (useIommu != d->UseIommu) {
        VeTranslateLocked(d, FALSE);
        d->UseIommu = useIommu;
    }
    NTSTATUS status = VeBufEnsureKind(d, &d->Bitstream, VE_BITSTREAM_BYTES, FALSE);
    if (!NT_SUCCESS(status)) return status;

    /* Room for moving the neighbour buffer up to its alignment, wherever Work lands. */
    const ULONG workBytes = PageAlign(sz.PicInfoBytes) + VE_NEIGHBOR_ALIGN + PageAlign(sz.NeighborBytes) +
                            PageAlign(sz.DeblockBytes) + PageAlign(sz.IntraPredBytes);
    status = VeBufEnsureKind(d, &d->Work, workBytes, FALSE);
    if (!NT_SUCCESS(status)) return status;
    ULONG off = 0u;
    d->PicInfoOff = off;
    off += PageAlign(sz.PicInfoBytes);
    off += (ULONG)((VE_NEIGHBOR_ALIGN - ((d->Work.Pa + off) & (VE_NEIGHBOR_ALIGN - 1u))) & (VE_NEIGHBOR_ALIGN - 1u));
    d->NeighborOff = off;
    off += PageAlign(sz.NeighborBytes);
    d->DeblockOff = off;
    off += PageAlign(sz.DeblockBytes);
    d->IntraPredOff = off;

    const ULONG stride = PageAlign(lumaBytes) + PageAlign(lumaBytes / 2u) + PageAlign(sz.MvColFieldBytes * 2u);
    if (d->CachedFrames < 0 && !d->UseIommu) {
        /* Cached frames hand the engine CPU physical addresses: only where those are its DMA addresses. */
        const ULONGLONG cpuPa = (ULONGLONG)MmGetPhysicalAddress(d->Work.Va).QuadPart;
        d->CachedFrames = (cpuPa == d->Work.Pa && VeReadParameter(L"CachedFrames", 1u) != 0u) ? 1 : 0;
        TraceLoggingWrite(SunxiTrace, "CedarVeFrameMemory",
            TraceLoggingInt32(d->CachedFrames, "Cached"),
            TraceLoggingHexUInt64(cpuPa, "CpuPhys"),
            TraceLoggingHexUInt64(d->Work.Pa, "DmaAddress"));
    }
    /* Luma and chroma cached (the CPU reads them); motion data only the engine touches. */
    const ULONG planeBytes[3] = { PageAlign(lumaBytes), PageAlign(lumaBytes / 2u), PageAlign(sz.MvColFieldBytes * 2u) };
    ULONG granted = 0u;
    for (; granted < c->Frames; ++granted) {
        BOOLEAN ok = TRUE;
        for (ULONG k = 0u; k < 3u && ok; ++k) {
            VE_DMA_BUF *b = &d->Frame[granted][k];
            const BOOLEAN cached = d->CachedFrames > 0 && k != VE_PLANE_MVCOL;
            ok = NT_SUCCESS(VeBufEnsureKind(d, b, planeBytes[k], cached));
        }
        if (!ok) break;
    }
    for (ULONG i = granted; i < SUNXI_VE_H264_MAX_FRAMES; ++i) {
        for (ULONG k = 0u; k < 3u; ++k) VeBufFree(d, &d->Frame[i][k]);
    }
    if (granted == 0u) return STATUS_INSUFFICIENT_RESOURCES;
    if (granted < c->Frames) {
        TraceLoggingWrite(SunxiTrace, "CedarVeFramesShort",
            TraceLoggingUInt32(c->PicWidthInMbs, "WidthInMbs"),
            TraceLoggingUInt32(rows, "HeightInMbs"),
            TraceLoggingUInt32(granted, "Granted"),
            TraceLoggingUInt32(c->Frames, "Asked"),
            TraceLoggingUInt32(stride, "FrameBytes"));
    }
    c->Frames = granted;

    d->PicWidthInMbs = c->PicWidthInMbs;
    d->PicHeightInMapUnits = c->PicHeightInMapUnits;
    d->FrameMbsOnly = c->FrameMbsOnly ? 1u : 0u;
    d->Frames = c->Frames;
    d->LumaBytes = lumaBytes;
    d->MvColFieldBytes = sz.MvColFieldBytes;
    d->FrameStride = stride;
    if (c->Quirks != SUNXI_VE_QUIRKS_KEEP) d->Quirks = c->Quirks;
    c->Quirks = d->Quirks;
    c->FrameBytes = lumaBytes + lumaBytes / 2u;
    c->Reserved = 0u;

    RtlZeroMemory(d->Work.Va, d->Work.Bytes);
    if (d->Work.CacheOps) VeCacheCleanInvalidate(d->Work.Va, d->Work.Bytes);
    for (ULONG i = 0u; i < granted; ++i) {
        for (ULONG k = 0u; k < 3u; ++k) {
            VE_DMA_BUF *b = &d->Frame[i][k];
            RtlZeroMemory(b->Va, b->Bytes);
            if (b->CacheOps) VeCacheCleanInvalidate(b->Va, b->Bytes);
        }
    }
    KeMemoryBarrier();
    SUNXI_VE_HW_IO io = MakeVeIo(d);
    SunxiVeHwReset(&io, d->Quirks, c->PicWidthInMbs * 16u);
    InterlockedExchange(&d->ActiveCodec, (LONG)SunxiVeCodecH264);
    d->IfaceWidthInMbs = 0u;
    d->Configured = TRUE;
    return STATUS_SUCCESS;
}

/*
 * Lock held. Builds d->Desc from what user mode sent: its parameters, with
 * every address replaced by one from the pool. Returns the check result.
 */
static SUNXI_VE_SLICE_CHECK VeBuildTestSliceLocked(VE_DEVICE *d, const SUNXI_VE_H264_DECODE_SLICE *req)
{
    SUNXI_VE_SLICE_DESC *desc = &d->Desc;
    RtlZeroMemory(desc, sizeof(*desc));
    desc->Codec = SunxiVeCodecH264;
    desc->BitstreamPhys = d->Bitstream.Pa;
    desc->BitstreamBytes = req->NalBytes;
    desc->SliceDataBitOffset = req->SliceDataBitOffset;
    desc->PicInfoPhys = d->Work.Pa + d->PicInfoOff;
    desc->NeighborPhys = d->Work.Pa + d->NeighborOff;
    desc->DeblockPhys = d->Work.Pa + d->DeblockOff;
    desc->IntraPredPhys = d->Work.Pa + d->IntraPredOff;
    desc->H264 = req->Params;

    /* The frames were sized for this stream and no other. */
    SUNXI_VE_H264_PARAMS *p = &desc->H264;
    if (p->PicWidthInMbs != d->PicWidthInMbs || p->PicHeightInMapUnits != d->PicHeightInMapUnits ||
        (p->FrameMbsOnly ? 1u : 0u) != d->FrameMbsOnly) {
        return SunxiVeSliceUnsupported;
    }
    for (ULONG i = 0u; i < SUNXI_VE_H264_MAX_FRAMES; ++i) {
        SUNXI_VE_H264_FRAME *f = &p->Frames[i];
        if (f->LumaPhys == 0ULL) {
            RtlZeroMemory(f, sizeof(*f));
            continue;
        }
        if (i >= d->Frames) return SunxiVeSliceBadFrame;
        f->LumaPhys = d->Frame[i][VE_PLANE_LUMA].Pa;
        f->ChromaPhys = d->Frame[i][VE_PLANE_CHROMA].Pa;
        f->MvColPhys = d->Frame[i][VE_PLANE_MVCOL].Pa;
        f->MvColFieldBytes = d->MvColFieldBytes;
    }
    return SunxiVeHwCheckSlice(desc);
}

VOID VeIoDeviceControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    VE_DEVICE *d = VeDev(WdfIoQueueGetDevice(Queue));
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    SIZE_T info = 0u;

    if (!d || !d->Active) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }

    /* METHOD_BUFFERED: input and output are the same memory; read the input before writing. */
    switch (IoControlCode) {
    case IOCTL_SUNXI_VE_QUERY: {
        SUNXI_VE_QUERY_OUT *out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (NT_SUCCESS(status)) {
            RtlZeroMemory(out, sizeof(*out));
            out->Abi = SUNXI_VE_IOCTL_ABI;
            out->SupportedCodecs = 0x1u;
            out->IpVersion = d->Version;
            out->Quirks = d->Quirks;
            out->PoolBytes = VeBytesHeld(d);   /* what the bring-up buffers hold now */
            out->MaxBitstreamBytes = VE_BITSTREAM_BYTES - VE_BITSTREAM_TAIL;
            out->SlicesCompleted = (ULONG)InterlockedCompareExchange(&d->SlicesCompleted, 0, 0);
            out->Faults = (ULONG)InterlockedCompareExchange(&d->Faults, 0, 0);
            info = sizeof(*out);
        }
        break;
    }

    case IOCTL_SUNXI_VE_RESET: {
        KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
        SUNXI_VE_HW_IO io = MakeVeIo(d);
        SunxiVeHwReset(&io, d->Quirks, d->Configured ? d->PicWidthInMbs * 16u : 0u);
        InterlockedExchange(&d->ActiveCodec, (LONG)SunxiVeCodecH264);
        KeReleaseMutex(&d->Lock, FALSE);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_SUNXI_VE_H264_CONFIGURE: {
        SUNXI_VE_H264_CONFIGURE *c = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*c), (PVOID *)&c, NULL);
        if (!NT_SUCCESS(status)) break;
        if (OutputBufferLength < sizeof(*c)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        VeFindIommu(d);                 /* passive, outside Lock: a PnP IRP to sunxi_iommu */
        KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
        status = VeConfigureLocked(d, c);
        /* The buffers now belong to this handle: freed at its cleanup. */
        d->Owner = WdfRequestGetFileObject(Request);
        KeReleaseMutex(&d->Lock, FALSE);
        if (NT_SUCCESS(status)) info = sizeof(*c);
        break;
    }

    case IOCTL_SUNXI_VE_H264_DECODE_SLICE: {
        SUNXI_VE_H264_DECODE_SLICE *req = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (!NT_SUCCESS(status)) break;
        if (OutputBufferLength < sizeof(SUNXI_VE_H264_DECODE_RESULT)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        const ULONG nalBytes = req->NalBytes;
        if (nalBytes == 0u || nalBytes > VE_BITSTREAM_BYTES - VE_BITSTREAM_TAIL ||
            InputBufferLength - sizeof(*req) < nalBytes) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }

        SUNXI_VE_H264_DECODE_RESULT result;
        RtlZeroMemory(&result, sizeof(result));
        KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
        if (!d->Configured) {
            status = STATUS_INVALID_DEVICE_STATE;
        } else {
            result.Check = (ULONG)VeBuildTestSliceLocked(d, req);
            if (result.Check != SunxiVeSliceOk) {
                status = STATUS_SUCCESS;        /* the answer is in the result */
            } else {
                RtlCopyMemory(d->Bitstream.Va, (const UCHAR *)req + sizeof(*req), nalBytes);
                RtlZeroMemory(d->Bitstream.Va + nalBytes, VE_BITSTREAM_TAIL);
                if (d->Bitstream.CacheOps) VeCacheCleanInvalidate(d->Bitstream.Va, nalBytes + VE_BITSTREAM_TAIL);
                VeTranslateLocked(d, d->UseIommu);
                KeMemoryBarrier();
                (void)VeRunSliceLocked(d, &d->Desc, 0ULL, FALSE, &result.IrqStatus);
                SUNXI_VE_HW_IO io = MakeVeIo(d);
                result.DecodedMbs = SunxiVeHwDecodedMbs(&io);
                status = STATUS_SUCCESS;
            }
        }
        KeReleaseMutex(&d->Lock, FALSE);
        if (NT_SUCCESS(status)) {
            RtlCopyMemory(req, &result, sizeof(result));
            info = sizeof(result);
        }
        break;
    }

    case IOCTL_SUNXI_VE_H264_READ_FRAME: {
        SUNXI_VE_H264_READ_FRAME *in = NULL;
        PVOID out = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
        if (!NT_SUCCESS(status)) break;
        const ULONG slot = in->Slot;
        KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
        const ULONG frameBytes = d->LumaBytes + d->LumaBytes / 2u;
        if (!d->Configured || slot >= d->Frames) {
            status = STATUS_INVALID_PARAMETER;
        } else if (OutputBufferLength < frameBytes) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            status = WdfRequestRetrieveOutputBuffer(Request, frameBytes, &out, NULL);
            if (NT_SUCCESS(status)) {
                const VE_DMA_BUF *luma = &d->Frame[slot][VE_PLANE_LUMA];
                const VE_DMA_BUF *chroma = &d->Frame[slot][VE_PLANE_CHROMA];
                if (luma->CacheOps) VeCacheCleanInvalidate(luma->Va, d->LumaBytes);
                if (chroma->CacheOps) VeCacheCleanInvalidate(chroma->Va, d->LumaBytes / 2u);
                KeMemoryBarrier();
                RtlCopyMemory(out, luma->Va, d->LumaBytes);
                RtlCopyMemory((PUCHAR)out + d->LumaBytes, chroma->Va, d->LumaBytes / 2u);
                info = frameBytes;
            }
        }
        KeReleaseMutex(&d->Lock, FALSE);
        break;
    }

    case IOCTL_SUNXI_VE_DUMP_REGS: {
        ULONG *out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, SUNXI_VE_DUMP_WORDS * sizeof(ULONG), (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status)) break;
        KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
        for (ULONG i = 0u; i < SUNXI_VE_DUMP_WORDS; ++i) {
            const ULONG off = i * 4u;
            out[i] = (off == SUNXI_VE_H264_SRAM_OFFSET || off == SUNXI_VE_H264_SRAM_DATA) ? 0u : VeRead32(d, off);
        }
        KeReleaseMutex(&d->Lock, FALSE);
        info = SUNXI_VE_DUMP_WORDS * sizeof(ULONG);
        break;
    }

    case IOCTL_SUNXI_VE_PROBE_VC1: {
        SUNXI_VE_PROBE_VC1_OUT *out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status)) break;
        if (!d->Active) {
            status = STATUS_DEVICE_NOT_READY;
            break;
        }
        RtlZeroMemory(out, sizeof(*out));
        static const ULONG regs[3] = { 0x20u, 0x1Cu, 0x40u };
        static const ULONG pattern[3] = { 0x07800438u, 0x00007844u, 0x12345000u };
        KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
        SUNXI_VE_HW_IO io = MakeVeIo(d);
        SunxiVeHwResetEngine(&io, d->Quirks, 1920u, SUNXI_VE_MODE_ENGINE_VC1);
        out->ModeAfterReset = VeRead32(d, SUNXI_VE_MODE);
        for (ULONG i = 0u; i < SUNXI_VE_PROBE_VC1_WORDS; ++i) out->Before[i] = VeRead32(d, SUNXI_VE_VC1_BASE + i * 4u);
        for (ULONG i = 0u; i < 3u; ++i) {
            out->Written[i] = pattern[i];
            VeWrite32(d, SUNXI_VE_VC1_BASE + regs[i], pattern[i]);
        }
        for (ULONG i = 0u; i < 3u; ++i) out->ReadBack[i] = VeRead32(d, SUNXI_VE_VC1_BASE + regs[i]);
        VeWrite32(d, SUNXI_VE_MODE, (VeRead32(d, SUNXI_VE_MODE) & ~SUNXI_VE_MODE_ENGINE_MASK) | SUNXI_VE_MODE_ENGINE_H264);
        out->ModeOtherEngine = VeRead32(d, SUNXI_VE_MODE);
        out->PicSizeOtherEngine = VeRead32(d, SUNXI_VE_VC1_BASE + 0x20u);
        VeWrite32(d, SUNXI_VE_MODE, (VeRead32(d, SUNXI_VE_MODE) & ~SUNXI_VE_MODE_ENGINE_MASK) | SUNXI_VE_MODE_ENGINE_VC1);
        for (ULONG i = 0u; i < 3u; ++i) VeWrite32(d, SUNXI_VE_VC1_BASE + regs[i], 0u);
        SunxiVeHwResetEngine(&io, d->Quirks, 1920u, SUNXI_VE_MODE_ENGINE_H264);
        d->IfaceCodec = 0u;         /* the next job resets the engine for its codec */
        d->Configured = FALSE;
        KeReleaseMutex(&d->Lock, FALSE);
        info = sizeof(*out);
        break;
    }

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, info);
}

/* The handle that configured the bring-up buffers goes away: so do they. */
VOID VeFileCleanup(_In_ WDFFILEOBJECT FileObject)
{
    VE_DEVICE *d = VeDev(WdfFileObjectGetDevice(FileObject));
    if (!d) return;
    KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
    if (d->Owner == FileObject) VeFreeBuffersLocked(d);
    KeReleaseMutex(&d->Lock, FALSE);
}
