/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "wddm_render_internal.hxx"

namespace sunxi_wddm {

volatile LONG g_LogPatchBlt = 0;

/*
 * GPU-written presents (1.0.0.208). The G2D copy of a blt-model present into
 * the OS's staging surface takes ~10 ms per 1080p frame whatever the format
 * (memory and IOMMU bound). Instead the staging surface's aperture pages are
 * offered to the presenting process as a GPU-only BO (SunxiGpuBoExportForeign,
 * import token kGpuDstTag | id): its driver draws each frame into them on
 * the GPU (RGBA to BGRA, ~1-2 ms) and presents with QUERY pitch 2; the
 * deferred job then only waits for the GPU and completes the present.
 * When DXGKRNL moves or drops the pages (BuildPagingBuffer, DestroyAllocation)
 * every GPU mapping of them goes to a dummy page first, then the GPU's work
 * so far is waited for, so no write reaches pages DXGKRNL took back.
 */
constexpr UINT64 kGpuDstTag = 0x7A47000000000000ull;   /* 'zG': import tokens of GPU-written targets */
volatile LONG g_GpuDstNext;
volatile LONG g_LogGpuDst;

/* g_ShareLock held. Can the GPU write this allocation's pages (an aperture BGRA surface)? */
bool ZcGpuDstUsable(const WddmAllocation *dst)
{
    /* An application's shared surface has its own producer: only DXGKRNL's (no token, or a
     * bit-63 token of the kernel's staging bookkeeping) is offered. */
    if (!g_SunxiGpuDstWrite || !g_SunxiZeroCopy || !dst || !dst->ApertureMdl || dst->ScanoutKey ||
        (dst->ShareToken && !(dst->ShareToken >> 63)) || !dst->Width || !dst->Height || !dst->SizeBytes)
        return false;
    if (dst->Format != D3DDDIFMT_A8R8G8B8 && dst->Format != D3DDDIFMT_X8R8G8B8) return false;
    const ULONG pitch = dst->Pitch ? dst->Pitch : dst->Width * 4u;
    if (pitch < dst->Width * 4u || (pitch & 63u) || static_cast<ULONGLONG>(pitch) * dst->Height > dst->SizeBytes)
        return false;
    const PMDL mdl = dst->ApertureMdl;
    if (MmGetMdlByteOffset(mdl) != 0u || (dst->ApertureMdlOffsetBytes & (PAGE_SIZE - 1u))) return false;
    const SIZE_T total = ADDRESS_AND_SIZE_TO_SPAN_PAGES(MmGetMdlVirtualAddress(mdl), MmGetMdlByteCount(mdl));
    const SIZE_T first = dst->ApertureMdlOffsetBytes >> PAGE_SHIFT;
    const SIZE_T pages = (dst->SizeBytes + PAGE_SIZE - 1u) >> PAGE_SHIFT;
    return first + pages <= total && pages <= 0x10000u;
}

/* The newest GPU job submitted that is still tracked (0 = none). */
ULONGLONG ZcNewestSubmitted(Adapter *a)
{
    ULONGLONG newest = 0u;
    for (ULONG i = 0; i < kSunxiGpuFenceSlotCount; ++i) {
        const ULONGLONG s = a->Gpu.Submit.FenceSlotSeq[i];
        if (s > newest) newest = s;
    }
    return newest;
}

VOID ZcDropGpuDst(Adapter *a, WddmAllocation *alloc, bool destroyed)
{
    if (!alloc || !g_ShareInit) return;
    ExAcquireFastMutex(&g_ShareLock);
    const UINT64 token = alloc->GpuDstToken;
    alloc->GpuDstToken = 0u;
    alloc->GpuDstMdl = nullptr;
    alloc->GpuDstOff = 0u;
    if (destroyed) {
        for (ULONG i = 0; i < kZcAsync; ++i) {
            if (g_ZcAsync[i].LastDst == alloc) g_ZcAsync[i].LastDst = nullptr;
        }
    }
    ExReleaseFastMutex(&g_ShareLock);
    if (!token || !a) return;
    /* Mappings onto the dummy page first (the next job flushes the MMU caches),
     * then everything submitted before that is waited for. */
    const ULONG changed = SunxiGpuBoRevokeForeign(&a->Gpu.Mem, token);
    if (changed) SunxiGpuSubmitMarkMmuDirty(&a->Gpu, PVR_MMU_CACHE_FLAG_ALL);
    ShareAclRemove(token);
    const ULONGLONG newest = ZcNewestSubmitted(a);
    if (newest) {
        ULONGLONG done = 0u;
        BOOLEAN signaled = FALSE;
        SunxiGpuSubmitWaitFence(&a->Gpu, newest, kZcGpuWaitMs, &done, &signaled);
    }
    InterlockedIncrement64(&g_GpuDstStat[1]);
    if (InterlockedIncrement(&g_LogGpuDst) <= 32) {
        SunxiGpuLog("SUNXI_KMD: GPU-written target 0x%llx of alloc %p revoked (%s), %lu mappings to the dummy page\n",
                    token, alloc, destroyed ? "destroyed" : "pages moved", changed);
    }
}

/* The allocation's pages changed (BuildPagingBuffer): its offered pages follow
 * instead of being revoked, so importers (DWM sampling a GDI surface, the
 * presenting application) keep working: unmap parks them on the dummy page,
 * map points them at the new pages. Falls back to ZcDropGpuDst. PASSIVE_LEVEL. */
VOID ZcRetargetGpuDst(Adapter *a, WddmAllocation *alloc, bool unmap)
{
    if (!alloc || !a || !g_ShareInit) return;
    ExAcquireFastMutex(&g_ShareLock);
    const UINT64 token = alloc->GpuDstToken;
    ULONG changed = MAXULONG;
    if (token) {
        if (unmap) {
            changed = SunxiGpuBoRetargetForeign(&a->Gpu.Mem, token, nullptr, 0u);
            if (changed != MAXULONG) {
                alloc->GpuDstMdl = nullptr;
                alloc->GpuDstOff = 0u;
            }
        } else if (ZcGpuDstUsable(alloc)) {
            const PMDL mdl = alloc->ApertureMdl;
            const SIZE_T off = alloc->ApertureMdlOffsetBytes;
            const ULONG pages = static_cast<ULONG>((alloc->SizeBytes + PAGE_SIZE - 1u) >> PAGE_SHIFT);
            changed = SunxiGpuBoRetargetForeign(&a->Gpu.Mem, token, MmGetMdlPfnArray(mdl) + (off >> PAGE_SHIFT), pages);
            if (changed != MAXULONG) {
                alloc->GpuDstMdl = mdl;
                alloc->GpuDstOff = off;
                if (UCHAR *va = static_cast<UCHAR *>(MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority | MdlMappingNoExecute))) {
                    __try {
                        KeInvalidateRangeAllCaches(va + off, pages << PAGE_SHIFT);
                    } __except (EXCEPTION_EXECUTE_HANDLER) {
                    }
                }
            }
        }
    }
    ExReleaseFastMutex(&g_ShareLock);
    if (!token) return;
    if (changed == MAXULONG) {
        ZcDropGpuDst(a, alloc, false);
        return;
    }
    if (changed) SunxiGpuSubmitMarkMmuDirty(&a->Gpu, PVR_MMU_CACHE_FLAG_ALL);
    /* Nothing submitted before goes on writing the pages DXGKRNL moves away from. */
    const ULONGLONG newest = ZcNewestSubmitted(a);
    if (newest) {
        ULONGLONG done = 0u;
        BOOLEAN signaled = FALSE;
        SunxiGpuSubmitWaitFence(&a->Gpu, newest, kZcGpuWaitMs, &done, &signaled);
    }
    if (InterlockedIncrement(&g_LogGpuDst) <= 48) {
        SunxiGpuLog("SUNXI_KMD: offered pages 0x%llx of alloc %p %s, %lu mappings changed\n", token, alloc,
                    unmap ? "parked (unmapped)" : "moved to the new pages", changed);
    }
}

/* SUNXI_WDDM_SHARE_ESC_GPUDST (the surface the token's back buffer was last presented
 * to) or, gdi, SUNXI_WDDM_SHARE_ESC_GDIPAGES (the GDI surface of that token itself).
 * PASSIVE_LEVEL, in the caller's process. */
NTSTATUS ZcGpuDstEscape(Adapter *a, SUNXI_WDDM_SHARE_ESC *esc, bool gdi)
{
    if (!a || !g_SunxiZeroCopy || !g_SunxiGpuDstWrite) return STATUS_NOT_SUPPORTED;
    const HANDLE pid = PsGetCurrentProcessId();
    if (!SunxiGpuWddmShareAllowed(esc->share_token, pid)) return STATUS_ACCESS_DENIED;
    NTSTATUS st = STATUS_NOT_FOUND;
    bool offered = false;
    ExAcquireFastMutex(&g_ShareLock);
    WddmAllocation *dst = nullptr;
    ZcAsync *z = nullptr;
    if (gdi) {
        dst = AsValidWddmAlloc(GdiSurfaceFind(esc->share_token));
        if (dst && !(dst->Flags & SUNXI_WDDM_ALLOC_GDI)) dst = nullptr;
    } else {
        z = ZcAsyncFind(esc->share_token, false);
        dst = z ? AsValidWddmAlloc(z->LastDst) : nullptr;
        /* The frame goes where the last present put it: whole, unscaled, inside the target. */
        if (dst) {
            const RECT &s = z->LastSrcRect, &d = z->LastDstRect;
            if (s.left || s.top || d.left < 0 || d.top < 0 || d.left >= 0x10000 || d.top >= 0x10000 ||
                d.right - d.left != s.right - s.left || d.bottom - d.top != s.bottom - s.top ||
                d.right > static_cast<LONG>(dst->Width) || d.bottom > static_cast<LONG>(dst->Height)) {
                dst = nullptr;
                st = STATUS_NOT_SUPPORTED;
            }
        }
    }
    if (dst && ZcGpuDstUsable(dst)) {
        const PMDL mdl = dst->ApertureMdl;
        const SIZE_T off = dst->ApertureMdlOffsetBytes;
        if (dst->GpuDstToken && (dst->GpuDstMdl != mdl || dst->GpuDstOff != off)) {
            st = STATUS_DEVICE_BUSY;   /* moved without a paging call seen: not offered again */
        } else if (dst->GpuDstToken) {
            st = STATUS_SUCCESS;
        } else {
            const ULONG id = static_cast<ULONG>(InterlockedIncrement(&g_GpuDstNext));
            const UINT64 token = kGpuDstTag | id;
            const SIZE_T pages = (dst->SizeBytes + PAGE_SIZE - 1u) >> PAGE_SHIFT;
            st = id ? SunxiGpuBoExportForeign(&a->Gpu.Mem, MmGetMdlPfnArray(mdl) + (off >> PAGE_SHIFT),
                                              static_cast<ULONG>(pages), token)
                    : STATUS_INSUFFICIENT_RESOURCES;
            if (NT_SUCCESS(st)) {
                dst->GpuDstToken = token;
                dst->GpuDstMdl = mdl;
                dst->GpuDstOff = off;
                ShareAclAdd(token, pid);
                offered = true;
                /* Nothing of the CPU's left in the caches over pages the GPU now writes. */
                if (UCHAR *va = static_cast<UCHAR *>(MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority | MdlMappingNoExecute))) {
                    __try {
                        KeInvalidateRangeAllCaches(va + off, static_cast<ULONG>(pages << PAGE_SHIFT));
                    } __except (EXCEPTION_EXECUTE_HANDLER) {
                    }
                }
            }
        }
        if (NT_SUCCESS(st)) {
            /* Every process given the pages may import them (the presenting
             * application writes them, DWM samples them). */
            if (!offered) ShareAclAdd(dst->GpuDstToken, pid);
            esc->user_ptr = dst->GpuDstToken;
            esc->pitch = dst->Pitch ? dst->Pitch : dst->Width * 4u;
            esc->height = dst->Height;
            esc->row_bytes = dst->Width * 4u;
            esc->payload_bytes = static_cast<sunxi_u32_t>(dst->Format);
            esc->generation = static_cast<ULONG>(dst->GpuDstToken);
            esc->reserved = 0u;
            if (z) {
                z->GpuDstRect = z->LastDstRect;
                esc->reserved = static_cast<sunxi_u32_t>(z->LastDstRect.left) |
                                (static_cast<sunxi_u32_t>(z->LastDstRect.top) << 16);
            }
        }
    }
    ExReleaseFastMutex(&g_ShareLock);
    if (offered) InterlockedIncrement64(&g_GpuDstStat[2]);
    if ((offered || !NT_SUCCESS(st)) && InterlockedIncrement(&g_LogGpuDst) <= 32) {
        SunxiGpuLog("SUNXI_KMD: GPU-written target for token 0x%llx: 0x%llx %lux%lu pitch %lu fmt %lu, st=0x%08lx\n",
                    esc->share_token, NT_SUCCESS(st) ? esc->user_ptr : 0ull, NT_SUCCESS(st) ? esc->row_bytes / 4u : 0u,
                    NT_SUCCESS(st) ? esc->height : 0u, NT_SUCCESS(st) ? esc->pitch : 0u,
                    NT_SUCCESS(st) ? esc->payload_bytes : 0u, st);
    }
    return st;
}

/* QUERY: does the caller have to ask SUNXI_WDDM_SHARE_ESC_GPUDST (again)? g_ShareLock held. */
bool ZcGpuDstNews(const ZcAsync *z)
{
    if (!z) return false;
    const WddmAllocation *d = AsValidWddmAlloc(z->LastDst);
    if (!d || !ZcGpuDstUsable(d)) return false;
    /* A new target, or the frame now goes elsewhere in it (the client area moved in the window). */
    return !d->GpuDstToken || static_cast<ULONG>(d->GpuDstToken) != z->GpuDstId ||
           !RectEq(z->LastDstRect, z->GpuDstRect);
}

/*
 * A present blt whose source was published to the share store reads it
 * there: the store is ordinary cached memory (the allocation is read through
 * the write-combined aperture), and a UMD that saw
 * SUNXI_WDDM_SHARE_REPLY_BLT_FROM_STORE no longer copies a published surface
 * into its allocation as well. Not when a blt or fill wrote the allocation
 * after the last publish, unless the caller has nothing else to read
 * (evenIfAllocNewer). 0: nothing was copied; the caller reads the allocation.
 * PASSIVE_LEVEL.
 */
SIZE_T BltFromShareStore(const WddmAllocation *srcAlloc, bool evenIfAllocNewer,
                         UCHAR *d, SIZE_T dBytes, SIZE_T dPitch, const WddmAllocation *dstAlloc,
                         const RECT &srcRect, const RECT &dstRect, const RECT *rects, ULONG rectCnt)
{
    if (!srcAlloc || !dstAlloc || !srcAlloc->ShareToken || !g_ShareInit || !d) return 0u;
    const bool swap = IsRgbaOrder(srcAlloc->Format) != IsRgbaOrder(dstAlloc->Format);
    SIZE_T copied = 0u;
    ExAcquireFastMutex(&g_ShareLock);
    /* This present depends on the store: an exporter of srcAlloc keeps publishing. */
    ShareNoteStoreReadLocked(srcAlloc->ShareToken);
    if (ShareEntry *e = ShareFindLocked(srcAlloc->ShareToken)) {
        if (e->Generation && e->RowBytes >= 4u && (evenIfAllocNewer || !e->AllocNewer)) {
            copied = BltRects(e->Pixels, e->Bytes, e->RowBytes, static_cast<LONG>(e->RowBytes / 4u),
                              static_cast<LONG>(e->Height),
                              d, dBytes, dPitch, static_cast<LONG>(dstAlloc->Width), static_cast<LONG>(dstAlloc->Height),
                              srcRect, dstRect, rects, rectCnt, swap);
        }
    }
    ExReleaseFastMutex(&g_ShareLock);
    return copied;
}

/* The allocation of a published surface was written here, past its store. PASSIVE_LEVEL. */
void ShareMarkAllocNewer(const WddmAllocation *alloc)
{
    if (!alloc || !alloc->ShareToken || !g_ShareInit) return;
    ExAcquireFastMutex(&g_ShareLock);
    if (ShareEntry *e = ShareFindLocked(alloc->ShareToken)) e->AllocNewer = true;
    ExReleaseFastMutex(&g_ShareLock);
}

SIZE_T PatchPresentBlt(Adapter *a, const DXGKARG_PATCH *p, const PresentBltCmd *cmd, const RECT *rects)
{
    if (!p->pAllocationList || p->AllocationListSize <= DXGK_PRESENT_DESTINATION_INDEX) return 0u;
    const auto &se = p->pAllocationList[DXGK_PRESENT_SOURCE_INDEX];
    const auto &de = p->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX];
    auto *srcAlloc = AsValidWddmAlloc(se.hDeviceSpecificAllocation);
    auto *dstAlloc = AsValidWddmAlloc(de.hDeviceSpecificAllocation);
    if (!srcAlloc || !dstAlloc || !dstAlloc->Width || !dstAlloc->Height) return 0u;

    SIZE_T dBytes = 0u;
    UCHAR *d = ResolveAllocPtr(a, dstAlloc, de.SegmentId, static_cast<ULONGLONG>(de.PhysicalAddress.QuadPart), &dBytes);
    if (!d) return 0u;
    const SIZE_T dPitch = dstAlloc->Pitch ? dstAlloc->Pitch : dstAlloc->Width * 4u;
    const bool swap = IsRgbaOrder(srcAlloc->Format) != IsRgbaOrder(dstAlloc->Format);
    SIZE_T copied = BltFromShareStore(srcAlloc, false, d, dBytes, dPitch, dstAlloc,
                                      cmd->SrcRect, cmd->DstRect, rects, cmd->RectCount);

    SIZE_T sBytes = 0u;
    const UCHAR *s = nullptr;
    if (!copied) {
        s = ResolveAllocPtr(a, srcAlloc, se.SegmentId, static_cast<ULONGLONG>(se.PhysicalAddress.QuadPart), &sBytes);
        if (s && srcAlloc->Width && srcAlloc->Height) {
            const SIZE_T sPitch = srcAlloc->Pitch ? srcAlloc->Pitch : srcAlloc->Width * 4u;
            copied = BltRects(s, sBytes, sPitch, static_cast<LONG>(srcAlloc->Width), static_cast<LONG>(srcAlloc->Height),
                              d, dBytes, dPitch, static_cast<LONG>(dstAlloc->Width), static_cast<LONG>(dstAlloc->Height),
                              cmd->SrcRect, cmd->DstRect, rects, cmd->RectCount, swap);
        } else {
            copied = BltFromShareStore(srcAlloc, true, d, dBytes, dPitch, dstAlloc,
                                       cmd->SrcRect, cmd->DstRect, rects, cmd->RectCount);
        }
    }
    KeMemoryBarrier();
    if (copied) ShareMarkAllocNewer(dstAlloc);

    if (InterlockedIncrement(&g_LogPatchBlt) <= 16 || copied == 0u) {
        static volatile LONG s_fail = 0;
        if (copied || InterlockedIncrement(&s_fail) <= 32) {
            SunxiGpuLog(
                "SUNXI_KMD: PatchBlt seg %lu->%lu src %p/%Iu dst %p/%Iu %lux%lu->%lux%lu fmt %lu->%lu rects %lu copied %Iu\n",
                se.SegmentId, de.SegmentId, s, sBytes, d, dBytes, srcAlloc->Width, srcAlloc->Height,
                dstAlloc->Width, dstAlloc->Height, static_cast<ULONG>(srcAlloc->Format),
                static_cast<ULONG>(dstAlloc->Format), cmd->RectCount, copied);
        }
    }
    return copied;
}

} // namespace sunxi_wddm
