/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "vidpn_internal.hxx"

namespace sunxi_vidpn {

static bool IsQuarterTurn(D3DKMDT_VIDPN_PRESENT_PATH_ROTATION r)
{
    const D3DKMDT_VIDPN_PRESENT_PATH_ROTATION n = NormalizeRotation(r);
    return n == D3DKMDT_VPPR_ROTATE90 || n == D3DKMDT_VPPR_ROTATE270;
}

static const DOD_TIMING *MatchTargetMode(const OutputSlot &out, const D3DKMDT_VIDEO_SIGNAL_INFO &sig)
{
    if (sig.ScanLineOrdering != D3DDDI_VSSLO_PROGRESSIVE &&
        sig.ScanLineOrdering != D3DDDI_VSSLO_UNINITIALIZED) {
        return nullptr;
    }

    /* 1. Exact match (active + total + pixel rate). */
    for (ULONG i = 0; i < out.ModeCount; ++i) {
        auto s = SignalFromTiming(out.Modes[i]);
        if (s.ActiveSize.cx == sig.ActiveSize.cx && s.ActiveSize.cy == sig.ActiveSize.cy &&
            s.TotalSize.cx == sig.TotalSize.cx && s.TotalSize.cy == sig.TotalSize.cy &&
            s.PixelRate == sig.PixelRate) {
            return &out.Modes[i];
        }
    }

    /* 2. Match active size + approximate pixel rate (<= 1% tolerance). */
    for (ULONG i = 0; i < out.ModeCount; ++i) {
        if (out.Modes[i].width == sig.ActiveSize.cx && out.Modes[i].height == sig.ActiveSize.cy) {
            if (sig.PixelRate == 0u || sig.PixelRate == D3DKMDT_FREQUENCY_NOTSPECIFIED) {
                return &out.Modes[i];
            }
            ULONGLONG diff = (out.Modes[i].hz > sig.PixelRate)
                                 ? (out.Modes[i].hz - sig.PixelRate)
                                 : (sig.PixelRate - out.Modes[i].hz);
            if (diff <= out.Modes[i].hz / 100u) return &out.Modes[i];
        }
    }
    return nullptr;
}

static NTSTATUS CommitSourceAndTargets(
    Adapter *a,
    ULONG sourceId,
    const ULONG *targetIds,
    const DOD_TIMING *targetTimings,
    ULONG targetCount)
{
    SourceSlot &src = a->Sources[sourceId];
    const DOD_TIMING &primaryTiming = targetTimings[0];

    bool useGop = (sourceId == 0u) &&
                  (a->GopPixels != nullptr) &&
                  DodTimingEqual(&primaryTiming, &a->GopTiming);

    /* Check if any hardware reprogram or framebuffer reallocation is actually required. */
    bool needFbChange = false;
    if (useGop) {
        needFbChange = !src.Pixels ||
                       src.Layout.width != primaryTiming.width ||
                       src.Layout.height != primaryTiming.height ||
                       (!a->RenderDriverMode && (!src.UsingGopFb || src.ActivePhys != a->Firmware.Base));
    } else {
        needFbChange = (!a->RenderDriverMode && src.UsingGopFb) || !src.Pixels ||
                       src.Layout.width != primaryTiming.width ||
                       src.Layout.height != primaryTiming.height;
    }

    bool anyHwChange = needFbChange;
    for (ULONG i = 0; i < targetCount; ++i) {
        const OutputSlot &out = a->Outputs[targetIds[i]];
        if (out.HwBoundSource != sourceId || !DodTimingEqual(&targetTimings[i], &out.CurrentTiming)) {
            anyHwChange = true;
            break;
        }
    }

    if (!anyHwChange) {
        for (ULONG i = 0; i < targetCount; ++i) {
            a->Outputs[targetIds[i]].BoundSource = sourceId;
            a->Outputs[targetIds[i]].DpmsOn = true;
        }
        return STATUS_SUCCESS;
    }

    /* Check hardware capability & feature mask before touching framebuffer or registers. */
    for (ULONG i = 0; i < targetCount; ++i) {
        const OutputSlot &out = a->Outputs[targetIds[i]];
        if (out.Kind == DodOutputHdmi &&
            (!SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HDMI_MODESET) || !a->Pipe.MappedAll)) {
            return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET_MODE;
        }
        if ((out.Kind == DodOutputDp || out.Kind == DodOutputEdp) &&
            (!SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_DP) || !a->Pipe.Dp.Mapped)) {
            return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET_MODE;
        }
        if (out.Kind == DodOutputDsi &&
            (!SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_DSI) || !a->Pipe.Dsi.Mapped)) {
            return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET_MODE;
        }
    }

    SUNXI_FB_ALLOC nextFb = {};
    ULONGLONG targetPhys = src.ActivePhys;
    ULONG targetPitch = src.Layout.pitch;
    BYTE *targetPixels = src.Pixels;
    SIZE_T targetBytes = src.Bytes;

    if (needFbChange) {
        if (useGop) {
            targetPhys = a->Firmware.Base;
            targetPitch = a->Firmware.Pitch;
            targetPixels = a->GopPixels;
            targetBytes = a->GopBytes;
        } else {
            targetPitch = primaryTiming.width * 4u;
            /*
             * In WDDM render mode when Display IOMMU is already translating
             * (or when a large 4K contiguous linear shadow FB cannot be carved
             * below 4 GiB), skip the unused DOD linear FB and program the DE352
             * mixer blank black (fbPhys=0) until DWM flips its IOMMU-mapped BO.
             */
            const bool skipLinearFb = a->RenderDriverMode && SunxiGpuDisplayTranslating();
            NTSTATUS allocSt = skipLinearFb
                ? STATUS_INSUFFICIENT_RESOURCES
                : PipelineAllocFb(primaryTiming.width, primaryTiming.height, targetPitch, &nextFb);
            if (NT_SUCCESS(allocSt)) {
                targetPhys = static_cast<ULONGLONG>(nextFb.Phys.QuadPart);
                targetPixels = nextFb.Pixels;
                targetBytes = nextFb.Bytes;
            } else if (a->RenderDriverMode) {
                targetPhys = 0ULL;
                targetPixels = a->GopPixels;
                targetBytes = a->GopBytes;
            } else {
                return allocSt;
            }
        }
    }

    ExWaitForRundownProtectionRelease(&a->Access);

    ULONG pllReg = 0u;
    NTSTATUS s = STATUS_SUCCESS;
    ULONG applied = 0u;
    for (ULONG i = 0; i < targetCount && NT_SUCCESS(s); ++i) {
        ULONG tmpReg = 0u;
        s = ApplyOutputMode(a, targetIds[i], sourceId, targetTimings[i], targetPhys, targetPitch, &tmpReg);
        if (NT_SUCCESS(s)) {
            pllReg = tmpReg;
            ++applied;
        }
    }

    bool rolledBack = false;
    if (NT_SUCCESS(s)) {
        if (needFbChange) {
            SUNXI_FB_ALLOC oldAlloc = src.AllocFb;
            const bool wasUsingGop = src.UsingGopFb;

            src.Pixels = targetPixels;
            src.Bytes = targetBytes;
            src.ActivePhys = targetPhys;
            src.ActiveTfbc16x4 = false;
            src.ActiveTfbcRgba = false;
            src.UsingGopFb = useGop;
            src.AllocFb = useGop ? SUNXI_FB_ALLOC{} : nextFb;
            src.Layout.width = primaryTiming.width;
            src.Layout.height = primaryTiming.height;
            src.Layout.pitch = targetPitch;

            if (sourceId == 0u) {
                a->Post.PhysicAddress.QuadPart = static_cast<LONGLONG>(targetPhys);
                a->Post.Width = primaryTiming.width;
                a->Post.Height = primaryTiming.height;
                a->Post.Pitch = targetPitch;
            }
            if (!wasUsingGop) PipelineFreeFb(&oldAlloc);
        }

        for (ULONG i = 0; i < targetCount; ++i) {
            OutputSlot &out = a->Outputs[targetIds[i]];
            out.BoundSource = sourceId;
            out.HwBoundSource = sourceId;
            out.CurrentTiming = targetTimings[i];
            out.DpmsOn = true;
        }
        ExReInitializeRundownProtection(&a->Access);
    } else {
        /* Roll back any targets already switched on this source. */
        bool allRb = true;
        for (ULONG i = 0; i < applied; ++i) {
            const OutputSlot &out = a->Outputs[targetIds[i]];
            if (src.ActivePhys && out.CurrentTiming.width) {
                NTSTATUS rb = ApplyOutputMode(a, targetIds[i], sourceId, out.CurrentTiming,
                                              src.ActivePhys, src.Layout.pitch, nullptr);
                if (!NT_SUCCESS(rb)) allRb = false;
            }
        }
        rolledBack = allRb;
        if (needFbChange && !useGop) PipelineFreeFb(&nextFb);
        if (rolledBack || a->RenderDriverMode) {
            ExReInitializeRundownProtection(&a->Access);
        } else {
            a->AdapterD0 = 0;
            for (ULONG sc = 0; sc < DOD_MAX_SOURCES; ++sc) InterlockedExchange(&a->Sources[sc].Committed, 0);
            a->RundownComplete = true;
            StopStageB(a);
            s = STATUS_DEVICE_HARDWARE_ERROR;
        }
    }

    TraceLoggingWrite(SunxiTrace, "DodModeset",
        TraceLoggingUInt32(sourceId, "SourceId"),
        TraceLoggingUInt32(targetIds[0], "TargetId"),
        TraceLoggingUInt32(primaryTiming.width, "NewWidth"),
        TraceLoggingUInt32(primaryTiming.height, "NewHeight"),
        TraceLoggingUInt32(primaryTiming.hz / 1000u, "PixelClkKhz"),
        TraceLoggingHexUInt32(pllReg, "PllReg"),
        TraceLoggingBoolean(useGop, "UseGopFb"),
        TraceLoggingBoolean(rolledBack, "RolledBack"),
        TraceLoggingNTStatus(s, "Status"));

    return s;
}

} // namespace sunxi_vidpn

NTSTATUS APIENTRY Commit(HANDLE ctx, const DXGKARG_COMMITVIDPN *q)
{
    using namespace sunxi_vidpn;

    auto *a = static_cast<Adapter *>(ctx);
    bool notifyHdmiAudio = false;
    {
    LifecycleGuard guard(a);
    if (!a->Started || !a->AdapterD0 || a->RundownComplete) return STATUS_DEVICE_NOT_READY;
    if (q->Flags.PathPoweredOff) return STATUS_SUCCESS;

    const ULONG srcId = q->AffectedVidPnSourceId;
    if (srcId >= a->SourceCount && srcId != D3DDDI_ID_ALL) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    }

    RefreshAllOutputModes(a);

    Graph g = {};
    auto v = q->hFunctionalVidPn;
    NTSTATUS s = Open(a, v, &g);
    if (!NT_SUCCESS(s)) return s;

    if (!g.Count || srcId == D3DDDI_ID_ALL) {
        if (!g.Count) {
            for (ULONG sc = 0; sc < a->SourceCount; ++sc) {
                InterlockedExchange(&a->Sources[sc].Committed, 0);
            }
            for (ULONG t = 0; t < a->OutputCount; ++t) {
                a->Outputs[t].BoundSource = D3DDDI_ID_UNINITIALIZED;
            }
        }
        TraceLoggingWrite(SunxiTrace, "DodVidPnCommit",
            TraceLoggingUInt32(srcId, "SourceId"),
            TraceLoggingUInt32(0u, "TargetCount"),
            TraceLoggingUInt32(0u, "Width"),
            TraceLoggingUInt32(0u, "Height"),
            TraceLoggingBoolean(FALSE, "Committed"),
            TraceLoggingNTStatus(STATUS_SUCCESS, "Status"));
        return STATUS_SUCCESS;
    }

    SIZE_T numFromSource = 0u;
    s = g.Paths->pfnGetNumPathsFromSource(g.Topology, srcId, &numFromSource);
    if (s == STATUS_GRAPHICS_SOURCE_NOT_IN_TOPOLOGY || numFromSource == 0u) {
        InterlockedExchange(&a->Sources[srcId].Committed, 0);
        for (ULONG t = 0; t < a->OutputCount; ++t) {
            if (a->Outputs[t].BoundSource == srcId) {
                a->Outputs[t].BoundSource = D3DDDI_ID_UNINITIALIZED;
            }
        }
        if (srcId > 0u && a->Pipe.MappedAll && a->Pipe.De) {
            PipelineDisableDeMixer(a->Pipe.De, srcId);
            for (ULONG t = 0; t < a->OutputCount; ++t) {
                if (a->Outputs[t].HwBoundSource == srcId) {
                    a->Outputs[t].HwBoundSource = D3DDDI_ID_UNINITIALIZED;
                }
            }
        }
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(s)) return s;
    if (numFromSource > DOD_MAX_OUTPUTS) return STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED;

    /* Validate pinned source mode first. */
    D3DKMDT_HVIDPNSOURCEMODESET ss = 0;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *sa = nullptr;
    s = g.Api->pfnAcquireSourceModeSet(v, srcId, &ss, &sa);
    if (!NT_SUCCESS(s)) return s;
    const D3DKMDT_VIDPN_SOURCE_MODE *sm = nullptr;
    s = sa->pfnAcquirePinnedModeInfo(ss, &sm);
    if (s == STATUS_GRAPHICS_MODE_NOT_PINNED) s = STATUS_SUCCESS;
    ULONG srcW = 0u, srcH = 0u;
    bool validSrcFmt = false;
    if (NT_SUCCESS(s) && sm) {
        const auto &f = sm->Format.Graphics;
        srcW = f.PrimSurfSize.cx;
        srcH = f.PrimSurfSize.cy;
        validSrcFmt = (sm->Type == D3DKMDT_RMT_GRAPHICS) &&
                      (f.VisibleRegionSize.cx == srcW) &&
                      (f.VisibleRegionSize.cy == srcH) &&
                      (f.PixelFormat == D3DDDIFMT_A8R8G8B8) &&
                      (f.PixelValueAccessMode == D3DKMDT_PVAM_DIRECT);
        sa->pfnReleaseModeInfo(ss, sm);
    }
    g.Api->pfnReleaseSourceModeSet(v, ss);
    if (!NT_SUCCESS(s)) return s;
    if (!sm) {
        InterlockedExchange(&a->Sources[srcId].Committed, 0);
        return STATUS_SUCCESS;
    }
    if (!validSrcFmt) return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;

    /* Collect and validate every target path driven by srcId. */
    ULONG targetIds[DOD_MAX_OUTPUTS] = {};
    DOD_TIMING targetTimings[DOD_MAX_OUTPUTS] = {};
    ULONG targetCount = 0u;
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION committedRot = D3DKMDT_VPPR_IDENTITY;
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION committedRawRot = D3DKMDT_VPPR_IDENTITY;
    bool sourceRotated = false;

    for (SIZE_T pi = 0; pi < numFromSource; ++pi) {
        D3DDDI_VIDEO_PRESENT_TARGET_ID tid = D3DDDI_ID_UNINITIALIZED;
        s = g.Paths->pfnEnumPathTargetsFromSource(g.Topology, srcId, pi, &tid);
        if (!NT_SUCCESS(s)) return s;

        const D3DKMDT_VIDPN_PRESENT_PATH *p = nullptr;
        s = g.Paths->pfnAcquirePathInfo(g.Topology, srcId, tid, &p);
        if (!NT_SUCCESS(s)) return s;
        bool validP = PathValid(a, *p);
        const D3DKMDT_VIDPN_PRESENT_PATH_ROTATION rawRot = p->ContentTransformation.Rotation;
        const D3DKMDT_VIDPN_PRESENT_PATH_ROTATION normRot = NormalizeRotation(rawRot);
        if (validP && pi == 0u && p->GammaRamp.Type != D3DDDI_GAMMARAMP_UNINITIALIZED) {
            (void)De352GammaSetRamp(&a->Sources[srcId].Gamma, &p->GammaRamp);
        }
        g.Paths->pfnReleasePathInfo(g.Topology, p);
        if (!validP) return STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED;

        D3DKMDT_HVIDPNTARGETMODESET ts = 0;
        const DXGK_VIDPNTARGETMODESET_INTERFACE *ta = nullptr;
        s = g.Api->pfnAcquireTargetModeSet(v, tid, &ts, &ta);
        if (!NT_SUCCESS(s)) return s;
        const D3DKMDT_VIDPN_TARGET_MODE *tm = nullptr;
        s = ta->pfnAcquirePinnedModeInfo(ts, &tm);
        if (s == STATUS_GRAPHICS_MODE_NOT_PINNED) s = STATUS_SUCCESS;
        const DOD_TIMING *matched = nullptr;
        if (NT_SUCCESS(s) && tm) {
            matched = MatchTargetMode(a->Outputs[tid], tm->VideoSignalInfo);
            ta->pfnReleaseModeInfo(ts, tm);
        }
        g.Api->pfnReleaseTargetModeSet(v, ts);
        if (!NT_SUCCESS(s)) return s;
        if (!tm) {
            InterlockedExchange(&a->Sources[srcId].Committed, 0);
            return STATUS_SUCCESS;
        }
        if (!matched) {
            TraceLoggingWrite(SunxiTrace, "DodVidPnCommit",
                TraceLoggingUInt32(srcId, "SourceId"),
                TraceLoggingUInt32(tid, "TargetId"),
                TraceLoggingUInt32(srcW, "Width"),
                TraceLoggingUInt32(srcH, "Height"),
                TraceLoggingBoolean(FALSE, "Committed"),
                TraceLoggingNTStatus(STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET_MODE, "Status"));
            return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET_MODE;
        }
        const bool dimNormal = (matched->width == srcW && matched->height == srcH);
        const bool dimSwapped = a->RenderDriverMode && IsQuarterTurn(normRot) &&
                                (matched->width == srcH && matched->height == srcW);
        if (!dimNormal && !dimSwapped) {
            return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
        }
        if (pi == 0u) {
            committedRot = normRot;
            committedRawRot = rawRot;
            sourceRotated = dimSwapped;
        }

        targetIds[targetCount] = tid;
        targetTimings[targetCount] = *matched;
        ++targetCount;
    }

    a->Sources[srcId].ActiveRotation = committedRot;
    a->Sources[srcId].RawRotation = committedRawRot;
    a->Sources[srcId].SourceRotated = sourceRotated;
    if (targetCount > 0u) {
        a->Sources[srcId].TargetWidth = targetTimings[0].width;
        a->Sources[srcId].TargetHeight = targetTimings[0].height;
    }

    s = CommitSourceAndTargets(a, srcId, targetIds, targetTimings, targetCount);
    if (!NT_SUCCESS(s)) {
        TraceLoggingWrite(SunxiTrace, "DodVidPnCommit",
            TraceLoggingUInt32(srcId, "SourceId"),
            TraceLoggingUInt32(targetCount, "TargetCount"),
            TraceLoggingUInt32(srcW, "Width"),
            TraceLoggingUInt32(srcH, "Height"),
            TraceLoggingBoolean(FALSE, "Committed"),
            TraceLoggingNTStatus(s, "Status"));
        return s;
    }

    if (a->Pipe.MappedAll && a->Pipe.De) {
        const ULONG gw = a->Sources[srcId].TargetWidth ? a->Sources[srcId].TargetWidth : a->Sources[srcId].Layout.width;
        const ULONG gh = a->Sources[srcId].TargetHeight ? a->Sources[srcId].TargetHeight : a->Sources[srcId].Layout.height;
        De352GammaApply(a->Pipe.De, srcId, gw, gh, &a->Sources[srcId].Gamma);
    }

    for (ULONG i = 0; i < targetCount; ++i) {
        if (targetIds[i] == a->HdmiTargetId) {
            SunxiHdmiAudioProviderSyncFromAdapter(&a->HdmiAudio);
            notifyHdmiAudio = true;
            break;
        }
    }

    InterlockedExchange(&a->Sources[srcId].Committed, 1);
    TraceLoggingWrite(SunxiTrace, "DodVidPnCommit",
        TraceLoggingUInt32(srcId, "SourceId"),
        TraceLoggingUInt32(targetCount, "TargetCount"),
        TraceLoggingUInt32(srcW, "SrcWidth"),
        TraceLoggingUInt32(srcH, "SrcHeight"),
        TraceLoggingUInt32(a->Sources[srcId].Layout.width, "Width"),
        TraceLoggingUInt32(a->Sources[srcId].Layout.height, "Height"),
        TraceLoggingUInt32(static_cast<ULONG>(committedRawRot), "RawRot"),
        TraceLoggingUInt32(static_cast<ULONG>(committedRot), "NormRot"),
        TraceLoggingBoolean(sourceRotated ? TRUE : FALSE, "SourceRotated"),
        TraceLoggingBoolean(TRUE, "Committed"),
        TraceLoggingNTStatus(STATUS_SUCCESS, "Status"));
    }
    if (notifyHdmiAudio) {
        SunxiHdmiAudioProviderNotifySinkChange(&a->HdmiAudio);
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY UpdatePath(HANDLE ctx, const DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *q)
{
    using namespace sunxi_vidpn;

    auto *a = static_cast<Adapter *>(ctx);
    if (!a || !q) return STATUS_INVALID_PARAMETER;
    if (!PathValid(a, q->VidPnPresentPathInfo)) {
        return STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED;
    }
    LifecycleGuard guard(a);
    const ULONG sid = q->VidPnPresentPathInfo.VidPnSourceId;
    if (sid < a->SourceCount) {
        const D3DKMDT_VIDPN_PRESENT_PATH_ROTATION rawRot =
            q->VidPnPresentPathInfo.ContentTransformation.Rotation;
        a->Sources[sid].RawRotation = rawRot;
        a->Sources[sid].ActiveRotation = NormalizeRotation(rawRot);

        const D3DKMDT_GAMMA_RAMP &gr = q->VidPnPresentPathInfo.GammaRamp;
        if (gr.Type != D3DDDI_GAMMARAMP_UNINITIALIZED) {
            NTSTATUS gst = De352GammaSetRamp(&a->Sources[sid].Gamma, &gr);
            if (!NT_SUCCESS(gst)) {
                return gst;
            }
            if (a->Started && a->AdapterD0 && a->Pipe.MappedAll && a->Pipe.De) {
                const ULONG gw = a->Sources[sid].TargetWidth ? a->Sources[sid].TargetWidth :
                                 (a->Sources[sid].Layout.width ? a->Sources[sid].Layout.width : a->GopTiming.width);
                const ULONG gh = a->Sources[sid].TargetHeight ? a->Sources[sid].TargetHeight :
                                 (a->Sources[sid].Layout.height ? a->Sources[sid].Layout.height : a->GopTiming.height);
                De352GammaApply(a->Pipe.De, sid, gw, gh, &a->Sources[sid].Gamma);
            }
            TraceLoggingWrite(SunxiTrace, "DodGammaUpdate",
                TraceLoggingUInt32(sid, "SourceId"),
                TraceLoggingUInt32(static_cast<ULONG>(gr.Type), "GammaType"),
                TraceLoggingBoolean(a->Sources[sid].Gamma.LutEnabled ? TRUE : FALSE, "LutEn"),
                TraceLoggingBoolean(a->Sources[sid].Gamma.CmEnabled ? TRUE : FALSE, "CmEn"),
                TraceLoggingUInt32(a->Sources[sid].Gamma.UpdateCount, "UpdateCount"));
        }
    }
    return STATUS_SUCCESS;
}
