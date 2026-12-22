/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include "gpu_accel_internal.hxx"
#include "gpu_bo.hxx"
#include "gpu_log.hxx"
#include "../../sunxi_iommu/sunxi_iommu_interface.h"     /* SUNXI_IOMMU_IDENTITY_BASE */

namespace {

const ULONG kVePoolTag = 'eVxS';
/* Bitstream and four work buffers; luma, chroma and motion data of every slot (a BO is pinned once per use). */
const ULONG kVeMaxPins = 5u + 3u * SUNXI_GPU_ACCEL_VE_FRAMES;

/* The private copy of one ACCEL_VE_H264 request and what was made of it. */
struct VE_SLICE_WORK {
    SUNXI_VE_SLICE_DESC Desc;
    SUNXI_VE_SLICE_EXTENTS Ext;
    SUNXI_VE_SLICE_RESULT Result;
    ULONG Pinned[kVeMaxPins];
    ULONG NumPinned;
    bool Iommu;             /* BOs through the IOMMU allowed (SunxiGpuBoPinEngine) */
    bool AnyIova;           /* an address of the slice is an IOVA: VE_DEC0/1 must translate */
};

/* The same for one ACCEL_VE_HEVC request (3 buffers + 3 per slot fit kVeMaxPins). */
struct VE_HEVC_SLICE_WORK {
    SUNXI_VE_HEVC_SLICE_DESC Desc;
    SUNXI_VE_HEVC_SLICE_EXTENTS Ext;
    SUNXI_VE_SLICE_RESULT Result;
    ULONG Pinned[kVeMaxPins];
    ULONG NumPinned;
    bool Iommu;
    bool AnyIova;
};
static_assert(3u + 3u * SUNXI_GPU_ACCEL_VE_HEVC_FRAMES <= kVeMaxPins, "pins of an HEVC slice");
static_assert(SUNXI_GPU_ACCEL_VE_HEVC_FRAMES == SUNXI_VE_HEVC_MAX_FRAMES, "slots of an HEVC slice");

/* One ACCEL_VE_MPEG12 request. */
struct VE_MPEG12_WORK {
    SUNXI_VE_MPEG12_DESC Desc;
    SUNXI_VE_MPEG12_EXTENTS Ext;
    SUNXI_VE_SLICE_RESULT Result;
    ULONG Pinned[kVeMaxPins];
    ULONG NumPinned;
    bool Iommu;
    bool AnyIova;
};
static_assert(SUNXI_GPU_ACCEL_VE_MPEG12_FRAMES == SUNXI_VE_MPEG_FRAMES, "frames of an MPEG picture");

/* One ACCEL_VE_VP8 request. */
struct VE_VP8_WORK {
    SUNXI_VE_VP8_DESC Desc;
    SUNXI_VE_VP8_EXTENTS Ext;
    SUNXI_VE_SLICE_RESULT Result;
    ULONG Pinned[kVeMaxPins];
    ULONG NumPinned;
    bool Iommu;
    bool AnyIova;
};
static_assert(SUNXI_GPU_ACCEL_VE_VP8_FRAMES == SUNXI_VE_VP8_FRAMES, "frames of a VP8 frame");

/* One ACCEL_VE_MPEG4 request. */
struct VE_MPEG4_WORK {
    SUNXI_VE_MPEG4_DESC Desc;
    SUNXI_VE_MPEG4_EXTENTS Ext;
    SUNXI_VE_SLICE_RESULT Result;
    ULONG Pinned[kVeMaxPins];
    ULONG NumPinned;
    bool Iommu;
    bool AnyIova;
};
static_assert(SUNXI_GPU_ACCEL_VE_MPEG4_FRAMES == SUNXI_VE_MPEG4_FRAMES, "frames of an MPEG-4 packet");

/* One ACCEL_VE_VC1 request. */
struct VE_VC1_WORK {
    SUNXI_VE_VC1_DESC Desc;
    SUNXI_VE_VC1_EXTENTS Ext;
    SUNXI_VE_SLICE_RESULT Result;
    ULONG Pinned[kVeMaxPins];
    ULONG NumPinned;
    bool Iommu;
    bool AnyIova;
};
static_assert(SUNXI_GPU_ACCEL_VE_VC1_FRAMES == SUNXI_VE_VC1_FRAMES, "frames of a VC-1 picture");

/* One ACCEL_VE_JPEG request. */
struct VE_JPEG_WORK {
    SUNXI_VE_JPEG_DESC Desc;
    SUNXI_VE_JPEG_EXTENTS Ext;
    SUNXI_VE_SLICE_RESULT Result;
    ULONG Pinned[kVeMaxPins];
    ULONG NumPinned;
    bool Iommu;
    bool AnyIova;
};

/* One ACCEL_VE_VP9 request. */
struct VE_VP9_WORK {
    SUNXI_VE_VP9_DESC Desc;
    SUNXI_VE_VP9_EXTENTS Ext;
    SUNXI_VE_SLICE_RESULT Result;
    ULONG Pinned[kVeMaxPins];
    ULONG NumPinned;
    bool Iommu;
    bool AnyIova;
};
static_assert(SUNXI_GPU_ACCEL_VE_VP9_FRAMES == SUNXI_VE_VP9_FRAMES, "frames of a VP9 frame");

/*
 * Pins the BO and turns an offset into it into an engine address and the
 * bytes that follow it in the BO, both in the address space the engine
 * will see: physical for a contiguous BO, the IOVA for one mapped through
 * the IOMMU (the whole BO is one IOVA run, so the bounds are those of the
 * BO either way). The BO stays pinned (w->Pinned) until VeUnpinAll, also
 * when the offset is refused.
 */
template <typename W>
NTSTATUS VeResolve(SUNXI_GPU_MEM_MGR *mem, W *w, ULONG handle, ULONGLONG offset, ULONG align,
                   uint64_t *phys, uint64_t *avail)
{
    *avail = 0ULL;
    if (handle == 0u || w->NumPinned >= kVeMaxPins) return STATUS_INVALID_PARAMETER;
    ULONGLONG base = 0ULL, size = 0ULL;
    bool iova = false;
    const NTSTATUS st = w->Iommu ? SunxiGpuBoPinEngine(mem, handle, &base, &size, &iova)
                                 : SunxiGpuBoPinContiguous(mem, handle, &base, &size);
    if (!NT_SUCCESS(st)) return st;
    w->Pinned[w->NumPinned++] = handle;
    /* A scattered CONTIGUOUS BO pinned the old way is at an IOVA too (below DRAM). */
    if (iova || base < SUNXI_IOMMU_IDENTITY_BASE) w->AnyIova = true;
    if (offset > size) return STATUS_BUFFER_OVERFLOW;
    ULONGLONG addr = base + offset;
    if (align > 1u) {
        /*
         * The engine wants this address on a boundary of what it emits: of
         * physical memory, or of the IOVA when it translates (the IOVA run
         * starts on a page, so the move is at most align - 4 KiB either way).
         */
        addr = (addr + (align - 1u)) & ~static_cast<ULONGLONG>(align - 1u);
        if (addr > base + size) return STATUS_BUFFER_OVERFLOW;
    }
    *phys = addr;
    *avail = base + size - addr;
    return STATUS_SUCCESS;
}

/*
 * A job the video engine driver ran (checked and fitting): its outcome, for
 * the first 16 jobs of each codec and every failed one up to 64, so the
 * board shows what the engine answered (the user-mode driver only sees the
 * numbers). irqStatus 0: no interrupt came (timeout, or the start gave up).
 */
VOID VeLogRan(const char *codec, volatile LONG *jobs, volatile LONG *failures, bool failed, ULONG irqStatus,
              ULONG decoded, ULONG width, ULONG height, bool iommu, bool anyIova)
{
    const LONG n = InterlockedIncrement(jobs);
    if (n > 16 && (!failed || InterlockedIncrement(failures) > 64)) return;
    SunxiGpuLog("SUNXI_GPU: accel: %s job %ld ran: engine status 0x%08lx%s, decoded %lu (%lu x %lu, IOMMU %s)\n",
                codec, n, irqStatus, failed ? " (FAILED)" : "", decoded, width, height,
                !iommu ? "off" : (anyIova ? "IOVA job" : "physical job"));
}

template <typename W>
VOID VeUnpinAll(SUNXI_GPU_MEM_MGR *mem, W *w)
{
    for (ULONG i = 0u; i < w->NumPinned; ++i) SunxiGpuBoUnpin(mem, w->Pinned[i]);
    w->NumPinned = 0u;
}

} // namespace

/*
 * One H.264 slice decoded into BOs (sunxi_gpu_uapi.h, ACCEL_VE_H264). r and
 * userDesc are the caller's private copies of what user mode sent. Every
 * address the engine gets is made here from a pinned BO: physical for a
 * contiguous BO below 4 GiB, an IOVA of the engine IOVA cache for any other
 * BO when the video engine driver has interface 3 and the IOMMU is there
 * (the slice then runs translated, SUNXI_VE_SLICE_IOVA). Either way the
 * video engine driver starts the slice only if what the engine reads and
 * writes for it fits the bytes that follow each address: the IOMMU's one
 * page table for all masters confines nothing.
 */
NTSTATUS SunxiGpuAccelEscVeH264(
    SUNXI_GPU_ACCEL_CLIENTS *c,
    SUNXI_GPU_MEM_MGR *mem,
    SUNXI_GPU_ESC_ACCEL_VE_H264 *r,
    const VOID *userDesc)
{
    if (!c || !c->Initialized || !mem || !r || !userDesc) return STATUS_DEVICE_NOT_READY;
    r->check = 0u;
    r->fits = 0u;
    r->irq_status = 0u;
    r->decoded_mbs = 0u;
    if (r->desc_abi != SUNXI_VE_SLICE_DESC_ABI || r->desc_bytes != sizeof(SUNXI_VE_SLICE_DESC)) {
        return STATUS_REVISION_MISMATCH;
    }
    if (!c->VeBound) return STATUS_DEVICE_NOT_READY;    /* racy; the call below checks again under the lock */

    auto *w = static_cast<VE_SLICE_WORK *>(ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(VE_SLICE_WORK), kVePoolTag));
    if (!w) return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(&w->Desc, userDesc, sizeof(w->Desc));
    SUNXI_VE_SLICE_DESC *d = &w->Desc;
    d->Codec = SunxiVeCodecH264;
    w->NumPinned = 0u;
    w->AnyIova = false;
    /* Racy read of the binding; the submit checks it again under the lock. */
    w->Iommu = g_SunxiGpuVeIommu != 0u && c->VeIface3.SubmitSliceCheckedEx != nullptr;

    NTSTATUS st = VeResolve(mem, w, r->bitstream_bo, d->BitstreamPhys, 1u, &d->BitstreamPhys, &w->Ext.Bitstream);
    if (NT_SUCCESS(st)) {
        st = VeResolve(mem, w, r->pic_info_bo, d->PicInfoPhys, 1u, &d->PicInfoPhys, &w->Ext.PicInfo);
    }
    if (NT_SUCCESS(st)) {
        st = VeResolve(mem, w, r->neighbor_bo, d->NeighborPhys, 0x4000u, &d->NeighborPhys, &w->Ext.Neighbor);
    }
    if (NT_SUCCESS(st)) {
        if (r->deblock_bo != 0u) {
            st = VeResolve(mem, w, r->deblock_bo, d->DeblockPhys, 1u, &d->DeblockPhys, &w->Ext.Deblock);
        } else {
            d->DeblockPhys = 0ULL;
        }
    }
    if (NT_SUCCESS(st)) {
        if (r->intra_pred_bo != 0u) {
            st = VeResolve(mem, w, r->intra_pred_bo, d->IntraPredPhys, 1u, &d->IntraPredPhys, &w->Ext.IntraPred);
        } else {
            d->IntraPredPhys = 0ULL;
        }
    }
    for (ULONG i = 0u; NT_SUCCESS(st) && i < SUNXI_GPU_ACCEL_VE_FRAMES; ++i) {
        SUNXI_VE_H264_FRAME *f = &d->H264.Frames[i];
        if (r->frames[i].picture_bo == 0u) {
            RtlZeroMemory(f, sizeof(*f));   /* LumaPhys 0 = empty slot */
            continue;
        }
        st = VeResolve(mem, w, r->frames[i].picture_bo, f->LumaPhys, 1u, &f->LumaPhys, &w->Ext.Frames[i].Luma);
        if (NT_SUCCESS(st)) {
            st = VeResolve(mem, w, r->frames[i].picture_bo, f->ChromaPhys, 1u, &f->ChromaPhys,
                           &w->Ext.Frames[i].Chroma);
        }
        if (NT_SUCCESS(st)) {
            st = VeResolve(mem, w, r->frames[i].mv_col_bo, f->MvColPhys, 1u, &f->MvColPhys, &w->Ext.Frames[i].MvCol);
        }
    }

    if (NT_SUCCESS(st)) {
        KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
        st = STATUS_DEVICE_NOT_READY;
        if (c->VeBound && w->Iommu && w->AnyIova) {
            /* IOVAs: the engine translates for this slice (physical runs in it mapped at themselves). */
            if (c->VeIface3.SubmitSliceCheckedEx) {
                st = c->VeIface3.SubmitSliceCheckedEx(c->VeIface3.Header.Context, d, &w->Ext, SUNXI_VE_SLICE_IOVA,
                                                      &w->Result);
                if (st == STATUS_NOT_SUPPORTED) {
                    /* The engine could not translate: refused, nothing started (user mode falls back). */
                    RtlZeroMemory(&w->Result, sizeof(w->Result));
                    st = STATUS_SUCCESS;
                }
            }
        } else if (c->VeBound && c->VeIface.SubmitSliceChecked) {
            /* Physical runs only (or an IOVA of a scattered CONTIGUOUS BO, as before interface 3). */
            st = c->VeIface.SubmitSliceChecked(c->VeIface.Header.Context, d, &w->Ext, &w->Result);
        }
        KeReleaseMutex(&c->Lock, FALSE);
        if (NT_SUCCESS(st)) {
            r->check = w->Result.Check;
            r->fits = w->Result.Fits;
            r->irq_status = w->Result.IrqStatus;
            r->decoded_mbs = w->Result.DecodedMbs;
        }
    }
    const ULONG nalBytes = d->BitstreamBytes;
    const ULONG widthInMbs = d->H264.PicWidthInMbs, heightInMapUnits = d->H264.PicHeightInMapUnits;
    const bool iommu = w->Iommu, anyIova = w->AnyIova;
    VeUnpinAll(mem, w);
    ExFreePoolWithTag(w, kVePoolTag);

    if (!NT_SUCCESS(st) || r->check != 0u || r->fits == 0u) {
        static volatile LONG s_log = 0;
        if (InterlockedIncrement(&s_log) <= 16) {
            SunxiGpuLog(
                "SUNXI_GPU: accel: H.264 slice refused: status 0x%08lx, check %u, fits %u (%lu x %lu macroblocks, bitstream bo %u, %lu bytes, IOMMU %s)\n",
                static_cast<ULONG>(st), r->check, r->fits, widthInMbs, heightInMapUnits, r->bitstream_bo, nalBytes,
                !iommu ? "off" : (anyIova ? "IOVA slice" : "physical slice"));
        }
    }
    return st;
}

/*
 * One HEVC slice segment decoded into BOs (sunxi_gpu_uapi.h, ACCEL_VE_HEVC),
 * the way SunxiGpuAccelEscVeH264 does an H.264 slice, through the video
 * engine's interface 4 (SubmitHevcSlice): every engine address made here
 * from a pinned BO, IOVA slices only with interface 3's IOMMU support and
 * Parameters\VeIommu, the slice started only if it fits its buffers.
 */
NTSTATUS SunxiGpuAccelEscVeHevc(
    SUNXI_GPU_ACCEL_CLIENTS *c,
    SUNXI_GPU_MEM_MGR *mem,
    SUNXI_GPU_ESC_ACCEL_VE_HEVC *r,
    const VOID *userDesc)
{
    if (!c || !c->Initialized || !mem || !r || !userDesc) return STATUS_DEVICE_NOT_READY;
    r->check = 0u;
    r->fits = 0u;
    r->irq_status = 0u;
    r->decoded_ctbs = 0u;
    if (r->desc_abi != SUNXI_VE_HEVC_SLICE_DESC_ABI || r->desc_bytes != sizeof(SUNXI_VE_HEVC_SLICE_DESC)) {
        return STATUS_REVISION_MISMATCH;
    }
    if (!c->VeBound || !c->VeIface4.SubmitHevcSlice) return STATUS_DEVICE_NOT_READY;    /* racy; checked again under the lock */
    if ((c->VeCaps.SupportedCodecs & SUNXI_VE_CODEC_BIT_HEVC_DESC2) == 0u) return STATUS_REVISION_MISMATCH;

    auto *w = static_cast<VE_HEVC_SLICE_WORK *>(
        ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(VE_HEVC_SLICE_WORK), kVePoolTag));
    if (!w) return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(&w->Desc, userDesc, sizeof(w->Desc));
    SUNXI_VE_HEVC_SLICE_DESC *d = &w->Desc;
    w->NumPinned = 0u;
    w->AnyIova = false;
    /* IOVA slices need the IOMMU support of interface 3 as well (QueryIommu, translation switching). */
    w->Iommu = g_SunxiGpuVeIommu != 0u && c->VeIface3.SubmitSliceCheckedEx != nullptr;

    /* Offsets the engine takes >> 8 are not moved: user mode wrote the entry points and keeps the motion data there. */
    NTSTATUS st = VeResolve(mem, w, r->bitstream_bo, d->BitstreamPhys, 1u, &d->BitstreamPhys, &w->Ext.Bitstream);
    if (NT_SUCCESS(st)) {
        st = VeResolve(mem, w, r->neighbor_bo, d->NeighborPhys, SUNXI_VE_HEVC_ADDR_ALIGN, &d->NeighborPhys,
                       &w->Ext.Neighbor);
    }
    if (NT_SUCCESS(st)) {
        if (r->entry_points_bo != 0u) {
            st = VeResolve(mem, w, r->entry_points_bo, d->EntryPointsPhys, 1u, &d->EntryPointsPhys,
                           &w->Ext.EntryPoints);
        } else {
            d->EntryPointsPhys = 0ULL;      /* the check refuses entry points without a table */
        }
    }
    for (ULONG i = 0u; NT_SUCCESS(st) && i < SUNXI_GPU_ACCEL_VE_HEVC_FRAMES; ++i) {
        SUNXI_VE_HEVC_FRAME *f = &d->Hevc.Frames[i];
        if (r->frames[i].picture_bo == 0u) {
            RtlZeroMemory(f, sizeof(*f));   /* LumaPhys 0 = empty slot */
            continue;
        }
        st = VeResolve(mem, w, r->frames[i].picture_bo, f->LumaPhys, 1u, &f->LumaPhys, &w->Ext.Frames[i].Luma);
        if (NT_SUCCESS(st)) {
            st = VeResolve(mem, w, r->frames[i].picture_bo, f->ChromaPhys, 1u, &f->ChromaPhys,
                           &w->Ext.Frames[i].Chroma);
        }
        if (NT_SUCCESS(st)) {
            st = VeResolve(mem, w, r->frames[i].mv_col_bo, f->MvColPhys, 1u, &f->MvColPhys, &w->Ext.Frames[i].MvCol);
        }
    }
    /* The secondary (P010) output; with BO 0 the addresses stay 0 and the check wants the format NONE. */
    if (NT_SUCCESS(st)) {
        if (r->secondary_bo != 0u) {
            st = VeResolve(mem, w, r->secondary_bo, d->SecondaryLumaPhys, 1u, &d->SecondaryLumaPhys,
                           &w->Ext.SecondaryLuma);
            if (NT_SUCCESS(st)) {
                st = VeResolve(mem, w, r->secondary_bo, d->SecondaryChromaPhys, 1u, &d->SecondaryChromaPhys,
                               &w->Ext.SecondaryChroma);
            }
        } else {
            d->SecondaryLumaPhys = 0ULL;
            d->SecondaryChromaPhys = 0ULL;
        }
    }

    {
        /* The addresses the engine gets, for the first slices (an IOMMU fault names an IOVA: which buffer). */
        static volatile LONG s_addr = 0;
        if (NT_SUCCESS(st) && InterlockedIncrement(&s_addr) <= 4) {
            const SUNXI_VE_HEVC_FRAME *cur = &d->Hevc.Frames[SUNXI_VE_HEVC_CUR_FRAME];
            SunxiGpuLog("SUNXI_GPU: accel: HEVC slice addresses: bitstream 0x%llx+%llu, neighbour 0x%llx+%llu, "
                        "entry points 0x%llx, cur luma 0x%llx chroma 0x%llx mv 0x%llx (+%llu), pitch %lu\n",
                        d->BitstreamPhys, w->Ext.Bitstream, d->NeighborPhys, w->Ext.Neighbor, d->EntryPointsPhys,
                        cur->LumaPhys, cur->ChromaPhys, cur->MvColPhys, w->Ext.Frames[SUNXI_VE_HEVC_CUR_FRAME].MvCol,
                        d->Pitch);
        }
    }

    if (NT_SUCCESS(st)) {
        KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
        st = STATUS_DEVICE_NOT_READY;
        if (c->VeBound && c->VeIface4.SubmitHevcSlice) {
            /*
             * Any IOVA (a BO of the engine IOVA cache, or a scattered
             * CONTIGUOUS BO pinned the old way, which version 2 translated
             * for H.264 as well): the engine translates for this slice.
             */
            const ULONG flags = w->AnyIova ? SUNXI_VE_SLICE_IOVA : 0u;
            st = c->VeIface4.SubmitHevcSlice(c->VeIface4.Header.Context, d, &w->Ext, flags, &w->Result);
            if (st == STATUS_NOT_SUPPORTED && flags != 0u) {
                /* The engine could not translate: refused, nothing started (user mode falls back). */
                RtlZeroMemory(&w->Result, sizeof(w->Result));
                st = STATUS_SUCCESS;
            }
        }
        KeReleaseMutex(&c->Lock, FALSE);
        if (NT_SUCCESS(st)) {
            r->check = w->Result.Check;
            r->fits = w->Result.Fits;
            r->irq_status = w->Result.IrqStatus;
            r->decoded_ctbs = w->Result.DecodedMbs;
        }
    }
    const ULONG nalBytes = d->BitstreamBytes;
    const ULONG width = d->Hevc.PicWidth, height = d->Hevc.PicHeight;
    const bool iommu = w->Iommu, anyIova = w->AnyIova;
    VeUnpinAll(mem, w);
    ExFreePoolWithTag(w, kVePoolTag);

    if (!NT_SUCCESS(st) || r->check != 0u || r->fits == 0u) {
        static volatile LONG s_log = 0;
        if (InterlockedIncrement(&s_log) <= 16) {
            SunxiGpuLog(
                "SUNXI_GPU: accel: HEVC slice refused: status 0x%08lx, check %u, fits %u (%lu x %lu, bitstream bo %u, %lu bytes, IOMMU %s)\n",
                static_cast<ULONG>(st), r->check, r->fits, width, height, r->bitstream_bo, nalBytes,
                !iommu ? "off" : (anyIova ? "IOVA slice" : "physical slice"));
        }
    } else {
        static volatile LONG s_jobs = 0, s_fail = 0;
        VeLogRan("HEVC", &s_jobs, &s_fail, (r->irq_status & SUNXI_VE_HEVC_STAT_INT_MASK) != SUNXI_VE_HEVC_STAT_SUCCESS,
                 r->irq_status, r->decoded_ctbs, width, height, iommu, anyIova);
    }
    return st;
}

/*
 * One MPEG-1/2 picture decoded into BOs (sunxi_gpu_uapi.h, ACCEL_VE_MPEG12),
 * as SunxiGpuAccelEscVeHevc: every engine address made here from a pinned
 * BO, the picture started only if it fits its buffers.
 */
NTSTATUS SunxiGpuAccelEscVeMpeg12(
    SUNXI_GPU_ACCEL_CLIENTS *c,
    SUNXI_GPU_MEM_MGR *mem,
    SUNXI_GPU_ESC_ACCEL_VE_MPEG12 *r,
    const VOID *userDesc)
{
    if (!c || !c->Initialized || !mem || !r || !userDesc) return STATUS_DEVICE_NOT_READY;
    r->check = 0u;
    r->fits = 0u;
    r->irq_status = 0u;
    r->decoded_mbs = 0u;
    if (r->desc_abi != SUNXI_VE_MPEG12_DESC_ABI || r->desc_bytes != sizeof(SUNXI_VE_MPEG12_DESC)) {
        return STATUS_REVISION_MISMATCH;
    }
    if (!c->VeBound || !c->VeIface4.SubmitMpeg12Picture) return STATUS_DEVICE_NOT_READY;   /* racy; again under the lock */

    auto *w = static_cast<VE_MPEG12_WORK *>(ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(VE_MPEG12_WORK), kVePoolTag));
    if (!w) return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(&w->Desc, userDesc, sizeof(w->Desc));
    SUNXI_VE_MPEG12_DESC *d = &w->Desc;
    w->NumPinned = 0u;
    w->AnyIova = false;
    w->Iommu = g_SunxiGpuVeIommu != 0u && c->VeIface3.SubmitSliceCheckedEx != nullptr;

    NTSTATUS st = VeResolve(mem, w, r->bitstream_bo, d->BitstreamPhys, 1u, &d->BitstreamPhys, &w->Ext.Bitstream);
    for (ULONG i = 0u; NT_SUCCESS(st) && i < SUNXI_GPU_ACCEL_VE_MPEG12_FRAMES; ++i) {
        SUNXI_VE_MPEG12_FRAME *f = &d->Mpeg.Frames[i];
        if (r->picture_bo[i] == 0u) {
            RtlZeroMemory(f, sizeof(*f));   /* a reference: the current frame; the current one: refused by the check */
            continue;
        }
        st = VeResolve(mem, w, r->picture_bo[i], f->LumaPhys, 1u, &f->LumaPhys, &w->Ext.Frames[i].Luma);
        if (NT_SUCCESS(st)) {
            st = VeResolve(mem, w, r->picture_bo[i], f->ChromaPhys, 1u, &f->ChromaPhys, &w->Ext.Frames[i].Chroma);
        }
    }
    {
        /* The addresses the engine gets, for the first jobs (an IOMMU fault names an IOVA: which buffer). */
        static volatile LONG s_addr = 0;
        if (NT_SUCCESS(st) && InterlockedIncrement(&s_addr) <= 4) {
            const SUNXI_VE_MPEG12_FRAME *fr = d->Mpeg.Frames;
            SunxiGpuLog("SUNXI_GPU: accel: MPEG job addresses: bitstream 0x%llx+%llu, cur 0x%llx/0x%llx (+%llu), "
                        "fwd 0x%llx/0x%llx, bwd 0x%llx/0x%llx, pitch %lu\n",
                        d->BitstreamPhys, w->Ext.Bitstream, fr[0].LumaPhys, fr[0].ChromaPhys, w->Ext.Frames[0].Luma,
                        fr[1].LumaPhys, fr[1].ChromaPhys, fr[2].LumaPhys, fr[2].ChromaPhys, d->Pitch);
        }
    }

    if (NT_SUCCESS(st)) {
        KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
        st = STATUS_DEVICE_NOT_READY;
        if (c->VeBound && c->VeIface4.SubmitMpeg12Picture) {
            const ULONG flags = w->AnyIova ? SUNXI_VE_SLICE_IOVA : 0u;
            st = c->VeIface4.SubmitMpeg12Picture(c->VeIface4.Header.Context, d, &w->Ext, flags, &w->Result);
            if (st == STATUS_NOT_SUPPORTED && flags != 0u) {
                RtlZeroMemory(&w->Result, sizeof(w->Result));
                st = STATUS_SUCCESS;
            }
        }
        KeReleaseMutex(&c->Lock, FALSE);
        if (NT_SUCCESS(st)) {
            r->check = w->Result.Check;
            r->fits = w->Result.Fits;
            r->irq_status = w->Result.IrqStatus;
            r->decoded_mbs = w->Result.DecodedMbs;
        }
    }
    const ULONG bytes = d->BitstreamBytes;
    const ULONG mbw = d->Mpeg.WidthInMbs, mbh = d->Mpeg.HeightInMbs;
    const bool iommu = w->Iommu, anyIova = w->AnyIova;
    VeUnpinAll(mem, w);
    ExFreePoolWithTag(w, kVePoolTag);

    if (!NT_SUCCESS(st) || r->check != 0u || r->fits == 0u) {
        static volatile LONG s_log = 0;
        if (InterlockedIncrement(&s_log) <= 16) {
            SunxiGpuLog(
                "SUNXI_GPU: accel: MPEG picture refused: status 0x%08lx, check %u, fits %u (%lu x %lu macroblocks, bitstream bo %u, %lu bytes, IOMMU %s)\n",
                static_cast<ULONG>(st), r->check, r->fits, mbw, mbh, r->bitstream_bo, bytes,
                !iommu ? "off" : (anyIova ? "IOVA picture" : "physical picture"));
        }
    } else {
        static volatile LONG s_jobs = 0, s_fail = 0;
        VeLogRan("MPEG-1/2", &s_jobs, &s_fail, (r->irq_status & SUNXI_VE_MPEG_STAT_INT_MASK) != SUNXI_VE_MPEG_STAT_SUCCESS,
                 r->irq_status, r->decoded_mbs, mbw * 16u, mbh * 16u, iommu, anyIova);
    }
    return st;
}

/*
 * One VP8 frame decoded into BOs (sunxi_gpu_uapi.h, ACCEL_VE_VP8), as
 * SunxiGpuAccelEscVeMpeg12. The probability table BO is read and written
 * by the engine: it is checked to fit like every other buffer.
 */
NTSTATUS SunxiGpuAccelEscVeVp8(
    SUNXI_GPU_ACCEL_CLIENTS *c,
    SUNXI_GPU_MEM_MGR *mem,
    SUNXI_GPU_ESC_ACCEL_VE_VP8 *r,
    const VOID *userDesc)
{
    if (!c || !c->Initialized || !mem || !r || !userDesc) return STATUS_DEVICE_NOT_READY;
    r->check = 0u;
    r->fits = 0u;
    r->irq_status = 0u;
    r->decoded_mbs = 0u;
    if (r->desc_abi != SUNXI_VE_VP8_DESC_ABI || r->desc_bytes != sizeof(SUNXI_VE_VP8_DESC)) {
        return STATUS_REVISION_MISMATCH;
    }
    if (!c->VeBound || !c->VeIface4.SubmitVp8Frame) return STATUS_DEVICE_NOT_READY;   /* racy; again under the lock */

    auto *w = static_cast<VE_VP8_WORK *>(ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(VE_VP8_WORK), kVePoolTag));
    if (!w) return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(&w->Desc, userDesc, sizeof(w->Desc));
    SUNXI_VE_VP8_DESC *d = &w->Desc;
    w->NumPinned = 0u;
    w->AnyIova = false;
    w->Iommu = g_SunxiGpuVeIommu != 0u && c->VeIface3.SubmitSliceCheckedEx != nullptr;

    NTSTATUS st = VeResolve(mem, w, r->bitstream_bo, d->BitstreamPhys, 1u, &d->BitstreamPhys, &w->Ext.Bitstream);
    if (NT_SUCCESS(st)) {
        st = VeResolve(mem, w, r->entropy_bo, d->EntropyPhys, 1u, &d->EntropyPhys, &w->Ext.Entropy);
    }
    for (ULONG i = 0u; NT_SUCCESS(st) && i < SUNXI_GPU_ACCEL_VE_VP8_FRAMES; ++i) {
        SUNXI_VE_VP8_FRAME *f = &d->Vp8.Frames[i];
        if (r->picture_bo[i] == 0u) {
            RtlZeroMemory(f, sizeof(*f));
            continue;
        }
        st = VeResolve(mem, w, r->picture_bo[i], f->LumaPhys, 1u, &f->LumaPhys, &w->Ext.Frames[i].Luma);
        if (NT_SUCCESS(st)) {
            st = VeResolve(mem, w, r->picture_bo[i], f->ChromaPhys, 1u, &f->ChromaPhys, &w->Ext.Frames[i].Chroma);
        }
    }

    if (NT_SUCCESS(st)) {
        KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
        st = STATUS_DEVICE_NOT_READY;
        if (c->VeBound && c->VeIface4.SubmitVp8Frame) {
            const ULONG flags = w->AnyIova ? SUNXI_VE_SLICE_IOVA : 0u;
            st = c->VeIface4.SubmitVp8Frame(c->VeIface4.Header.Context, d, &w->Ext, flags, &w->Result);
            if (st == STATUS_NOT_SUPPORTED && flags != 0u) {
                RtlZeroMemory(&w->Result, sizeof(w->Result));
                st = STATUS_SUCCESS;
            }
        }
        KeReleaseMutex(&c->Lock, FALSE);
        if (NT_SUCCESS(st)) {
            r->check = w->Result.Check;
            r->fits = w->Result.Fits;
            r->irq_status = w->Result.IrqStatus;
            r->decoded_mbs = w->Result.DecodedMbs;
        }
    }
    const ULONG bytes = d->BitstreamBytes;
    const ULONG width = d->Vp8.Width, height = d->Vp8.Height;
    const bool iommu = w->Iommu, anyIova = w->AnyIova;
    VeUnpinAll(mem, w);
    ExFreePoolWithTag(w, kVePoolTag);

    if (!NT_SUCCESS(st) || r->check != 0u || r->fits == 0u) {
        static volatile LONG s_log = 0;
        if (InterlockedIncrement(&s_log) <= 16) {
            SunxiGpuLog(
                "SUNXI_GPU: accel: VP8 frame refused: status 0x%08lx, check %u, fits %u (%lu x %lu, bitstream bo %u, %lu bytes, IOMMU %s)\n",
                static_cast<ULONG>(st), r->check, r->fits, width, height, r->bitstream_bo, bytes,
                !iommu ? "off" : (anyIova ? "IOVA frame" : "physical frame"));
        }
    } else {
        static volatile LONG s_jobs = 0, s_fail = 0;
        VeLogRan("VP8", &s_jobs, &s_fail, (r->irq_status & SUNXI_VE_H264_STAT_INT_MASK) != SUNXI_VE_H264_STAT_SLICE_DONE,
                 r->irq_status, r->decoded_mbs, width, height, iommu, anyIova);
    }
    return st;
}

/*
 * One MPEG-4 / H.263 packet decoded into BOs (sunxi_gpu_uapi.h,
 * ACCEL_VE_MPEG4), as SunxiGpuAccelEscVeMpeg12. The three per-stream
 * buffers live in one BO (aux_bo); each is fitted against the bytes that
 * follow it in that BO.
 */
NTSTATUS SunxiGpuAccelEscVeMpeg4(
    SUNXI_GPU_ACCEL_CLIENTS *c,
    SUNXI_GPU_MEM_MGR *mem,
    SUNXI_GPU_ESC_ACCEL_VE_MPEG4 *r,
    const VOID *userDesc)
{
    if (!c || !c->Initialized || !mem || !r || !userDesc) return STATUS_DEVICE_NOT_READY;
    r->check = 0u;
    r->fits = 0u;
    r->irq_status = 0u;
    r->decoded_mbs = 0u;
    if (r->desc_abi != SUNXI_VE_MPEG4_DESC_ABI || r->desc_bytes != sizeof(SUNXI_VE_MPEG4_DESC)) {
        return STATUS_REVISION_MISMATCH;
    }
    if (!c->VeBound || !c->VeIface4.SubmitMpeg4Packet) return STATUS_DEVICE_NOT_READY;   /* racy; again under the lock */

    auto *w = static_cast<VE_MPEG4_WORK *>(ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(VE_MPEG4_WORK), kVePoolTag));
    if (!w) return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(&w->Desc, userDesc, sizeof(w->Desc));
    SUNXI_VE_MPEG4_DESC *d = &w->Desc;
    SUNXI_VE_MPEG4_PARAMS *p = &d->Mpeg4;
    w->NumPinned = 0u;
    w->AnyIova = false;
    w->Iommu = g_SunxiGpuVeIommu != 0u && c->VeIface3.SubmitSliceCheckedEx != nullptr;

    NTSTATUS st = VeResolve(mem, w, r->bitstream_bo, d->BitstreamPhys, 1u, &d->BitstreamPhys, &w->Ext.Bitstream);
    if (NT_SUCCESS(st)) st = VeResolve(mem, w, r->aux_bo, p->MbInfoPhys, 1u, &p->MbInfoPhys, &w->Ext.MbInfo);
    if (NT_SUCCESS(st)) st = VeResolve(mem, w, r->aux_bo, p->DcAcPhys, 1u, &p->DcAcPhys, &w->Ext.DcAc);
    if (NT_SUCCESS(st)) st = VeResolve(mem, w, r->aux_bo, p->NotCodedPhys, 1u, &p->NotCodedPhys, &w->Ext.NotCoded);
    for (ULONG i = 0u; NT_SUCCESS(st) && i < SUNXI_GPU_ACCEL_VE_MPEG4_FRAMES; ++i) {
        SUNXI_VE_MPEG12_FRAME *f = &p->Frames[i];
        if (r->picture_bo[i] == 0u) {
            RtlZeroMemory(f, sizeof(*f));   /* a reference: the current frame; the current one: refused by the check */
            continue;
        }
        st = VeResolve(mem, w, r->picture_bo[i], f->LumaPhys, 1u, &f->LumaPhys, &w->Ext.Frames[i].Luma);
        if (NT_SUCCESS(st)) {
            st = VeResolve(mem, w, r->picture_bo[i], f->ChromaPhys, 1u, &f->ChromaPhys, &w->Ext.Frames[i].Chroma);
        }
    }

    if (NT_SUCCESS(st)) {
        KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
        st = STATUS_DEVICE_NOT_READY;
        if (c->VeBound && c->VeIface4.SubmitMpeg4Packet) {
            const ULONG flags = w->AnyIova ? SUNXI_VE_SLICE_IOVA : 0u;
            st = c->VeIface4.SubmitMpeg4Packet(c->VeIface4.Header.Context, d, &w->Ext, flags, &w->Result);
            if (st == STATUS_NOT_SUPPORTED && flags != 0u) {
                RtlZeroMemory(&w->Result, sizeof(w->Result));
                st = STATUS_SUCCESS;
            }
        }
        KeReleaseMutex(&c->Lock, FALSE);
        if (NT_SUCCESS(st)) {
            r->check = w->Result.Check;
            r->fits = w->Result.Fits;
            r->irq_status = w->Result.IrqStatus;
            r->decoded_mbs = w->Result.DecodedMbs;
        }
    }
    const ULONG bytes = d->BitstreamBytes;
    const ULONG mbw = p->WidthInMbs, mbh = p->HeightInMbs, first = d->FirstMb, count = d->MbCount;
    const bool iommu = w->Iommu, anyIova = w->AnyIova;
    VeUnpinAll(mem, w);
    ExFreePoolWithTag(w, kVePoolTag);

    if (!NT_SUCCESS(st) || r->check != 0u || r->fits == 0u) {
        static volatile LONG s_log = 0;
        if (InterlockedIncrement(&s_log) <= 16) {
            SunxiGpuLog(
                "SUNXI_GPU: accel: MPEG-4 packet refused: status 0x%08lx, check %u, fits %u (%lu x %lu macroblocks, MBs %lu+%lu, bitstream bo %u, %lu bytes, IOMMU %s)\n",
                static_cast<ULONG>(st), r->check, r->fits, mbw, mbh, first, count, r->bitstream_bo, bytes,
                !iommu ? "off" : (anyIova ? "IOVA packet" : "physical packet"));
        }
    } else {
        static volatile LONG s_jobs = 0, s_fail = 0;
        VeLogRan("MPEG-4", &s_jobs, &s_fail, (r->irq_status & SUNXI_VE_MPEG_STAT_INT_MASK) != SUNXI_VE_MPEG_STAT_SUCCESS,
                 r->irq_status, r->decoded_mbs, mbw * 16u, mbh * 16u, iommu, anyIova);
    }
    return st;
}

/*
 * One VC-1 picture or field decoded into BOs (sunxi_gpu_uapi.h,
 * ACCEL_VE_VC1), as SunxiGpuAccelEscVeMpeg4. The engine driver must have
 * the call (an interface 4 from before VE 22.0.0.33 has none) and report
 * SUNXI_VE_CODEC_BIT_VC1.
 */
NTSTATUS SunxiGpuAccelEscVeVc1(
    SUNXI_GPU_ACCEL_CLIENTS *c,
    SUNXI_GPU_MEM_MGR *mem,
    SUNXI_GPU_ESC_ACCEL_VE_VC1 *r,
    const VOID *userDesc)
{
    if (!c || !c->Initialized || !mem || !r || !userDesc) return STATUS_DEVICE_NOT_READY;
    r->check = 0u;
    r->fits = 0u;
    r->irq_status = 0u;
    r->decoded_mbs = 0u;
    if (r->desc_abi != SUNXI_VE_VC1_DESC_ABI || r->desc_bytes != sizeof(SUNXI_VE_VC1_DESC)) {
        return STATUS_REVISION_MISMATCH;
    }
    if (!c->VeBound || !c->VeIface4.SubmitVc1Picture || (c->VeCaps.SupportedCodecs & SUNXI_VE_CODEC_BIT_VC1) == 0u) {
        return STATUS_DEVICE_NOT_READY;   /* racy; again under the lock */
    }

    auto *w = static_cast<VE_VC1_WORK *>(ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(VE_VC1_WORK), kVePoolTag));
    if (!w) return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(&w->Desc, userDesc, sizeof(w->Desc));
    SUNXI_VE_VC1_DESC *d = &w->Desc;
    SUNXI_VE_VC1_PARAMS *p = &d->Vc1;
    w->NumPinned = 0u;
    w->AnyIova = false;
    w->Iommu = g_SunxiGpuVeIommu != 0u && c->VeIface3.SubmitSliceCheckedEx != nullptr;

    NTSTATUS st = VeResolve(mem, w, r->bitstream_bo, d->BitstreamPhys, 1u, &d->BitstreamPhys, &w->Ext.Bitstream);
    if (NT_SUCCESS(st)) st = VeResolve(mem, w, r->aux_bo, p->AuxPhys, 1u, &p->AuxPhys, &w->Ext.Aux);
    for (ULONG i = 0u; NT_SUCCESS(st) && i < SUNXI_GPU_ACCEL_VE_VC1_FRAMES; ++i) {
        SUNXI_VE_MPEG12_FRAME *f = &p->Frames[i];
        if (r->picture_bo[i] == 0u) {
            RtlZeroMemory(f, sizeof(*f));   /* a reference: the current frame; the current one: refused by the check */
            continue;
        }
        st = VeResolve(mem, w, r->picture_bo[i], f->LumaPhys, 1u, &f->LumaPhys, &w->Ext.Frames[i].Luma);
        if (NT_SUCCESS(st)) {
            st = VeResolve(mem, w, r->picture_bo[i], f->ChromaPhys, 1u, &f->ChromaPhys, &w->Ext.Frames[i].Chroma);
        }
    }

    if (NT_SUCCESS(st)) {
        KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
        st = STATUS_DEVICE_NOT_READY;
        if (c->VeBound && c->VeIface4.SubmitVc1Picture) {
            const ULONG flags = w->AnyIova ? SUNXI_VE_SLICE_IOVA : 0u;
            st = c->VeIface4.SubmitVc1Picture(c->VeIface4.Header.Context, d, &w->Ext, flags, &w->Result);
            if (st == STATUS_NOT_SUPPORTED && flags != 0u) {
                RtlZeroMemory(&w->Result, sizeof(w->Result));
                st = STATUS_SUCCESS;
            }
        }
        KeReleaseMutex(&c->Lock, FALSE);
        if (NT_SUCCESS(st)) {
            r->check = w->Result.Check;
            r->fits = w->Result.Fits;
            r->irq_status = w->Result.IrqStatus;
            r->decoded_mbs = w->Result.DecodedMbs;
        }
    }
    const ULONG bytes = d->BitstreamBytes, startBit = d->StartBit;
    const ULONG mbw = p->WidthInMbs, mbh = p->HeightInMbs, type = p->PicCtrl & 7u;
    const bool iommu = w->Iommu, anyIova = w->AnyIova;
    VeUnpinAll(mem, w);
    ExFreePoolWithTag(w, kVePoolTag);

    if (!NT_SUCCESS(st) || r->check != 0u || r->fits == 0u) {
        static volatile LONG s_log = 0;
        if (InterlockedIncrement(&s_log) <= 16) {
            SunxiGpuLog(
                "SUNXI_GPU: accel: VC-1 picture refused: status 0x%08lx, check %u, fits %u (%lu x %lu macroblocks, type %lu, bitstream bo %u, %lu bytes from bit %lu, IOMMU %s)\n",
                static_cast<ULONG>(st), r->check, r->fits, mbw, mbh, type, r->bitstream_bo, bytes, startBit,
                !iommu ? "off" : (anyIova ? "IOVA picture" : "physical picture"));
        }
    } else {
        static volatile LONG s_jobs = 0, s_fail = 0;
        VeLogRan("VC-1", &s_jobs, &s_fail, (r->irq_status & SUNXI_VE_VC1_STAT_INT_MASK) != SUNXI_VE_VC1_STAT_DONE,
                 r->irq_status, r->decoded_mbs, mbw * 16u, mbh * 16u, iommu, anyIova);
    }
    return st;
}

/* One JPEG picture decoded into a BO (sunxi_gpu_uapi.h, ACCEL_VE_JPEG), as SunxiGpuAccelEscVeMpeg12. */
NTSTATUS SunxiGpuAccelEscVeJpeg(
    SUNXI_GPU_ACCEL_CLIENTS *c,
    SUNXI_GPU_MEM_MGR *mem,
    SUNXI_GPU_ESC_ACCEL_VE_JPEG *r,
    const VOID *userDesc)
{
    if (!c || !c->Initialized || !mem || !r || !userDesc) return STATUS_DEVICE_NOT_READY;
    r->check = 0u;
    r->fits = 0u;
    r->irq_status = 0u;
    r->decoded_mbs = 0u;
    if (r->desc_abi != SUNXI_VE_JPEG_DESC_ABI || r->desc_bytes != sizeof(SUNXI_VE_JPEG_DESC)) {
        return STATUS_REVISION_MISMATCH;
    }
    if (!c->VeBound || !c->VeIface4.SubmitJpegPicture) return STATUS_DEVICE_NOT_READY;   /* racy; again under the lock */

    auto *w = static_cast<VE_JPEG_WORK *>(ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(VE_JPEG_WORK), kVePoolTag));
    if (!w) return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(&w->Desc, userDesc, sizeof(w->Desc));
    SUNXI_VE_JPEG_DESC *d = &w->Desc;
    SUNXI_VE_MPEG12_FRAME *o = &d->Jpeg.Output;
    w->NumPinned = 0u;
    w->AnyIova = false;
    w->Iommu = g_SunxiGpuVeIommu != 0u && c->VeIface3.SubmitSliceCheckedEx != nullptr;

    NTSTATUS st = VeResolve(mem, w, r->bitstream_bo, d->BitstreamPhys, 1u, &d->BitstreamPhys, &w->Ext.Bitstream);
    if (NT_SUCCESS(st)) st = VeResolve(mem, w, r->picture_bo, o->LumaPhys, 1u, &o->LumaPhys, &w->Ext.Luma);
    if (NT_SUCCESS(st)) st = VeResolve(mem, w, r->picture_bo, o->ChromaPhys, 1u, &o->ChromaPhys, &w->Ext.Chroma);

    if (NT_SUCCESS(st)) {
        KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
        st = STATUS_DEVICE_NOT_READY;
        if (c->VeBound && c->VeIface4.SubmitJpegPicture) {
            const ULONG flags = w->AnyIova ? SUNXI_VE_SLICE_IOVA : 0u;
            st = c->VeIface4.SubmitJpegPicture(c->VeIface4.Header.Context, d, &w->Ext, flags, &w->Result);
            if (st == STATUS_NOT_SUPPORTED && flags != 0u) {
                RtlZeroMemory(&w->Result, sizeof(w->Result));
                st = STATUS_SUCCESS;
            }
        }
        KeReleaseMutex(&c->Lock, FALSE);
        if (NT_SUCCESS(st)) {
            r->check = w->Result.Check;
            r->fits = w->Result.Fits;
            r->irq_status = w->Result.IrqStatus;
            r->decoded_mbs = w->Result.DecodedMbs;
        }
    }
    const ULONG bytes = d->BitstreamBytes;
    const ULONG cols = d->Jpeg.McuColumns, rows = d->Jpeg.McuRows, format = d->Jpeg.Format;
    const bool iommu = w->Iommu, anyIova = w->AnyIova;
    VeUnpinAll(mem, w);
    ExFreePoolWithTag(w, kVePoolTag);

    if (!NT_SUCCESS(st) || r->check != 0u || r->fits == 0u) {
        static volatile LONG s_log = 0;
        if (InterlockedIncrement(&s_log) <= 16) {
            SunxiGpuLog(
                "SUNXI_GPU: accel: JPEG picture refused: status 0x%08lx, check %u, fits %u (%lu x %lu MCUs, format %lu, bitstream bo %u, %lu bytes, IOMMU %s)\n",
                static_cast<ULONG>(st), r->check, r->fits, cols, rows, format, r->bitstream_bo, bytes,
                !iommu ? "off" : (anyIova ? "IOVA picture" : "physical picture"));
        }
    } else {
        static volatile LONG s_jobs = 0, s_fail = 0;
        VeLogRan("JPEG", &s_jobs, &s_fail, (r->irq_status & SUNXI_VE_JPEG_STAT_ACK) == 0u ||
                                               (r->irq_status & SUNXI_VE_JPEG_STAT_RESTART_ERROR) != 0u,
                 r->irq_status, r->decoded_mbs, cols, rows, iommu, anyIova);
    }
    return st;
}

/*
 * One VP9 frame decoded into BOs (sunxi_gpu_uapi.h, ACCEL_VE_VP9), as
 * SunxiGpuAccelEscVeMpeg12. The table BO is read and written by the engine
 * (probabilities in, symbol counts and segment ids out); the neighbour and
 * col-MV BOs are its scratch and history. Each is fitted like every other.
 */
NTSTATUS SunxiGpuAccelEscVeVp9(
    SUNXI_GPU_ACCEL_CLIENTS *c,
    SUNXI_GPU_MEM_MGR *mem,
    SUNXI_GPU_ESC_ACCEL_VE_VP9 *r,
    const VOID *userDesc)
{
    if (!c || !c->Initialized || !mem || !r || !userDesc) return STATUS_DEVICE_NOT_READY;
    r->check = 0u;
    r->fits = 0u;
    r->irq_status = 0u;
    r->decoded_mbs = 0u;
    if (r->desc_abi != SUNXI_VE_VP9_DESC_ABI || r->desc_bytes != sizeof(SUNXI_VE_VP9_DESC)) {
        return STATUS_REVISION_MISMATCH;
    }
    if (!c->VeBound || !c->VeIface4.SubmitVp9Frame) return STATUS_DEVICE_NOT_READY;   /* racy; again under the lock */

    auto *w = static_cast<VE_VP9_WORK *>(ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(VE_VP9_WORK), kVePoolTag));
    if (!w) return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(&w->Desc, userDesc, sizeof(w->Desc));
    SUNXI_VE_VP9_DESC *d = &w->Desc;
    w->NumPinned = 0u;
    w->AnyIova = false;
    w->Iommu = g_SunxiGpuVeIommu != 0u && c->VeIface3.SubmitSliceCheckedEx != nullptr;

    NTSTATUS st = VeResolve(mem, w, r->bitstream_bo, d->BitstreamPhys, 1u, &d->BitstreamPhys, &w->Ext.Bitstream);
    if (NT_SUCCESS(st)) st = VeResolve(mem, w, r->table_bo, d->TablePhys, 1u, &d->TablePhys, &w->Ext.Table);
    if (NT_SUCCESS(st)) st = VeResolve(mem, w, r->neighbour_bo, d->NeighbourPhys, 1u, &d->NeighbourPhys, &w->Ext.Neighbour);
    if (NT_SUCCESS(st)) st = VeResolve(mem, w, r->col_mv_bo, d->ColMvPhys, 1u, &d->ColMvPhys, &w->Ext.ColMv);
    for (ULONG i = 0u; NT_SUCCESS(st) && i < SUNXI_GPU_ACCEL_VE_VP9_FRAMES; ++i) {
        SUNXI_VE_VP9_FRAME *f = &d->Vp9.Frames[i];
        if (r->picture_bo[i] == 0u) {
            RtlZeroMemory(f, sizeof(*f));   /* refused by the check where a picture is needed */
            continue;
        }
        st = VeResolve(mem, w, r->picture_bo[i], f->LumaPhys, 1u, &f->LumaPhys, &w->Ext.Frames[i].Luma);
        if (NT_SUCCESS(st)) {
            st = VeResolve(mem, w, r->picture_bo[i], f->ChromaPhys, 1u, &f->ChromaPhys, &w->Ext.Frames[i].Chroma);
        }
    }

    if (NT_SUCCESS(st)) {
        KeWaitForSingleObject(&c->Lock, Executive, KernelMode, FALSE, nullptr);
        st = STATUS_DEVICE_NOT_READY;
        if (c->VeBound && c->VeIface4.SubmitVp9Frame) {
            const ULONG flags = w->AnyIova ? SUNXI_VE_SLICE_IOVA : 0u;
            st = c->VeIface4.SubmitVp9Frame(c->VeIface4.Header.Context, d, &w->Ext, flags, &w->Result);
            if (st == STATUS_NOT_SUPPORTED && flags != 0u) {
                RtlZeroMemory(&w->Result, sizeof(w->Result));
                st = STATUS_SUCCESS;
            }
        }
        KeReleaseMutex(&c->Lock, FALSE);
        if (NT_SUCCESS(st)) {
            r->check = w->Result.Check;
            r->fits = w->Result.Fits;
            r->irq_status = w->Result.IrqStatus;
            r->decoded_mbs = w->Result.DecodedMbs;
        }
    }
    const ULONG bytes = d->BitstreamBytes;
    const ULONG width = d->Vp9.Width, height = d->Vp9.Height;
    const bool iommu = w->Iommu, anyIova = w->AnyIova;
    VeUnpinAll(mem, w);
    ExFreePoolWithTag(w, kVePoolTag);

    if (!NT_SUCCESS(st) || r->check != 0u || r->fits == 0u) {
        static volatile LONG s_log = 0;
        if (InterlockedIncrement(&s_log) <= 16) {
            SunxiGpuLog(
                "SUNXI_GPU: accel: VP9 frame refused: status 0x%08lx, check %u, fits %u (%lu x %lu, bitstream bo %u, %lu bytes, IOMMU %s)\n",
                static_cast<ULONG>(st), r->check, r->fits, width, height, r->bitstream_bo, bytes,
                !iommu ? "off" : (anyIova ? "IOVA frame" : "physical frame"));
        }
    } else {
        static volatile LONG s_jobs = 0, s_fail = 0;
        VeLogRan("VP9", &s_jobs, &s_fail, (r->irq_status & SUNXI_VE_HEVC_STAT_INT_MASK) != SUNXI_VE_HEVC_STAT_SUCCESS,
                 r->irq_status, r->decoded_mbs, width, height, iommu, anyIova);
    }
    return st;
}
