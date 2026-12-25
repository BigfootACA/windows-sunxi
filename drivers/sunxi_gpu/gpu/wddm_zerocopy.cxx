/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "wddm_render_internal.hxx"

namespace sunxi_wddm {

SIZE_T BltRects(const UCHAR *s, SIZE_T sBytes, SIZE_T sPitch, LONG sW, LONG sH,
                UCHAR *d, SIZE_T dBytes, SIZE_T dPitch, LONG dW, LONG dH,
                const RECT &srcRect, const RECT &dstRect, const RECT *rects, ULONG rectCnt, bool swap)
{
    SIZE_T copied = 0u;
    const LONG dx = srcRect.left - dstRect.left;
    const LONG dy = srcRect.top - dstRect.top;
    for (ULONG r = 0u; r < rectCnt; ++r) {
        LONG dl = max(rects[r].left, 0L), dt = max(rects[r].top, 0L);
        LONG dr = min(rects[r].right, dW), db = min(rects[r].bottom, dH);
        LONG sl = dl + dx, st = dt + dy;
        if (sl < 0) { dl -= sl; sl = 0; }
        if (st < 0) { dt -= st; st = 0; }
        if (sl + (dr - dl) > sW) dr = dl + (sW - sl);
        if (st + (db - dt) > sH) db = dt + (sH - st);
        if (dl >= dr || dt >= db) continue;
        const SIZE_T rowBytes = static_cast<SIZE_T>(dr - dl) * 4u;
        for (LONG y = 0; y < db - dt; ++y) {
            const SIZE_T sOff = static_cast<SIZE_T>(st + y) * sPitch + static_cast<SIZE_T>(sl) * 4u;
            const SIZE_T dOff = static_cast<SIZE_T>(dt + y) * dPitch + static_cast<SIZE_T>(dl) * 4u;
            if (sOff + rowBytes > sBytes || dOff + rowBytes > dBytes) continue;
            if (!swap) {
                RtlCopyMemory(d + dOff, s + sOff, rowBytes);
            } else {
                const auto *s32 = reinterpret_cast<const ULONG *>(s + sOff);
                auto *d32 = reinterpret_cast<ULONG *>(d + dOff);
                for (LONG x = 0; x < dr - dl; ++x) {
                    const ULONG v = s32[x];
                    d32[x] = (v & 0xFF00FF00u) | ((v & 0x00FF0000u) >> 16) | ((v & 0x000000FFu) << 16);
                }
            }
            copied += rowBytes;
        }
    }
    return copied;
}

/*
 * Zero-copy present blt (docs/bringup/zero-copy-surfaces.md, P3): the back
 * buffer and the destination (DWM's redirection surface) both offer
 * CONTIGUOUS BOs under their share tokens. The G2D engine copies the
 * rectangles from one to the other; the CPU touches no pixel and the
 * destination's allocation is not involved (no AllocNewer: its owner draws
 * from the BO). Only same-order 32 bpp. 0: not taken, the caller goes on as
 * before. PASSIVE_LEVEL; the G2D call returns when the engine is done.
 */
/*
 * The destination as the G2D sees it: an exported BO (pinned), or, when
 * g_SunxiZeroCopy, a DXGKRNL aperture allocation (staging / shadow, which
 * the OS reads with the CPU) mapped through the IOMMU for this job. The
 * aperture is cached memory: the caller cleans and invalidates the CPU
 * caches over the written rows before and after the engine runs (dVa).
 */
struct ZcDst {
    ULONGLONG Phys;
    ULONGLONG Bytes;
    bool Aperture;       /* the allocation's own pages at its cached IOVA (ZcIova) */
};

/* Where the time of G2D presents into aperture pages goes (us, summed; ETW every 256 presents). */
volatile LONG64 g_ZcTime[5];   /* map, clean before, engine, invalidate after, presents */

VOID ZcTimeAdd(ULONG k, LONGLONG ticks, LONGLONG freq)
{
    if (freq > 0) InterlockedAdd64(&g_ZcTime[k], ticks * 1000000 / freq);
}

/* The allocation's pages leave the aperture, or move: drop the IOVA. PASSIVE_LEVEL. */
VOID ZcReleaseIova(WddmAllocation *alloc)
{
    if (!alloc) return;
    const ULONG iova = static_cast<ULONG>(InterlockedExchange(reinterpret_cast<volatile LONG *>(&alloc->ZcIova), 0));
    if (iova) SunxiGpuIommuUnmapPages(iova, alloc->ZcIovaPages);
    alloc->ZcIovaPages = 0u;
    alloc->ZcIovaMdl = nullptr;
    alloc->ZcIovaOff = 0u;
}

bool ZcDstFromAperture(WddmAllocation *dst, ZcDst *z)
{
    if (!g_SunxiZeroCopy || !dst || !dst->SizeBytes) return false;
    PMDL mdl = dst->ApertureMdl ? dst->ApertureMdl : dst->PteMdl;
    const SIZE_T mdlOff = dst->ApertureMdl ? dst->ApertureMdlOffsetBytes : 0u;
    if (!mdl) return false;
    if (MmGetMdlByteOffset(mdl) != 0u || (mdlOff & (PAGE_SIZE - 1u))) return false;
    const SIZE_T total = ADDRESS_AND_SIZE_TO_SPAN_PAGES(MmGetMdlVirtualAddress(mdl), MmGetMdlByteCount(mdl));
    const SIZE_T first = mdlOff >> PAGE_SHIFT;
    const SIZE_T pages = (dst->SizeBytes + PAGE_SIZE - 1u) >> PAGE_SHIFT;
    if (first + pages > total || pages > 0xFFFFFu) return false;
    /* Mapped once per placement: ~2000 page-table entries per 1080p frame otherwise. */
    if (!dst->ZcIova || dst->ZcIovaMdl != mdl || dst->ZcIovaOff != mdlOff) {
        ZcReleaseIova(dst);
        ULONG iova = 0u;
        if (!NT_SUCCESS(SunxiGpuIommuMapPages(MmGetMdlPfnArray(mdl) + first, static_cast<ULONG>(pages), &iova)) ||
            !iova)
            return false;
        dst->ZcIovaPages = static_cast<ULONG>(pages);
        dst->ZcIovaMdl = mdl;
        dst->ZcIovaOff = mdlOff;
        InterlockedExchange(reinterpret_cast<volatile LONG *>(&dst->ZcIova), static_cast<LONG>(iova));
    }
    z->Phys = dst->ZcIova;
    z->Bytes = static_cast<ULONGLONG>(dst->ZcIovaPages) << PAGE_SHIFT;
    return true;
}

/* Clean + invalidate the CPU caches over the rows the rectangles touch (dVa: the allocation's kernel view). */
VOID ZcFlushRows(UCHAR *dVa, SIZE_T dVaBytes, ULONG pitch, const RECT *rects, ULONG rectCnt, ULONG height)
{
    if (!dVa || !pitch || !rects) return;
    LONG top = MAXLONG, bottom = 0;
    for (ULONG i = 0; i < rectCnt; ++i) {
        top = min(top, max(rects[i].top, 0L));
        bottom = max(bottom, min(rects[i].bottom, static_cast<LONG>(height)));
    }
    if (bottom <= top) return;
    SIZE_T off = static_cast<SIZE_T>(top) * pitch, len = static_cast<SIZE_T>(bottom - top) * pitch;
    if (off >= dVaBytes) return;
    if (len > dVaBytes - off) len = dVaBytes - off;
    __try {
        KeInvalidateRangeAllCaches(dVa + off, static_cast<ULONG>(len));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

SIZE_T ZeroCopyPresentBlt(Adapter *a, const WddmAllocation *src, const WddmAllocation *dst,
                          const RECT &srcRect, const RECT &dstRect, const RECT *rects, ULONG rectCnt,
                          UCHAR *dVa, SIZE_T dVaBytes, bool *outAperture,
                          ULONGLONG pinnedSrcPhys, ULONGLONG pinnedSrcBytes)
{
    if (outAperture) *outAperture = false;
    /* Why a present did not go BO to BO: the first few of each kind, to ETW. */
    static volatile LONG s_why[6];
    auto why = [&](ULONG k, const char *what, NTSTATUS st) -> SIZE_T {
        if (k < 6u && InterlockedIncrement(&s_why[k]) <= 4)
            SunxiGpuLog(
                "SUNXI_KMD: zero-copy blt not taken (%s st=0x%08lx): src token=0x%llx %lux%lu pitch=%lu fmt=%lu "
                "seg=%lu key=0x%llx; dst token=0x%llx %lux%lu pitch=%lu fmt=%lu seg=%lu key=0x%llx\n",
                what, static_cast<ULONG>(st), src ? src->ShareToken : 0ull, src ? src->Width : 0u,
                src ? src->Height : 0u, src ? src->Pitch : 0u, src ? static_cast<ULONG>(src->Format) : 0u,
                src ? src->SegmentId : 0u, src ? src->ScanoutKey : 0ull, dst ? dst->ShareToken : 0ull,
                dst ? dst->Width : 0u, dst ? dst->Height : 0u, dst ? dst->Pitch : 0u,
                dst ? static_cast<ULONG>(dst->Format) : 0u, dst ? dst->SegmentId : 0u, dst ? dst->ScanoutKey : 0ull);
        return 0u;
    };
    if (!a || !src || !dst || !a->Gpu.Accel) return why(0u, "no adapter/G2D", STATUS_SUCCESS);
    if (!src->ShareToken) return why(1u, "no token", STATUS_SUCCESS);
    if (!src->Pitch || !dst->Pitch) return why(2u, "layout", STATUS_SUCCESS);
    if (src->Format == D3DDDIFMT_A16B16G16R16F || dst->Format == D3DDDIFMT_A16B16G16R16F) {
        return why(2u, "fp16", STATUS_SUCCESS);
    }
    /* R and B swapped between the two (an RGBA back buffer into a BGRA
     * surface): the G2D converts on the way (interface-2 video path). */
    const bool swapRb = IsRgbaOrder(src->Format) != IsRgbaOrder(dst->Format);
    ULONGLONG sPhys = 0, sBytes = 0, dPhys = 0, dBytes = 0;
    ULONG sHandle = 0, dHandle = 0;
    /* A queued job pinned its source when the present came (the back buffer may have other pages now). */
    NTSTATUS st = STATUS_SUCCESS;
    if (pinnedSrcPhys) {
        sPhys = pinnedSrcPhys;
        sBytes = pinnedSrcBytes;
    } else {
        st = SunxiGpuBoPinExport(&a->Gpu.Mem, src->ShareToken, &sPhys, &sBytes, &sHandle);
        if (!NT_SUCCESS(st)) return why(3u, "src not exported", st);
    }
    ZcDst z = {};
    ULONG boIova = 0u;
    ULONG boIovaPages = 0u;
    LARGE_INTEGER zf = {}, zt0 = KeQueryPerformanceCounter(&zf), zt1 = zt0, zt2 = zt0;
    st = dst->ShareToken ? SunxiGpuBoPinExport(&a->Gpu.Mem, dst->ShareToken, &dPhys, &dBytes, &dHandle)
                         : STATUS_NOT_FOUND;
    if (st == STATUS_INVALID_DEVICE_REQUEST && dst->ShareToken) {
        /* Non-contiguous linear exported BO (e.g. DXGI Desktop Duplication target):
         * map its scattered BackingMdl into G2D IOMMU for this blit. */
        PMDL dMdl = nullptr;
        ULONGLONG mdlBytes = 0u;
        ULONG mdlHandle = 0u;
        NTSTATUS mst = SunxiGpuBoPinExportMdl(&a->Gpu.Mem, dst->ShareToken, &dMdl, &mdlBytes, &mdlHandle);
        if (NT_SUCCESS(mst) && dMdl && mdlBytes && MmGetMdlByteOffset(dMdl) == 0u) {
            const SIZE_T totalPages = ADDRESS_AND_SIZE_TO_SPAN_PAGES(MmGetMdlVirtualAddress(dMdl), MmGetMdlByteCount(dMdl));
            const SIZE_T needPages = (static_cast<SIZE_T>(mdlBytes) + PAGE_SIZE - 1u) >> PAGE_SHIFT;
            ULONG mappedIova = 0u;
            if (needPages > 0u && needPages <= totalPages && needPages <= 0xFFFFFu &&
                NT_SUCCESS(SunxiGpuIommuMapPages(MmGetMdlPfnArray(dMdl), static_cast<ULONG>(needPages), &mappedIova)) &&
                mappedIova != 0u) {
                boIova = mappedIova;
                boIovaPages = static_cast<ULONG>(needPages);
                dPhys = mappedIova;
                dBytes = mdlBytes;
                dHandle = mdlHandle;
                st = STATUS_SUCCESS;
            } else {
                SunxiGpuBoUnpin(&a->Gpu.Mem, mdlHandle);
            }
        }
    }
    if (!NT_SUCCESS(st)) {
        /* No export: the destination's own pages (a DXGKRNL staging / shadow surface). */
        if (!dVa || !ZcDstFromAperture(const_cast<WddmAllocation *>(dst), &z)) {
            if (sHandle) SunxiGpuBoUnpin(&a->Gpu.Mem, sHandle);
            return why(4u, "dst not exported, no IOMMU view", st);
        }
        z.Aperture = true;
        dPhys = z.Phys;
        dBytes = z.Bytes;
        zt1 = KeQueryPerformanceCounter(nullptr);
        /* No dirty CPU line may land on the engine's output later. */
        ZcFlushRows(dVa, dVaBytes, dst->Pitch, rects, rectCnt, dst->Height);
        zt2 = KeQueryPerformanceCounter(nullptr);
    }
    const LONG dx = srcRect.left - dstRect.left, dy = srcRect.top - dstRect.top;
    SIZE_T copied = 0u;
    for (ULONG i = 0; i < rectCnt; ++i) {
        RECT r = rects[i];
        if (r.left < 0) r.left = 0;
        if (r.top < 0) r.top = 0;
        if (r.right > static_cast<LONG>(dst->Width)) r.right = static_cast<LONG>(dst->Width);
        if (r.bottom > static_cast<LONG>(dst->Height)) r.bottom = static_cast<LONG>(dst->Height);
        if (r.left + dx < 0) r.left = -dx;
        if (r.top + dy < 0) r.top = -dy;
        if (r.right + dx > static_cast<LONG>(src->Width)) r.right = static_cast<LONG>(src->Width) - dx;
        if (r.bottom + dy > static_cast<LONG>(src->Height)) r.bottom = static_cast<LONG>(src->Height) - dy;
        if (r.right <= r.left || r.bottom <= r.top) continue;
        const ULONG w = static_cast<ULONG>(r.right - r.left), h = static_cast<ULONG>(r.bottom - r.top);
        /* Both rectangles inside their BOs. */
        if (static_cast<ULONGLONG>(r.bottom + dy - 1) * src->Pitch + static_cast<ULONGLONG>(r.right + dx) * 4u > sBytes ||
            static_cast<ULONGLONG>(r.bottom - 1) * dst->Pitch + static_cast<ULONGLONG>(r.right) * 4u > dBytes) {
            copied = 0u;
            break;
        }
        if (swapRb) {
            /* Interface 2 video path: RGB -> RGB at 1:1 skips the scaler; the
             * scale/CSC path of interface 1 knows no RGBA8. */
            SUNXI_G2D_VIDEO_DESC v = {};
            v.Src.Phys[0] = sPhys;
            v.Src.Pitch[0] = src->Pitch;
            v.Src.Format = IsRgbaOrder(src->Format) ? SUNXI_G2D_FMT_RGBA8 : SUNXI_G2D_FMT_BGRA8;
            v.Src.Width = src->Width;
            v.Src.Height = src->Height;
            v.Src.X = static_cast<uint32_t>(r.left + dx);
            v.Src.Y = static_cast<uint32_t>(r.top + dy);
            v.Src.W = w;
            v.Src.H = h;
            v.Dst.Phys[0] = dPhys;
            v.Dst.Pitch[0] = dst->Pitch;
            v.Dst.Format = IsRgbaOrder(dst->Format) ? SUNXI_G2D_FMT_RGBA8 : SUNXI_G2D_FMT_BGRA8;
            v.Dst.Width = dst->Width;
            v.Dst.Height = dst->Height;
            v.Dst.X = static_cast<uint32_t>(r.left);
            v.Dst.Y = static_cast<uint32_t>(r.top);
            v.Dst.W = w;
            v.Dst.H = h;
            /* A present copies colours whatever their alpha (G2D 12.8.51.464+; older ones ignore it). */
            v.Flags = SUNXI_G2D_VIDEO_OPAQUE;
            st = SunxiGpuAccelG2dVideoPhys(a->Gpu.Accel, &v);
            if (!NT_SUCCESS(st)) {
                why(5u, "G2D convert", st);
                copied = 0u;
                break;
            }
            copied += static_cast<SIZE_T>(w) * h * 4u;
            continue;
        }
        SUNXI_G2D_BLIT_DESC d = {};
        d.SrcPhys = sPhys;
        d.DstPhys = dPhys;
        d.Width = w;
        d.Height = h;
        d.SrcPitch = src->Pitch;
        d.DstPitch = dst->Pitch;
        d.Format = SUNXI_G2D_FMT_BGRA8;   /* bytes copied as they are: either order */
        d.SrcX = static_cast<uint32_t>(r.left + dx);
        d.SrcY = static_cast<uint32_t>(r.top + dy);
        d.DstX = static_cast<uint32_t>(r.left);
        d.DstY = static_cast<uint32_t>(r.top);
        st = SunxiGpuAccelG2dBlitPhys(a->Gpu.Accel, &d);
        if (!NT_SUCCESS(st)) {
            why(5u, "G2D blit", st);
            copied = 0u;
            break;
        }
        copied += static_cast<SIZE_T>(w) * h * 4u;
    }
    if (z.Aperture) {
        const LARGE_INTEGER zt3 = KeQueryPerformanceCounter(nullptr);
        /* Lines the CPU fetched (or prefetched) while the engine wrote are stale. */
        ZcFlushRows(dVa, dVaBytes, dst->Pitch, rects, rectCnt, dst->Height);
        const LARGE_INTEGER zt4 = KeQueryPerformanceCounter(nullptr);
        if (outAperture) *outAperture = copied != 0u;
        ZcTimeAdd(0u, zt1.QuadPart - zt0.QuadPart, zf.QuadPart);
        ZcTimeAdd(1u, zt2.QuadPart - zt1.QuadPart, zf.QuadPart);
        ZcTimeAdd(2u, zt3.QuadPart - zt2.QuadPart, zf.QuadPart);
        ZcTimeAdd(3u, zt4.QuadPart - zt3.QuadPart, zf.QuadPart);
        const LONG64 n = InterlockedIncrement64(&g_ZcTime[4]);
        if ((n & 255) == 0) {
            SunxiGpuLog("SUNXI_KMD: zero-copy aperture presents: %lld, us each: map %lld, clean %lld, G2D %lld, invalidate %lld\n",
                        n, InterlockedExchange64(&g_ZcTime[0], 0) / 256, InterlockedExchange64(&g_ZcTime[1], 0) / 256,
                        InterlockedExchange64(&g_ZcTime[2], 0) / 256, InterlockedExchange64(&g_ZcTime[3], 0) / 256);
        }
    }
    if (boIova) {
        static volatile LONG s_ddaLog = 0;
        if (InterlockedIncrement(&s_ddaLog) <= 8) {
            SunxiGpuLog("SUNXI_KMD: zero-copy DDA MDL blt dst=0x%llx %lux%lu iova=0x%lx pages=%lu copied=%Iu\n",
                        dst->ShareToken, dst->Width, dst->Height, boIova, boIovaPages, copied);
        }
        SunxiGpuIommuUnmapPages(boIova, boIovaPages);
    }
    if (copied && dHandle) SunxiGpuSubmitMarkMmuDirty(&a->Gpu, PVR_MMU_CACHE_FLAG_ALL);
    if (dHandle) SunxiGpuBoUnpin(&a->Gpu.Mem, dHandle);
    if (sHandle) SunxiGpuBoUnpin(&a->Gpu.Mem, sHandle);
    return copied;
}

/*
 * Deferred zero-copy present blts (pipelining, 1.0.0.203). The user-mode
 * driver no longer waits for the GPU before a present: it hands over the
 * GPU submit sequence its frame ends with (SUNXI_WDDM_SHARE_ESC_QUERY,
 * user_ptr). WddmPresent queues a job instead of copying; WddmSubmitCommand
 * gives it the present's submission fence and holds that fence back (the
 * per-node barrier: nothing at or after it is reported complete); a worker
 * thread waits for the GPU sequence, runs the G2D, then lifts the barrier
 * and reports. So the G2D copies frame N while the GPU renders N+1, and
 * whoever reads the destination after the present (DWM, the OS's staging
 * readers) still sees it complete. The user-mode driver waits for the copy
 * of a back buffer before it renders into it again (SUNXI_WDDM_SHARE_ESC_WAITCOPY).
 */
struct ZcJob {
    volatile LONG State;      /* 0 free, 1 built by Present, 2 queued by SubmitCommand */
    Adapter *A;
    WddmAllocation *Src;
    WddmAllocation *Dst;
    RECT SrcRect;
    RECT DstRect;
    /* What changed (DXGKARG_PRESENT dirty rectangles); DstRect alone when the
     * application named none or more than fit. */
    RECT Rects[kZcJobRects];
    ULONG RectCount;
    UINT64 SrcToken;
    ULONGLONG WaitSeq;
    ULONG Node;
    ULONG Fence;
    ULONG PrevFence;
    LONGLONG BuiltAt;
    LONGLONG SubmittedAt;    /* KeQueryInterruptTime at ZcSubmit, 0 = not submitted */
    /* The source pages as offered when the present came, pinned until the copy is done. */
    ULONG SrcPin;
    ULONGLONG SrcPhys;
    ULONGLONG SrcBytes;
    /* The GPU drew the frame into Dst itself (SUNXI_WDDM_SHARE_ESC_GPUDST): wait, no copy. */
    bool GpuWrote;
    UINT64 GpuDstToken;
    /* Not a present: GDI commands (WddmRenderKm) the worker runs on the CPU, in order. */
    struct GdiBatch *Gdi;
    UINT64 GdiDst;           /* the surfaces they write: GdiTokenBit of each share token */
    /* Optional WDDM 2.7+/3.2 HwQueue 64-bit progress fence completion (#82). */
    VOID *HwqFenceCpuVa;
    UINT64 HwqFenceId;
};

ZcJob g_ZcJobs[kZcJobs];
KSPIN_LOCK g_ZcLock;                      /* zero = released */
ULONG g_ZcFifo[kZcJobs];                  /* queued job indices, submit order */
ULONG g_ZcHead, g_ZcCount;
volatile LONG64 g_ZcBarrier[kWddmEngineNodeCount]; /* packed (PrevFence << 32) | Fence of oldest queued job, 0 = none */
KEVENT g_ZcWork, g_ZcDone;
volatile LONG g_ZcInit;                   /* 0 none, 1 starting, 2 running, 3 stopping */
PVOID g_ZcThread;
volatile LONG g_ZcStop;
volatile LONG64 g_ZcStat[7];              /* jobs, GPU wait us, G2D us, failures, built-to-done us, queue depth at submit (sum), submit-to-start us */
volatile LONG64 g_GpuDstStat[3];          /* GPU-written presents, targets revoked, targets offered */

/* A present a GPU-written target can take: the whole back buffer, unscaled, inside the target. */
bool ZcGpuDstRectOk(const RECT &s, const RECT &d, const WddmAllocation *src, const WddmAllocation *dst)
{
    return src && dst && s.left == 0 && s.top == 0 && s.right == static_cast<LONG>(src->Width) &&
           s.bottom == static_cast<LONG>(src->Height) && d.left >= 0 && d.top >= 0 && d.left < 0x10000 &&
           d.top < 0x10000 && d.right - d.left == s.right && d.bottom - d.top == s.bottom &&
           d.right <= static_cast<LONG>(dst->Width) && d.bottom <= static_cast<LONG>(dst->Height);
}

ZcAsync g_ZcAsync[kZcAsync];

ZcAsync *ZcAsyncFind(UINT64 token, bool create)
{
    ZcAsync *free = nullptr;
    for (ULONG i = 0; i < kZcAsync; ++i) {
        if (g_ZcAsync[i].Token == token) return &g_ZcAsync[i];
        if (!g_ZcAsync[i].Token && !free) free = &g_ZcAsync[i];
    }
    if (!create) return nullptr;
    if (!free) {
        /* Recycle one with nothing pending. */
        for (ULONG i = 0; i < kZcAsync && !free; ++i) {
            if (!g_ZcAsync[i].Pending) free = &g_ZcAsync[i];
        }
        if (!free) return nullptr;
    }
    free->Token = token;
    free->WaitSeq = 0u;
    free->PublishSeq = 0u;
    free->Pending = 0;
    free->On = false;
    free->GpuWrote = false;
    free->GpuDstId = 0u;
    free->LastDst = nullptr;
    free->LastSrcRect = free->LastDstRect = free->GpuDstRect = RECT{};
    return free;
}

VOID ZcWorker(PVOID ctx);

/* PASSIVE_LEVEL: the worker thread, once. */
bool ZcEnsureWorker()
{
    if (InterlockedCompareExchange(&g_ZcInit, 0, 0) == 2) return true;
    if (InterlockedCompareExchange(&g_ZcInit, 1, 0) != 0) return InterlockedCompareExchange(&g_ZcInit, 0, 0) == 2;
    KeInitializeEvent(&g_ZcWork, SynchronizationEvent, FALSE);
    KeInitializeEvent(&g_ZcDone, NotificationEvent, FALSE);
    InterlockedExchange(&g_ZcStop, 0);
    HANDLE h = nullptr;
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, nullptr, OBJ_KERNEL_HANDLE, nullptr, nullptr);
    if (!NT_SUCCESS(PsCreateSystemThread(&h, THREAD_ALL_ACCESS, &oa, nullptr, nullptr, ZcWorker, nullptr))) {
        InterlockedExchange(&g_ZcInit, 0);
        return false;
    }
    PVOID obj = nullptr;
    (void)ObReferenceObjectByHandle(h, SYNCHRONIZE, nullptr, KernelMode, &obj, nullptr);
    ZwClose(h);
    g_ZcThread = obj;
    InterlockedExchange(&g_ZcInit, 2);
    return true;
}

/* The barrier a node's completions may not pass; called with g_ZcLock held. */
VOID ZcSetBarrierLocked(ULONG node)
{
    ULONG b = 0u;
    ULONG prev = 0u;
    for (ULONG i = 0; i < g_ZcCount; ++i) {
        const ZcJob &j = g_ZcJobs[g_ZcFifo[(g_ZcHead + i) % kZcJobs]];
        if (j.Node == node) {
            b = j.Fence;
            prev = j.PrevFence;
            break;
        }
    }
    InterlockedExchange64(&g_ZcBarrier[node], PackFenceBarrier(b, prev));
}

VOID ZcWorker(PVOID)
{
    for (;;) {
        KeWaitForSingleObject(&g_ZcWork, Executive, KernelMode, FALSE, nullptr);
        for (;;) {
            KIRQL irql;
            KeAcquireSpinLock(&g_ZcLock, &irql);
            ZcJob *j = g_ZcCount ? &g_ZcJobs[g_ZcFifo[g_ZcHead]] : nullptr;
            KeReleaseSpinLock(&g_ZcLock, irql);
            if (!j) break;
            Adapter *a = j->A;
            /* A dropped job (ZcDropJob): only its pin to release. */
            const bool dropped = j->Node >= kWddmEngineNodeCount;
            /* GDI commands: run in submission order, after every present queued before them. */
            const bool gdiJob = j->Gdi != nullptr;
            if (gdiJob) {
                if (!dropped && !InterlockedCompareExchange(&g_ZcStop, 0, 0)) GdiRunBatch(a, j->Gdi);
                GdiFreeBatch(j->Gdi);
                j->Gdi = nullptr;
            }
            LARGE_INTEGER f = {}, t0 = KeQueryPerformanceCounter(&f);
            const LONGLONG startIt = static_cast<LONGLONG>(KeQueryInterruptTime());
            /* The frame must be on the source's pages. */
            if (!dropped && j->WaitSeq && !InterlockedCompareExchange(&g_ZcStop, 0, 0)) {
                ULONGLONG done = 0u;
                BOOLEAN signaled = FALSE;
                SunxiGpuSubmitWaitFence(&a->Gpu, j->WaitSeq, kZcGpuWaitMs, &done, &signaled);
            }
            const LARGE_INTEGER t1 = KeQueryPerformanceCounter(nullptr);
            SIZE_T copied = 0u;
            bool aperture = false;
            if (!dropped && j->GpuWrote) {
                /* The frame is on the target's pages already, if they are still the ones offered
                 * (otherwise it went to the dummy page: a lost frame, the producer publishes). */
                WddmAllocation *dst = InterlockedCompareExchange(&g_ZcStop, 0, 0) ? nullptr : AsValidWddmAlloc(j->Dst);
                bool same = false;
                if (dst) {
                    ExAcquireFastMutex(&g_ShareLock);
                    SIZE_T off = 0u;
                    const PMDL mdl = ZcDstMdl(dst, &off);
                    same = mdl && dst->GpuDstToken == j->GpuDstToken && dst->GpuDstMdl == mdl && dst->GpuDstOff == off;
                    ExReleaseFastMutex(&g_ShareLock);
                }
                if (same) {
                    SIZE_T vaBytes = 0u;
                    UCHAR *va = (dst->SegmentId || dst->PteVa)
                        ? ResolveAllocPtr(a, dst, dst->SegmentId, static_cast<ULONGLONG>(dst->SegmentAddr.QuadPart), &vaBytes)
                        : nullptr;
                    const ULONG pitch = dst->Pitch ? dst->Pitch : dst->Width * 4u;
                    /* The OS reads them with the CPU: no stale lines over what the GPU wrote. */
                    ZcFlushRows(va, vaBytes, pitch, j->Rects, j->RectCount, dst->Height);
                    ShareMarkAllocNewer(dst);
                    copied = static_cast<SIZE_T>(pitch) * dst->Height;
                    aperture = true;
                    InterlockedIncrement64(&g_GpuDstStat[0]);
                }
            } else if (!dropped && !InterlockedCompareExchange(&g_ZcStop, 0, 0) && AsValidWddmAlloc(j->Src) &&
                AsValidWddmAlloc(j->Dst)) {
                WddmAllocation *dst = j->Dst;
                SIZE_T vaBytes = 0u;
                UCHAR *va = (dst->SegmentId || dst->ApertureMdl || dst->PteVa)
                    ? ResolveAllocPtr(a, dst, dst->SegmentId, static_cast<ULONGLONG>(dst->SegmentAddr.QuadPart), &vaBytes)
                    : nullptr;
                copied = ZeroCopyPresentBlt(a, j->Src, dst, j->SrcRect, j->DstRect, j->Rects, j->RectCount, va, vaBytes, &aperture,
                                            j->SrcPhys, j->SrcBytes);
                if (!copied && va && dst->Width && dst->Height) {
                    const SIZE_T dPitch = dst->Pitch ? dst->Pitch : dst->Width * 4u;
                    copied = BltFromShareStore(j->Src, false, va, vaBytes, dPitch, dst,
                                               j->SrcRect, j->DstRect, j->Rects, j->RectCount);
                    if (copied) {
                        KeMemoryBarrier();
                        ShareMarkAllocNewer(dst);
                    }
                } else if (copied && aperture) {
                    ShareMarkAllocNewer(dst);
                }
            }
            if (j->SrcPin) {
                SunxiGpuBoUnpin(&a->Gpu.Mem, j->SrcPin);
                j->SrcPin = 0u;
            }
            const LARGE_INTEGER t2 = KeQueryPerformanceCounter(nullptr);
            TraceLoggingWrite(SunxiTrace, "ZcJobDone",
                TraceLoggingUInt32(dropped ? 0u : gdiJob ? 1u : j->GpuWrote ? 2u : 3u, "Kind"),
                TraceLoggingUInt64(j->SrcToken, "Token"),
                TraceLoggingUInt64(copied, "Copied"),
                TraceLoggingBool(aperture, "Aperture"),
                TraceLoggingInt64((startIt - j->BuiltAt) / 10, "SinceBuiltUs"),
                TraceLoggingInt64(j->SubmittedAt ? (startIt - j->SubmittedAt) / 10 : -1, "SinceSubmitUs"),
                TraceLoggingInt64(f.QuadPart ? (t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart : 0, "WaitUs"),
                TraceLoggingInt64(f.QuadPart ? (t2.QuadPart - t1.QuadPart) * 1000000 / f.QuadPart : 0, "CopyUs"));
            /* Lost frame: the producer goes back to publishing its surface. */
            if (j->SrcToken) ShareSetZcBlt(j->SrcToken, copied != 0u);
            if (f.QuadPart && !dropped && !gdiJob) {
                InterlockedIncrement64(&g_ZcStat[0]);
                InterlockedAdd64(&g_ZcStat[1], (t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart);
                InterlockedAdd64(&g_ZcStat[2], (t2.QuadPart - t1.QuadPart) * 1000000 / f.QuadPart);
                if (!copied) InterlockedIncrement64(&g_ZcStat[3]);
                const LONGLONG nowIt = static_cast<LONGLONG>(KeQueryInterruptTime());
                InterlockedAdd64(&g_ZcStat[4], (nowIt - j->BuiltAt) / 10);
                if (j->SubmittedAt) InterlockedAdd64(&g_ZcStat[6], (startIt - j->SubmittedAt) / 10);
            }
            /* Done: out of the FIFO, the barrier moves to the next job, the fence is reported. */
            const ULONG node = j->Node;
            const UINT64 token = j->SrcToken;
            VOID *hwqFenceCpuVa = j->HwqFenceCpuVa;
            const UINT64 hwqFenceId = j->HwqFenceId;
            KIRQL irql2;
            KeAcquireSpinLock(&g_ZcLock, &irql2);
            const bool droppedNow = dropped || (j->Node >= kWddmEngineNodeCount);
            g_ZcHead = (g_ZcHead + 1u) % kZcJobs;
            --g_ZcCount;
            if (!droppedNow && !hwqFenceCpuVa && node < kWddmEngineNodeCount) ZcSetBarrierLocked(node);
            InterlockedExchange(&j->State, 0);
            if (ZcAsync *z = token ? ZcAsyncFind(token, false) : nullptr) InterlockedDecrement(&z->Pending);
            KeReleaseSpinLock(&g_ZcLock, irql2);
            KeSetEvent(&g_ZcDone, IO_NO_INCREMENT, FALSE);
            if (hwqFenceCpuVa) {
                HwqAdvanceFenceCpuVa(hwqFenceCpuVa, hwqFenceId);
                if (a && !droppedNow && node < kWddmEngineNodeCount &&
                    InterlockedCompareExchange(&g_WddmInReset, 0, 0) == 0) {
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_2)
                    DXGKARGCB_NOTIFY_INTERRUPT_DATA notify = {};
                    notify.InterruptType = DXGK_INTERRUPT_MONITORED_FENCE_SIGNALED;
                    notify.MonitoredFenceSignaled.NodeOrdinal = node;
                    notify.MonitoredFenceSignaled.EngineOrdinal = 0u;
                    (void)WddmNotifyInterruptSync(a, notify);
#endif
                }
            } else if (a && !droppedNow && node < kWddmEngineNodeCount &&
                InterlockedCompareExchange(&g_WddmInReset, 0, 0) == 0) {
                DXGKARGCB_NOTIFY_INTERRUPT_DATA notify = {};
                notify.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
                notify.DmaCompleted.NodeOrdinal = node;
                (void)WddmNotifyInterruptSync(a, notify, nullptr, TRUE);
            }
            /* A preemption that waited for this node's zero-copy or VidSch queue (task 11 / #70). */
            if (!hwqFenceCpuVa && a && !droppedNow && node < kWddmEngineNodeCount &&
                InterlockedCompareExchange(&g_WddmInReset, 0, 0) == 0 &&
                InterlockedCompareExchange64(&g_ZcBarrier[node], 0, 0) == 0 &&
                InterlockedCompareExchange64(&g_VidSchBarrier[node], 0, 0) == 0) {
                ZcFlushPreempt(a, node);
            }
            const LONG64 n = InterlockedCompareExchange64(&g_ZcStat[0], 0, 0);
            if (n && (n & 255) == 0) {
                const LONG64 depthSum = InterlockedExchange64(&g_ZcStat[5], 0);
                SunxiGpuLog("SUNXI_KMD: zero-copy deferred presents: %lld, us each: GPU wait %lld, G2D %lld, built to done %lld, "
                            "submitted to started %lld; queue at submit %lld.%02lld; failed %lld; "
                            "GPU-written %lld, targets offered %lld, revoked %lld\n",
                            n, InterlockedExchange64(&g_ZcStat[1], 0) / 256, InterlockedExchange64(&g_ZcStat[2], 0) / 256,
                            InterlockedExchange64(&g_ZcStat[4], 0) / 256, InterlockedExchange64(&g_ZcStat[6], 0) / 256,
                            depthSum / 256, (depthSum % 256) * 100 / 256,
                            InterlockedCompareExchange64(&g_ZcStat[3], 0, 0),
                            InterlockedCompareExchange64(&g_GpuDstStat[0], 0, 0),
                            InterlockedCompareExchange64(&g_GpuDstStat[2], 0, 0),
                            InterlockedCompareExchange64(&g_GpuDstStat[1], 0, 0));
            }
        }
        if (InterlockedCompareExchange(&g_ZcStop, 0, 0)) break;
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/*
 * WddmPresent: a job for this blt, or false (copy now). Only for a source the
 * user-mode driver offered with a GPU sequence (an exported back buffer).
 */
bool ZcQueuePresent(Adapter *a, WddmAllocation *src, WddmAllocation *dst, const DXGKARG_PRESENT *p, ULONG *outJob)
{
    if (!g_SunxiZeroCopy || !a || !src || !dst || !src->ShareToken || !a->Gpu.Accel || !g_ShareInit) return false;
    if (!ZcEnsureWorker()) return false;
    ULONGLONG seq = 0u;
    ULONGLONG pubSeq = 0u;
    bool async = false, gpuWrote = false;
    UINT64 gpuTok = 0u;
    ExAcquireFastMutex(&g_ShareLock);
    if (ZcAsync *z = ZcAsyncFind(src->ShareToken, false)) {
        seq = z->WaitSeq;
        pubSeq = z->PublishSeq;
        async = z->On;
        z->LastDst = dst;   /* for SUNXI_WDDM_SHARE_ESC_GPUDST */
        z->LastSrcRect = p->SrcRect;
        z->LastDstRect = p->DstRect;
        /* The GPU drew into this very target, still on the pages it was offered with,
         * at the place this present puts the frame. */
        SIZE_T dstOff = 0u;
        const PMDL dstMdl = ZcDstMdl(dst, &dstOff);
        if (z->GpuWrote && z->GpuDstId && dst->GpuDstToken && dstMdl &&
            static_cast<ULONG>(dst->GpuDstToken) == z->GpuDstId && dst->GpuDstMdl == dstMdl &&
            dst->GpuDstOff == dstOff && RectEq(p->DstRect, z->GpuDstRect) &&
            ZcGpuDstRectOk(p->SrcRect, p->DstRect, src, dst)) {
            gpuWrote = true;
            gpuTok = dst->GpuDstToken;
        }
    }
    ExReleaseFastMutex(&g_ShareLock);
    if (!async) {
        /* If producer published asynchronously via pitch=3 (PublishSeq), ensure GPU finished before sync blt. */
        if (pubSeq) {
            ULONGLONG done = 0u;
            BOOLEAN signaled = FALSE;
            (void)SunxiGpuSubmitWaitFence(&a->Gpu, pubSeq, 250u, &done, &signaled);
        }
        return false;
    }
    /* The pages offered now: the back buffer moves to its other pages right after this present
     * (not needed when the GPU wrote the target: nothing reads the source later). */
    ULONGLONG sPhys = 0u, sBytes = 0u;
    ULONG sPin = 0u;
    if (!gpuWrote && !NT_SUCCESS(SunxiGpuBoPinExport(&a->Gpu.Mem, src->ShareToken, &sPhys, &sBytes, &sPin)))
        return false;
    KIRQL irql;
    KeAcquireSpinLock(&g_ZcLock, &irql);
    ULONG idx = kZcJobs;
    for (ULONG i = 0; i < kZcJobs; ++i) {
        if (g_ZcJobs[i].State == 0) {
            idx = i;
            break;
        }
    }
    if (idx < kZcJobs) {
        ZcJob &j = g_ZcJobs[idx];
        j.State = 1;
        j.A = a;
        j.Src = src;
        j.Dst = dst;
        j.SrcRect = p->SrcRect;
        j.DstRect = p->DstRect;
        /* Only what changed, when the application says so (Present1 dirty rectangles). */
        if (p->SubRectCnt > 0u && p->SubRectCnt <= kZcJobRects && p->pDstSubRects) {
            RtlCopyMemory(j.Rects, p->pDstSubRects, p->SubRectCnt * sizeof(RECT));
            j.RectCount = p->SubRectCnt;
        } else {
            j.Rects[0] = p->DstRect;
            j.RectCount = 1u;
        }
        j.SrcToken = src->ShareToken;
        j.WaitSeq = seq;
        j.Fence = 0u;
        j.Node = 0u;
        j.BuiltAt = static_cast<LONGLONG>(KeQueryInterruptTime());
        j.SubmittedAt = 0;
        j.SrcPin = sPin;
        j.SrcPhys = sPhys;
        j.SrcBytes = sBytes;
        j.GpuWrote = gpuWrote;
        j.GpuDstToken = gpuTok;
        j.Gdi = nullptr;
        j.GdiDst = 0ULL;
        j.HwqFenceCpuVa = nullptr;
        j.HwqFenceId = 0ULL;
        if (ZcAsync *z = ZcAsyncFind(src->ShareToken, false)) InterlockedIncrement(&z->Pending);
    }
    KeReleaseSpinLock(&g_ZcLock, irql);
    if (idx == kZcJobs) {
        if (sPin) SunxiGpuBoUnpin(&a->Gpu.Mem, sPin);
        return false;
    }
    *outJob = idx;
    return true;
}

/* A free deferred job carrying batch b (State 1, like a built present). PASSIVE_LEVEL. */
bool ZcQueueGdi(Adapter *a, GdiBatch *b, UINT64 dstBits, ULONG *outJob)
{
    if (!ZcEnsureWorker()) return false;
    const ULONGLONG until = KeQueryInterruptTime() + 2000ull * 10000ull;   /* 2 s */
    for (;;) {
        KIRQL irql;
        KeAcquireSpinLock(&g_ZcLock, &irql);
        ULONG idx = kZcJobs;
        for (ULONG i = 0; i < kZcJobs; ++i) {
            if (g_ZcJobs[i].State == 0) {
                idx = i;
                break;
            }
        }
        if (idx < kZcJobs) {
            ZcJob &j = g_ZcJobs[idx];
            RtlZeroMemory(&j, sizeof(j));
            j.State = 1;
            j.A = a;
            j.Gdi = b;
            j.GdiDst = dstBits;
            j.BuiltAt = static_cast<LONGLONG>(KeQueryInterruptTime());
        }
        KeReleaseSpinLock(&g_ZcLock, irql);
        if (idx < kZcJobs) {
            *outJob = idx;
            return true;
        }
        if (KeQueryInterruptTime() >= until) return false;
        KeClearEvent(&g_ZcDone);
        LARGE_INTEGER t;
        t.QuadPart = -10000LL;   /* 1 ms */
        KeWaitForSingleObject(&g_ZcDone, Executive, KernelMode, FALSE, &t);
    }
}

/* WddmSubmitCommand (up to DISPATCH_LEVEL): the job gets its fence and goes to the worker. */
bool ZcSubmit(ULONG job, ULONG node, ULONG fence, ULONG prevFence,
              VOID *hwqFenceCpuVa, UINT64 hwqFenceId)
{
    if (job >= kZcJobs || node >= kWddmEngineNodeCount) return false;
    KIRQL irql;
    KeAcquireSpinLock(&g_ZcLock, &irql);
    ZcJob &j = g_ZcJobs[job];
    bool ok = j.State == 1 && g_ZcCount < kZcJobs;
    if (ok) {
        j.State = 2;
        j.Node = node;
        j.Fence = fence;
        j.PrevFence = prevFence;
        j.HwqFenceCpuVa = hwqFenceCpuVa;
        j.HwqFenceId = hwqFenceId;
        j.SubmittedAt = static_cast<LONGLONG>(KeQueryInterruptTime());
        g_ZcFifo[(g_ZcHead + g_ZcCount) % kZcJobs] = job;
        ++g_ZcCount;
        InterlockedAdd64(&g_ZcStat[5], g_ZcCount);
        if (!hwqFenceCpuVa) ZcSetBarrierLocked(node);
    }
    KeReleaseSpinLock(&g_ZcLock, irql);
    if (ok) KeSetEvent(&g_ZcWork, IO_NO_INCREMENT, FALSE);
    return ok;
}

VOID ZcDropNode(ULONG node)
{
    KIRQL irql;
    KeAcquireSpinLock(&g_ZcLock, &irql);
    for (ULONG i = 0u; i < g_ZcCount; ++i) {
        ZcJob &j = g_ZcJobs[g_ZcFifo[(g_ZcHead + i) % kZcJobs]];
        if (node == ~0u || j.Node == node) {
            j.Node = kWddmEngineNodeCount;
            j.Fence = 0u;
        }
    }
    if (node == ~0u) {
        for (ULONG n = 0u; n < kWddmEngineNodeCount; ++n) {
            InterlockedExchange64(&g_ZcBarrier[n], 0LL);
        }
    } else if (node < kWddmEngineNodeCount) {
        ZcSetBarrierLocked(node);
    }
    KeReleaseSpinLock(&g_ZcLock, irql);
}

/* A built job that never reached the worker (no submit, a full queue): free it. Up to DISPATCH_LEVEL. */
VOID ZcDropJob(ULONG job)
{
    if (job >= kZcJobs) return;
    KIRQL irql;
    KeAcquireSpinLock(&g_ZcLock, &irql);
    ZcJob &j = g_ZcJobs[job];
    bool queued = false;
    if (j.State == 1 && g_ZcCount < kZcJobs) {
        /* The worker unpins its source (the memory manager's lock is not for
         * DISPATCH_LEVEL): queued without a node or a fence, no copy. */
        j.State = 2;
        j.Node = kWddmEngineNodeCount;
        j.Fence = 0u;
        g_ZcFifo[(g_ZcHead + g_ZcCount) % kZcJobs] = job;
        ++g_ZcCount;
        queued = true;
    }
    KeReleaseSpinLock(&g_ZcLock, irql);
    if (queued) KeSetEvent(&g_ZcWork, IO_NO_INCREMENT, FALSE);
    /* No ShareSetZcBlt here (a fast mutex, and this runs at DISPATCH_LEVEL). */
}

/* SUNXI_WDDM_SHARE_ESC_WAITCOPY: until no job from token is pending (or timeoutMs). PASSIVE_LEVEL. */
VOID ZcWaitCopies(UINT64 token, ULONG timeoutMs)
{
    if (InterlockedCompareExchange(&g_ZcInit, 0, 0) != 2) return;
    const ULONGLONG until = KeQueryInterruptTime() + static_cast<ULONGLONG>(timeoutMs) * 10000ull;
    for (;;) {
        LONG pending = 0;
        ExAcquireFastMutex(&g_ShareLock);
        if (const ZcAsync *z = ZcAsyncFind(token, false)) pending = z->Pending;
        ExReleaseFastMutex(&g_ShareLock);
        if (pending <= 0 || KeQueryInterruptTime() >= until) return;
        KeClearEvent(&g_ZcDone);
        LARGE_INTEGER t;
        t.QuadPart = -10000LL;   /* 1 ms, then look again */
        KeWaitForSingleObject(&g_ZcDone, Executive, KernelMode, FALSE, &t);
    }
}

/* Until no GDI batch that writes the surface is on its way (or timeoutMs): GDI's drawing is recorded when its
 * device context is flushed, but the worker runs it later, and a lock of the allocation does not wait for it.
 * PASSIVE_LEVEL. */
VOID ZcWaitGdi(UINT64 token, ULONG timeoutMs)
{
    const UINT64 bit = GdiTokenBit(token);
    if (!bit || InterlockedCompareExchange(&g_ZcInit, 0, 0) != 2) return;
    const ULONGLONG from = KeQueryInterruptTime(), until = from + static_cast<ULONGLONG>(timeoutMs) * 10000ull;
    bool waited = false;
    for (;;) {
        bool pending = false;
        KeClearEvent(&g_ZcDone);
        KIRQL irql;
        KeAcquireSpinLock(&g_ZcLock, &irql);
        for (ULONG i = 0; i < kZcJobs && !pending; ++i) pending = g_ZcJobs[i].State != 0 && (g_ZcJobs[i].GdiDst & bit) != 0;
        KeReleaseSpinLock(&g_ZcLock, irql);
        const ULONGLONG now = KeQueryInterruptTime();
        if (!pending || now >= until) {
            if (waited) {
                TraceLoggingWrite(SunxiTrace, "GdiWait", TraceLoggingUInt64(token, "Token"),
                    TraceLoggingInt64(static_cast<LONGLONG>(now - from) / 10, "WaitUs"), TraceLoggingBool(pending, "TimedOut"));
            }
            return;
        }
        waited = true;
        LARGE_INTEGER t;
        t.QuadPart = -10000LL;   /* 1 ms, then look again */
        KeWaitForSingleObject(&g_ZcDone, Executive, KernelMode, FALSE, &t);
    }
}

/* PASSIVE_LEVEL, device stop: the worker finishes the queue and leaves. */
VOID ZcStopWorker()
{
    if (InterlockedCompareExchange(&g_ZcInit, 3, 2) != 2) return;
    InterlockedExchange(&g_ZcStop, 1);
    KeSetEvent(&g_ZcWork, IO_NO_INCREMENT, FALSE);
    if (g_ZcThread) {
        KeWaitForSingleObject(g_ZcThread, Executive, KernelMode, FALSE, nullptr);
        ObDereferenceObject(g_ZcThread);
        g_ZcThread = nullptr;
    }
    /* Jobs built but never submitted still hold their source. */
    for (ULONG i = 0; i < kZcJobs; ++i) {
        ZcJob &j = g_ZcJobs[i];
        if (j.State && j.SrcPin && j.A) SunxiGpuBoUnpin(&j.A->Gpu.Mem, j.SrcPin);
        j.SrcPin = 0u;
    }
    KIRQL irql;
    KeAcquireSpinLock(&g_ZcLock, &irql);
    g_ZcCount = 0u;
    g_ZcHead = 0u;
    for (ULONG i = 0; i < kZcJobs; ++i) g_ZcJobs[i].State = 0;
    for (ULONG n = 0; n < kWddmEngineNodeCount; ++n) InterlockedExchange64(&g_ZcBarrier[n], 0LL);
    KeReleaseSpinLock(&g_ZcLock, irql);
    InterlockedExchange(&g_ZcInit, 0);
}

} // namespace sunxi_wddm
