/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "wddm_render_internal.hxx"

namespace sunxi_wddm {

/* Cache-blocked 32x32 32-bpp software rotator for portrait/flipped primary scanout.
 * Rotation semantics match D3DKMDT_VIDPN_PRESENT_PATH_ROTATION (clockwise content rotation):
 *   ROTATE90:  src(w x h) -> dst(h x w), dst(h-1-y, x) = src(x, y)
 *   ROTATE180: src(w x h) -> dst(w x h), dst(w-1-x, h-1-y) = src(x, y)
 *   ROTATE270: src(w x h) -> dst(h x w), dst(y, w-1-x) = src(x, y) */
VOID RotateBgra32(
    UCHAR *dstBytes,
    ULONG dstPitch,
    const UCHAR *srcBytes,
    ULONG srcW,
    ULONG srcH,
    ULONG srcPitch,
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION rot)
{
    const ULONG srcStride = srcPitch >> 2;
    const ULONG dstStride = dstPitch >> 2;
    const ULONG *src = reinterpret_cast<const ULONG *>(srcBytes);
    ULONG *dst = reinterpret_cast<ULONG *>(dstBytes);
    constexpr ULONG kTile = 32u;

    if (rot == D3DKMDT_VPPR_ROTATE180) {
        for (ULONG y = 0u; y < srcH; ++y) {
            const ULONG *sRow = src + static_cast<SIZE_T>(y) * srcStride;
            ULONG *dRow = dst + static_cast<SIZE_T>(srcH - 1u - y) * dstStride;
            for (ULONG x = 0u; x < srcW; ++x) {
                dRow[srcW - 1u - x] = sRow[x];
            }
        }
        return;
    }

    if (rot == D3DKMDT_VPPR_ROTATE90) {
        for (ULONG by = 0u; by < srcH; by += kTile) {
            const ULONG yEnd = (by + kTile < srcH) ? (by + kTile) : srcH;
            for (ULONG bx = 0u; bx < srcW; bx += kTile) {
                const ULONG xEnd = (bx + kTile < srcW) ? (bx + kTile) : srcW;
                for (ULONG y = by; y < yEnd; ++y) {
                    const ULONG *sRow = src + static_cast<SIZE_T>(y) * srcStride;
                    const ULONG dx = srcH - 1u - y;
                    for (ULONG x = bx; x < xEnd; ++x) {
                        dst[static_cast<SIZE_T>(x) * dstStride + dx] = sRow[x];
                    }
                }
            }
        }
        return;
    }

    if (rot == D3DKMDT_VPPR_ROTATE270) {
        for (ULONG by = 0u; by < srcH; by += kTile) {
            const ULONG yEnd = (by + kTile < srcH) ? (by + kTile) : srcH;
            for (ULONG bx = 0u; bx < srcW; bx += kTile) {
                const ULONG xEnd = (bx + kTile < srcW) ? (bx + kTile) : srcW;
                for (ULONG y = by; y < yEnd; ++y) {
                    const ULONG *sRow = src + static_cast<SIZE_T>(y) * srcStride;
                    for (ULONG x = bx; x < xEnd; ++x) {
                        const ULONG dy = srcW - 1u - x;
                        dst[static_cast<SIZE_T>(dy) * dstStride + y] = sRow[x];
                    }
                }
            }
        }
    }
}

NTSTATUS APIENTRY WddmSetVidPnSourceAddress(HANDLE hAdapter, const DXGKARG_SETVIDPNSOURCEADDRESS *p)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a || !p || p->VidPnSourceId >= a->SourceCount) return STATUS_INVALID_PARAMETER;

    NTSTATUS reapplySt = STATUS_SUCCESS;
    ULONGLONG phys = 0ULL;
    ULONGLONG prevPhys = a->Sources[p->VidPnSourceId].ActivePhys;

    /* What the next CRTC_VSYNC must report (see g_WddmFlipAddr). Note: in WDDM 2.x
     * aperture offset 0x0 is a valid primary address, so track validity separately. */
    InterlockedExchange64(&g_WddmFlipAddr[p->VidPnSourceId], p->PrimaryAddress.QuadPart);
    const bool hasPrimary = (p->hAllocation != nullptr) || (p->PrimaryAddress.QuadPart != 0LL);
    InterlockedExchange(&g_WddmFlipAddrValid[p->VidPnSourceId], hasPrimary ? 1 : 0);

    if (hasPrimary) {
        ULONGLONG rawAddr = static_cast<ULONGLONG>(p->PrimaryAddress.QuadPart);
        auto *alloc = AsValidWddmAlloc(p->hAllocation);
        bool scanoutOk = true;
        bool useTfbc = false;
        bool useTfbcRgba = false;
        phys = rawAddr;
        const ULONGLONG vramBase = static_cast<ULONGLONG>(a->VramPhys.QuadPart);
        const SourceSlot &curSrc = a->Sources[p->VidPnSourceId];
        const D3DKMDT_VIDPN_PRESENT_PATH_ROTATION activeRot = curSrc.ActiveRotation;
        const bool needKmdRotate =
            alloc && alloc->Width > 0u && alloc->Height > 0u && alloc->Pitch >= alloc->Width * 4u &&
            curSrc.SourceRotated &&
            (activeRot == D3DKMDT_VPPR_ROTATE90 ||
             activeRot == D3DKMDT_VPPR_ROTATE180 ||
             activeRot == D3DKMDT_VPPR_ROTATE270);
        ULONG rotatedOutW = 0u, rotatedOutH = 0u, rotatedOutPitch = 0u;

        if (needKmdRotate) {
            const UCHAR *srcVa = nullptr;
            const SIZE_T srcBytes = static_cast<SIZE_T>(alloc->Pitch) * alloc->Height;
            if (HasLocalVramSegment(a) && p->PrimarySegment == kWddmLocalVramSegId && a->VramVa) {
                const ULONGLONG off = (rawAddr >= vramBase) ? (rawAddr - vramBase) : rawAddr;
                if (off + srcBytes <= a->VramBytes) {
                    srcVa = static_cast<const UCHAR *>(a->VramVa) + off;
                }
            } else if (alloc->ApertureMdl) {
                PMDL mdl = alloc->ApertureMdl;
                if (mdl->MdlFlags & (MDL_MAPPED_TO_SYSTEM_VA | MDL_SOURCE_IS_NONPAGED_POOL)) {
                    srcVa = static_cast<const UCHAR *>(mdl->MappedSystemVa);
                } else if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
                    srcVa = static_cast<const UCHAR *>(MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority));
                }
                if (srcVa && alloc->ApertureMdlOffsetBytes + srcBytes <= MmGetMdlByteCount(mdl)) {
                    srcVa += alloc->ApertureMdlOffsetBytes;
                } else {
                    srcVa = nullptr;
                }
            }
            const ULONG dstW = (activeRot == D3DKMDT_VPPR_ROTATE180) ? alloc->Width : alloc->Height;
            const ULONG dstH = (activeRot == D3DKMDT_VPPR_ROTATE180) ? alloc->Height : alloc->Width;
            const ULONG dstPitch = dstW * 4u;
            const SIZE_T dstBytes = static_cast<SIZE_T>(dstPitch) * dstH;
            const SIZE_T slotBytes = (dstBytes + PAGE_SIZE - 1u) & ~(static_cast<SIZE_T>(PAGE_SIZE) - 1u);
            if (srcVa && a->VramVa && dstBytes > 0u && slotBytes <= a->VramBytes) {
                SIZE_T slotOff = 0u;
                if (p->VidPnSourceId == 0u && slotBytes <= a->VramBytes / 2u) {
                    if (prevPhys == vramBase) slotOff = slotBytes;
                    if (srcVa == static_cast<const UCHAR *>(a->VramVa) + slotOff) {
                        slotOff = (slotOff == 0u) ? slotBytes : 0u;
                    }
                }
                const LONGLONG before = KeQueryPerformanceCounter(nullptr).QuadPart;
                RotateBgra32(static_cast<UCHAR *>(a->VramVa) + slotOff, dstPitch,
                             srcVa, alloc->Width, alloc->Height, alloc->Pitch, activeRot);
                KeMemoryBarrier();
                InterlockedAdd64(&g_StatFlipCopyTicks, KeQueryPerformanceCounter(nullptr).QuadPart - before);
                InterlockedIncrement(&g_StatFlipCopies);
                phys = vramBase + slotOff;
                InterlockedIncrement(&g_WddmFlipCopies);
                rotatedOutW = dstW;
                rotatedOutH = dstH;
                rotatedOutPitch = dstPitch;
            } else {
                scanoutOk = false;
                phys = prevPhys;
            }
        } else if (HasLocalVramSegment(a) && p->PrimarySegment == kWddmLocalVramSegId &&
            rawAddr >= vramBase && rawAddr < vramBase + a->VramBytes) {
            /*
             * The segment descriptor's BaseAddress is VramPhys, so DXGKRNL
             * hands out absolute bus addresses (1.0.0.31 kd: raw=0x5a2f9000
             * in the 0x59b10000 reserve), as ResolveVramPtr already handles.
             */
            phys = rawAddr;
        } else if (HasLocalVramSegment(a) && p->PrimarySegment == kWddmLocalVramSegId && rawAddr < a->VramBytes) {
            phys = vramBase + rawAddr;
        } else {
            /*
             * Not in local VRAM (e.g. StartAdapter got no contiguous VRAM and
             * the primary went to the aperture): the address is a segment
             * offset. Scan out only if the backing pages are contiguous; never
             * program the offset itself into the DE as a bus address.
             */
            ULONGLONG ap = 0ULL;
            const SIZE_T bytes = alloc ? static_cast<SIZE_T>(alloc->Pitch) * alloc->Height : 0u;
            const UCHAR *primVa = nullptr;
            if (alloc && alloc->ApertureMdl) {
                PMDL mdl = alloc->ApertureMdl;
                if (mdl->MdlFlags & (MDL_MAPPED_TO_SYSTEM_VA | MDL_SOURCE_IS_NONPAGED_POOL)) {
                    primVa = static_cast<const UCHAR *>(mdl->MappedSystemVa);
                } else if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
                    primVa = static_cast<const UCHAR *>(MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority));
                }
                if (primVa) primVa += alloc->ApertureMdlOffsetBytes;
            }
            /*
             * A primary the user-mode driver rendered into a contiguous BO
             * (g_Scanout): show the BO itself. ActivePhys is stored inside
             * the reader window, so that a binding taken away at this very
             * moment sees its pages on screen and keeps them.
             */
            ULONGLONG boPhys = 0ULL;
            ULONG boFlags = 0u;
            const UINT64 lookupKey = alloc ? (alloc->ScanoutKey ? alloc->ScanoutKey : alloc->ShareToken) : 0ULL;
            InterlockedIncrement(&g_ScanoutReaders);
            bool direct = alloc && lookupKey != 0ULL &&
                ScanoutLookup(lookupKey, alloc->Width, alloc->Height, alloc->Pitch, &boPhys, &boFlags, true);
            if (direct && p->VidPnSourceId != 0u && (boFlags & SUNXI_GPU_SCANOUT_FLAG_TFBC_16X4) != 0u) {
                direct = false; /* DE352 disp1 (UI3) lacks TFBD */
            }
            if (direct) a->Sources[p->VidPnSourceId].ActivePhys = boPhys;
            InterlockedDecrement(&g_ScanoutReaders);
            if (direct) {
                phys = boPhys;
                useTfbc = (boFlags & SUNXI_GPU_SCANOUT_FLAG_TFBC_16X4) != 0u;
                useTfbcRgba = (boFlags & SUNXI_GPU_SCANOUT_FLAG_RGBA) != 0u;
                InterlockedIncrement(&g_StatFlipDirect);
                if (useTfbc) InterlockedIncrement(&g_StatFlipDirectTfbd);
            } else if (alloc && g_SunxiApertureCached < 2u && !SunxiGpuDisplayTranslating() &&
                       ApertureScanoutPhys(alloc, bytes, &ap)) {
                phys = ap;
            } else if (primVa && a->VramVa && bytes > 0u && bytes <= a->VramBytes &&
                       alloc->ApertureMdlOffsetBytes + bytes <= MmGetMdlByteCount(alloc->ApertureMdl)) {
                /*
                 * WDDM 2.x: no carve-out segment, so the primary sits in
                 * scattered aperture pages. Copy it into the carve-out and
                 * scan that out (one frame copy per flip; same pitch).
                 */
                /*
                 * Two buffers when the carve-out holds two: copy into the
                 * half the DE is not scanning out, so that the frame on
                 * screen is never the one being written (the tear line of
                 * 1.0.0.154, where every copy went into the live buffer).
                 */
                const SIZE_T slotBytes = (bytes + PAGE_SIZE - 1u) & ~(static_cast<SIZE_T>(PAGE_SIZE) - 1u);
                SIZE_T slotOff = 0u;
                if (p->VidPnSourceId == 0u && slotBytes <= a->VramBytes / 2u) {
                    if (prevPhys == vramBase) slotOff = slotBytes;
                    InterlockedExchange(&g_StatFlipCopySlots, 2);
                } else {
                    InterlockedExchange(&g_StatFlipCopySlots, 1);
                }
                const LONGLONG before = KeQueryPerformanceCounter(nullptr).QuadPart;
                RtlCopyMemory(static_cast<UCHAR *>(a->VramVa) + slotOff, primVa, bytes);
                KeMemoryBarrier();
                InterlockedAdd64(&g_StatFlipCopyTicks, KeQueryPerformanceCounter(nullptr).QuadPart - before);
                InterlockedIncrement(&g_StatFlipCopies);
                phys = vramBase + slotOff;
                InterlockedIncrement(&g_WddmFlipCopies);
            } else {
                scanoutOk = false;
                phys = prevPhys;
                if (InterlockedIncrement(&g_LogApertureWarn) <= 8) {
                    PMDL mdl = alloc ? alloc->ApertureMdl : nullptr;
                    SunxiGpuLog(
                        "SUNXI_KMD: primary seg=%lu raw=0x%llx (%lu bytes) has no contiguous bus address: "
                        "not scanned out (local VRAM %s %Iu) alloc=%p mdl=%p flags=0x%x off=%Iu mdlbytes=%lu va=%p irql=%u\n",
                        p->PrimarySegment, rawAddr, static_cast<ULONG>(bytes),
                        a->VramVa ? "present" : "MISSING", a->VramBytes, alloc, mdl,
                        mdl ? static_cast<ULONG>(mdl->MdlFlags) : 0u,
                        alloc ? alloc->ApertureMdlOffsetBytes : 0u,
                        mdl ? MmGetMdlByteCount(mdl) : 0ul, primVa,
                        static_cast<ULONG>(KeGetCurrentIrql()));
                }
            }
        }

        if (scanoutOk) {
            InterlockedExchange(&g_MpoActive[p->VidPnSourceId], 0);
            for (ULONG ml = 1u; ml < kMpoMaxPlanes; ++ml) {
                g_MpoLayers[p->VidPnSourceId][ml].Enabled = false;
                g_MpoLayers[p->VidPnSourceId][ml].Seen = false;
                g_MpoLayers[p->VidPnSourceId][ml].PresentId = 0ULL;
                RtlZeroMemory(&g_MpoLayers[p->VidPnSourceId][ml].Desc,
                              sizeof(g_MpoLayers[p->VidPnSourceId][ml].Desc));
            }
            SourceSlot &src = a->Sources[p->VidPnSourceId];
            src.OverlayCount = 0u;
            RtlZeroMemory(src.Overlays, sizeof(src.Overlays));
            src.ActivePhys = phys;
            src.ActiveTfbc16x4 = useTfbc;
            src.ActiveTfbcRgba = useTfbcRgba;
            src.UsingGopFb = false;
            if (rotatedOutW > 0u && rotatedOutH > 0u && rotatedOutPitch > 0u) {
                src.Layout.width = rotatedOutW;
                src.Layout.height = rotatedOutH;
                src.Layout.pitch = rotatedOutPitch;
            } else if (alloc && alloc->Width > 0u && alloc->Height > 0u && alloc->Pitch > 0u) {
                if (src.Layout.width == 0u || src.Layout.height == 0u ||
                    (alloc->Width == src.Layout.width && alloc->Height == src.Layout.height)) {
                    src.Layout.width = alloc->Width;
                    src.Layout.height = alloc->Height;
                    src.Layout.pitch = alloc->Pitch;
                }
            }
            if (a->Pipe.MappedAll && a->Pipe.De) {
                reapplySt = ReapplySourcePlanes(a, p->VidPnSourceId);
            }
        }
        InterlockedExchange(&g_NonMpoFlipPending[p->VidPnSourceId], 1);
        if (p->VidPnSourceId == 0u) {
            MpoTraceRecord(4u, p->Flags.Value | (scanoutOk ? 0x01000000u : 0u), p->PrimarySegment,
                           static_cast<ULONGLONG>(p->PrimaryAddress.QuadPart), phys);
        }
        if (p->Flags.FlipImmediate ||
            InterlockedCompareExchange(&a->VsyncEnabled, 0, 0) == 0) {
            if (InterlockedCompareExchange(&a->VsyncTimerInit, 0, 0) != 0) {
                KeInsertQueueDpc(&a->VsyncDpc, nullptr, nullptr);
            }
        }
    }

    if (hasPrimary && (InterlockedIncrement(&g_StatFlips) & 63) == 0) {
        const LONG64 now = static_cast<LONG64>(KeQueryInterruptTime());
        const LONG64 last = InterlockedExchange64(&g_StatLastAt, now);
        const LONG copies = InterlockedExchange(&g_StatFlipCopies, 0);
        const LONG directs = InterlockedExchange(&g_StatFlipDirect, 0);
        const LONG directTfbd = InterlockedExchange(&g_StatFlipDirectTfbd, 0);
        const LONG64 copyTicks = InterlockedExchange64(&g_StatFlipCopyTicks, 0);
        const LONG vsyncs = InterlockedExchange(&g_StatVsyncs, 0);
        const LONG pFlip = InterlockedExchange(&g_StatPresentFlip, 0);
        const LONG pBlt = InterlockedExchange(&g_StatPresentBlt, 0);
        const LONG pOther = InterlockedExchange(&g_StatPresentOther, 0);
        LARGE_INTEGER freq = {};
        (void)KeQueryPerformanceCounter(&freq);
        const LONG64 ms = last ? (now - last) / 10000 : 0;
        if (ms > 0 && freq.QuadPart > 0) {
            SunxiGpuLog(
                "SUNXI_KMD: console frames: 64 flips in %lld ms (%lld.%lld per second); %ld scanned out of their BO (%ld TFBD); "
                "%ld copied into the scan-out buffer, "
                "mean %lld us each (%ld buf, %s); %ld vsyncs (%lld per second); presents: %ld flip, %ld blt, %ld other; irql %u\n",
                ms, 64000 / ms, (640000 / ms) % 10, directs, directTfbd, copies,
                copies ? copyTicks * 1000000 / freq.QuadPart / copies : 0,
                g_StatFlipCopySlots, g_SunxiApertureCached >= 2u ? "cached" : "wc",
                vsyncs, static_cast<LONG64>(vsyncs) * 1000 / ms, pFlip, pBlt, pOther,
                static_cast<ULONG>(KeGetCurrentIrql()));
            /* Kernel time of the DDIs over the same interval: us per call (calls). */
            LONG64 us[kDdiCount];
            LONG calls[kDdiCount];
            for (ULONG k = 0; k < kDdiCount; ++k) {
                us[k] = InterlockedExchange64(&g_DdiUs[k], 0);
                calls[k] = InterlockedExchange(&g_DdiCalls[k], 0);
            }
            SunxiGpuLog(
                "SUNXI_KMD: DDI us per call (calls): present %lld (%ld), submit %lld (%ld), patch %lld (%ld), "
                "paging %lld (%ld), render %lld (%ld)\n",
                calls[kDdiPresent] ? us[kDdiPresent] / calls[kDdiPresent] : 0, calls[kDdiPresent],
                calls[kDdiSubmit] ? us[kDdiSubmit] / calls[kDdiSubmit] : 0, calls[kDdiSubmit],
                calls[kDdiPatch] ? us[kDdiPatch] / calls[kDdiPatch] : 0, calls[kDdiPatch],
                calls[kDdiPaging] ? us[kDdiPaging] / calls[kDdiPaging] : 0, calls[kDdiPaging],
                calls[kDdiRender] ? us[kDdiRender] / calls[kDdiRender] : 0, calls[kDdiRender]);
        }
    }

    static volatile LONG s_setAddrChanges = 0;
    if (InterlockedIncrement(&g_LogSetAddrDbg) <= 24 ||
        (phys != prevPhys && InterlockedIncrement(&s_setAddrChanges) <= 96)) {
        const WddmAllocation *shown = AsValidWddmAlloc(p->hAllocation);
        SunxiGpuLog(
            "SUNXI_KMD: SetVidPnSourceAddress src=%lu seg=%lu raw=0x%llx phys=0x%llx flags=0x%lx alloc token=0x%llx key=0x%llx aflags=0x%lx %lux%lu fmt=%lu\n",
            p->VidPnSourceId, p->PrimarySegment,
            static_cast<ULONGLONG>(p->PrimaryAddress.QuadPart), phys, p->Flags.Value,
            shown ? shown->ShareToken : 0ull, shown ? shown->ScanoutKey : 0ull, shown ? shown->Flags : 0ul,
            shown ? shown->Width : 0ul, shown ? shown->Height : 0ul, shown ? static_cast<ULONG>(shown->Format) : 0ul);
    }

    if (phys != prevPhys || InterlockedIncrement(&g_LogSetAddrCount) <= 16) {
        const SourceSlot &src = a->Sources[p->VidPnSourceId];
        TraceLoggingWrite(SunxiTrace, "WddmSetVidPnAddr",
            TraceLoggingUInt32(p->VidPnSourceId, "SourceId"),
            TraceLoggingUInt32(p->PrimarySegment, "Segment"),
            TraceLoggingHexUInt64(static_cast<ULONGLONG>(p->PrimaryAddress.QuadPart), "RawAddr"),
            TraceLoggingHexUInt64(phys, "Phys"),
            TraceLoggingUInt32(src.Layout.width, "Width"),
            TraceLoggingUInt32(src.Layout.height, "Height"),
            TraceLoggingUInt32(src.Layout.pitch, "Pitch"),
            TraceLoggingNTStatus(reapplySt, "ReapplyStatus"));
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmSetPalette(HANDLE hAdapter, const DXGKARG_SETPALETTE *p)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(p);
    return STATUS_SUCCESS;
}

} // namespace sunxi_wddm
