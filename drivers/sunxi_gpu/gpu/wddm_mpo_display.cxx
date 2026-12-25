/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "wddm_render_internal.hxx"

namespace sunxi_wddm {

bool WddmFormatToDe352(D3DDDIFORMAT fmt, DE352_PIXEL_FORMAT *outFmt, bool *outHasAlpha, ULONG *outBpp)
{
    if (static_cast<UINT>(fmt) == static_cast<UINT>(kFmtNv12)) {
        *outFmt = De352FmtNv12; *outHasAlpha = false; *outBpp = 1u; return true;
    }
    switch (fmt) {
    case D3DDDIFMT_A8R8G8B8:
        *outFmt = De352FmtArgb8888; *outHasAlpha = true;  *outBpp = 4u; return true;
    case D3DDDIFMT_X8R8G8B8:
        *outFmt = De352FmtXrgb8888; *outHasAlpha = false; *outBpp = 4u; return true;
    case D3DDDIFMT_A8B8G8R8:
        *outFmt = De352FmtAbgr8888; *outHasAlpha = true;  *outBpp = 4u; return true;
    case D3DDDIFMT_X8B8G8R8:
        *outFmt = De352FmtXbgr8888; *outHasAlpha = false; *outBpp = 4u; return true;
    case D3DDDIFMT_A2R10G10B10:
        *outFmt = De352FmtArgb2101010; *outHasAlpha = true; *outBpp = 4u; return true;
    case D3DDDIFMT_A2B10G10R10:
        *outFmt = De352FmtAbgr2101010; *outHasAlpha = true; *outBpp = 4u; return true;
    case D3DDDIFMT_R5G6B5:
        *outFmt = De352FmtRgb565;   *outHasAlpha = false; *outBpp = 2u; return true;
    default:
        return false;
    }
}

bool WddmColorSpaceToDe352Csc(
    DE352_PIXEL_FORMAT fmt,
    D3DDDI_COLOR_SPACE_TYPE cs,
    DE352_CSC_MODE *outCsc)
{
    if (!De352FormatIsYuv(fmt)) {
        /* DE352 RGB channels have no hardware ST.2084 (PQ) tone-mapper or
         * G10 linear->sRGB gamma encoder. Accept sRGB RGB planes directly and
         * let DWM's shader compositor tone-map HDR10/scRGB onto SDR outputs. */
        if (cs == D3DDDI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ||
            cs == D3DDDI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709) {
            *outCsc = De352CscBypass;
            return true;
        }
        return false;
    }

    switch (cs) {
    case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709:
    case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G22_TOPLEFT_P2020:
    case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020:
    case D3DDDI_COLOR_SPACE_RGB_FULL_G22_NONE_P709:
    case D3DDDI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709:
        *outCsc = De352CscBt709Limited;
        return true;
    case D3DDDI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709:
    case D3DDDI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020:
        *outCsc = De352CscBt709Full;
        return true;
    case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601:
        *outCsc = De352CscBt601Limited;
        return true;
    case D3DDDI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601:
    case D3DDDI_COLOR_SPACE_YCBCR_FULL_G22_NONE_P709_X601:
        *outCsc = De352CscBt601Full;
        return true;
    default:
        return false;
    }
}

bool ValidateMpoRects(
    const RECT &src,
    const RECT &dst,
    const RECT &clip,
    ULONG allocW,
    ULONG allocH,
    ULONG outW,
    ULONG outH,
    bool allowScale,
    bool isYuv,
    ULONG *outSrcX,
    ULONG *outSrcY,
    ULONG *outSrcW,
    ULONG *outSrcH,
    LONG *outDstX,
    LONG *outDstY,
    ULONG *outDstW,
    ULONG *outDstH)
{
    if (src.left < 0 || src.top < 0 || src.right <= src.left || src.bottom <= src.top) return false;
    if (dst.right <= dst.left || dst.bottom <= dst.top) return false;
    const ULONG srcW = static_cast<ULONG>(src.right - src.left);
    const ULONG srcH = static_cast<ULONG>(src.bottom - src.top);
    const ULONG dstW = static_cast<ULONG>(dst.right - dst.left);
    const ULONG dstH = static_cast<ULONG>(dst.bottom - dst.top);
    const bool scaled = (srcW != dstW || srcH != dstH);
    if (scaled && !allowScale) return false;
    if (static_cast<ULONG>(src.right) > allocW || static_cast<ULONG>(src.bottom) > allocH) return false;
    if (scaled || isYuv) {
        if (srcW < DE352_SCALER_MIN_DIM || srcH < DE352_SCALER_MIN_DIM ||
            dstW < DE352_SCALER_MIN_DIM || dstH < DE352_SCALER_MIN_DIM) {
            return false;
        }
        if (static_cast<ULONGLONG>(dstW) * DE352_SCALER_MAX_SHRINK < srcW ||
            static_cast<ULONGLONG>(srcW) * DE352_SCALER_MAX_STRETCH < dstW ||
            static_cast<ULONGLONG>(dstH) * DE352_SCALER_MAX_SHRINK < srcH ||
            static_cast<ULONGLONG>(srcH) * DE352_SCALER_MAX_STRETCH < dstH) {
            return false;
        }
    }

    LONG x0 = dst.left;
    LONG y0 = dst.top;
    LONG x1 = dst.right;
    LONG y1 = dst.bottom;
    if (clip.right > clip.left && clip.bottom > clip.top) {
        if (clip.left > x0) x0 = clip.left;
        if (clip.top > y0) y0 = clip.top;
        if (clip.right < x1) x1 = clip.right;
        if (clip.bottom < y1) y1 = clip.bottom;
    }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > static_cast<LONG>(outW)) x1 = static_cast<LONG>(outW);
    if (y1 > static_cast<LONG>(outH)) y1 = static_cast<LONG>(outH);
    if (x1 <= x0 || y1 <= y0) return false;

    const ULONG visDstW = static_cast<ULONG>(x1 - x0);
    const ULONG visDstH = static_cast<ULONG>(y1 - y0);
    ULONG visSrcX = static_cast<ULONG>(src.left);
    ULONG visSrcY = static_cast<ULONG>(src.top);
    ULONG visSrcW = srcW;
    ULONG visSrcH = srcH;
    if (!scaled) {
        visSrcX = static_cast<ULONG>(src.left + (x0 - dst.left));
        visSrcY = static_cast<ULONG>(src.top + (y0 - dst.top));
        visSrcW = visDstW;
        visSrcH = visDstH;
    } else if (x0 != dst.left || y0 != dst.top || visDstW != dstW || visDstH != dstH) {
        const ULONG offX = static_cast<ULONG>(x0 - dst.left);
        const ULONG offY = static_cast<ULONG>(y0 - dst.top);
        visSrcX = static_cast<ULONG>(src.left) + static_cast<ULONG>((static_cast<ULONGLONG>(offX) * srcW) / dstW);
        visSrcY = static_cast<ULONG>(src.top)  + static_cast<ULONG>((static_cast<ULONGLONG>(offY) * srcH) / dstH);
        visSrcW = static_cast<ULONG>((static_cast<ULONGLONG>(visDstW) * srcW + dstW - 1u) / dstW);
        visSrcH = static_cast<ULONG>((static_cast<ULONGLONG>(visDstH) * srcH + dstH - 1u) / dstH);
        if (visSrcX + visSrcW > static_cast<ULONG>(src.right))  visSrcW = static_cast<ULONG>(src.right) - visSrcX;
        if (visSrcY + visSrcH > static_cast<ULONG>(src.bottom)) visSrcH = static_cast<ULONG>(src.bottom) - visSrcY;
    }
    if (isYuv) {
        visSrcX &= ~1u;
        visSrcY &= ~1u;
        visSrcW &= ~1u;
        visSrcH &= ~1u;
    }
    if (scaled || isYuv) {
        if (visSrcW < DE352_SCALER_MIN_DIM || visSrcH < DE352_SCALER_MIN_DIM ||
            visDstW < DE352_SCALER_MIN_DIM || visDstH < DE352_SCALER_MIN_DIM) {
            return false;
        }
    } else if (visSrcW == 0u || visSrcH == 0u) {
        return false;
    }

    *outSrcX = visSrcX;
    *outSrcY = visSrcY;
    *outSrcW = visSrcW;
    *outSrcH = visSrcH;
    *outDstX = x0;
    *outDstY = y0;
    *outDstW = visDstW;
    *outDstH = visDstH;
    return true;
}

/* Assign disp0 hardware channels (VI0: 4096 YUV/RGB/TFBD, VI1: 2560 YUV/RGB/TFBD, UI0: 2560 RGB/TFBD). */
struct Disp0ChanReq {
    bool isYuv;
    bool need4kLineBuf;
};
bool AssignDisp0Channels(const Disp0ChanReq *reqs, ULONG count, DE352_CHANNEL_ID *outCh)
{
    if (count > kMpoMaxPlanes) return false;
    bool usedVi0 = false, usedVi1 = false, usedUi0 = false;
    bool assigned[kMpoMaxPlanes] = {};

    /* Pass 1: planes requiring 4096-px line buffer must take VI0 (at most 1). */
    for (ULONG i = 0u; i < count; ++i) {
        if (reqs[i].need4kLineBuf) {
            if (usedVi0) return false;
            usedVi0 = true;
            outCh[i] = De352ChanVi0;
            assigned[i] = true;
        }
    }
    /* Pass 2: remaining YUV planes must take VI0 or VI1. */
    for (ULONG i = 0u; i < count; ++i) {
        if (assigned[i] || !reqs[i].isYuv) continue;
        if (!usedVi0) { usedVi0 = true; outCh[i] = De352ChanVi0; }
        else if (!usedVi1) { usedVi1 = true; outCh[i] = De352ChanVi1; }
        else return false;
        assigned[i] = true;
    }
    /* Pass 3: remaining RGB planes take UI0 -> VI0 -> VI1. */
    for (ULONG i = 0u; i < count; ++i) {
        if (assigned[i]) continue;
        if (!usedUi0) { usedUi0 = true; outCh[i] = De352ChanUi0; }
        else if (!usedVi0) { usedVi0 = true; outCh[i] = De352ChanVi0; }
        else if (!usedVi1) { usedVi1 = true; outCh[i] = De352ChanVi1; }
        else return false;
        assigned[i] = true;
    }
    return true;
}

NTSTATUS APIENTRY WddmCheckMultiPlaneOverlaySupport3(
    HANDLE hAdapter,
    DXGKARG_CHECKMULTIPLANEOVERLAYSUPPORT3 *p)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a || !p) return STATUS_INVALID_PARAMETER;
    p->Supported = FALSE;
    p->ReturnInfo.Value = 0u;
    InterlockedIncrement(&g_StatMpoChecks);

    auto reject = [&](ULONG code, ULONG layerIdx, ULONG fmt, ULONG cs, ULONG flags) -> NTSTATUS {
        g_LastMpoRejectCode = (code << 24) | ((p->PlaneCount & 0xFFu) << 16) |
                              ((layerIdx & 0xFu) << 12) | (fmt & 0xFFFu);
        g_LastMpoRejectAux = (cs & 0xFFu) | ((p->PostCompositionCount & 0xFu) << 8) |
                             ((flags & 0xFFFFFu) << 12);
        InterlockedIncrement(&g_StatMpoCheckNo);
        return STATUS_SUCCESS;
    };

    if (!MpoActive() || !a->Pipe.MappedAll || !a->Pipe.De ||
        p->PlaneCount == 0u || p->PlaneCount > kMpoMaxPlanes || !p->ppPlanes) {
        return reject(1u, 0u, 0u, 0u, 0u);
    }

    /*
     * Application windows (RGB) are left to DWM's composition. For a window with a plane of
     * its own, DWM returns the buffers only after the plane has flipped away from them at a
     * vertical blank, those of dropped frames included, so a swap chain of two or three
     * buffers is held to one frame per refresh (62 instead of 670 frames per second for a
     * D3D12 window). Video is paced by the refresh anyway and saves its colour conversion;
     * our OpenGL and Vulkan libraries present from a thread of their own and save the
     * composition (6 % in glmark2 and vkmark). One plane is DWM's own.
     */
    if (g_SunxiWddmMpo < 2u && p->PlaneCount > 1u) {
        ULONG plain = 0u;
        for (UINT i = 0u; i < p->PlaneCount; ++i) {
            const WddmAllocation *alloc = p->ppPlanes[i] ? AsValidWddmAlloc(p->ppPlanes[i]->hAllocation) : nullptr;
            DE352_PIXEL_FORMAT fmt = De352FmtXrgb8888;
            bool alpha = false;
            ULONG bpp = 4u;
            const bool video = alloc && WddmFormatToDe352(alloc->Format, &fmt, &alpha, &bpp) && De352FormatIsYuv(fmt);
            if (!video && !(alloc && (alloc->Flags & SUNXI_WDDM_ALLOC_PLANE))) ++plain;
        }
        if (plain > 1u) return reject(16u, 0u, 0u, 0u, p->PlaneCount);
    }

    /* Accept identity post-composition entries (no flip, identity rotation, 1:1 rect). */
    for (UINT pcIdx = 0u; pcIdx < p->PostCompositionCount; ++pcIdx) {
        if (!p->ppPostComposition || !p->ppPostComposition[pcIdx]) {
            return reject(2u, pcIdx, 0u, 0u, 0u);
        }
        const DXGK_MULTIPLANE_OVERLAY_POST_COMPOSITION &pc = p->ppPostComposition[pcIdx]->PostComposition;
        if (pc.Flags.VerticalFlip || pc.Flags.HorizontalFlip ||
            pc.Rotation != D3DDDI_ROTATION_IDENTITY ||
            (pc.SrcRect.right - pc.SrcRect.left) != (pc.DstRect.right - pc.DstRect.left) ||
            (pc.SrcRect.bottom - pc.SrcRect.top) != (pc.DstRect.bottom - pc.DstRect.top)) {
            return reject(3u, pcIdx, 0u, 0u, pc.Flags.Value);
        }
    }

    bool layerUsed[kMpoMaxPlanes] = {};
    Disp0ChanReq chanReqs[kMpoMaxPlanes] = {};
    ULONG disp0PlaneCount = 0u;
    for (UINT i = 0u; i < p->PlaneCount; ++i) {
        const DXGK_MULTIPLANE_OVERLAY_PLANE_WITH_SOURCE2 *pl = p->ppPlanes[i];
        if (!pl || pl->VidPnSourceId >= a->SourceCount || pl->LayerIndex >= kMpoMaxPlanes) {
            return reject(4u, pl ? pl->LayerIndex : 15u, 0u, 0u, pl ? pl->VidPnSourceId : 0u);
        }
        if (pl->VidPnSourceId != 0u && p->PlaneCount > 1u) {
            return reject(5u, pl->LayerIndex, 0u, 0u, pl->VidPnSourceId);
        }
        if (layerUsed[pl->LayerIndex]) {
            return reject(6u, pl->LayerIndex, 0u, 0u, 0u);
        }
        layerUsed[pl->LayerIndex] = true;

        const DXGK_MULTIPLANE_OVERLAY_ATTRIBUTES3 &attr = pl->PlaneAttributes;
        if (attr.Rotation != D3DDDI_ROTATION_IDENTITY ||
            (a->Sources[pl->VidPnSourceId].ActiveRotation != D3DKMDT_VPPR_IDENTITY &&
             a->Sources[pl->VidPnSourceId].ActiveRotation != D3DKMDT_VPPR_UNINITIALIZED)) {
            return reject(7u, pl->LayerIndex, 0u, static_cast<ULONG>(attr.ColorSpaceType),
                          static_cast<ULONG>(attr.Rotation));
        }
        if (attr.Flags.VerticalFlip || attr.Flags.HorizontalFlip) {
            return reject(8u, pl->LayerIndex, 0u, static_cast<ULONG>(attr.ColorSpaceType), attr.Flags.Value);
        }

        const WddmAllocation *alloc = AsValidWddmAlloc(pl->hAllocation);
        if (!alloc || alloc->Width == 0u || alloc->Height == 0u || alloc->Pitch == 0u) {
            return reject(10u, pl->LayerIndex, alloc ? static_cast<ULONG>(alloc->Format) : 0u,
                          static_cast<ULONG>(attr.ColorSpaceType), alloc ? 1u : 0u);
        }
        DE352_PIXEL_FORMAT deFmt = De352FmtXrgb8888;
        bool hasAlpha = false;
        ULONG bpp = 4u;
        if (!WddmFormatToDe352(alloc->Format, &deFmt, &hasAlpha, &bpp)) {
            return reject(11u, pl->LayerIndex, static_cast<ULONG>(alloc->Format),
                          static_cast<ULONG>(attr.ColorSpaceType), 0u);
        }
        const bool isYuv = De352FormatIsYuv(deFmt);
        if (isYuv && pl->VidPnSourceId != 0u) {
            return reject(11u, pl->LayerIndex, static_cast<ULONG>(alloc->Format),
                          static_cast<ULONG>(attr.ColorSpaceType), 1u);
        }
        DE352_CSC_MODE cscMode = De352CscBypass;
        if (!WddmColorSpaceToDe352Csc(deFmt, attr.ColorSpaceType, &cscMode)) {
            return reject(9u, pl->LayerIndex, static_cast<ULONG>(alloc->Format),
                          static_cast<ULONG>(attr.ColorSpaceType), 0u);
        }

        const SourceSlot &src = a->Sources[pl->VidPnSourceId];
        const ULONG outW = src.Layout.width ? src.Layout.width : a->GopTiming.width;
        const ULONG outH = src.Layout.height ? src.Layout.height : a->GopTiming.height;
        ULONG sx = 0u, sy = 0u, sw = 0u, sh = 0u, dw = 0u, dh = 0u;
        LONG dx = 0, dy = 0;
        if (!ValidateMpoRects(attr.SrcRect, attr.DstRect, attr.ClipRect,
                              alloc->Width, alloc->Height, outW, outH,
                              pl->VidPnSourceId == 0u, isYuv,
                              &sx, &sy, &sw, &sh, &dx, &dy, &dw, &dh)) {
            const ULONG srcW = static_cast<ULONG>(attr.SrcRect.right - attr.SrcRect.left);
            const ULONG dstW = static_cast<ULONG>(attr.DstRect.right - attr.DstRect.left);
            const ULONG rectFlags = ((srcW != dstW) ? 1u : 0u) |
                                    (((attr.SrcRect.bottom - attr.SrcRect.top) != (attr.DstRect.bottom - attr.DstRect.top)) ? 2u : 0u) |
                                    ((static_cast<ULONG>(attr.SrcRect.right) > alloc->Width) ? 4u : 0u) |
                                    ((static_cast<ULONG>(attr.SrcRect.bottom) > alloc->Height) ? 8u : 0u);
            return reject(12u, pl->LayerIndex, static_cast<ULONG>(alloc->Format),
                          static_cast<ULONG>(attr.ColorSpaceType), rectFlags);
        }

        /* Layer 0 can always scan out (direct BO or carve-out). Overlay layers (>0)
         * require a direct zero-copy BO binding (ScanoutKey or exported ShareToken)
         * or contiguous aperture pages so DE352 scans them out without copying. */
        const SIZE_T bytes = WddmAllocTotalBytes(alloc);
        /* A texture array: which slice to show is not known here. The GPU composes it. */
        if (isYuv && alloc->SizeBytes >= 2u * bytes) {
            return reject(15u, pl->LayerIndex, static_cast<ULONG>(alloc->Format),
                          static_cast<ULONG>(attr.ColorSpaceType), static_cast<ULONG>(alloc->SizeBytes / bytes));
        }
        if (pl->LayerIndex > 0u || isYuv) {
            ULONGLONG phys = 0ULL;
            bool scannable = (alloc->ScanoutKey && ScanoutLookup(alloc->ScanoutKey, alloc->Width, alloc->Height, alloc->Pitch, &phys)) ||
                             (alloc->ShareToken && ScanoutBindExported(a, alloc)) ||
                             (g_SunxiApertureCached < 2u && !SunxiGpuDisplayTranslating() && ApertureScanoutPhys(alloc, bytes, &phys));
            if (!scannable) {
                const ULONG sf = (alloc->ScanoutKey ? 1u : 0u) |
                                 (alloc->ShareToken ? 2u : 0u) |
                                 (alloc->ApertureMdl ? 4u : 0u) |
                                 ((alloc->Flags & 0xFFFFu) << 4);
                return reject(13u, pl->LayerIndex, static_cast<ULONG>(alloc->Format),
                              static_cast<ULONG>(attr.ColorSpaceType), sf);
            }
        } else if (alloc->ShareToken && !alloc->ScanoutKey) {
            /* Pre-bind shared fullscreen app surface if promoted to Layer 0 (IndependentFlip). */
            (void)ScanoutBindExported(a, alloc);
        }

        if (pl->VidPnSourceId == 0u) {
            bool isTfbd = false;
            const UINT64 lk = alloc->ScanoutKey ? alloc->ScanoutKey : alloc->ShareToken;
            ULONGLONG tmpPhys = 0ULL;
            ULONG tmpFlags = 0u;
            if (!isYuv && lk && ScanoutLookup(lk, alloc->Width, alloc->Height, alloc->Pitch, &tmpPhys, &tmpFlags) &&
                (tmpFlags & SUNXI_GPU_SCANOUT_FLAG_TFBC_16X4) != 0u) {
                isTfbd = true;
            }
            const bool isScaled = (sw != dw || sh != dh);
            const bool need4k = (isTfbd && alloc->Width > 2560u) ||
                                ((isYuv || isScaled) && sw > 2560u);
            if ((isYuv || isScaled) && sw > 4096u) {
                return reject(14u, pl->LayerIndex, static_cast<ULONG>(alloc->Format),
                              static_cast<ULONG>(attr.ColorSpaceType), sw);
            }
            chanReqs[disp0PlaneCount].isYuv = isYuv;
            chanReqs[disp0PlaneCount].need4kLineBuf = need4k;
            ++disp0PlaneCount;
        }
    }

    if (disp0PlaneCount > 0u) {
        DE352_CHANNEL_ID assigned[kMpoMaxPlanes] = {};
        if (!AssignDisp0Channels(chanReqs, disp0PlaneCount, assigned)) {
            return reject(14u, 0u, 0u, 0u, disp0PlaneCount);
        }
    }

    p->Supported = TRUE;
    InterlockedIncrement(&g_StatMpoCheckYes);
    MpoTraceRecord(5u, p->PlaneCount | 0x100u, 0u,
                   (p->PlaneCount > 0u && p->ppPlanes[0]) ? static_cast<ULONGLONG>(p->ppPlanes[0]->PlaneAttributes.ColorSpaceType) : 0ULL,
                   (p->PlaneCount > 1u && p->ppPlanes[1]) ? static_cast<ULONGLONG>(p->ppPlanes[1]->PlaneAttributes.ColorSpaceType) : 0ULL);
    if (InterlockedIncrement(&g_LogMpoCheck) <= 16) {
        SunxiGpuLog("SUNXI_KMD: CheckMultiPlaneOverlaySupport3 SUPPORTED planes=%u (yes=%ld no=%ld)\n",
                    p->PlaneCount, g_StatMpoCheckYes, g_StatMpoCheckNo);
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmSetVidPnSourceAddressWithMultiPlaneOverlay3(
    HANDLE hAdapter,
    DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3 *p)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a || !p || p->VidPnSourceId >= a->SourceCount) return STATUS_INVALID_PARAMETER;

    const ULONG srcId = p->VidPnSourceId;
    SourceSlot &src = a->Sources[srcId];
    const ULONG outW = src.Layout.width ? src.Layout.width : a->GopTiming.width;
    const ULONG outH = src.Layout.height ? src.Layout.height : a->GopTiming.height;
    const ULONGLONG vramBase = static_cast<ULONGLONG>(a->VramPhys.QuadPart);
    const ULONGLONG prevPhys = src.ActivePhys;

    p->OutputFlags.Value = 0u;
    InterlockedIncrement(&g_StatMpoFlips);
    bool anyImmediate = false;
    ULONG trEnabledMask = 0u, trImmMask = 0u, trPhysMask = 0u, trInFlags0 = 0u, trInFlags1 = 0u;
    ULONGLONG trPid0 = 0ULL, trPid1 = 0ULL;

    for (UINT i = 0u; i < p->PlaneCount && p->ppPlanes; ++i) {
        DXGK_MULTIPLANE_OVERLAY_PLANE3 *pl = p->ppPlanes[i];
        if (!pl || pl->LayerIndex >= kMpoMaxPlanes) continue;
        pl->OutputFlags.Value = 0u;
        if (pl->LayerIndex == 0u) { trInFlags0 = pl->InputFlags.Value; trPid0 = pl->PresentId; }
        else if (pl->LayerIndex == 1u) { trInFlags1 = pl->InputFlags.Value; trPid1 = pl->PresentId; }
        if (pl->InputFlags.Enabled) trEnabledMask |= (1u << pl->LayerIndex);
        if (pl->InputFlags.FlipImmediate || pl->InputFlags.FlipImmediateNoTearing) {
            anyImmediate = true;
            trImmMask |= (1u << pl->LayerIndex);
        }

        MpoLayerState &ls = g_MpoLayers[srcId][pl->LayerIndex];
        ls.Seen = true;
        ls.PresentId = pl->PresentId;
        if (!pl->InputFlags.Enabled || pl->ContextCount == 0u || !pl->ppContextData || !pl->ppContextData[0]) {
            ls.Enabled = false;
            RtlZeroMemory(&ls.Desc, sizeof(ls.Desc));
            continue;
        }

        const DXGK_PRIMARYCONTEXTDATA *cd = pl->ppContextData[0];
        const WddmAllocation *alloc = AsValidWddmAlloc(cd->hAllocation);
        if (!alloc) {
            ls.Enabled = false;
            continue;
        }

        DE352_PIXEL_FORMAT deFmt = De352FmtXrgb8888;
        bool hasAlpha = false;
        ULONG bpp = 4u;
        if (!WddmFormatToDe352(alloc->Format, &deFmt, &hasAlpha, &bpp)) {
            ls.Enabled = false;
            continue;
        }

        const bool isYuv = De352FormatIsYuv(deFmt);
        DE352_CSC_MODE cscMode = De352CscBypass;
        if (!WddmColorSpaceToDe352Csc(deFmt, pl->PlaneAttributes.ColorSpaceType, &cscMode)) {
            cscMode = isYuv ? De352CscBt709Limited : De352CscBypass;
        }

        const DXGK_MULTIPLANE_OVERLAY_ATTRIBUTES3 &attr = pl->PlaneAttributes;
        ULONG sx = 0u, sy = 0u, sw = 0u, sh = 0u, dw = 0u, dh = 0u;
        LONG dx = 0, dy = 0;
        if (!ValidateMpoRects(attr.SrcRect, attr.DstRect, attr.ClipRect,
                              alloc->Width, alloc->Height, outW, outH,
                              srcId == 0u, isYuv,
                              &sx, &sy, &sw, &sh, &dx, &dy, &dw, &dh)) {
            ls.Enabled = false;
            continue;
        }

        /* Resolve scanout physical/IOVA address (lock-free DIRQL-safe). */
        ULONGLONG phys = 0ULL;
        ULONG boFlags = 0u;
        const SIZE_T bytes = WddmAllocTotalBytes(alloc);
        const UINT64 lookupKey = alloc->ScanoutKey ? alloc->ScanoutKey : alloc->ShareToken;
        InterlockedIncrement(&g_ScanoutReaders);
        bool direct = lookupKey != 0ULL &&
            ScanoutLookup(lookupKey, alloc->Width, alloc->Height, alloc->Pitch, &phys, &boFlags, true);
        if (direct && srcId != 0u && (boFlags & SUNXI_GPU_SCANOUT_FLAG_TFBC_16X4) != 0u) {
            direct = false; /* DE352 disp1 (UI3) lacks TFBD */
        }
        if (direct && pl->LayerIndex == 0u) src.ActivePhys = phys;
        InterlockedDecrement(&g_ScanoutReaders);

        const bool layerTfbc = direct && !isYuv && srcId == 0u &&
                               (boFlags & SUNXI_GPU_SCANOUT_FLAG_TFBC_16X4) != 0u &&
                               (alloc->Width & 15u) == 0u && (alloc->Height & 3u) == 0u &&
                               alloc->Pitch == alloc->Width * 4u;
        if (direct) {
            InterlockedIncrement(&g_StatFlipDirect);
            if (layerTfbc) InterlockedIncrement(&g_StatFlipDirectTfbd);
        } else if (g_SunxiApertureCached < 2u && !SunxiGpuDisplayTranslating() &&
                   ApertureScanoutPhys(alloc, bytes, &phys)) {
            /* Contiguous aperture pages. */
        } else if (pl->LayerIndex == 0u && !isYuv && alloc->ApertureMdl && a->VramVa &&
                   bytes > 0u && bytes <= a->VramBytes &&
                   alloc->ApertureMdlOffsetBytes + bytes <= MmGetMdlByteCount(alloc->ApertureMdl)) {
            const UCHAR *primVa = nullptr;
            PMDL mdl = alloc->ApertureMdl;
            if (mdl->MdlFlags & (MDL_MAPPED_TO_SYSTEM_VA | MDL_SOURCE_IS_NONPAGED_POOL)) {
                primVa = static_cast<const UCHAR *>(mdl->MappedSystemVa);
            } else if (KeGetCurrentIrql() <= DISPATCH_LEVEL) {
                primVa = static_cast<const UCHAR *>(MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority));
            }
            if (primVa) {
                primVa += alloc->ApertureMdlOffsetBytes;
                const SIZE_T slotBytes = (bytes + PAGE_SIZE - 1u) & ~(static_cast<SIZE_T>(PAGE_SIZE) - 1u);
                SIZE_T slotOff = 0u;
                if (srcId == 0u && slotBytes <= a->VramBytes / 2u && prevPhys == vramBase) {
                    slotOff = slotBytes;
                }
                RtlCopyMemory(static_cast<UCHAR *>(a->VramVa) + slotOff, primVa, bytes);
                KeMemoryBarrier();
                phys = vramBase + slotOff;
                InterlockedIncrement(&g_StatFlipCopies);
                InterlockedIncrement(&g_WddmFlipCopies);
            }
        }

        if (!phys) {
            ls.Enabled = false;
            RtlZeroMemory(&ls.Desc, sizeof(ls.Desc));
            continue;
        }
        trPhysMask |= (1u << pl->LayerIndex);

        DE352_PLANE_DESC d = {};
        d.enabled = true;
        d.channel = (srcId != 0u) ? De352ChanUi3 : De352ChanUi0;
        d.format = deFmt;
        d.csc_mode = cscMode;
        /* WDDM MPO LayerIndex 0 is topmost; DE352 sorts z_order ascending (cursor = 100). */
        d.z_order = (kMpoMaxPlanes - 1u) - pl->LayerIndex;
        d.global_alpha = 255u;
        const bool alphaBlend = (attr.Blend.AlphaBlend != 0u) && hasAlpha;
        d.ignore_pixel_alpha = !alphaBlend;
        d.premultiplied = alphaBlend;
        d.src_x = sx;
        d.src_y = sy;
        d.src_w = sw;
        d.src_h = sh;
        d.dst_x = dx;
        d.dst_y = dy;
        d.dst_w = dw;
        d.dst_h = dh;
        d.phys_addr[0] = phys;
        d.pitch[0] = alloc->Pitch;
        if (deFmt == De352FmtNv12) {
            d.phys_addr[1] = phys + static_cast<ULONGLONG>(alloc->Pitch) * alloc->Height;
            d.pitch[1] = alloc->Pitch;
        }
        d.tfbc_16x4 = layerTfbc;
        d.fb_width = alloc->Width;
        d.fb_height = alloc->Height;

        ls.Enabled = true;
        ls.Desc = d;
    }

    /* Assemble active DE352 plane list (up to 3 MPO layers + optional HW cursor on UI1).
     * Route wide (>2560 px TFBD/YUV/scaled) planes to VI0, remaining YUV planes to VI0/VI1,
     * and RGB planes to UI0/VI0/VI1. */
    DE352_PLANE_DESC active[DE352_MAX_PLANES_PER_DISP] = {};
    Disp0ChanReq activeReqs[kMpoMaxPlanes] = {};
    ULONG activeCount = 0u;
    ULONGLONG desktopPhys = 0ULL;
    bool desktopTfbc = false;
    bool desktopTfbcRgba = false;
    for (ULONG l = 0u; l < kMpoMaxPlanes && activeCount < DE352_MAX_PLANES_PER_DISP; ++l) {
        if (!g_MpoLayers[srcId][l].Enabled) continue;
        DE352_PLANE_DESC d = g_MpoLayers[srcId][l].Desc;
        if (srcId == 0u) {
            const bool yuv = De352FormatIsYuv(d.format);
            const bool scaled = (d.src_w != d.dst_w || d.src_h != d.dst_h);
            activeReqs[activeCount].isYuv = yuv;
            activeReqs[activeCount].need4kLineBuf =
                (d.tfbc_16x4 && d.fb_width > 2560u) || ((yuv || scaled) && d.src_w > 2560u);
        }
        if (!desktopPhys && !De352FormatIsYuv(d.format) &&
            d.src_w == outW && d.src_h == outH &&
            d.dst_w == outW && d.dst_h == outH) {
            desktopPhys = d.phys_addr[0];
            desktopTfbc = d.tfbc_16x4;
            desktopTfbcRgba = (d.format == De352FmtAbgr8888 || d.format == De352FmtXbgr8888);
        }
        active[activeCount++] = d;
    }
    if (srcId == 0u && activeCount > 0u) {
        DE352_CHANNEL_ID assigned[kMpoMaxPlanes] = {};
        if (AssignDisp0Channels(activeReqs, activeCount, assigned)) {
            for (ULONG i = 0u; i < activeCount; ++i) {
                active[i].channel = assigned[i];
            }
        }
    }

    const ULONG mpoPlaneCount = activeCount;
    if (mpoPlaneCount > 1u) {
        InterlockedIncrement(&g_StatMpoMultiFlips);
    }

    if (mpoPlaneCount > 0u) {
        /* Record active overlay descriptors in SourceSlot so ScanoutOnScreen protects their BOs. */
        src.UsingGopFb = false;
        if (desktopPhys) {
            src.ActivePhys = desktopPhys;
            src.ActiveTfbc16x4 = desktopTfbc;
            src.ActiveTfbcRgba = desktopTfbcRgba;
        }
        src.OverlayCount = mpoPlaneCount;
        for (ULONG k = 0u; k < DE352_MAX_PLANES_PER_DISP; ++k) {
            if (k < mpoPlaneCount) src.Overlays[k] = active[k];
            else RtlZeroMemory(&src.Overlays[k], sizeof(src.Overlays[k]));
        }

        /* Append hardware cursor on UI1 if active. */
        if (srcId == 0u && activeCount < DE352_MAX_PLANES_PER_DISP &&
            SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_CURSOR) &&
            src.Cursor.Allocated && src.Cursor.HasShape && src.Cursor.Visible &&
            src.Cursor.Width > 0u && src.Cursor.Height > 0u && src.Cursor.Phys.QuadPart > 0) {
            DE352_PLANE_DESC &cur = active[activeCount++];
            RtlZeroMemory(&cur, sizeof(cur));
            cur.enabled = true;
            cur.channel = De352ChanUi1;
            cur.format = De352FmtArgb8888;
            cur.z_order = 100u;
            cur.global_alpha = 255u;
            cur.ignore_pixel_alpha = false;
            cur.premultiplied = false;
            cur.src_w = cur.dst_w = src.Cursor.Width;
            cur.src_h = cur.dst_h = src.Cursor.Height;
            cur.dst_x = src.Cursor.X - src.Cursor.HotX;
            cur.dst_y = src.Cursor.Y - src.Cursor.HotY;
            cur.phys_addr[0] = static_cast<ULONGLONG>(src.Cursor.Phys.QuadPart);
            cur.pitch[0] = DE352_MAX_CURSOR_DIM * 4u;
        }

        if (a->Pipe.MappedAll && a->Pipe.De) {
            DE352_PLANE_PLAN plan = {};
            if (De352PlanPlanes(srcId, outW, outH, active, activeCount, &plan)) {
                De352HwApplyPlanePlan(a->Pipe.De, &plan);
            }
        }
    } else if (src.OverlayCount > 0u) {
        /* All MPO planes disabled: restore the last full-screen desktop primary + cursor
         * instead of applying a cursor-only plan that blanks the display. */
        src.OverlayCount = 0u;
        RtlZeroMemory(src.Overlays, sizeof(src.Overlays));
        if (a->Pipe.MappedAll && a->Pipe.De) {
            (void)ReapplySourcePlanes(a, srcId);
        }
    }

    if (srcId == 0u) {
        MpoTraceRecord(
            1u,
            (p->PlaneCount & 0xFFu) | ((trEnabledMask & 0xFFu) << 8) |
                ((trImmMask & 0xFFu) << 16) | ((trPhysMask & 0xFFu) << 24),
            (trInFlags0 & 0xFFu) | ((trInFlags1 & 0xFFu) << 8) |
                ((p->InputFlags.Value & 0xFFFFu) << 16),
            trPid0,
            trPid1);
    }
    InterlockedExchange(&g_MpoActive[srcId], 1);
    InterlockedExchange(&g_MpoFlipPending[srcId], 1);
    if (anyImmediate || InterlockedCompareExchange(&a->VsyncEnabled, 0, 0) == 0) {
        /* Guarantee CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2 fires to retire previous
         * primary DXGRESOURCE::m_Rundown even for immediate flips or paused VSync. */
        if (InterlockedCompareExchange(&a->VsyncTimerInit, 0, 0) != 0) {
            KeInsertQueueDpc(&a->VsyncDpc, nullptr, nullptr);
        }
    }
    if (InterlockedIncrement(&g_LogMpoFlip) <= 16) {
        SunxiGpuLog("SUNXI_KMD: SetVidPnAddrMPO3 src=%lu inPlanes=%u active=%lu multiFlips=%ld tfbd=%ld phys0=0x%llx%s phys1=0x%llx\n",
                    srcId, p->PlaneCount, activeCount, g_StatMpoMultiFlips, g_StatFlipDirectTfbd,
                    activeCount > 0u ? active[0].phys_addr[0] : 0ULL,
                    (activeCount > 0u && active[0].tfbc_16x4) ? "(TFBC)" : "",
                    activeCount > 1u ? active[1].phys_addr[0] : 0ULL);
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmPostMultiPlaneOverlayPresent(
    HANDLE hAdapter,
    const DXGKARG_POSTMULTIPLANEOVERLAYPRESENT *p)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(p);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmGetMultiPlaneOverlayCaps(
    HANDLE hAdapter,
    DXGKARG_GETMULTIPLANEOVERLAYCAPS *p)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a || !p) return STATUS_INVALID_PARAMETER;
    InterlockedIncrement(&g_StatMpoCapsCalls);
    p->OverlayCaps.Value = 0u;
    const ULONG kOneFloat = 0x3F800000u; /* IEEE-754 1.0f without touching FP regs */
    RtlCopyMemory(&p->MaxStretchFactor, &kOneFloat, sizeof(kOneFloat));
    RtlCopyMemory(&p->MaxShrinkFactor, &kOneFloat, sizeof(kOneFloat));
    if (!MpoActive() || p->VidPnSourceId != 0u) {
        p->MaxPlanes = 1u;
        p->MaxRGBPlanes = 1u;
        p->MaxYUVPlanes = 0u;
        return STATUS_SUCCESS;
    }
    p->MaxPlanes = kMpoMaxPlanes;
    p->MaxRGBPlanes = kMpoMaxPlanes;
    p->MaxYUVPlanes = 2u;
    const ULONG kStretch8  = 0x41000000u; /* IEEE-754 8.0f (no FP regs) */
    const ULONG kShrink025 = 0x3E800000u; /* IEEE-754 0.25f */
    RtlCopyMemory(&p->MaxStretchFactor, &kStretch8, sizeof(kStretch8));
    RtlCopyMemory(&p->MaxShrinkFactor, &kShrink025, sizeof(kShrink025));
    p->OverlayCaps.StretchRGB = 1u;
    p->OverlayCaps.StretchYUV = 1u;
    p->OverlayCaps.BilinearFilter = 1u;
    p->OverlayCaps.HighFilter = 1u;
    p->OverlayCaps.Immediate = 1u;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmGetPostCompositionCaps(
    HANDLE hAdapter,
    DXGKARG_GETPOSTCOMPOSITIONCAPS *p)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!p) return STATUS_INVALID_PARAMETER;
    const ULONG kOneFloat = 0x3F800000u; /* IEEE-754 1.0f without touching FP regs */
    RtlCopyMemory(&p->MaxStretchFactor, &kOneFloat, sizeof(kOneFloat));
    RtlCopyMemory(&p->MaxShrinkFactor, &kOneFloat, sizeof(kOneFloat));
    return STATUS_SUCCESS;
}

} // namespace sunxi_wddm
