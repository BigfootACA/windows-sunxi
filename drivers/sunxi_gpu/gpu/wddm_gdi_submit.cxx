/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "wddm_render_internal.hxx"

namespace sunxi_wddm {

volatile LONG g_LogSubmitBlt = 0;

NTSTATUS APIENTRY WddmPatch(HANDLE hAdapter, const DXGKARG_PATCH *p)
{
    DdiTimer ddiTimer(kDdiPatch);
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a || !p || !p->pDmaBuffer) return STATUS_SUCCESS;
    const auto *base = static_cast<const UCHAR *>(p->pDmaBuffer);
    SIZE_T off = p->DmaBufferSubmissionStartOffset;
    const SIZE_T end = min(static_cast<SIZE_T>(p->DmaBufferSubmissionEndOffset), static_cast<SIZE_T>(p->DmaBufferSize));
    while (off + sizeof(PresentBltCmd) <= end) {
        const auto *cmd = reinterpret_cast<const PresentBltCmd *>(base + off);
        static volatile LONG s_patchLog = 0;
        if (InterlockedIncrement(&s_patchLog) <= 16) {
            const ULONG sSeg = (p->pAllocationList && p->AllocationListSize > DXGK_PRESENT_SOURCE_INDEX)
                ? p->pAllocationList[DXGK_PRESENT_SOURCE_INDEX].SegmentId : 0u;
            const ULONG dSeg = (p->pAllocationList && p->AllocationListSize > DXGK_PRESENT_DESTINATION_INDEX)
                ? p->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX].SegmentId : 0u;
            SunxiGpuLog("SUNXI_KMD: WddmPatch magic=0x%08lx seg %lu->%lu allocs=%u\n",
                        cmd->Magic, sSeg, dSeg, p->AllocationListSize);
        }
        if (cmd->Magic != kPresentBltMagic || cmd->RectCount == 0u || cmd->RectCount > 64u) break;
        const SIZE_T len = sizeof(PresentBltCmd) + static_cast<SIZE_T>(cmd->RectCount) * sizeof(RECT);
        if (off + len > end) break;
        (void)PatchPresentBlt(a, p, cmd, reinterpret_cast<const RECT *>(cmd + 1));
        off += len;
    }
    return STATUS_SUCCESS;
}

/* The command buffer is the user-mode driver's memory: read it once, under SEH (no unwinding objects here). */
bool ReadTrackCmd(const VOID *src, SUNXI_GPU_TRACK_CMD *out)
{
    __try {
        RtlCopyMemory(out, src, sizeof(*out));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}

NTSTATUS APIENTRY WddmRender(HANDLE hContext, DXGKARG_RENDER *p)
{
    DdiTimer ddiTimer(kDdiRender);
    UNREFERENCED_PARAMETER(hContext);
    if (!p) return STATUS_INVALID_PARAMETER;
    if (p->pDmaBufferPrivateData && p->DmaBufferPrivateDataSize >= sizeof(ULONG)) {
        *static_cast<ULONG *>(p->pDmaBufferPrivateData) = 0u; /* no PresentBltPriv */
    }
    /*
     * A tracking packet (SUNXI_GPU_TRACK_CMD): the only command buffer the
     * user-mode driver sends here, the GPU jobs themselves go by escape. The
     * record goes into the DMA buffer too, so the packet is not empty.
     */
    static_assert(sizeof(TrackPriv) <= 64u, "fits DmaBufferPrivateDataSize");
    static_assert(sizeof(SUNXI_GPU_TRACK_CMD) == 16u, "user-mode layout");
    if (p->pCommand && p->CommandLength == sizeof(SUNXI_GPU_TRACK_CMD) &&
        p->pDmaBufferPrivateData && p->DmaBufferPrivateDataSize >= sizeof(TrackPriv) &&
        p->pDmaBuffer && p->DmaSize >= sizeof(SUNXI_GPU_TRACK_CMD)) {
        SUNXI_GPU_TRACK_CMD cmd = {};
        if (ReadTrackCmd(p->pCommand, &cmd) && cmd.magic == SUNXI_GPU_TRACK_MAGIC) {
            auto *tp = static_cast<TrackPriv *>(p->pDmaBufferPrivateData);
            tp->Magic = kTrackPrivMagic;
            tp->Flags = cmd.flags;
            tp->GpuSeq = cmd.gpu_seq;
            RtlCopyMemory(p->pDmaBuffer, &cmd, sizeof(cmd));
            p->pDmaBuffer = static_cast<UCHAR *>(p->pDmaBuffer) + sizeof(cmd);
        }
    }
    /* Pass command stream through cleanly; PowerVR UMD submits via Escape or DMA buffer. */
    p->pCommand = static_cast<UCHAR *>(const_cast<VOID *>(p->pCommand)) + p->CommandLength;
    return STATUS_SUCCESS;
}

/* DXGK_CREATECONTEXTFLAGS::VirtualAddressing, kept in WddmContext::Flags. */
constexpr ULONG kCtxFlagVirtualAddressing = 0x4u;

NTSTATUS APIENTRY WddmPresent(HANDLE hContext, DXGKARG_PRESENT *p)
{
    DdiTimer ddiTimer(kDdiPresent);
    auto *ctx = static_cast<WddmContext *>(hContext);
    if (!ctx || !ctx->Device || !ctx->Device->Owner || !p) return STATUS_INVALID_PARAMETER;
    Adapter *a = ctx->Device->Owner;
    if (p->pDmaBufferPrivateData && p->DmaBufferPrivateDataSize >= sizeof(ULONG)) {
        *static_cast<ULONG *>(p->pDmaBufferPrivateData) = 0u; /* set below for a blt */
    }
    InterlockedIncrement(p->Flags.Flip ? &g_StatPresentFlip : p->Flags.Blt ? &g_StatPresentBlt : &g_StatPresentOther);

    SIZE_T copiedBytes = 0u;
    ULONG srcSeg = 0u, dstSeg = 0u;
    bool zcQueued = false;   /* a deferred zero-copy job does this blt (ZcQueuePresent) */
    struct {
        HANDLE SrcHandle, DstHandle;
        const void *SrcAlloc, *DstAlloc, *SrcBase, *DstBase;
        ULONGLONG SrcPhys, DstPhys;
        SIZE_T SrcBytes, DstBytes;
        ULONG SrcW, SrcH, SrcPitch, DstW, DstH, DstPitch;
        ULONG ViaShare, SrcFmt, DstFmt;
        UINT64 SrcToken, DstToken;
    } diag = {};

    if (p->pAllocationList) {
        /*
         * A context with GPU virtual addressing gets DXGK_PRESENTALLOCATIONINFO
         * entries (32 bytes) in the same union, not DXGK_ALLOCATIONLIST (24):
         * read as the latter, no surface was recognised and no blt was done.
         */
        struct PresentEntry {
            HANDLE hDeviceSpecificAllocation;
            PHYSICAL_ADDRESS PhysicalAddress;
            ULONG SegmentId;
        } srcEnt = {}, dstEnt = {};
        const bool virt = (ctx->Flags & kCtxFlagVirtualAddressing) != 0u;
        auto entry = [p, virt](ULONG i, PresentEntry *e) {
            if (virt) {
                const DXGK_PRESENTALLOCATIONINFO &n = p->pAllocationInfo[i];
                e->hDeviceSpecificAllocation = n.hDeviceSpecificAllocation;
                e->PhysicalAddress = n.PhysicalAddress;
                e->SegmentId = n.SegmentId;
            } else {
                const DXGK_ALLOCATIONLIST &n = p->pAllocationList[i];
                e->hDeviceSpecificAllocation = n.hDeviceSpecificAllocation;
                e->PhysicalAddress = n.PhysicalAddress;
                e->SegmentId = n.SegmentId;
            }
        };
        entry(DXGK_PRESENT_SOURCE_INDEX, &srcEnt);
        entry(DXGK_PRESENT_DESTINATION_INDEX, &dstEnt);
        srcSeg = srcEnt.SegmentId;
        dstSeg = dstEnt.SegmentId;

        auto *srcAlloc = AsValidWddmAlloc(srcEnt.hDeviceSpecificAllocation);
        auto *dstAlloc = AsValidWddmAlloc(dstEnt.hDeviceSpecificAllocation);
        diag.SrcHandle = srcEnt.hDeviceSpecificAllocation;
        diag.DstHandle = dstEnt.hDeviceSpecificAllocation;
        diag.SrcAlloc = srcAlloc;
        diag.DstAlloc = dstAlloc;
        diag.SrcPhys = static_cast<ULONGLONG>(srcEnt.PhysicalAddress.QuadPart);
        diag.DstPhys = static_cast<ULONGLONG>(dstEnt.PhysicalAddress.QuadPart);
        if (srcAlloc) {
            diag.SrcToken = srcAlloc->ShareToken;
            diag.SrcFmt = static_cast<ULONG>(srcAlloc->Format);
            diag.SrcW = srcAlloc->Width;
            diag.SrcH = srcAlloc->Height;
        }
        if (dstAlloc) {
            diag.DstToken = dstAlloc->ShareToken;
            diag.DstFmt = static_cast<ULONG>(dstAlloc->Format);
            diag.DstW = dstAlloc->Width;
            diag.DstH = dstAlloc->Height;
        }

        if (p->Flags.Blt && srcAlloc && dstAlloc) {
            ULONG rectCnt = (p->SubRectCnt > 0u && p->pDstSubRects) ? p->SubRectCnt : 1u;
            const RECT *rects = (p->SubRectCnt > 0u && p->pDstSubRects) ? p->pDstSubRects : &p->DstRect;
            auto *dma = static_cast<UCHAR *>(p->pDmaBuffer);
            const SIZE_T room = dma ? static_cast<SIZE_T>(p->DmaSize) : 0u;
            if (rectCnt > 64u || sizeof(PresentBltCmd) + rectCnt * sizeof(RECT) > room) {
                rectCnt = 1u;
                rects = &p->DstRect;
            }
            const SIZE_T need = sizeof(PresentBltCmd) + rectCnt * sizeof(RECT);
            if (need > room) return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
            auto *cmd = reinterpret_cast<PresentBltCmd *>(dma);
            cmd->Magic = kPresentBltMagic;
            cmd->RectCount = rectCnt;
            cmd->SrcRect = p->SrcRect;
            cmd->DstRect = p->DstRect;
            cmd->SrcAddr = 0u;
            cmd->DstAddr = 0u;
            RtlCopyMemory(cmd + 1, rects, rectCnt * sizeof(RECT));
            /* Pipelined: the G2D does it once the GPU is done, the fence waits for it. */
            ULONG zcJob = 0u;
            if (p->pDmaBufferPrivateData && p->DmaBufferPrivateDataSize >= sizeof(ZcPresentPriv) &&
                ZcQueuePresent(a, srcAlloc, dstAlloc, p, &zcJob)) {
                cmd->Magic = kPresentZcMagic;   /* WddmPatch must not copy it with the CPU */
                auto *zp = static_cast<ZcPresentPriv *>(p->pDmaBufferPrivateData);
                zp->Magic = kZcPrivMagic;
                zp->Job = zcJob;
                zcQueued = true;
            }
            if (!virt && p->pPatchLocationListOut && p->PatchLocationListOutSize >= 2u) {
                /* Offsets relative to this present's start in the DMA buffer:
                 * blt presents get their own DMA buffer from DXGKRNL. */
                D3DDDI_PATCHLOCATIONLIST *pl = p->pPatchLocationListOut;
                RtlZeroMemory(pl, 2u * sizeof(*pl));
                pl[0].AllocationIndex = DXGK_PRESENT_SOURCE_INDEX;
                pl[0].SlotId = 0u;
                pl[0].PatchOffset = static_cast<UINT>(FIELD_OFFSET(PresentBltCmd, SrcAddr));
                pl[1].AllocationIndex = DXGK_PRESENT_DESTINATION_INDEX;
                pl[1].SlotId = 1u;
                pl[1].PatchOffset = static_cast<UINT>(FIELD_OFFSET(PresentBltCmd, DstAddr));
                p->pPatchLocationListOut = pl + 2;
            }
            p->pDmaBuffer = dma + need;
            /*
             * The copy itself happens in WddmPatch (PASSIVE_LEVEL, allocations
             * resident thanks to the patch locations above). WddmSubmitCommand
             * still honours a PresentBltPriv record, but none is queued:
             * copying again at DISPATCH_LEVEL doubled the per-frame cost.
             */
        }

        if (p->Flags.Blt && srcAlloc && dstAlloc) {
            /*
             * Queued above for WddmPatch. DXGKRNL calls Patch only when an
             * allocation was not resident (or moved) at build time; with
             * WDDM 2.x residency (UMD MakeResident) both are usually resident
             * already and Patch never runs, so copy now. The UMD wrote the
             * back buffer through pfnLockCb before pfnPresentCb.
             */
            diag.ViaShare = 2u;
            if (zcQueued) {
                diag.ViaShare = 8u;   /* deferred G2D job */
                copiedBytes = static_cast<SIZE_T>(dstAlloc->Width) * dstAlloc->Height * 4u;
                /* The producer may skip the store (the worker takes it back if the copy fails). */
                ShareSetZcBlt(srcAlloc->ShareToken, true);
            } else {
                const ULONG zcCnt = (p->SubRectCnt > 0u && p->pDstSubRects) ? p->SubRectCnt : 1u;
                const RECT *zcRects = (p->SubRectCnt > 0u && p->pDstSubRects) ? p->pDstSubRects : &p->DstRect;
                SIZE_T zcVaBytes = 0u;
                UCHAR *zcVa = (dstEnt.SegmentId != 0u || dstAlloc->ApertureMdl || dstAlloc->PteVa)
                    ? ResolveAllocPtr(a, dstAlloc, dstEnt.SegmentId,
                                      static_cast<ULONGLONG>(dstEnt.PhysicalAddress.QuadPart), &zcVaBytes)
                    : nullptr;
                bool zcAperture = false;
                copiedBytes = ZeroCopyPresentBlt(a, srcAlloc, dstAlloc, p->SrcRect, p->DstRect, zcRects, zcCnt,
                                                 zcVa, zcVaBytes, &zcAperture);
                if (copiedBytes) diag.ViaShare = zcAperture ? 7u : 6u; /* G2D: into the aperture pages / BO to BO */
                /* Readers of a DXGKRNL surface look at the allocation: as after a CPU copy. */
                if (copiedBytes && zcAperture) ShareMarkAllocNewer(dstAlloc);
                /* Tells the producer whether it may skip the store (or must go back to it). */
                ShareSetZcBlt(srcAlloc->ShareToken, copiedBytes != 0u);
            }
            if (!copiedBytes && (dstEnt.SegmentId != 0u || dstAlloc->ApertureMdl || dstAlloc->PteVa) &&
                dstAlloc->Width && dstAlloc->Height) {
                SIZE_T sB = 0u, dB = 0u;
                UCHAR *d = ResolveAllocPtr(a, dstAlloc, dstEnt.SegmentId,
                    static_cast<ULONGLONG>(dstEnt.PhysicalAddress.QuadPart), &dB);
                const ULONG rectCnt = (p->SubRectCnt > 0u && p->pDstSubRects) ? p->SubRectCnt : 1u;
                const RECT *rects = (p->SubRectCnt > 0u && p->pDstSubRects) ? p->pDstSubRects : &p->DstRect;
                const SIZE_T dPitch = dstAlloc->Pitch ? dstAlloc->Pitch : dstAlloc->Width * 4u;
                /* A published source: from the share store (see BltFromShareStore). */
                if (d) {
                    copiedBytes = BltFromShareStore(srcAlloc, false, d, dB, dPitch, dstAlloc,
                                                    p->SrcRect, p->DstRect, rects, rectCnt);
                }
                if (copiedBytes) {
                    diag.ViaShare = 4u; /* copied at present time, from the share store */
                } else if (d && (srcEnt.SegmentId != 0u || srcAlloc->ApertureMdl || srcAlloc->PteVa) &&
                           srcAlloc->Width && srcAlloc->Height) {
                    const UCHAR *s = ResolveAllocPtr(a, srcAlloc, srcEnt.SegmentId,
                        static_cast<ULONGLONG>(srcEnt.PhysicalAddress.QuadPart), &sB);
                    if (s) {
                        copiedBytes = BltRects(s, sB, srcAlloc->Pitch ? srcAlloc->Pitch : srcAlloc->Width * 4u,
                                               static_cast<LONG>(srcAlloc->Width), static_cast<LONG>(srcAlloc->Height),
                                               d, dB, dPitch,
                                               static_cast<LONG>(dstAlloc->Width), static_cast<LONG>(dstAlloc->Height),
                                               p->SrcRect, p->DstRect, rects, rectCnt,
                                               IsRgbaOrder(srcAlloc->Format) != IsRgbaOrder(dstAlloc->Format));
                        diag.ViaShare = 3u; /* copied at present time */
                    }
                }
                if (d && diag.ViaShare != 2u) {
                    KeMemoryBarrier();
                    if (copiedBytes) ShareMarkAllocNewer(dstAlloc);
                }
            }
        } else if (p->Flags.Blt && srcAlloc && dstAlloc) {
            SIZE_T srcBytes = 0u, dstBytes = 0u;
            const UCHAR *srcBase = ResolveAllocPtr(
                a, srcAlloc, srcEnt.SegmentId, static_cast<ULONGLONG>(srcEnt.PhysicalAddress.QuadPart), &srcBytes);
            UCHAR *dstBase = ResolveAllocPtr(
                a, dstAlloc, dstEnt.SegmentId, static_cast<ULONGLONG>(dstEnt.PhysicalAddress.QuadPart), &dstBytes);
            diag.SrcBase = srcBase;
            diag.DstBase = dstBase;
            diag.SrcBytes = srcBytes;
            diag.DstBytes = dstBytes;
            diag.SrcW = srcAlloc->Width;
            diag.SrcH = srcAlloc->Height;
            diag.SrcPitch = srcAlloc->Pitch;
            diag.DstW = dstAlloc->Width;
            diag.DstH = dstAlloc->Height;
            diag.DstPitch = dstAlloc->Pitch;

            const ULONG srcW = srcAlloc->Width;
            const ULONG srcH = srcAlloc->Height;
            const ULONG srcPitch = srcAlloc->Pitch ? srcAlloc->Pitch : (srcW * 4u);
            const ULONG dstW = dstAlloc->Width;
            const ULONG dstH = dstAlloc->Height;
            const ULONG dstPitch = dstAlloc->Pitch ? dstAlloc->Pitch : (dstW * 4u);

            if (srcBase && dstBase && srcW > 0u && srcH > 0u && dstW > 0u && dstH > 0u) {
                const UINT rectCnt = (p->SubRectCnt > 0u && p->pDstSubRects) ? p->SubRectCnt : 1u;
                const RECT *rects = (p->SubRectCnt > 0u && p->pDstSubRects) ? p->pDstSubRects : &p->DstRect;
                const LONG dx = p->SrcRect.left - p->DstRect.left;
                const LONG dy = p->SrcRect.top - p->DstRect.top;

                for (UINT r = 0u; r < rectCnt; ++r) {
                    LONG dl = rects[r].left;
                    LONG dt = rects[r].top;
                    LONG dr = rects[r].right;
                    LONG db = rects[r].bottom;
                    if (dl < 0) dl = 0;
                    if (dt < 0) dt = 0;
                    if (dr > static_cast<LONG>(dstW)) dr = static_cast<LONG>(dstW);
                    if (db > static_cast<LONG>(dstH)) db = static_cast<LONG>(dstH);
                    if (dl >= dr || dt >= db) continue;

                    LONG sl = dl + dx;
                    LONG st = dt + dy;
                    if (sl < 0) { dl -= sl; sl = 0; }
                    if (st < 0) { dt -= st; st = 0; }
                    if (sl + (dr - dl) > static_cast<LONG>(srcW)) dr = dl + (static_cast<LONG>(srcW) - sl);
                    if (st + (db - dt) > static_cast<LONG>(srcH)) db = dt + (static_cast<LONG>(srcH) - st);
                    if (dl >= dr || dt >= db) continue;

                    const SIZE_T rowBytes = static_cast<SIZE_T>(dr - dl) * 4u;
                    for (LONG y = 0; y < (db - dt); ++y) {
                        const SIZE_T sOff = static_cast<SIZE_T>(st + y) * srcPitch + static_cast<SIZE_T>(sl) * 4u;
                        const SIZE_T dOff = static_cast<SIZE_T>(dt + y) * dstPitch + static_cast<SIZE_T>(dl) * 4u;
                        if (sOff + rowBytes <= srcBytes && dOff + rowBytes <= dstBytes) {
                            RtlCopyMemory(dstBase + dOff, srcBase + sOff, rowBytes);
                            copiedBytes += rowBytes;
                        }
                    }
                }
                KeMemoryBarrier();
            }
        } else if (p->Flags.ColorFill && dstAlloc) {
            SIZE_T dstBytes = 0u;
            UCHAR *dstBase = ResolveAllocPtr(
                a, dstAlloc, dstEnt.SegmentId, static_cast<ULONGLONG>(dstEnt.PhysicalAddress.QuadPart), &dstBytes);
            const ULONG dstW = dstAlloc->Width;
            const ULONG dstH = dstAlloc->Height;
            const ULONG dstPitch = dstAlloc->Pitch ? dstAlloc->Pitch : (dstW * 4u);
            if (dstBase && dstW > 0u && dstH > 0u) {
                const UINT rectCnt = (p->SubRectCnt > 0u && p->pDstSubRects) ? p->SubRectCnt : 1u;
                const RECT *rects = (p->SubRectCnt > 0u && p->pDstSubRects) ? p->pDstSubRects : &p->DstRect;
                for (UINT r = 0u; r < rectCnt; ++r) {
                    LONG dl = (rects[r].left < 0) ? 0 : rects[r].left;
                    LONG dt = (rects[r].top < 0) ? 0 : rects[r].top;
                    LONG dr = (rects[r].right > static_cast<LONG>(dstW)) ? static_cast<LONG>(dstW) : rects[r].right;
                    LONG db = (rects[r].bottom > static_cast<LONG>(dstH)) ? static_cast<LONG>(dstH) : rects[r].bottom;
                    if (dl >= dr || dt >= db) continue;
                    const SIZE_T rowBytes = static_cast<SIZE_T>(dr - dl) * 4u;
                    for (LONG y = dt; y < db; ++y) {
                        const SIZE_T dOff = static_cast<SIZE_T>(y) * dstPitch + static_cast<SIZE_T>(dl) * 4u;
                        if (dOff + rowBytes <= dstBytes) {
                            auto *px = reinterpret_cast<ULONG *>(dstBase + dOff);
                            for (LONG x = 0; x < (dr - dl); ++x) px[x] = p->Color;
                            copiedBytes += rowBytes;
                        }
                    }
                }
                KeMemoryBarrier();
                if (copiedBytes) ShareMarkAllocNewer(dstAlloc);
            }
        }
    }

    /* Blt-model swapchains (DXGI_SWAP_EFFECT_DISCARD/SEQUENTIAL) present through here. */
    if (p->Flags.Blt) {
        static volatile LONG s_bltLog = 0, s_bltFail = 0;
        const bool failed = copiedBytes == 0u;
        /* Also the first present of every new (source, destination, path) pair:
         * which chain a frame takes (app -> staging -> shadow -> primary). */
        static volatile LONG64 s_pairs[32];
        static volatile LONG s_pairCount = 0;
        const LONG64 pair = static_cast<LONG64>(
            (diag.SrcToken * 0x9E3779B97F4A7C15ull) ^ (diag.DstToken * 0xC2B2AE3D27D4EB4Full) ^
            (static_cast<ULONGLONG>(diag.ViaShare) << 56) ^ static_cast<ULONGLONG>(p->Flags.Value)) | 1;
        bool newPair = true;
        for (LONG i = 0; i < s_pairCount && i < 32; ++i) {
            if (s_pairs[i] == pair) newPair = false;
        }
        if (newPair) {
            const LONG slot = InterlockedIncrement(&s_pairCount) - 1;
            if (slot < 32) s_pairs[slot] = pair;
            else newPair = false;
        }
        if (newPair || InterlockedIncrement(&s_bltLog) <= 16 || (failed && InterlockedIncrement(&s_bltFail) <= 32)) {
            SunxiGpuLog(
                "SUNXI_KMD: PresentBlt flags=0x%x share=%lu token 0x%llx->0x%llx fmt %lu->%lu seg %lu->%lu alloc %p->%p phys 0x%llx->0x%llx "
                "base %p->%p bytes %Iu->%Iu src %lux%lu/%lu dst %lux%lu/%lu srcR %ld,%ld,%ld,%ld dstR %ld,%ld,%ld,%ld subrects %u copied %Iu\n",
                p->Flags.Value, diag.ViaShare, diag.SrcToken, diag.DstToken, diag.SrcFmt, diag.DstFmt, srcSeg, dstSeg,
                diag.SrcAlloc, diag.DstAlloc, diag.SrcPhys, diag.DstPhys, diag.SrcBase, diag.DstBase,
                diag.SrcBytes, diag.DstBytes, diag.SrcW, diag.SrcH, diag.SrcPitch, diag.DstW, diag.DstH, diag.DstPitch,
                p->SrcRect.left, p->SrcRect.top, p->SrcRect.right, p->SrcRect.bottom,
                p->DstRect.left, p->DstRect.top, p->DstRect.right, p->DstRect.bottom,
                p->SubRectCnt, copiedBytes);
        }
        /*
         * Every blt present (cheap when no ETW session listens): which
         * allocation received which dirty area. Stale regions in the RDP view
         * while DWM's own picture is right: does the destination rotate
         * between several IddCx buffers that each get only this frame's rects?
         */
        RECT u = p->DstRect;
        if (p->SubRectCnt > 0u && p->pDstSubRects) {
            u = p->pDstSubRects[0];
            for (UINT r = 1u; r < p->SubRectCnt; ++r) {
                const RECT &q = p->pDstSubRects[r];
                if (q.left < u.left) u.left = q.left;
                if (q.top < u.top) u.top = q.top;
                if (q.right > u.right) u.right = q.right;
                if (q.bottom > u.bottom) u.bottom = q.bottom;
            }
        }
        TraceLoggingWrite(SunxiTrace, "WddmPresentBlt",
            TraceLoggingPointer(diag.SrcAlloc, "Src"),
            TraceLoggingPointer(diag.DstAlloc, "Dst"),
            TraceLoggingUInt32(diag.DstW, "DstW"),
            TraceLoggingUInt32(diag.DstH, "DstH"),
            TraceLoggingUInt32(p->SubRectCnt, "SubRects"),
            TraceLoggingInt32(u.left, "UL"), TraceLoggingInt32(u.top, "UT"),
            TraceLoggingInt32(u.right, "UR"), TraceLoggingInt32(u.bottom, "UB"),
            TraceLoggingUInt32(diag.ViaShare, "Via"),
            TraceLoggingUInt64(copiedBytes, "Copied"));
    }

    if (InterlockedIncrement(&g_LogPresentCount) <= 16) {
        TraceLoggingWrite(SunxiTrace, "WddmPresent",
            TraceLoggingHexUInt32(p->Flags.Value, "Flags"),
            TraceLoggingUInt32(srcSeg, "SrcSeg"),
            TraceLoggingUInt32(dstSeg, "DstSeg"),
            TraceLoggingUInt32(p->SubRectCnt, "SubRects"),
            TraceLoggingUInt64(copiedBytes, "CopiedBytes"));
    }
    return STATUS_SUCCESS;
}

VOID WddmRunPresentBlt(Adapter *a, PVOID privData, UINT privBytes)
{
    if (!privData || privBytes < sizeof(PresentBltPriv)) return;
    auto *pd = static_cast<PresentBltPriv *>(privData);
    if (pd->Magic != kPresentBltMagic) return;
    pd->Magic = 0u;
    WddmAllocation *src = AsValidWddmAlloc(pd->Src);
    WddmAllocation *dst = AsValidWddmAlloc(pd->Dst);
    SIZE_T copied = 0u, sBytes = 0u, dBytes = 0u;
    const UCHAR *s = nullptr;
    UCHAR *d = nullptr;
    if (src && dst && src->Width && src->Height && dst->Width && dst->Height) {
        s = ResolveAllocPtr(a, src, src->SegmentId, static_cast<ULONGLONG>(src->SegmentAddr.QuadPart), &sBytes);
        d = ResolveAllocPtr(a, dst, dst->SegmentId, static_cast<ULONGLONG>(dst->SegmentAddr.QuadPart), &dBytes);
        if (s && d) {
            const RECT one = pd->DstRect;
            copied = BltRects(s, sBytes, src->Pitch ? src->Pitch : src->Width * 4u,
                              static_cast<LONG>(src->Width), static_cast<LONG>(src->Height),
                              d, dBytes, dst->Pitch ? dst->Pitch : dst->Width * 4u,
                              static_cast<LONG>(dst->Width), static_cast<LONG>(dst->Height),
                              pd->SrcRect, pd->DstRect, &one, 1u,
                              IsRgbaOrder(src->Format) != IsRgbaOrder(dst->Format));
            KeMemoryBarrier();
        }
    }
    static volatile LONG s_fail = 0;
    if (InterlockedIncrement(&g_LogSubmitBlt) <= 16 || (!copied && InterlockedIncrement(&s_fail) <= 32)) {
        SunxiGpuLog(
            "SUNXI_KMD: SubmitBlt irql=%u src %p seg %lu mdl %p -> %p/%Iu dst %p seg %lu mdl %p -> %p/%Iu %lux%lu->%lux%lu fmt %lu->%lu copied %Iu\n",
            static_cast<ULONG>(KeGetCurrentIrql()),
            src, src ? src->SegmentId : 0u, src ? src->ApertureMdl : nullptr, s, sBytes,
            dst, dst ? dst->SegmentId : 0u, dst ? dst->ApertureMdl : nullptr, d, dBytes,
            src ? src->Width : 0u, src ? src->Height : 0u, dst ? dst->Width : 0u, dst ? dst->Height : 0u,
            src ? static_cast<ULONG>(src->Format) : 0u, dst ? static_cast<ULONG>(dst->Format) : 0u, copied);
    }
}

NTSTATUS APIENTRY WddmSubmitCommand(HANDLE hAdapter, const DXGKARG_SUBMITCOMMAND *p)
{
    DdiTimer ddiTimer(kDdiSubmit);
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a || !p) return STATUS_INVALID_PARAMETER;

    const ULONG node = p->NodeOrdinal;
    const ULONG prevSub = (node < kWddmEngineNodeCount)
        ? static_cast<ULONG>(InterlockedCompareExchange(&a->NodeLastSubmitted[node], 0, 0))
        : 0u;

    /* A deferred zero-copy present: the worker reports its fence once the G2D is done. */
    if (p->pDmaBufferPrivateData && p->DmaBufferPrivateDataSize >= sizeof(ZcPresentPriv)) {
        auto *zp = static_cast<ZcPresentPriv *>(p->pDmaBufferPrivateData);
        if (zp->Magic == kZcPrivMagic) {
            zp->Magic = 0u;
            if (!ZcSubmit(zp->Job, node, p->SubmissionFenceId, prevSub)) ZcDropJob(zp->Job);
        }
    }

    /* Blt-model present queued by WddmPresent: both allocations are resident now. */
    WddmRunPresentBlt(a, p->pDmaBufferPrivateData, p->DmaBufferPrivateDataSize);

    /*
     * A tracking packet: held until its GPU job completes (TrackAdvance), before
     * the fence becomes the node's last submitted one. The notification below
     * then reports only what was before it (g_TrackBarrier).
     */
    if (p->pDmaBufferPrivateData && p->DmaBufferPrivateDataSize >= sizeof(TrackPriv)) {
        const auto *tp = static_cast<const TrackPriv *>(p->pDmaBufferPrivateData);
        if (tp->Magic == kTrackPrivMagic) (void)TrackHold(a, node, p->SubmissionFenceId, tp->Flags, tp->GpuSeq, prevSub);
    }

    if (node < kWddmEngineNodeCount) {
        InterlockedIncrement(&g_WddmNodeSubmitCount[node]);
    }

    /* Complete submission fence at DIRQL through DXGKRNL interrupt notification path. */
    DXGKARGCB_NOTIFY_INTERRUPT_DATA notify = {};
    notify.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
    notify.DmaCompleted.SubmissionFenceId = p->SubmissionFenceId;
    notify.DmaCompleted.NodeOrdinal = p->NodeOrdinal;
    notify.DmaCompleted.EngineOrdinal = p->EngineOrdinal;
    ULONG reported = 0u;
    const BOOLEAN ok = WddmNotifyInterruptSync(a, notify, &reported, FALSE, TRUE);
    WddmStartFenceTimer(a);

    RecordWddmTrace(0u, node, p->EngineOrdinal, p->SubmissionFenceId, reported, p->Flags.Value);
    const LONG logIdx = InterlockedIncrement(&g_LogSubmitCount);
    if (logIdx <= 12 || !ok) {
        SunxiGpuLog(
            "SUNXI_KMD: Submit #%ld node=%lu eng=%lu fence=%lu reported=%lu flags=0x%lx ok=%u\n",
            logIdx, node, p->EngineOrdinal, p->SubmissionFenceId, reported, p->Flags.Value, ok ? 1u : 0u);
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmSubmitCommandVirtual(HANDLE hAdapter, const DXGKARG_SUBMITCOMMANDVIRTUAL *p)
{
    DdiTimer ddiTimer(kDdiSubmit);
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a || !p) return STATUS_INVALID_PARAMETER;

    const ULONG node = p->NodeOrdinal;
    const ULONG prevSub = (node < kWddmEngineNodeCount)
        ? static_cast<ULONG>(InterlockedCompareExchange(&a->NodeLastSubmitted[node], 0, 0))
        : 0u;
    TraceLoggingWrite(SunxiTrace, "SubmitVirtualPriv",
        TraceLoggingPointer(p->hContext, "Context"), TraceLoggingUInt32(node, "Node"),
        TraceLoggingUInt32(p->SubmissionFenceId, "Fence"), TraceLoggingUInt32(p->DmaBufferSize, "DmaBytes"),
        TraceLoggingPointer(p->pDmaBufferPrivateData, "Priv"), TraceLoggingUInt32(p->DmaBufferPrivateDataSize, "PrivBytes"),
        TraceLoggingUInt32(p->DmaBufferUmdPrivateDataSize, "UmdBytes"),
        TraceLoggingHexUInt32(p->pDmaBufferPrivateData && p->DmaBufferPrivateDataSize >= sizeof(ULONG)
                                  ? *static_cast<const ULONG *>(p->pDmaBufferPrivateData) : 0u, "Magic"));

    if (p->pDmaBufferPrivateData && p->DmaBufferPrivateDataSize >= sizeof(ZcPresentPriv)) {
        auto *zp = static_cast<ZcPresentPriv *>(p->pDmaBufferPrivateData);
        if (zp->Magic == kZcPrivMagic) {
            zp->Magic = 0u;
            if (!ZcSubmit(zp->Job, node, p->SubmissionFenceId, prevSub)) ZcDropJob(zp->Job);
        }
    }

    WddmRunPresentBlt(a, p->pDmaBufferPrivateData, p->DmaBufferPrivateDataSize);

    if (p->pDmaBufferPrivateData && p->DmaBufferPrivateDataSize >= sizeof(TrackPriv)) {
        const auto *tp = static_cast<const TrackPriv *>(p->pDmaBufferPrivateData);
        if (tp->Magic == kTrackPrivMagic) (void)TrackHold(a, node, p->SubmissionFenceId, tp->Flags, tp->GpuSeq, prevSub);
    }

    /* WDDM native VidSch submission (#70): enqueue PowerVR job onto PASSIVE_LEVEL worker. */
    if (!p->Flags.NullRendering && p->hContext && p->pDmaBufferPrivateData) {
        const ULONG umdBytes = (p->DmaBufferUmdPrivateDataSize > 0u &&
                                p->DmaBufferUmdPrivateDataSize <= p->DmaBufferPrivateDataSize)
            ? p->DmaBufferUmdPrivateDataSize
            : p->DmaBufferPrivateDataSize;
        if (umdBytes >= sizeof(SUNXI_WDDM_VIDSCH_PRIV)) {
            const auto *ctx = static_cast<const WddmContext *>(p->hContext);
            auto *vp = static_cast<SUNXI_WDDM_VIDSCH_PRIV *>(p->pDmaBufferPrivateData);
            if (ctx->Magic == kWddmCtxMagic && ctx->IsVidSchSubmit &&
                vp->magic == SUNXI_WDDM_VIDSCH_PRIV_MAGIC &&
                vp->total_bytes >= sizeof(SUNXI_WDDM_VIDSCH_PRIV) &&
                vp->total_bytes <= umdBytes &&
                vp->total_bytes <= SUNXI_WDDM_VIDSCH_PRIV_MAX) {
                /* Consume once before enqueue: if VidSch preempts & resubmits this DMA buffer,
                 * never submit a duplicate PowerVR job (matches ZcPresentPriv / PresentBltPriv). */
                if (VidSchEnqueue(a, ctx->OwnerPid, node, p->SubmissionFenceId, prevSub, vp, vp->total_bytes)) {
                    vp->magic = 0u;
                }
            }
        }
    }

    if (node < kWddmEngineNodeCount) {
        InterlockedIncrement(&g_WddmNodeSubmitCount[node]);
    }

    DXGKARGCB_NOTIFY_INTERRUPT_DATA notify = {};
    notify.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
    notify.DmaCompleted.SubmissionFenceId = p->SubmissionFenceId;
    notify.DmaCompleted.NodeOrdinal = p->NodeOrdinal;
    notify.DmaCompleted.EngineOrdinal = p->EngineOrdinal;
    ULONG reported = 0u;
    const BOOLEAN ok = WddmNotifyInterruptSync(a, notify, &reported, FALSE, TRUE);
    WddmStartFenceTimer(a);

    RecordWddmTrace(3u, node, p->EngineOrdinal, p->SubmissionFenceId, reported, p->Flags.Value);
    static volatile LONG s_vsubLog = 0;
    const LONG logIdx = InterlockedIncrement(&s_vsubLog);
    if (logIdx <= 24 || !ok) {
        SunxiGpuLog(
            "SUNXI_KMD: SubmitVirtual #%ld node=%lu eng=%lu fence=%lu reported=%lu va=0x%llx sz=%u flags=0x%lx ok=%u\n",
            logIdx, node, p->EngineOrdinal, p->SubmissionFenceId, reported,
            static_cast<ULONGLONG>(p->DmaBufferVirtualAddress), p->DmaBufferSize,
            p->Flags.Value, ok ? 1u : 0u);
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmPreemptCommand(HANDLE hAdapter, const DXGKARG_PREEMPTCOMMAND *p)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a || !p) return STATUS_INVALID_PARAMETER;

    const ULONG node = p->NodeOrdinal;
    if (node < kWddmEngineNodeCount) {
        InterlockedIncrement(&g_WddmNodePreemptCount[node]);

        /*
         * Task 11 / #70: a deferred zero-copy present or queued VidSch GPU job
         * cannot be aborted in flight. Reporting the preemption now would declare
         * it preempted while it still completes later (bugcheck 0x119/1). Defer
         * the notification until both ZcWorker and VidSchWorker have drained.
         */
        if (InterlockedCompareExchange64(&g_ZcBarrier[node], 0, 0) != 0 ||
            InterlockedCompareExchange64(&g_VidSchBarrier[node], 0, 0) != 0) {
            InterlockedExchange(&a->PreemptFence[node], static_cast<LONG>(p->PreemptionFenceId));
            InterlockedExchange(&a->PreemptEngine[node], static_cast<LONG>(p->EngineOrdinal));
            InterlockedExchange(&a->PreemptPending[node], 1);
            RecordWddmTrace(1u, node, p->EngineOrdinal, p->PreemptionFenceId, 0xFFFFFFFFu, p->Flags.Value);
            /* The queues may have drained between the check and the flag: then report it here. */
            if (InterlockedCompareExchange64(&g_ZcBarrier[node], 0, 0) == 0 &&
                InterlockedCompareExchange64(&g_VidSchBarrier[node], 0, 0) == 0) {
                ZcFlushPreempt(a, node);
            }
            return STATUS_SUCCESS;
        }
        /* Packets after the last completed one are preempted: block timer/DPC completions while dropping g_Track. */
        InterlockedExchange(&a->PreemptInProgress[node], 1);
        TrackDrop(node);
    }

    DXGKARGCB_NOTIFY_INTERRUPT_DATA notify = {};
    notify.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
    notify.DmaPreempted.PreemptionFenceId = p->PreemptionFenceId;
    notify.DmaPreempted.NodeOrdinal = p->NodeOrdinal;
    notify.DmaPreempted.EngineOrdinal = p->EngineOrdinal;
    notify.DmaPreempted.LastCompletedFenceId = 0u; /* Populated atomically inside DIRQL thunk */
    ULONG reportedDone = 0u;
    const BOOLEAN ok = WddmNotifyInterruptSync(a, notify, &reportedDone);
    if (!ok && node < kWddmEngineNodeCount) {
        InterlockedExchange(&a->PreemptInProgress[node], 0);
    }

    RecordWddmTrace(1u, node, p->EngineOrdinal, p->PreemptionFenceId, reportedDone, p->Flags.Value);
    const LONG logIdx = InterlockedIncrement(&g_LogPreemptCount);
    if (logIdx <= 24 || (logIdx & 63) == 0 || !ok) {
        SunxiGpuLog(
            "SUNXI_KMD: Preempt #%ld node=%lu eng=%lu preFence=%lu lastDone=%lu flags=0x%lx ok=%u\n",
            logIdx, node, p->EngineOrdinal, p->PreemptionFenceId, reportedDone, p->Flags.Value, ok ? 1u : 0u);
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmQueryCurrentFence(HANDLE hAdapter, DXGKARG_QUERYCURRENTFENCE *p)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!p) return STATUS_INVALID_PARAMETER;
    const ULONG node = (p->NodeOrdinal < kWddmEngineNodeCount) ? p->NodeOrdinal : 0u;
    p->CurrentFence = static_cast<UINT>(InterlockedCompareExchange(&FenceDone(static_cast<Adapter *>(hAdapter))[node], 0, 0));
    return STATUS_SUCCESS;
}

} // namespace sunxi_wddm
