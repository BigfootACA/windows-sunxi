/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "wddm_render_internal.hxx"

namespace sunxi_wddm {

/*
 * GDI hardware acceleration (1.0.0.221, Parameters\GdiAccel).
 *
 * With SupportKernelModeCommandBuffer, GDI (and CDD) send their drawing as
 * DXGK_RENDERKM_COMMAND lists to DxgkDdiRenderKm instead of drawing with the
 * CPU into staging copies, and DWM's redirection surfaces become GDI TEXTURE
 * allocations: windowed presents land in them (GPU-written, see ZcGpuDstEscape)
 * and DWM samples their pages directly (SUNXI_WDDM_SHARE_ESC_GDIPAGES). The
 * commands themselves are run here on the CPU, on the aperture pages (all GDI
 * surfaces are cached aperture allocations). RenderKm copies them, with their
 * rectangles and resolved allocations, into a GdiBatch; the batch rides a
 * deferred job (ZcJob::Gdi), so the worker runs it after every present queued
 * before it and the DMA buffer's fence is reported only after it.
 * Semantics: MSDN DXGK_GDIARG_* (nearest sampling as COLORONCOLOR, the
 * ClearType formula with the 512x16 A8 gamma table).
 */
constexpr ULONG kGdiBatchMagic = 'bGxS';
constexpr ULONG kGdiDmaMagic = 'dGxS';      /* first ULONG of its DMA buffer: WddmPatch leaves it */
constexpr ULONG kGdiMaxRects = 16384u;      /* per command */
constexpr ULONG kGdiAllocs = 4u;            /* Dst, Src, Gamma, Alpha */

struct GdiOp {
    DXGK_RENDERKM_COMMAND Cmd;              /* as given (pSubRects unused: Rects) */
    WddmAllocation *A[kGdiAllocs];
    ULONG Off[kGdiAllocs];                  /* where the rows start in the first page (EXISTINGSYSMEM under GpuMmu) */
    ULONG RectCount;
    ULONG Bytes;                            /* to the next GdiOp */
    RECT Rects[1];
};

struct GdiBatch {
    ULONG Magic;
    ULONG Count;
    SIZE_T Bytes;
    LONGLONG BuiltAt;
    UINT64 DstBits;                         /* GdiTokenBit of the surfaces written */
    ULONGLONG Data[1];                      /* GdiOps */
};

volatile LONG64 g_GdiStat[8];   /* batches, ops, ops failed, run us, by op: bitblt, colorfill, alphablend+stretch+transparent, cleartype */
volatile LONG g_LogGdi;

struct GdiSurf {
    UCHAR *Va;
    SIZE_T Bytes;
    ULONG Pitch;
    LONG W, H;
    ULONG Bpp;
    bool Rgba;
    bool Flush;      /* the GPU may read it: clean the lines written */
};

bool GdiSurfMap(Adapter *a, WddmAllocation *alloc, GdiSurf *s, ULONG off, ULONG pitch = 0u)
{
    RtlZeroMemory(s, sizeof(*s));
    if (!alloc || !alloc->Width || !alloc->Height) return false;
    SIZE_T bytes = 0u;
    UCHAR *va = ResolveAllocPtr(a, alloc, alloc->SegmentId, static_cast<ULONGLONG>(alloc->SegmentAddr.QuadPart), &bytes);
    if (off && va && !alloc->ApertureMdl && alloc->PteMdl) {
        const SIZE_T len = MmGetMdlByteCount(alloc->PteMdl);
        if (len <= off) return false;
        va += off;
        bytes = min(alloc->SizeBytes, len - off);
    }
    if (!va || !bytes) return false;
    s->Bpp = GdiBytesPerPixel(alloc->Format);
    s->Pitch = pitch ? pitch : (alloc->Pitch ? alloc->Pitch : alloc->Width * s->Bpp);
    s->W = static_cast<LONG>(alloc->Width);
    s->H = static_cast<LONG>(alloc->Height);
    const SIZE_T row = static_cast<SIZE_T>(s->W) * s->Bpp;
    if (s->Pitch < row || bytes < row) return false;
    const SIZE_T rows = (bytes - row) / s->Pitch + 1u;   /* rows that fit in the mapping */
    if (rows < static_cast<SIZE_T>(s->H)) s->H = static_cast<LONG>(rows);
    s->Va = va;
    s->Bytes = bytes;
    s->Rgba = IsRgbaOrder(alloc->Format);
    const ULONG t = (alloc->Flags & SUNXI_WDDM_ALLOC_GDI) ? alloc->GdiType : 0u;
    s->Flush = t != static_cast<ULONG>(D3DKMDT_GDISURFACE_STAGING_CPUVISIBLE) &&
               t != static_cast<ULONG>(D3DKMDT_GDISURFACE_EXISTINGSYSMEM) &&
               t != static_cast<ULONG>(D3DKMDT_GDISURFACE_LOOKUPTABLE);
    return true;
}

inline UCHAR *GdiPx(const GdiSurf &s, LONG x, LONG y)
{
    return s.Va + static_cast<SIZE_T>(y) * s.Pitch + static_cast<SIZE_T>(x) * s.Bpp;
}

inline ULONG GdiSwapRB(ULONG v)
{
    return (v & 0xFF00FF00u) | ((v >> 16) & 0xFFu) | ((v & 0xFFu) << 16);
}

/* A GDI ROP3 (index bit = P<<2 | S<<1 | D) on 32 bits at once. */
inline ULONG GdiRop3(ULONG rop, ULONG p, ULONG s, ULONG d)
{
    ULONG r = 0u;
    for (ULONG i = 0; i < 8u; ++i) {
        if (rop & (1u << i)) r |= ((i & 4u) ? p : ~p) & ((i & 2u) ? s : ~s) & ((i & 1u) ? d : ~d);
    }
    return r;
}

/* r clipped to the surface; false = nothing left. */
inline bool GdiClip(RECT *r, const GdiSurf &s)
{
    r->left = max(r->left, 0L);
    r->top = max(r->top, 0L);
    r->right = min(r->right, s.W);
    r->bottom = min(r->bottom, s.H);
    return r->left < r->right && r->top < r->bottom;
}

/* Nearest source coordinate (MSDN, the truncating form). */
inline LONG GdiMap1(LONG d, LONG dLo, LONG dHi, LONG sLo, LONG sHi)
{
    const LONGLONG wd = dHi - dLo, ws = sHi - sLo;
    if (wd <= 0) return sLo;
    return sLo + static_cast<LONG>(((2LL * (d - dLo) + 1LL) * ws) / (2LL * wd));
}

inline ULONG GdiMul255(ULONG a, ULONG b)
{
    const ULONG t = a * b + 128u;
    return (t + (t >> 8)) >> 8;
}

VOID GdiFlush(const GdiSurf &d, const RECT *rects, ULONG n)
{
    if (d.Flush) ZcFlushRows(d.Va, d.Bytes, d.Pitch, rects, n, static_cast<ULONG>(d.H));
}

/* rop3 for the named BitBlt / ColorFill operations. */
ULONG GdiBltRop(WORD rop, WORD rop3)
{
    switch (rop) {
    case DXGK_GDIROP_SRCCOPY: return 0xCCu;
    case DXGK_GDIROP_SRCINVERT: return 0x66u;
    case DXGK_GDIROP_SRCAND: return 0x88u;
    case DXGK_GDIROP_SRCOR: return 0xEEu;
    case DXGK_GDIROP_ROP3: return rop3 & 0xFFu;
    default: return 0x100u;
    }
}

ULONG GdiFillRop(WORD rop, WORD rop3)
{
    switch (rop) {
    case DXGK_GDIROPCF_PATCOPY: return 0xF0u;
    case DXGK_GDIROPCF_PATINVERT: return 0x5Au;
    case DXGK_GDIROPCF_PDXN: return 0xA5u;
    case DXGK_GDIROPCF_DSTINVERT: return 0x55u;
    case DXGK_GDIROPCF_PATAND: return 0xA0u;
    case DXGK_GDIROPCF_PATOR: return 0xFAu;
    case DXGK_GDIROPCF_ROP3: return rop3 & 0xFFu;
    default: return 0x100u;
    }
}

bool GdiBitBlt(const GdiSurf &d, const GdiSurf &s, bool same, const DXGK_GDIARG_BITBLT &c, const RECT *rects, ULONG n)
{
    const ULONG rop = GdiBltRop(c.Rop, c.Rop3);
    if (rop > 0xFFu || s.Bpp != d.Bpp) return false;
    const bool swap = d.Bpp == 4u && s.Rgba != d.Rgba;
    const LONG ox = c.SrcRect.left - c.DstRect.left, oy = c.SrcRect.top - c.DstRect.top;
    for (ULONG i = 0; i < n; ++i) {
        RECT r = rects[i];
        if (!GdiClip(&r, d)) continue;
        /* The source side clipped too. */
        if (r.left + ox < 0) r.left = -ox;
        if (r.top + oy < 0) r.top = -oy;
        if (r.right + ox > s.W) r.right = s.W - ox;
        if (r.bottom + oy > s.H) r.bottom = s.H - oy;
        if (r.left >= r.right || r.top >= r.bottom) continue;
        const LONG w = r.right - r.left;
        /* Same surface: rows and pixels in the order that does not overwrite unread source. */
        const bool up = same && oy < 0;
        const bool left = same && oy == 0 && ox < 0;
        for (LONG k = 0; k < r.bottom - r.top; ++k) {
            const LONG y = up ? r.bottom - 1 - k : r.top + k;
            UCHAR *dp = GdiPx(d, r.left, y);
            const UCHAR *sp = GdiPx(s, r.left + ox, y + oy);
            if (rop == 0xCCu && !swap) {
                RtlMoveMemory(dp, sp, static_cast<SIZE_T>(w) * d.Bpp);
                continue;
            }
            for (LONG m = 0; m < w; ++m) {
                const LONG x = left ? w - 1 - m : m;
                if (d.Bpp == 4u) {
                    ULONG sv = reinterpret_cast<const ULONG *>(sp)[x];
                    if (swap) sv = GdiSwapRB(sv);
                    ULONG &dv = reinterpret_cast<ULONG *>(dp)[x];
                    dv = rop == 0xCCu ? sv : GdiRop3(rop, 0u, sv, dv);
                } else {
                    dp[x] = static_cast<UCHAR>(GdiRop3(rop, 0u, sp[x], dp[x]));
                }
            }
        }
    }
    GdiFlush(d, rects, n);
    return true;
}

bool GdiColorFill(const GdiSurf &d, const DXGK_GDIARG_COLORFILL &c, const RECT *rects, ULONG n)
{
    const ULONG rop = GdiFillRop(c.Rop, c.Rop3);
    if (rop > 0xFFu) return false;
    const ULONG pat = d.Bpp == 4u ? c.Color : (c.Color & 0xFFu) * 0x01010101u;
    for (ULONG i = 0; i < n; ++i) {
        RECT r = rects[i];
        if (!GdiClip(&r, d)) continue;
        const LONG w = r.right - r.left;
        for (LONG y = r.top; y < r.bottom; ++y) {
            UCHAR *dp = GdiPx(d, r.left, y);
            if (d.Bpp == 4u) {
                auto *p32 = reinterpret_cast<ULONG *>(dp);
                if (rop == 0xF0u) {
                    for (LONG x = 0; x < w; ++x) p32[x] = pat;
                } else {
                    for (LONG x = 0; x < w; ++x) p32[x] = GdiRop3(rop, pat, 0u, p32[x]);
                }
            } else if (rop == 0xF0u) {
                RtlFillMemory(dp, static_cast<SIZE_T>(w), static_cast<UCHAR>(pat));
            } else {
                for (LONG x = 0; x < w; ++x) dp[x] = static_cast<UCHAR>(GdiRop3(rop, pat, 0u, dp[x]));
            }
        }
    }
    GdiFlush(d, rects, n);
    return true;
}

/* AlphaBlend, StretchBlt, TransparentBlt: nearest source pixel for each destination pixel. */
enum class GdiStretchKind { Alpha, Copy, Key };

bool GdiStretch(const GdiSurf &d, const GdiSurf &s, GdiStretchKind kind, const RECT &sr, const RECT &dr,
                const RECT *rects, ULONG n, ULONG sca, bool srcAlpha, ULONG key, bool honorAlpha)
{
    if (d.Bpp != 4u || s.Bpp != 4u) return false;
    const bool swap = s.Rgba != d.Rgba;
    for (ULONG i = 0; i < n; ++i) {
        RECT r = rects[i];
        if (!GdiClip(&r, d)) continue;
        for (LONG y = r.top; y < r.bottom; ++y) {
            const LONG ys = GdiMap1(y, dr.top, dr.bottom, sr.top, sr.bottom);
            if (ys < 0 || ys >= s.H) continue;
            auto *dp = reinterpret_cast<ULONG *>(GdiPx(d, 0, y));
            const auto *sp = reinterpret_cast<const ULONG *>(GdiPx(s, 0, ys));
            for (LONG x = r.left; x < r.right; ++x) {
                const LONG xs = GdiMap1(x, dr.left, dr.right, sr.left, sr.right);
                if (xs < 0 || xs >= s.W) continue;
                ULONG sv = sp[xs];
                if (kind == GdiStretchKind::Key) {
                    /* The key is in the source's (A8R8G8B8) terms. */
                    const ULONG cmp = s.Rgba ? GdiSwapRB(sv) : sv;
                    if ((honorAlpha ? cmp : (cmp & 0x00FFFFFFu)) == key) continue;
                }
                if (swap) sv = GdiSwapRB(sv);
                if (kind != GdiStretchKind::Alpha) {
                    dp[x] = sv;
                    continue;
                }
                /* AC_SRC_OVER: premultiplied source with its alpha, scaled by the constant. */
                const ULONG dv = dp[x];
                ULONG out = 0u;
                if (srcAlpha) {
                    const ULONG sa = GdiMul255(sv >> 24, sca);
                    for (ULONG sh = 0; sh < 32u; sh += 8u) {
                        const ULONG sc = GdiMul255((sv >> sh) & 0xFFu, sca);
                        const ULONG dc = GdiMul255((dv >> sh) & 0xFFu, 255u - sa);
                        out |= min(sc + dc, 255u) << sh;
                    }
                } else {
                    for (ULONG sh = 0; sh < 32u; sh += 8u) {
                        const ULONG v = GdiMul255((sv >> sh) & 0xFFu, sca) + GdiMul255((dv >> sh) & 0xFFu, 255u - sca);
                        out |= min(v, 255u) << sh;
                    }
                }
                dp[x] = out;
            }
        }
    }
    GdiFlush(d, rects, n);
    return true;
}

bool GdiClearType(const GdiSurf &d, const GdiSurf &alpha, const GdiSurf *gamma, const DXGK_GDIARG_CLEARTYPEBLEND &c,
                  const RECT *rects, ULONG n)
{
    if (d.Bpp != 4u || alpha.Bpp != 4u) return false;
    const UCHAR *gt = nullptr, *igt = nullptr;
    if (c.Gamma != D3DKM_INVALID_GAMMA_INDEX) {
        if (!gamma || gamma->Bpp != 1u || c.Gamma >= 16u || static_cast<LONG>(c.Gamma) >= gamma->H || gamma->W < 512)
            return false;
        gt = gamma->Va + static_cast<SIZE_T>(c.Gamma) * gamma->Pitch;
        igt = gt + 256;
    }
    /* Colours in A8R8G8B8: channel k of a pixel value at bit 8*k (b, g, r). */
    for (ULONG i = 0; i < n; ++i) {
        RECT r = rects[i];
        if (!GdiClip(&r, d)) continue;
        for (LONG y = r.top; y < r.bottom; ++y) {
            const LONG ay = y + c.DstToAlphaOffsetY;
            if (ay < 0 || ay >= alpha.H) continue;
            auto *dp = reinterpret_cast<ULONG *>(GdiPx(d, 0, y));
            const auto *ap = reinterpret_cast<const ULONG *>(GdiPx(alpha, 0, ay));
            for (LONG x = r.left; x < r.right; ++x) {
                const LONG ax = x + c.DstToAlphaOffsetX;
                if (ax < 0 || ax >= alpha.W) continue;
                const ULONG av = alpha.Rgba ? GdiSwapRB(ap[ax]) : ap[ax];
                if (!(av & 0x00FFFFFFu)) continue;   /* A == 0: the destination stays */
                ULONG dv = d.Rgba ? GdiSwapRB(dp[x]) : dp[x];
                ULONG out = dv & 0xFF000000u;
                const ULONG ar = (av >> 16) & 0xFFu, ag = (av >> 8) & 0xFFu;
                for (ULONG sh = 0; sh < 24u; sh += 8u) {
                    const ULONG a = (av >> sh) & 0xFFu;
                    const ULONG dc = (dv >> sh) & 0xFFu;
                    const ULONG fc = (c.Color >> sh) & 0xFFu;
                    ULONG o;
                    if (gt) {
                        if (a == 0u) {
                            o = dc;
                        } else if (a == 255u) {
                            o = (c.Color2 >> sh) & 0xFFu;
                        } else {
                            const ULONG t = gt[dc];
                            o = igt[(t * (255u - a) + fc * a + 127u) / 255u];
                        }
                    } else {
                        const ULONG k = fc >= dc ? ar : ag;
                        o = (dc * (255u - k) + fc * k + 127u) / 255u;
                    }
                    out |= o << sh;
                }
                dp[x] = d.Rgba ? GdiSwapRB(out) : out;
            }
        }
    }
    GdiFlush(d, rects, n);
    return true;
}

/* The deferred-job worker, PASSIVE_LEVEL: every command of the batch, in order. */
VOID GdiRunBatch(Adapter *a, GdiBatch *b)
{
    if (!a || !b || b->Magic != kGdiBatchMagic) return;
    LARGE_INTEGER f = {}, t0 = KeQueryPerformanceCounter(&f);
    const UCHAR *cur = reinterpret_cast<const UCHAR *>(b->Data);
    const UCHAR *end = reinterpret_cast<const UCHAR *>(b) + b->Bytes;
    ULONG failed = 0u;
    for (ULONG k = 0; k < b->Count && cur + FIELD_OFFSET(GdiOp, Rects) <= end; ++k) {
        const auto *op = reinterpret_cast<const GdiOp *>(cur);
        cur += op->Bytes;
        GdiSurf d = {}, s = {}, g = {};
        bool ok = false;
        const auto &cmd = op->Cmd;
        switch (cmd.OpCode) {
        case DXGK_GDIOP_BITBLT:
            ok = GdiSurfMap(a, op->A[0], &d, op->Off[0]) && GdiSurfMap(a, op->A[1], &s, op->Off[1]) &&
                 GdiBitBlt(d, s, op->A[0] == op->A[1], cmd.Command.BitBlt, op->Rects, op->RectCount);
            InterlockedIncrement64(&g_GdiStat[4]);
            break;
        case DXGK_GDIOP_COLORFILL:
            ok = GdiSurfMap(a, op->A[0], &d, op->Off[0]) && GdiColorFill(d, cmd.Command.ColorFill, op->Rects, op->RectCount);
            InterlockedIncrement64(&g_GdiStat[5]);
            break;
        case DXGK_GDIOP_ALPHABLEND: {
            const auto &c = cmd.Command.AlphaBlend;
            ok = GdiSurfMap(a, op->A[0], &d, op->Off[0]) && GdiSurfMap(a, op->A[1], &s, op->Off[1]) &&
                 GdiStretch(d, s, GdiStretchKind::Alpha, c.SrcRect, c.DstRect, op->Rects, op->RectCount,
                            c.SourceConstantAlpha, c.SourceHasAlpha != FALSE, 0u, false);
            InterlockedIncrement64(&g_GdiStat[6]);
            break;
        }
        case DXGK_GDIOP_STRETCHBLT: {
            const auto &c = cmd.Command.StretchBlt;
            ok = GdiSurfMap(a, op->A[0], &d, op->Off[0]) && GdiSurfMap(a, op->A[1], &s, op->Off[1]) &&
                 GdiStretch(d, s, GdiStretchKind::Copy, c.SrcRect, c.DstRect, op->Rects, op->RectCount, 255u, false, 0u, false);
            InterlockedIncrement64(&g_GdiStat[6]);
            break;
        }
        case DXGK_GDIOP_TRANSPARENTBLT: {
            const auto &c = cmd.Command.TransparentBlt;
            ok = GdiSurfMap(a, op->A[0], &d, op->Off[0]) && GdiSurfMap(a, op->A[1], &s, op->Off[1]) &&
                 GdiStretch(d, s, GdiStretchKind::Key, c.SrcRect, c.DstRect, op->Rects, op->RectCount, 255u, false,
                            c.Color, c.Flags.HonorAlpha != 0u);
            InterlockedIncrement64(&g_GdiStat[6]);
            break;
        }
        case DXGK_GDIOP_CLEARTYPEBLEND: {
            const auto &c = cmd.Command.ClearTypeBlend;
            const bool haveGamma = op->A[2] && GdiSurfMap(a, op->A[2], &g, op->Off[2]);
            ok = GdiSurfMap(a, op->A[0], &d, op->Off[0]) && GdiSurfMap(a, op->A[3], &s, op->Off[3], c.AlphaSurfPitch) &&
                 GdiClearType(d, s, haveGamma ? &g : nullptr, c, op->Rects, op->RectCount);
            InterlockedIncrement64(&g_GdiStat[7]);
            break;
        }
        default:
            ok = true;   /* DXGK_GDIOP_ESCAPE and unknown: ignored */
            break;
        }
        /* Every command, when an ETW session listens: what went where, and the middle pixel on both sides after it. */
        if (TraceLoggingProviderEnabled(SunxiTrace, 0, 0)) {
            const RECT &r0 = op->Rects[0], &sr = cmd.Command.BitBlt.SrcRect;   /* SrcRect comes first in every command with a source */
            const bool haveSrc = op->A[1] != nullptr;
            const LONG mx = (r0.left + r0.right) / 2, my = (r0.top + r0.bottom) / 2;
            const LONG nx = (sr.left + sr.right) / 2, ny = (sr.top + sr.bottom) / 2;
            const ULONG dpx = d.Va && d.Bpp == 4u && mx >= 0 && my >= 0 && mx < d.W && my < d.H
                ? *reinterpret_cast<const ULONG *>(GdiPx(d, mx, my)) : 0xDEADu;
            const ULONG spx = haveSrc && s.Va && s.Bpp == 4u && nx >= 0 && ny >= 0 && nx < s.W && ny < s.H
                ? *reinterpret_cast<const ULONG *>(GdiPx(s, nx, ny)) : 0xDEADu;
            TraceLoggingWrite(SunxiTrace, "GdiOp",
                TraceLoggingUInt32(static_cast<ULONG>(cmd.OpCode), "Op"), TraceLoggingBoolean(ok, "Ok"),
                TraceLoggingHexUInt64(op->A[0] ? op->A[0]->ShareToken : 0u, "Dst"),
                TraceLoggingUInt32(op->A[0] ? op->A[0]->Width : 0u, "DstW"), TraceLoggingUInt32(op->A[0] ? op->A[0]->Height : 0u, "DstH"),
                TraceLoggingUInt32(op->A[0] ? op->A[0]->GdiType : 0u, "DstType"),
                TraceLoggingHexUInt64(haveSrc ? op->A[1]->ShareToken : 0u, "Src"),
                TraceLoggingUInt32(haveSrc ? op->A[1]->Width : 0u, "SrcW"), TraceLoggingUInt32(haveSrc ? op->A[1]->Height : 0u, "SrcH"),
                TraceLoggingUInt32(haveSrc ? op->A[1]->GdiType : 0u, "SrcType"),
                TraceLoggingInt32(r0.left, "L"), TraceLoggingInt32(r0.top, "T"), TraceLoggingInt32(r0.right, "R"), TraceLoggingInt32(r0.bottom, "B"),
                TraceLoggingUInt32(op->RectCount, "Rects"), TraceLoggingHexUInt32(dpx, "DstPixel"), TraceLoggingHexUInt32(spx, "SrcPixel"));
        }
        if (!ok) {
            ++failed;
            if (InterlockedIncrement(&g_LogGdi) <= 24) {
                SunxiGpuLog("SUNXI_KMD: GDI op %lu not run: dst %p (%lux%lu fmt %lu seg %lu mdl %p) src %p rects %lu\n",
                            static_cast<ULONG>(cmd.OpCode), op->A[0], op->A[0] ? op->A[0]->Width : 0u,
                            op->A[0] ? op->A[0]->Height : 0u, op->A[0] ? static_cast<ULONG>(op->A[0]->Format) : 0u,
                            op->A[0] ? op->A[0]->SegmentId : 0u, op->A[0] ? op->A[0]->ApertureMdl : nullptr, op->A[1],
                            op->RectCount);
            }
        }
    }
    const LARGE_INTEGER t1 = KeQueryPerformanceCounter(nullptr);
    const LONG64 batches = InterlockedIncrement64(&g_GdiStat[0]);
    InterlockedAdd64(&g_GdiStat[1], b->Count);
    InterlockedAdd64(&g_GdiStat[2], failed);
    if (f.QuadPart) InterlockedAdd64(&g_GdiStat[3], (t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart);
    if ((batches & 1023) == 1) {
        SunxiGpuLog("SUNXI_KMD: GDI batches %lld, ops %lld (bitblt %lld, fill %lld, blend/stretch/key %lld, cleartype %lld), "
                    "not run %lld, %lld us in all, %ld surfaces did not fit the table\n",
                    batches, InterlockedCompareExchange64(&g_GdiStat[1], 0, 0), InterlockedCompareExchange64(&g_GdiStat[4], 0, 0),
                    InterlockedCompareExchange64(&g_GdiStat[5], 0, 0), InterlockedCompareExchange64(&g_GdiStat[6], 0, 0),
                    InterlockedCompareExchange64(&g_GdiStat[7], 0, 0), InterlockedCompareExchange64(&g_GdiStat[2], 0, 0),
                    InterlockedCompareExchange64(&g_GdiStat[3], 0, 0), g_GdiSurfaceFull);
    }
}

VOID GdiFreeBatch(GdiBatch *b)
{
    if (b) {
        b->Magic = 0u;
        ExFreePoolWithTag(b, kWddmPoolTag);
    }
}

/* The fields every GDI command has, by opcode: rectangles and allocation-list indices. */
bool GdiCmdInfo(const DXGK_RENDERKM_COMMAND *c, ULONG *nRects, const RECT **rects, ULONG idx[kGdiAllocs],
                SIZE_T *argBytes)
{
    for (ULONG i = 0; i < kGdiAllocs; ++i) idx[i] = MAXULONG;
    const auto &u = c->Command;
    switch (c->OpCode) {
    case DXGK_GDIOP_BITBLT:
        *nRects = u.BitBlt.NumSubRects; *rects = u.BitBlt.pSubRects;
        idx[0] = u.BitBlt.DstAllocationIndex; idx[1] = u.BitBlt.SrcAllocationIndex;
        *argBytes = sizeof(u.BitBlt);
        return true;
    case DXGK_GDIOP_COLORFILL:
        *nRects = u.ColorFill.NumSubRects; *rects = u.ColorFill.pSubRects;
        idx[0] = u.ColorFill.DstAllocationIndex;
        *argBytes = sizeof(u.ColorFill);
        return true;
    case DXGK_GDIOP_ALPHABLEND:
        *nRects = u.AlphaBlend.NumSubRects; *rects = u.AlphaBlend.pSubRects;
        idx[0] = u.AlphaBlend.DstAllocationIndex; idx[1] = u.AlphaBlend.SrcAllocationIndex;
        *argBytes = sizeof(u.AlphaBlend);
        return true;
    case DXGK_GDIOP_STRETCHBLT:
        *nRects = u.StretchBlt.NumSubRects; *rects = u.StretchBlt.pSubRects;
        idx[0] = u.StretchBlt.DstAllocationIndex; idx[1] = u.StretchBlt.SrcAllocationIndex;
        *argBytes = sizeof(u.StretchBlt);
        return true;
    case DXGK_GDIOP_TRANSPARENTBLT:
        *nRects = u.TransparentBlt.NumSubRects; *rects = u.TransparentBlt.pSubRects;
        idx[0] = u.TransparentBlt.DstAllocationIndex; idx[1] = u.TransparentBlt.SrcAllocationIndex;
        *argBytes = sizeof(u.TransparentBlt);
        return true;
    case DXGK_GDIOP_CLEARTYPEBLEND:
        *nRects = u.ClearTypeBlend.NumSubRects; *rects = u.ClearTypeBlend.pSubRects;
        idx[0] = u.ClearTypeBlend.DstAllocationIndex;
        idx[2] = u.ClearTypeBlend.Gamma != D3DKM_INVALID_GAMMA_INDEX ? u.ClearTypeBlend.GammaSurfAllocationIndex : MAXULONG;
        idx[3] = u.ClearTypeBlend.AlphaSurfAllocationIndex;
        *argBytes = sizeof(u.ClearTypeBlend);
        return true;
    default:
        *nRects = 0u; *rects = nullptr; *argBytes = 0u;
        return false;
    }
}

/* The commands of a RenderKm / RenderGdi call, checked and copied: *out = the batch, nullptr when there is
 * nothing to draw. gpuVa: the list holds GPU virtual addresses (RenderGdi). */
static NTSTATUS GdiRecord(const VOID *command, UINT commandLength, const DXGK_ALLOCATIONLIST *list, UINT listSize,
                          bool gpuVa, GdiBatch **outBatch, ULONG *outCount)
{
    *outBatch = nullptr;
    *outCount = 0u;
    const auto *start = static_cast<const UCHAR *>(command);
    const auto *end = start + commandLength;
    const SIZE_T kHdr = FIELD_OFFSET(DXGK_RENDERKM_COMMAND, Command);

    /* Pass 1: check every command, size the batch. */
    SIZE_T total = FIELD_OFFSET(GdiBatch, Data);
    ULONG count = 0u;
    for (const UCHAR *cur = start; cur < end;) {
        if (static_cast<SIZE_T>(end - cur) < kHdr) return STATUS_INVALID_USER_BUFFER;
        const auto *c = reinterpret_cast<const DXGK_RENDERKM_COMMAND *>(cur);
        if (c->CommandSize < kHdr || c->CommandSize > static_cast<SIZE_T>(end - cur)) return STATUS_INVALID_USER_BUFFER;
        cur += c->CommandSize;
        ULONG n = 0u, idx[kGdiAllocs];
        const RECT *rects = nullptr;
        SIZE_T argBytes = 0u;
        if (!GdiCmdInfo(c, &n, &rects, idx, &argBytes)) {
            if (c->OpCode == DXGK_GDIOP_ESCAPE) continue;
            return STATUS_INVALID_PARAMETER;
        }
        if (c->CommandSize < kHdr + argBytes || n > kGdiMaxRects || (n && !rects)) return STATUS_INVALID_PARAMETER;
        for (ULONG i = 0; i < kGdiAllocs; ++i) {
            if (idx[i] == MAXULONG) continue;
            if (idx[i] >= listSize || !AsValidWddmAlloc(list[idx[i]].hDeviceSpecificAllocation))
                return STATUS_INVALID_HANDLE;
        }
        const SIZE_T opBytes = (FIELD_OFFSET(GdiOp, Rects) + static_cast<SIZE_T>(max(n, 1u)) * sizeof(RECT) + 7u) & ~static_cast<SIZE_T>(7u);
        total += opBytes;
        ++count;
    }

    /* Pass 2: the batch. */
    GdiBatch *b = nullptr;
    if (count) {
        b = static_cast<GdiBatch *>(ExAllocatePool2(POOL_FLAG_NON_PAGED, total, kWddmPoolTag));
        if (!b) return STATUS_NO_MEMORY;
        b->Magic = kGdiBatchMagic;
        b->Count = count;
        b->Bytes = total;
        b->BuiltAt = static_cast<LONGLONG>(KeQueryInterruptTime());
        b->DstBits = 0ULL;
        auto *out = reinterpret_cast<UCHAR *>(b->Data);
        for (const UCHAR *cur = start; cur < end;) {
            const auto *c = reinterpret_cast<const DXGK_RENDERKM_COMMAND *>(cur);
            cur += c->CommandSize;
            ULONG n = 0u, idx[kGdiAllocs];
            const RECT *rects = nullptr;
            SIZE_T argBytes = 0u;
            if (!GdiCmdInfo(c, &n, &rects, idx, &argBytes)) continue;
            auto *op = reinterpret_cast<GdiOp *>(out);
            const SIZE_T opBytes = (FIELD_OFFSET(GdiOp, Rects) + static_cast<SIZE_T>(max(n, 1u)) * sizeof(RECT) + 7u) & ~static_cast<SIZE_T>(7u);
            RtlZeroMemory(op, opBytes);
            RtlCopyMemory(&op->Cmd, c, min(static_cast<SIZE_T>(c->CommandSize), sizeof(op->Cmd)));
            for (ULONG i = 0; i < kGdiAllocs; ++i) {
                if (idx[i] == MAXULONG) continue;
                op->A[i] = AsValidWddmAlloc(list[idx[i]].hDeviceSpecificAllocation);
                /* No aperture MDL tells where in its first page GDI's own memory starts: the address does. */
                if (gpuVa) op->Off[i] = static_cast<ULONG>(list[idx[i]].VirtualAddress & (PAGE_SIZE - 1u));
            }
            if (op->A[0]) b->DstBits |= GdiTokenBit(op->A[0]->ShareToken);
            if (n) {
                RtlCopyMemory(op->Rects, rects, n * sizeof(RECT));
                op->RectCount = n;
            } else {
                /* No sub-rectangles: the destination rectangle (clipped when run). */
                op->Rects[0] = c->OpCode == DXGK_GDIOP_COLORFILL ? c->Command.ColorFill.DstRect
                             : c->OpCode == DXGK_GDIOP_CLEARTYPEBLEND ? c->Command.ClearTypeBlend.DstRect
                             : c->Command.BitBlt.DstRect;   /* DstRect is at offset 16 in BitBlt/AlphaBlend/TransparentBlt/StretchBlt */
                op->RectCount = 1u;
            }
            op->Bytes = static_cast<ULONG>(opBytes);
            out += opBytes;
        }
    }

    *outBatch = b;
    *outCount = count;
    return STATUS_SUCCESS;
}

/* Hand the batch to the deferred-job worker; the job travels in the DMA buffer's private data. */
static VOID GdiQueue(Adapter *a, GdiBatch *b, ULONG count, VOID *priv)
{
    if (!b) return;
    ULONG job = 0u;
    if (!ZcQueueGdi(a, b, b->DstBits, &job)) {
        GdiFreeBatch(b);
        static volatile LONG s_full;
        if (InterlockedIncrement(&s_full) <= 8) SunxiGpuLog("SUNXI_KMD: GDI batch of %lu ops dropped: no deferred job free\n", count);
        return;   /* the drawing is lost, the device lives on */
    }
    auto *zp = static_cast<ZcPresentPriv *>(priv);
    zp->Magic = kZcPrivMagic;
    zp->Job = job;
}

NTSTATUS APIENTRY WddmRenderKm(HANDLE hContext, DXGKARG_RENDER *p)
{
    DdiTimer ddiTimer(kDdiRender);
    auto *ctx = static_cast<WddmContext *>(hContext);
    if (!ctx || !ctx->Device || !ctx->Device->Owner || !p || !p->pCommand) return STATUS_INVALID_PARAMETER;
    Adapter *a = ctx->Device->Owner;
    if (!p->pDmaBufferPrivateData || p->DmaBufferPrivateDataSize < sizeof(ZcPresentPriv) || !p->pDmaBuffer ||
        p->DmaSize < 2u * sizeof(ULONG))
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(p->pDmaBufferPrivateData, sizeof(ZcPresentPriv));

    GdiBatch *b = nullptr;
    ULONG count = 0u;
    const NTSTATUS st = GdiRecord(p->pCommand, p->CommandLength, p->pAllocationList, p->AllocationListSize, false, &b, &count);
    if (!NT_SUCCESS(st)) return st;

    /* The DMA buffer: a marker, then one patch location per allocation so every
     * allocation of the list is resident when the job runs. */
    auto *dma = static_cast<UCHAR *>(p->pDmaBuffer);
    auto *words = reinterpret_cast<ULONG *>(dma);
    const ULONG maxWords = p->DmaSize / sizeof(ULONG);
    ULONG used = 2u;
    words[0] = kGdiDmaMagic;
    words[1] = count;
    D3DDDI_PATCHLOCATIONLIST *pl = p->pPatchLocationListOut;
    ULONG plLeft = pl ? p->PatchLocationListOutSize : 0u;
    for (UINT i = 0; i < p->AllocationListSize && used < maxWords && plLeft; ++i) {
        if (!p->pAllocationList[i].hDeviceSpecificAllocation) continue;
        words[used] = 0u;
        RtlZeroMemory(pl, sizeof(*pl));
        pl->AllocationIndex = i;
        pl->SlotId = i;
        pl->PatchOffset = used * sizeof(ULONG);
        ++pl;
        --plLeft;
        ++used;
    }
    p->pPatchLocationListOut = pl;
    p->pDmaBuffer = dma + used * sizeof(ULONG);
    p->pCommand = static_cast<const UCHAR *>(p->pCommand) + p->CommandLength;

    GdiQueue(a, b, count, p->pDmaBufferPrivateData);
    return STATUS_SUCCESS;
}

/* The same for contexts with GPU virtual addresses: DXGKRNL keeps the list resident, nothing to patch. */
NTSTATUS APIENTRY WddmRenderGdi(HANDLE hContext, DXGKARG_RENDERGDI *p)
{
    DdiTimer ddiTimer(kDdiRender);
    auto *ctx = static_cast<WddmContext *>(hContext);
    if (!ctx || !ctx->Device || !ctx->Device->Owner || !p || !p->pCommand) return STATUS_INVALID_PARAMETER;
    if (!p->pDmaBufferPrivateData || p->DmaBufferPrivateDataSize < sizeof(ZcPresentPriv) || !p->pDmaBuffer ||
        p->DmaSize < 2u * sizeof(ULONG))
    {
        static volatile LONG s_bad;
        if (InterlockedIncrement(&s_bad) <= 4) {
            SunxiGpuLog("SUNXI_KMD: RenderGdi ctx=%p flags 0x%lx refused: private data %p/%u, dma %p/%u\n", ctx, ctx->Flags,
                        p->pDmaBufferPrivateData, p->DmaBufferPrivateDataSize, p->pDmaBuffer, p->DmaSize);
        }
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(p->pDmaBufferPrivateData, sizeof(ZcPresentPriv));

    GdiBatch *b = nullptr;
    ULONG count = 0u;
    const NTSTATUS st = GdiRecord(p->pCommand, p->CommandLength, p->pAllocationList, p->AllocationListSize, true, &b, &count);
    static volatile LONG s_log;
    if (!NT_SUCCESS(st) || count) {
        if (InterlockedIncrement(&s_log) <= 8) {
            SunxiGpuLog("SUNXI_KMD: RenderGdi ctx=%p %u bytes, %lu ops, %u allocations, dma %u, st=0x%08lx\n",
                        ctx, p->CommandLength, count, p->AllocationListSize, p->DmaSize, st);
        }
    }
    if (!NT_SUCCESS(st)) return st;

    auto *words = static_cast<ULONG *>(p->pDmaBuffer);
    words[0] = kGdiDmaMagic;
    words[1] = count;
    p->pDmaBuffer = words + 2;
    p->pCommand = static_cast<const UCHAR *>(p->pCommand) + p->CommandLength;
    GdiQueue(ctx->Device->Owner, b, count, p->pDmaBufferPrivateData);
    /* What the driver used of the private data: DXGKRNL hands exactly that much to SubmitCommandVirtual. */
    p->pDmaBufferPrivateData = static_cast<UCHAR *>(p->pDmaBufferPrivateData) + sizeof(ZcPresentPriv);
    return STATUS_SUCCESS;
}

} // namespace sunxi_wddm
