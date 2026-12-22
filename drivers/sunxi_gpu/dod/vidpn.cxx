/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "vidpn_internal.hxx"

/*
 * Guard against writing WDDM 2.9+ fields (e.g. MinimumVSyncFreq) into a
 * WDDM 1.2 D3DKMDT_VIDPN_TARGET_MODE allocated by dxgkrnl for a DOD adapter.
 */
C_ASSERT(FIELD_OFFSET(D3DKMDT_VIDPN_TARGET_MODE, VideoSignalInfo) == 8u);
C_ASSERT(sizeof(D3DKMDT_VIDEO_SIGNAL_INFO) == 56u);
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_2)
C_ASSERT(FIELD_OFFSET(D3DKMDT_VIDPN_TARGET_MODE, WireFormatAndPreference) == 64u);
#endif

namespace sunxi_vidpn {

NTSTATUS Open(Adapter *a, D3DKMDT_HVIDPN v, Graph *g)
{
    NTSTATUS s = a->Dxg.DxgkCbQueryVidPnInterface(v, DXGK_VIDPN_INTERFACE_VERSION_V1, &g->Api);
    if (NT_SUCCESS(s)) s = g->Api->pfnGetTopology(v, &g->Topology, &g->Paths);
    if (NT_SUCCESS(s)) s = g->Paths->pfnGetNumPaths(g->Topology, &g->Count);
    return s;
}

D3DKMDT_VIDPN_PRESENT_PATH_ROTATION NormalizeRotation(D3DKMDT_VIDPN_PRESENT_PATH_ROTATION r)
{
    if (r == D3DKMDT_VPPR_UNINITIALIZED ||
        r == D3DKMDT_VPPR_UNPINNED ||
        r == D3DKMDT_VPPR_NOTSPECIFIED) {
        return D3DKMDT_VPPR_IDENTITY;
    }
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM1_3_PATH_INDEPENDENT_ROTATION)
    if (r >= D3DKMDT_VPPR_IDENTITY && r <= D3DKMDT_VPPR_ROTATE270_OFFSET270) {
        const D3DKMDT_VIDPN_PRESENT_PATH_ROTATION c = D3DKMDT_VPPR_GET_CONTENT_ROTATION(r);
        if (c == D3DKMDT_VPPR_IDENTITY || c == D3DKMDT_VPPR_ROTATE90 ||
            c == D3DKMDT_VPPR_ROTATE180 || c == D3DKMDT_VPPR_ROTATE270) {
            return c;
        }
    }
#endif
    if (r == D3DKMDT_VPPR_IDENTITY || r == D3DKMDT_VPPR_ROTATE90 ||
        r == D3DKMDT_VPPR_ROTATE180 || r == D3DKMDT_VPPR_ROTATE270) {
        return r;
    }
    return D3DKMDT_VPPR_UNINITIALIZED;
}

bool PathValid(const Adapter *a, const D3DKMDT_VIDPN_PRESENT_PATH &p)
{
    if (p.VidPnSourceId >= a->SourceCount || p.VidPnTargetId >= a->OutputCount) return false;
    const auto &t = p.ContentTransformation;
    const bool okScale =
        t.Scaling == D3DKMDT_VPPS_UNINITIALIZED ||
        t.Scaling == D3DKMDT_VPPS_IDENTITY ||
        t.Scaling == D3DKMDT_VPPS_UNPINNED ||
        t.Scaling == D3DKMDT_VPPS_NOTSPECIFIED;
    const bool okRot = a->RenderDriverMode
        ? (NormalizeRotation(t.Rotation) != D3DKMDT_VPPR_UNINITIALIZED)
        : (t.Rotation == D3DKMDT_VPPR_UNINITIALIZED ||
           t.Rotation == D3DKMDT_VPPR_IDENTITY ||
           t.Rotation == D3DKMDT_VPPR_UNPINNED ||
           t.Rotation == D3DKMDT_VPPR_NOTSPECIFIED);
    return okScale && okRot;
}

static ULONG Gcd32(ULONG a, ULONG b)
{
    while (b != 0u) {
        ULONG t = a % b;
        a = b;
        b = t;
    }
    return a ? a : 1u;
}

D3DKMDT_VIDEO_SIGNAL_INFO SignalFromTiming(const DOD_TIMING &t)
{
    D3DKMDT_VIDEO_SIGNAL_INFO signal = {};
    signal.VideoStandard = D3DKMDT_VSS_OTHER;
    signal.ActiveSize.cx = t.width;
    signal.ActiveSize.cy = t.height;
    const ULONG htotal = t.width + t.hfront + t.hsync + t.hback;
    const ULONG vtotal = t.height + t.vfront + t.vsync + t.vback;
    signal.TotalSize.cx = (htotal >= t.width) ? htotal : t.width;
    signal.TotalSize.cy = (vtotal >= t.height) ? vtotal : t.height;
    const ULONGLONG totalPx = static_cast<ULONGLONG>(signal.TotalSize.cx) * signal.TotalSize.cy;
    if (t.hz > 0u && signal.TotalSize.cx > 0u && totalPx > 0ULL && totalPx <= MAXULONG) {
        signal.PixelRate = t.hz;
        const ULONG gh = Gcd32(t.hz, signal.TotalSize.cx);
        signal.HSyncFreq.Numerator = t.hz / gh;
        signal.HSyncFreq.Denominator = signal.TotalSize.cx / gh;
        const ULONG denomV = static_cast<ULONG>(totalPx);
        const ULONG gv = Gcd32(t.hz, denomV);
        signal.VSyncFreq.Numerator = t.hz / gv;
        signal.VSyncFreq.Denominator = denomV / gv;
    } else {
        signal.PixelRate = D3DKMDT_FREQUENCY_NOTSPECIFIED;
        signal.HSyncFreq.Numerator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
        signal.HSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
        signal.VSyncFreq.Numerator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
        signal.VSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    }
    signal.ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
    return signal;
}

static ULONG StrideForMode(const Adapter *a, ULONG sourceId, const DOD_TIMING &t)
{
    if (sourceId == 0u && DodTimingEqual(&t, &a->GopTiming)) return a->Firmware.Pitch;
    return t.width * 4u;
}

static NTSTATUS AddSourceModesForTarget(
    const Adapter *a,
    const Graph &g,
    D3DKMDT_HVIDPN v,
    D3DDDI_VIDEO_PRESENT_SOURCE_ID sourceId,
    const D3DDDI_VIDEO_PRESENT_TARGET_ID *targets,
    ULONG targetCount)
{
    D3DKMDT_HVIDPNSOURCEMODESET set;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *api;
    NTSTATUS s = g.Api->pfnCreateNewSourceModeSet(v, sourceId, &set, &api);
    if (!NT_SUCCESS(s)) return s;

    struct AddedKey { ULONG w, h, stride; };
    AddedKey added[DOD_MAX_MODES * DOD_MAX_OUTPUTS * 2u] = {};
    ULONG addedCount = 0u;

    auto tryAddSrcMode = [&](ULONG w, ULONG h, ULONG stride) {
        if (!NT_SUCCESS(s)) return;
        for (ULONG j = 0; j < addedCount; ++j) {
            if (added[j].w == w && added[j].h == h && added[j].stride == stride) return;
        }
        D3DKMDT_VIDPN_SOURCE_MODE *m = nullptr;
        s = api->pfnCreateNewModeInfo(set, &m);
        if (NT_SUCCESS(s)) {
            m->Type = D3DKMDT_RMT_GRAPHICS;
            auto &f = m->Format.Graphics;
            f.PrimSurfSize.cx = w;
            f.PrimSurfSize.cy = h;
            f.VisibleRegionSize = f.PrimSurfSize;
            f.Stride = stride;
            f.PixelFormat = D3DDDIFMT_A8R8G8B8;
            f.ColorBasis = D3DKMDT_CB_SCRGB;
            f.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;
            s = api->pfnAddMode(set, m);
            if (!NT_SUCCESS(s)) {
                api->pfnReleaseModeInfo(set, m);
                if (s == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) s = STATUS_SUCCESS;
            } else if (addedCount < ARRAYSIZE(added)) {
                added[addedCount++] = { w, h, stride };
            }
        }
    };

    for (ULONG ti = 0; ti < targetCount && NT_SUCCESS(s); ++ti) {
        const OutputSlot &out = a->Outputs[targets[ti]];
        for (ULONG i = 0; i < out.ModeCount && NT_SUCCESS(s); ++i) {
            const DOD_TIMING &t = out.Modes[i];
            tryAddSrcMode(t.width, t.height, StrideForMode(a, sourceId, t));
            if (a->RenderDriverMode && t.width != t.height) {
                tryAddSrcMode(t.height, t.width, t.height * 4u);
            }
        }
    }

    if (NT_SUCCESS(s)) s = g.Api->pfnAssignSourceModeSet(v, sourceId, set);
    if (!NT_SUCCESS(s)) g.Api->pfnReleaseSourceModeSet(v, set);
    return s;
}

static NTSTATUS TryAddOneTargetMode(
    D3DKMDT_HVIDPNTARGETMODESET set,
    const DXGK_VIDPNTARGETMODESET_INTERFACE *api,
    const D3DKMDT_VIDEO_SIGNAL_INFO &sig,
    bool preferred,
    bool forceUnspecifiedFreq)
{
    D3DKMDT_VIDPN_TARGET_MODE *m = nullptr;
    NTSTATUS s = api->pfnCreateNewModeInfo(set, &m);
    if (!NT_SUCCESS(s)) return s;

    /*
     * Only write WDDM 1.2 fields (VideoSignalInfo + Preference), matching MS
     * KMDOD (bdd_dmm.cxx). Never touch WDDM 2.2 WireFormatAndPreference.Rgb or
     * WDDM 2.9 MinimumVSyncFreq because our DOD declares DXGKDDI_WDDMv1_2 and
     * dxgkrnl allocates the WDDM 1.2 D3DKMDT_VIDPN_TARGET_MODE structure size.
     */
    m->VideoSignalInfo = sig;
    if (forceUnspecifiedFreq) {
        m->VideoSignalInfo.TotalSize = m->VideoSignalInfo.ActiveSize;
        m->VideoSignalInfo.PixelRate = D3DKMDT_FREQUENCY_NOTSPECIFIED;
        m->VideoSignalInfo.HSyncFreq.Numerator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
        m->VideoSignalInfo.HSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
        m->VideoSignalInfo.VSyncFreq.Numerator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
        m->VideoSignalInfo.VSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    }
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_2)
    m->WireFormatAndPreference.Value = 0u;
    m->WireFormatAndPreference.Preference = preferred ? D3DKMDT_MP_PREFERRED : D3DKMDT_MP_NOTPREFERRED;
#else
    m->Preference = preferred ? D3DKMDT_MP_PREFERRED : D3DKMDT_MP_NOTPREFERRED;
#endif

    s = api->pfnAddMode(set, m);
    if (!NT_SUCCESS(s)) {
        api->pfnReleaseModeInfo(set, m);
    }
    return s;
}

/* Refresh rate of a timing, rounded to whole Hz. */
static ULONG TimingHz(const DOD_TIMING &t)
{
    const ULONGLONG ht = static_cast<ULONGLONG>(t.width) + t.hfront + t.hsync + t.hback;
    const ULONGLONG vt = static_cast<ULONGLONG>(t.height) + t.vfront + t.vsync + t.vback;
    if (!ht || !vt) return 0u;
    return static_cast<ULONG>((static_cast<ULONGLONG>(t.hz) + (ht * vt) / 2u) / (ht * vt));
}

/*
 * A 24/25/30 Hz timing (CEA film / broadcast modes) is not offered when the
 * sink also takes the same size at 48 Hz or more. Windows once picked
 * 1920x1080@25 over the EDID's preferred 1080p60 (2026-12-12, after a power
 * cycle) and the HDMI sink showed nothing; the desktop has no use for them.
 */
static bool LowRateWithBetter(const OutputSlot &out, ULONG i)
{
    const ULONG hz = TimingHz(out.Modes[i]);
    if (hz >= 48u) return false;
    for (ULONG j = 0; j < out.ModeCount; ++j) {
        if (j != i && out.Modes[j].width == out.Modes[i].width && out.Modes[j].height == out.Modes[i].height &&
            TimingHz(out.Modes[j]) >= 48u) {
            return true;
        }
    }
    return false;
}

static NTSTATUS AddTargetModes(
    const Adapter *a,
    const Graph &g,
    D3DKMDT_HVIDPN v,
    D3DDDI_VIDEO_PRESENT_TARGET_ID targetId,
    const D3DKMDT_VIDPN_SOURCE_MODE *pinnedSource)
{
    const OutputSlot &out = a->Outputs[targetId];
    D3DKMDT_HVIDPNTARGETMODESET set;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *api;
    NTSTATUS s = g.Api->pfnCreateNewTargetModeSet(v, targetId, &set, &api);
    if (!NT_SUCCESS(s)) return s;

    ULONG added = 0u;
    NTSTATUS lastErr = STATUS_SUCCESS;
    for (ULONG i = 0; i < out.ModeCount; ++i) {
        if (pinnedSource && pinnedSource->Type == D3DKMDT_RMT_GRAPHICS) {
            const ULONG sx = pinnedSource->Format.Graphics.PrimSurfSize.cx;
            const ULONG sy = pinnedSource->Format.Graphics.PrimSurfSize.cy;
            const bool matchNormal = (out.Modes[i].width == sx && out.Modes[i].height == sy);
            const bool matchRotated = a->RenderDriverMode &&
                (out.Modes[i].width == sy && out.Modes[i].height == sx);
            if (!matchNormal && !matchRotated) {
                continue;
            }
        }
        if (LowRateWithBetter(out, i)) continue;
        const D3DKMDT_VIDEO_SIGNAL_INFO sig = SignalFromTiming(out.Modes[i]);
        const bool preferred = (added == 0u);

        /*
         * WDDM KMDOD without hardware VSync interrupt control must report
         * D3DKMDT_FREQUENCY_NOTSPECIFIED for target mode frequencies (matching
         * Microsoft bdd_dmm.cxx). Full WDDM 1.3 Render mode has VSync interrupt
         * pacing and reports actual target signal frequencies.
         */
        NTSTATUS ms = TryAddOneTargetMode(set, api, sig, preferred, !a->RenderDriverMode);

        if (NT_SUCCESS(ms)) {
            ++added;
        } else if (ms != STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) {
            lastErr = ms;
            TraceLoggingWrite(SunxiTrace, "DodTargetModeErr",
                TraceLoggingUInt32(targetId, "TargetId"),
                TraceLoggingUInt32(i, "ModeIdx"),
                TraceLoggingUInt32(sig.ActiveSize.cx, "Width"),
                TraceLoggingUInt32(sig.ActiveSize.cy, "Height"),
                TraceLoggingUInt32(sig.TotalSize.cx, "HTotal"),
                TraceLoggingUInt32(sig.TotalSize.cy, "VTotal"),
                TraceLoggingUInt32(sig.VSyncFreq.Numerator, "VSyncNum"),
                TraceLoggingUInt32(sig.VSyncFreq.Denominator, "VSyncDen"),
                TraceLoggingUInt32(sig.HSyncFreq.Numerator, "HSyncNum"),
                TraceLoggingUInt32(sig.HSyncFreq.Denominator, "HSyncDen"),
                TraceLoggingUInt64(static_cast<UINT64>(sig.PixelRate), "PixelRate"),
                TraceLoggingNTStatus(ms, "Status"));
        }
    }

    if (added == 0u && !NT_SUCCESS(lastErr)) {
        s = lastErr;
    } else {
        s = g.Api->pfnAssignTargetModeSet(v, targetId, set);
    }
    if (!NT_SUCCESS(s)) g.Api->pfnReleaseTargetModeSet(v, set);
    return s;
}

} // namespace sunxi_vidpn

NTSTATUS APIENTRY Supported(HANDLE ctx, DXGKARG_ISSUPPORTEDVIDPN *q)
{
    using namespace sunxi_vidpn;

    auto *a = static_cast<Adapter *>(ctx);
    q->IsVidPnSupported = FALSE;
    if (!q->hDesiredVidPn) {
        q->IsVidPnSupported = TRUE;
        TraceLoggingWrite(SunxiTrace, "DodIsSupportedVidPn",
            TraceLoggingUInt32(0u, "PathCount"),
            TraceLoggingBoolean(TRUE, "Supported"),
            TraceLoggingNTStatus(STATUS_SUCCESS, "Status"));
        return STATUS_SUCCESS;
    }

    Graph g = {};
    NTSTATUS s = Open(a, q->hDesiredVidPn, &g);
    if (!NT_SUCCESS(s)) {
        TraceLoggingWrite(SunxiTrace, "DodIsSupportedVidPn",
            TraceLoggingUInt32(0u, "PathCount"),
            TraceLoggingBoolean(FALSE, "Supported"),
            TraceLoggingNTStatus(s, "Status"));
        return s;
    }
    if (!g.Count) {
        q->IsVidPnSupported = TRUE;
        TraceLoggingWrite(SunxiTrace, "DodIsSupportedVidPn",
            TraceLoggingUInt32(0u, "PathCount"),
            TraceLoggingBoolean(TRUE, "Supported"),
            TraceLoggingNTStatus(STATUS_SUCCESS, "Status"));
        return STATUS_SUCCESS;
    }
    if (g.Count > a->OutputCount) {
        TraceLoggingWrite(SunxiTrace, "DodIsSupportedVidPn",
            TraceLoggingUInt32(static_cast<ULONG>(g.Count), "PathCount"),
            TraceLoggingBoolean(FALSE, "Supported"),
            TraceLoggingNTStatus(STATUS_SUCCESS, "Status"));
        return STATUS_SUCCESS;
    }

    bool targetUsed[DOD_MAX_OUTPUTS] = {};
    bool supported = true;
    ULONG failSrc = 0u, failTgt = 0u, failScale = 0u, failRot = 0u;
    const D3DKMDT_VIDPN_PRESENT_PATH *p = nullptr;
    s = g.Paths->pfnAcquireFirstPathInfo(g.Topology, &p);
    while (NT_SUCCESS(s) && p) {
        if (!PathValid(a, *p) || targetUsed[p->VidPnTargetId]) {
            supported = false;
            failSrc = p->VidPnSourceId;
            failTgt = p->VidPnTargetId;
            failScale = static_cast<ULONG>(p->ContentTransformation.Scaling);
            failRot = static_cast<ULONG>(p->ContentTransformation.Rotation);
        } else {
            targetUsed[p->VidPnTargetId] = true;
        }
        const D3DKMDT_VIDPN_PRESENT_PATH *next = nullptr;
        NTSTATUS ns = g.Paths->pfnAcquireNextPathInfo(g.Topology, p, &next);
        g.Paths->pfnReleasePathInfo(g.Topology, p);
        p = nullptr;
        if (ns == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET) {
            s = STATUS_SUCCESS;
            break;
        }
        s = ns;
        p = next;
    }

    if (NT_SUCCESS(s)) {
        q->IsVidPnSupported = supported ? TRUE : FALSE;
    }

    TraceLoggingWrite(SunxiTrace, "DodIsSupportedVidPn",
        TraceLoggingUInt32(static_cast<ULONG>(g.Count), "PathCount"),
        TraceLoggingBoolean(q->IsVidPnSupported != FALSE, "Supported"),
        TraceLoggingUInt32(failSrc, "FailSrc"),
        TraceLoggingUInt32(failTgt, "FailTgt"),
        TraceLoggingUInt32(failScale, "FailScale"),
        TraceLoggingUInt32(failRot, "FailRot"),
        TraceLoggingNTStatus(s, "Status"));
    return s;
}

NTSTATUS APIENTRY EnumModes(HANDLE ctx, const DXGKARG_ENUMVIDPNCOFUNCMODALITY *q)
{
    using namespace sunxi_vidpn;

    auto *a = static_cast<Adapter *>(ctx);
    LifecycleGuard guard(a);
    RefreshAllOutputModes(a);

    Graph g = {};
    auto v = q->hConstrainingVidPn;
    NTSTATUS s = Open(a, v, &g);
    if (!NT_SUCCESS(s) || !g.Count) {
        TraceLoggingWrite(SunxiTrace, "DodEnumModes",
            TraceLoggingUInt32(static_cast<ULONG>(q->EnumPivotType), "PivotType"),
            TraceLoggingUInt32(static_cast<ULONG>(g.Count), "PathCount"),
            TraceLoggingNTStatus(s, "Status"));
        return s;
    }
    if (g.Count > a->OutputCount) {
        TraceLoggingWrite(SunxiTrace, "DodEnumModes",
            TraceLoggingUInt32(static_cast<ULONG>(q->EnumPivotType), "PivotType"),
            TraceLoggingUInt32(static_cast<ULONG>(g.Count), "PathCount"),
            TraceLoggingNTStatus(STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED, "Status"));
        return STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED;
    }

    /* Collect all paths once so we know which targets belong to each source. */
    D3DKMDT_VIDPN_PRESENT_PATH paths[DOD_MAX_OUTPUTS] = {};
    ULONG pathCount = 0u;
    const D3DKMDT_VIDPN_PRESENT_PATH *p = nullptr;
    s = g.Paths->pfnAcquireFirstPathInfo(g.Topology, &p);
    while (NT_SUCCESS(s) && p) {
        if (!PathValid(a, *p) || pathCount >= DOD_MAX_OUTPUTS) {
            g.Paths->pfnReleasePathInfo(g.Topology, p);
            s = STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED;
            break;
        }
        paths[pathCount++] = *p;
        const D3DKMDT_VIDPN_PRESENT_PATH *next = nullptr;
        NTSTATUS ns = g.Paths->pfnAcquireNextPathInfo(g.Topology, p, &next);
        g.Paths->pfnReleasePathInfo(g.Topology, p);
        p = nullptr;
        if (ns == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET) {
            s = STATUS_SUCCESS;
            break;
        }
        s = ns;
        p = next;
    }

    bool sourceDone[DOD_MAX_SOURCES] = {};
    PCSTR failStep = "Done";

    for (ULONG idx = 0; idx < pathCount && NT_SUCCESS(s); ++idx) {
        auto &path = paths[idx];
        const D3DDDI_VIDEO_PRESENT_SOURCE_ID srcId = path.VidPnSourceId;
        const D3DDDI_VIDEO_PRESENT_TARGET_ID tgtId = path.VidPnTargetId;

        /* Inspect pinned source mode (needed both for source and target cofunctionality). */
        D3DKMDT_HVIDPNSOURCEMODESET smSet = 0;
        const DXGK_VIDPNSOURCEMODESET_INTERFACE *smApi = nullptr;
        const D3DKMDT_VIDPN_SOURCE_MODE *pinnedSrc = nullptr;
        s = g.Api->pfnAcquireSourceModeSet(v, srcId, &smSet, &smApi);
        if (!NT_SUCCESS(s)) { failStep = "AcquireSourceModeSet"; break; }
        s = smApi->pfnAcquirePinnedModeInfo(smSet, &pinnedSrc);
        if (s == STATUS_GRAPHICS_MODE_NOT_PINNED) s = STATUS_SUCCESS;
        if (!NT_SUCCESS(s)) {
            failStep = "AcquirePinnedSource";
            g.Api->pfnReleaseSourceModeSet(v, smSet);
            break;
        }

        /* 1. Populate Source Mode Set if not pivot, not pinned, and not yet populated. */
        const bool isSourcePivot = (q->EnumPivotType == D3DKMDT_EPT_VIDPNSOURCE) &&
                                   (q->EnumPivot.VidPnSourceId == srcId);
        if (!isSourcePivot && !pinnedSrc && !sourceDone[srcId]) {
            g.Api->pfnReleaseSourceModeSet(v, smSet);
            smSet = 0;
            D3DDDI_VIDEO_PRESENT_TARGET_ID srcTargets[DOD_MAX_OUTPUTS] = {};
            ULONG srcTargetCount = 0u;
            for (ULONG k = 0; k < pathCount; ++k) {
                if (paths[k].VidPnSourceId == srcId && srcTargetCount < DOD_MAX_OUTPUTS) {
                    srcTargets[srcTargetCount++] = paths[k].VidPnTargetId;
                }
            }
            s = AddSourceModesForTarget(a, g, v, srcId, srcTargets, srcTargetCount);
            if (!NT_SUCCESS(s)) failStep = "AddSourceModes";
            sourceDone[srcId] = true;
        }

        /* 2. Populate Target Mode Set if not pivot and not pinned. */
        const bool isTargetPivot = (q->EnumPivotType == D3DKMDT_EPT_VIDPNTARGET) &&
                                   (q->EnumPivot.VidPnTargetId == tgtId);
        if (NT_SUCCESS(s) && !isTargetPivot) {
            D3DKMDT_HVIDPNTARGETMODESET tmSet = 0;
            const DXGK_VIDPNTARGETMODESET_INTERFACE *tmApi = nullptr;
            s = g.Api->pfnAcquireTargetModeSet(v, tgtId, &tmSet, &tmApi);
            if (!NT_SUCCESS(s)) {
                failStep = "AcquireTargetModeSet";
            } else {
                const D3DKMDT_VIDPN_TARGET_MODE *pinnedTgt = nullptr;
                s = tmApi->pfnAcquirePinnedModeInfo(tmSet, &pinnedTgt);
                if (s == STATUS_GRAPHICS_MODE_NOT_PINNED) s = STATUS_SUCCESS;
                if (pinnedTgt) tmApi->pfnReleaseModeInfo(tmSet, pinnedTgt);
                g.Api->pfnReleaseTargetModeSet(v, tmSet);
                if (!NT_SUCCESS(s)) {
                    failStep = "AcquirePinnedTarget";
                } else if (!pinnedTgt) {
                    s = AddTargetModes(a, g, v, tgtId, pinnedSrc);
                    if (!NT_SUCCESS(s)) failStep = "AddTargetModes";
                }
            }
        }

        if (pinnedSrc && smSet) smApi->pfnReleaseModeInfo(smSet, pinnedSrc);
        if (smSet) g.Api->pfnReleaseSourceModeSet(v, smSet);

        /* 3. Update path scaling/rotation support ONLY when unpinned (matching MS KMDOD). */
        if (NT_SUCCESS(s)) {
            const bool pivotPath =
                (q->EnumPivotType == D3DKMDT_EPT_SCALING || q->EnumPivotType == D3DKMDT_EPT_ROTATION) &&
                q->EnumPivot.VidPnSourceId == srcId &&
                q->EnumPivot.VidPnTargetId == tgtId;
            auto &transform = path.ContentTransformation;
            bool modified = false;

            if (!(pivotPath && q->EnumPivotType == D3DKMDT_EPT_SCALING) &&
                (transform.Scaling == D3DKMDT_VPPS_UNPINNED ||
                 transform.Scaling == D3DKMDT_VPPS_UNINITIALIZED ||
                 transform.Scaling == D3DKMDT_VPPS_NOTSPECIFIED)) {
                RtlZeroMemory(&transform.ScalingSupport, sizeof(transform.ScalingSupport));
                transform.ScalingSupport.Identity = 1;
                modified = true;
            }
            if (!(pivotPath && q->EnumPivotType == D3DKMDT_EPT_ROTATION) &&
                (transform.Rotation == D3DKMDT_VPPR_UNPINNED ||
                 transform.Rotation == D3DKMDT_VPPR_UNINITIALIZED ||
                 transform.Rotation == D3DKMDT_VPPR_NOTSPECIFIED)) {
                RtlZeroMemory(&transform.RotationSupport, sizeof(transform.RotationSupport));
                transform.RotationSupport.Identity = 1;
                transform.RotationSupport.Offset0 = 1;
                if (a->RenderDriverMode) {
                    /*
                     * Only advertise 0/90/180/270 content rotation with Offset0 (0x1F).
                     * Setting Offset90/180/270 (bits 5..7) on a 0-degree mounted monitor
                     * triggers dxgkrnl BugCheck 0x113 (0x1C, mask, 2, 0).
                     */
                    transform.RotationSupport.Rotate90 = 1;
                    transform.RotationSupport.Rotate180 = 1;
                    transform.RotationSupport.Rotate270 = 1;
                }
                modified = true;
            }
            if (modified) {
                s = g.Paths->pfnUpdatePathSupportInfo(g.Topology, &path);
                if (!NT_SUCCESS(s)) failStep = "UpdatePathSupport";
            }
        }
    }

    TraceLoggingWrite(SunxiTrace, "DodEnumModes",
        TraceLoggingString(failStep, "Step"),
        TraceLoggingUInt32(static_cast<ULONG>(q->EnumPivotType), "PivotType"),
        TraceLoggingUInt32(pathCount, "PathCount"),
        TraceLoggingNTStatus(s, "Status"));
    return s;
}

NTSTATUS APIENTRY RecommendMonitor(HANDLE ctx, const DXGKARG_RECOMMENDMONITORMODES *q)
{
    using namespace sunxi_vidpn;

    auto *a = static_cast<Adapter *>(ctx);
    LifecycleGuard guard(a);
    if (q->VideoPresentTargetId >= a->OutputCount) return STATUS_INVALID_PARAMETER;

    RefreshOutputModes(a, q->VideoPresentTargetId);
    const OutputSlot &out = a->Outputs[q->VideoPresentTargetId];

    auto api = q->pMonitorSourceModeSetInterface;
    auto set = q->hMonitorSourceModeSet;
    NTSTATUS status = STATUS_SUCCESS;
    for (ULONG i = 0; i < out.ModeCount; ++i) {
        if (LowRateWithBetter(out, i)) continue;     /* as in AddTargetModes */
        D3DKMDT_MONITOR_SOURCE_MODE *m = nullptr;
        NTSTATUS s = api->pfnCreateNewModeInfo(set, &m);
        if (!NT_SUCCESS(s)) { status = s; break; }
        m->VideoSignalInfo = SignalFromTiming(out.Modes[i]);
        m->Origin = D3DKMDT_MCO_DRIVER;
        m->Preference = (i == 0u) ? D3DKMDT_MP_PREFERRED : D3DKMDT_MP_NOTPREFERRED;
        m->ColorBasis = D3DKMDT_CB_SRGB;
        m->ColorCoeffDynamicRanges.FirstChannel = 8;
        m->ColorCoeffDynamicRanges.SecondChannel = 8;
        m->ColorCoeffDynamicRanges.ThirdChannel = 8;
        m->ColorCoeffDynamicRanges.FourthChannel = 8;
        s = api->pfnAddMode(set, m);
        if (!NT_SUCCESS(s)) {
            api->pfnReleaseModeInfo(set, m);
            if (s != STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) { status = s; break; }
        }
    }

    TraceLoggingWrite(SunxiTrace, "DodRecommendMonitor",
        TraceLoggingUInt32(q->VideoPresentTargetId, "TargetId"),
        TraceLoggingUInt32(out.ModeCount, "ModeCount"),
        TraceLoggingNTStatus(status, "Status"));
    return status;
}
