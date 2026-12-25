/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "adapter.hxx"
extern "C" {
#include "sun60i_hw_calc.h"
#include "dp_calc.h"
#include "dsi_calc.h"
}

namespace {

void OnHotplugChanged(void *ctx, unsigned long long generation, bool connected)
{
    auto *a = static_cast<Adapter *>(ctx);
    if (!a || !a->Started || !a->AdapterD0) return;

    const ULONG uid = a->HdmiTargetId;
    if (uid >= a->OutputCount) return;

    a->Outputs[uid].Connected = connected;

    SUNXI_HOTPLUG_SNAPSHOT snap = {};
    bool isHdmi = a->Outputs[uid].IsHdmi;
    const UINT32 pclk = a->Outputs[uid].CurrentTiming.hz;
    if (connected && a->Hotplug && NT_SUCCESS(SunxiHotplugSnapshot(a->Hotplug, &snap)) &&
        snap.connected && snap.length >= 128u) {
        DOD_EDID_INFO parsed = {};
        if (DodEdidParse(snap.edid, snap.length, &parsed) && parsed.valid) {
            isHdmi = parsed.is_hdmi;
        }
        SunxiHdmiAudioProviderUpdateFromHotplug(
            &a->HdmiAudio, generation, TRUE, isHdmi ? TRUE : FALSE, pclk, snap.edid, snap.length);
    } else {
        SunxiHdmiAudioProviderUpdateFromHotplug(
            &a->HdmiAudio, generation, connected ? TRUE : FALSE, isHdmi ? TRUE : FALSE, pclk, nullptr, 0u);
    }
    SunxiHdmiAudioProviderNotifySinkChange(&a->HdmiAudio);

    DXGK_CHILD_STATUS cs = {};
    cs.Type = StatusConnection;
    cs.ChildUid = uid;
    cs.HotPlug.Connected = connected ? TRUE : FALSE;
    NTSTATUS s = a->Dxg.DxgkCbIndicateChildStatus(a->Dxg.DeviceHandle, &cs);

    TraceLoggingWrite(SunxiTrace, "DodHotplug",
        TraceLoggingUInt32(uid, "ChildUid"),
        TraceLoggingUInt64(generation, "Generation"),
        TraceLoggingBoolean(connected, "Connected"),
        TraceLoggingNTStatus(s, "IndicateStatus"));
}

bool HasOutputMode(const OutputSlot *out, const DOD_TIMING *t)
{
    for (ULONG i = 0; i < out->ModeCount; ++i) {
        if (DodTimingEqual(&out->Modes[i], t)) return true;
    }
    return false;
}

void ResetOutputModesToBaseline(Adapter *a, OutputSlot *out)
{
    out->ModeCount = 0u;
    if (out->IsGopOutput) {
        out->Modes[out->ModeCount++] = a->GopTiming;
        out->CurrentTiming = a->GopTiming;
    } else if (out->Kind == DodOutputDsi && a->Pipe.Dsi.HasPanelTiming) {
        out->Modes[out->ModeCount++] = a->Pipe.Dsi.PanelTiming;
        out->CurrentTiming = a->Pipe.Dsi.PanelTiming;
    }
    if (out->Kind == DodOutputHdmi) {
        out->IsHdmi = true;
    }
}

void PopulateDpModesFromEdid(Adapter *a, OutputSlot *out)
{
    out->ModeCount = 0u;
    if (out->IsGopOutput) {
        out->Modes[out->ModeCount++] = out->CurrentTiming;
        if (!HasOutputMode(out, &a->GopTiming) && out->ModeCount < DOD_MAX_MODES) {
            out->Modes[out->ModeCount++] = a->GopTiming;
        }
    }

    if (out->EdidLength < 128u) return;

    DOD_EDID_INFO parsed = {};
    if (!DodEdidParse(out->Edid, out->EdidLength, &parsed) || !parsed.valid) return;
    out->ColorCaps = parsed.color;
    out->VrrCaps = parsed.vrr;

    ULONG maxRate = a->Pipe.Dp.MaxLinkRateMbps;
    ULONG maxLanes = a->Pipe.Dp.MaxLanes;
    if (a->Pipe.Dp.SinkCapsValid) {
        if (a->Pipe.Dp.SinkCaps.max_link_rate_mbps < maxRate) maxRate = a->Pipe.Dp.SinkCaps.max_link_rate_mbps;
        if (a->Pipe.Dp.SinkCaps.max_lane_count < maxLanes)    maxLanes = a->Pipe.Dp.SinkCaps.max_lane_count;
    }
    if (a->Pipe.Dp.UsbDpState && maxLanes > 2u) maxLanes = 2u;

    for (ULONG i = 0; i < parsed.mode_count && out->ModeCount < DOD_MAX_MODES; ++i) {
        DP_STREAM_CONFIG st = {};
        if (!DpComputeStreamConfig(&parsed.modes[i], maxRate, maxLanes, 8u,
                                   a->Pipe.Dp.PclkLimitKhz, a->Pipe.Dp.UsbDpState, &st)) {
            continue;
        }
        if (HasOutputMode(out, &parsed.modes[i])) continue;
        out->Modes[out->ModeCount++] = parsed.modes[i];
    }

    if (!out->IsGopOutput && out->ModeCount > 0u && out->CurrentTiming.width == 0u) {
        out->CurrentTiming = out->Modes[0];
    }
}

VOID NTAPI OnDpAltChanged(PVOID ctx, const SUNXI_DP_ALT_STATE *state)
{
    auto *a = static_cast<Adapter *>(ctx);
    if (!a || !state) return;

    ULONG dpUid = D3DDDI_ID_UNINITIALIZED;
    bool connected = false;
    NTSTATUS applyStatus = STATUS_SUCCESS;
    SIZE_T edidLen = 0u;
    ULONG modeCount = 0u;

    {
        LifecycleGuard guard(a);
        if (!a->Started || !a->AdapterD0 || a->DpTargetId >= a->OutputCount || !a->Pipe.Dp.Mapped) {
            return;
        }
        dpUid = a->DpTargetId;
        OutputSlot *out = &a->Outputs[dpUid];

        applyStatus = DpHwApplyAltMode(&a->Pipe.Dp, state->PinAssignment, state->Orientation);
        connected = (state->Orientation != SunxiDpAltOrientationNone) &&
                    (state->HpdHigh != FALSE) &&
                    (state->PinAssignment != SunxiDpAltPinNone);
        out->Connected = connected;
        out->EdidGeneration++;

        if (connected) {
            (void)DpHwProbeSink(&a->Pipe.Dp);
            SIZE_T len = 0u;
            if (NT_SUCCESS(DpHwReadEdid(&a->Pipe.Dp, out->Edid, sizeof(out->Edid), &len))) {
                out->EdidLength = len;
            } else {
                out->EdidLength = 0u;
            }
            PopulateDpModesFromEdid(a, out);
        } else {
            out->EdidLength = 0u;
            ResetOutputModesToBaseline(a, out);
        }
        edidLen = out->EdidLength;
        modeCount = out->ModeCount;
    }

    /* Indicate child status outside LifecycleGuard to prevent re-entrant lock inversion. */
    DXGK_CHILD_STATUS cs = {};
    cs.Type = StatusConnection;
    cs.ChildUid = dpUid;
    cs.HotPlug.Connected = connected ? TRUE : FALSE;
    NTSTATUS indStatus = a->Dxg.DxgkCbIndicateChildStatus(a->Dxg.DeviceHandle, &cs);

    TraceLoggingWrite(SunxiTrace, "DodDpAlt",
        TraceLoggingUInt32(dpUid, "ChildUid"),
        TraceLoggingBoolean(state->Orientation != SunxiDpAltOrientationNone, "CableConnected"),
        TraceLoggingBoolean(state->HpdHigh != FALSE, "HpdHigh"),
        TraceLoggingUInt32(state->PinAssignment, "PinAssignment"),
        TraceLoggingUInt32(state->Orientation, "Orientation"),
        TraceLoggingUInt32(static_cast<ULONG>(edidLen), "EdidBytes"),
        TraceLoggingUInt32(modeCount, "ModeCount"),
        TraceLoggingNTStatus(applyStatus, "ApplyStatus"),
        TraceLoggingNTStatus(indStatus, "IndicateStatus"));
}

void ConfigureDpFromFirmware(Adapter *a)
{
    SUNXI_DP_HW *dp = &a->Pipe.Dp;
    dp->IsEdp = (a->Firmware.DpIsEdp != FALSE);
    dp->AltMode = (a->Firmware.DpAltMode != FALSE);
    dp->MaxLanes = a->Firmware.DpMaxLanes ? a->Firmware.DpMaxLanes : 4u;
    dp->MaxLinkRateMbps = a->Firmware.DpMaxLinkRateMbps ? a->Firmware.DpMaxLinkRateMbps : 5400u;
    dp->PclkLimitKhz = a->Firmware.DpPclkLimitKhz ? a->Firmware.DpPclkLimitKhz : 200000u;
    for (ULONG i = 0; i < 4u; ++i) {
        dp->LaneRemap[i] = a->Firmware.DpLaneRemap[i];
        dp->TypecRemap[i] = a->Firmware.DpTypecRemap[i];
        dp->LaneInvert[i] = a->Firmware.DpLaneInvert[i];
    }
}

void ConfigureDsiFromFirmware(Adapter *a)
{
    SUNXI_DSI_HW *dsi = &a->Pipe.Dsi;
    dsi->Lanes = a->Firmware.DsiLanes ? a->Firmware.DsiLanes : 4u;
    dsi->Format = static_cast<DSI_PIXEL_FORMAT>(a->Firmware.DsiFormat);
    dsi->Mode = static_cast<DSI_VIDEO_MODE>(a->Firmware.DsiMode);
    if (a->Firmware.DsiHasTiming) {
        C_ASSERT(sizeof(DOD_TIMING) == sizeof(a->Firmware.DsiTiming));
        RtlCopyMemory(&dsi->PanelTiming, a->Firmware.DsiTiming, sizeof(a->Firmware.DsiTiming));
        dsi->HasPanelTiming = true;
    } else if (a->Firmware.GopOutput == DodOutputDsi) {
        dsi->PanelTiming = a->GopTiming;
        dsi->HasPanelTiming = true;
    }
    if (a->Firmware.DsiInitSeqBytes > 0u && a->Firmware.DsiInitSeqBytes <= DSI_MAX_INIT_SEQ_BYTES) {
        RtlCopyMemory(dsi->InitSeq, a->Firmware.DsiInitSeq, a->Firmware.DsiInitSeqBytes);
        dsi->InitSeqBytes = a->Firmware.DsiInitSeqBytes;
    }
}

void InitOutputSlot(Adapter *a, ULONG idx, DOD_OUTPUT_KIND kind, bool isGop)
{
    OutputSlot *out = &a->Outputs[idx];
    RtlZeroMemory(out, sizeof(*out));
    out->Kind = kind;
    out->Present = true;
    out->IsGopOutput = isGop;
    out->Connected = isGop || (kind == DodOutputEdp) || (kind == DodOutputDsi);
    out->IsHdmi = (kind == DodOutputHdmi);
    out->DpmsOn = isGop;
    out->NeedsInitSeq = (kind == DodOutputDsi) && !isGop;
    out->AcpiUid = isGop ? a->GopPost.AcpiId : (0x100u + idx);
    out->BoundSource = isGop ? 0u : D3DDDI_ID_UNINITIALIZED;
    out->HwBoundSource = isGop ? 0u : D3DDDI_ID_UNINITIALIZED;
    ResetOutputModesToBaseline(a, out);

    if (kind == DodOutputHdmi) a->HdmiTargetId = idx;
    else if (kind == DodOutputDp || kind == DodOutputEdp) a->DpTargetId = idx;
    else if (kind == DodOutputDsi) a->DsiTargetId = idx;
}

} // namespace

void RefreshOutputModes(Adapter *a, ULONG targetId)
{
    if (!a || targetId >= a->OutputCount) return;
    OutputSlot *out = &a->Outputs[targetId];
    if (!out->Present) return;

    if (out->Kind == DodOutputHdmi) {
        if (!SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HDMI_MODESET) || !a->Pipe.MappedAll || !a->Hotplug) {
            if (out->ModeCount == 0u) ResetOutputModesToBaseline(a, out);
            return;
        }

        SUNXI_HOTPLUG_SNAPSHOT snap = {};
        if (!NT_SUCCESS(SunxiHotplugSnapshot(a->Hotplug, &snap))) return;

        if (!snap.connected || snap.length < 128u) {
            out->Connected = snap.connected;
            if (out->EdidGeneration != snap.generation || out->EdidLength != 0u) {
                out->EdidGeneration = snap.generation;
                out->EdidLength = 0u;
                ResetOutputModesToBaseline(a, out);
            }
            SunxiHdmiAudioProviderSyncFromAdapter(&a->HdmiAudio);
            return;
        }

        out->Connected = true;
        const SIZE_T copyLen = (snap.length <= sizeof(out->Edid)) ? snap.length : sizeof(out->Edid);
        if (out->EdidGeneration == snap.generation && out->EdidLength == copyLen && out->ModeCount > 0u) {
            SunxiHdmiAudioProviderSyncFromAdapter(&a->HdmiAudio);
            return;
        }

        RtlCopyMemory(out->Edid, snap.edid, copyLen);
        out->EdidGeneration = snap.generation;
        out->EdidLength = copyLen;

        DOD_EDID_INFO parsed = {};
        if (!DodEdidParse(snap.edid, snap.length, &parsed) || !parsed.valid) {
            ResetOutputModesToBaseline(a, out);
            SunxiHdmiAudioProviderSyncFromAdapter(&a->HdmiAudio);
            return;
        }

        out->IsHdmi = parsed.is_hdmi;
        out->ColorCaps = parsed.color;
        out->VrrCaps = parsed.vrr;
        out->ModeCount = 0u;
        SunxiHdmiAudioProviderSyncFromAdapter(&a->HdmiAudio);

        if (out->CurrentTiming.width != 0u) {
            out->Modes[out->ModeCount++] = out->CurrentTiming;
        }
        if (out->IsGopOutput && !HasOutputMode(out, &a->GopTiming) && out->ModeCount < DOD_MAX_MODES) {
            out->Modes[out->ModeCount++] = a->GopTiming;
        }

        const ULONG refHz = a->Firmware.ReferenceClockHz;
        for (ULONG i = 0; i < parsed.mode_count && out->ModeCount < DOD_MAX_MODES; ++i) {
            if (!Sun60iValidateMode(&parsed.modes[i], refHz)) continue;
            if (HasOutputMode(out, &parsed.modes[i])) continue;
            out->Modes[out->ModeCount++] = parsed.modes[i];
        }

        TraceLoggingWrite(SunxiTrace, "DodEdidModes",
            TraceLoggingUInt32(targetId, "TargetId"),
            TraceLoggingUInt64(snap.generation, "Generation"),
            TraceLoggingUInt32(static_cast<ULONG>(snap.length), "EdidBytes"),
            TraceLoggingBoolean(out->IsHdmi, "IsHdmi"),
            TraceLoggingUInt32(out->ModeCount, "ModeCount"));

        if (targetId == 0u && out->ModeCount > 1u) {
            MaybeRunModesetSelfTest(a);
        }
        return;
    }

    if (out->Kind == DodOutputDp || out->Kind == DodOutputEdp) {
        if (!a->Pipe.Dp.Mapped) {
            if (out->ModeCount == 0u) ResetOutputModesToBaseline(a, out);
            return;
        }
        const bool connected = (out->Kind == DodOutputEdp) ? true :
                               (a->Pipe.Dp.AltMode && a->DpAlt.Bound) ? out->Connected :
                               DpHwGetHpdState(&a->Pipe.Dp);
        out->Connected = connected;
        if (!connected) {
            out->EdidLength = 0u;
            ResetOutputModesToBaseline(a, out);
            return;
        }
        if (out->EdidLength == 0u) {
            (void)DpHwProbeSink(&a->Pipe.Dp);
            SIZE_T len = 0u;
            if (NT_SUCCESS(DpHwReadEdid(&a->Pipe.Dp, out->Edid, sizeof(out->Edid), &len))) {
                out->EdidLength = len;
            }
            PopulateDpModesFromEdid(a, out);
        }
        if (out->ModeCount == 0u) ResetOutputModesToBaseline(a, out);
        return;
    }

    if (out->Kind == DodOutputDsi) {
        if (out->ModeCount == 0u) ResetOutputModesToBaseline(a, out);
    }
}

void RefreshAllOutputModes(Adapter *a)
{
    for (ULONG i = 0; i < a->OutputCount; ++i) {
        RefreshOutputModes(a, i);
    }
}

NTSTATUS ApplyOutputMode(
    Adapter *a,
    ULONG targetId,
    ULONG sourceId,
    const DOD_TIMING &mode,
    ULONGLONG phys,
    ULONG pitch,
    ULONG *outPllReg)
{
    if (!a || targetId >= a->OutputCount || sourceId >= a->SourceCount) {
        return STATUS_INVALID_PARAMETER;
    }
    OutputSlot *out = &a->Outputs[targetId];
    if (outPllReg) *outPllReg = 0u;

    if (out->Kind == DodOutputHdmi) {
        if (!SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HDMI_MODESET) || !a->Pipe.MappedAll) {
            return STATUS_NOT_SUPPORTED;
        }
        NTSTATUS s = PipelineApplyMode(&a->Pipe, sourceId, a->Firmware.ReferenceClockHz,
                                       &mode, out->IsHdmi, phys, pitch, outPllReg);
        if (NT_SUCCESS(s)) {
            const SourceSlot &src = a->Sources[sourceId];
            if ((SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_CURSOR) && src.Cursor.Visible && src.Cursor.HasShape) ||
                (SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_PLANES) && src.OverlayCount > 0u)) {
                (void)De352ComposeSourcePlanes(
                    a->Pipe.De, sourceId, mode.width, mode.height, phys, pitch,
                    SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_PLANES) ? src.Overlays : nullptr,
                    SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_PLANES) ? src.OverlayCount : 0u,
                    SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_CURSOR) ? &src.Cursor : nullptr);
            }
            if (a->Pipe.De && (src.Gamma.LutEnabled || src.Gamma.CmEnabled)) {
                De352GammaApply(a->Pipe.De, sourceId, mode.width, mode.height, &src.Gamma);
            }
        }
        return s;
    }

    if (out->Kind == DodOutputDp || out->Kind == DodOutputEdp) {
        if (!SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_DP) || !a->Pipe.Dp.Mapped) {
            return STATUS_NOT_SUPPORTED;
        }
        DP_STREAM_CONFIG st = {};
        NTSTATUS s = DpHwApplyMode(&a->Pipe.Dp, sourceId, &mode, phys, pitch, &st);
        if (NT_SUCCESS(s)) {
            if (outPllReg) {
                *outPllReg = (st.link_rate_mbps << 8) | (st.lane_count & 0xFFu);
            }
            const SourceSlot &src = a->Sources[sourceId];
            if ((SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_CURSOR) && src.Cursor.Visible && src.Cursor.HasShape) ||
                (SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_PLANES) && src.OverlayCount > 0u)) {
                (void)De352ComposeSourcePlanes(
                    a->Pipe.De, sourceId, mode.width, mode.height, phys, pitch,
                    SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_PLANES) ? src.Overlays : nullptr,
                    SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_PLANES) ? src.OverlayCount : 0u,
                    SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_CURSOR) ? &src.Cursor : nullptr);
            }
        }
        return s;
    }

    if (out->Kind == DodOutputDsi) {
        if (!SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_DSI) || !a->Pipe.Dsi.Mapped) {
            return STATUS_NOT_SUPPORTED;
        }
        NTSTATUS s = DsiHwApplyMode(&a->Pipe.Dsi, sourceId, a->Firmware.ReferenceClockHz,
                                    &mode, phys, pitch, out->NeedsInitSeq);
        if (NT_SUCCESS(s)) {
            out->NeedsInitSeq = false;
            const SourceSlot &src = a->Sources[sourceId];
            if ((SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_CURSOR) && src.Cursor.Visible && src.Cursor.HasShape) ||
                (SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_PLANES) && src.OverlayCount > 0u)) {
                (void)De352ComposeSourcePlanes(
                    a->Pipe.De, sourceId, mode.width, mode.height, phys, pitch,
                    SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_PLANES) ? src.Overlays : nullptr,
                    SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_PLANES) ? src.OverlayCount : 0u,
                    SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_CURSOR) ? &src.Cursor : nullptr);
            }
        }
        return s;
    }

    return STATUS_NOT_SUPPORTED;
}

NTSTATUS SetOutputDpms(Adapter *a, ULONG targetId, bool on)
{
    if (!a || targetId >= a->OutputCount) return STATUS_INVALID_PARAMETER;
    OutputSlot *out = &a->Outputs[targetId];
    const ULONG srcId = (out->BoundSource < a->SourceCount) ? out->BoundSource : 0u;
    const SourceSlot *src = &a->Sources[srcId];
    const ULONGLONG phys = src->ActivePhys ? src->ActivePhys : a->Firmware.Base;
    const ULONG pitch = src->Layout.pitch ? src->Layout.pitch : a->Firmware.Pitch;

    if (out->Kind == DodOutputHdmi) {
        if (!SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HDMI_MODESET) || !a->Pipe.MappedAll) {
            return STATUS_SUCCESS;
        }
        NTSTATUS s = PipelineSetDpms(&a->Pipe, srcId, on, a->Firmware.ReferenceClockHz,
                                     &out->CurrentTiming, out->IsHdmi, phys, pitch);
        if (on && NT_SUCCESS(s) && a->Pipe.De) {
            (void)ReapplySourcePlanes(a, srcId);
            const ULONG gw = out->CurrentTiming.width ? out->CurrentTiming.width : src->Layout.width;
            const ULONG gh = out->CurrentTiming.height ? out->CurrentTiming.height : src->Layout.height;
            if (gw > 0u && gh > 0u && (src->Gamma.LutEnabled || src->Gamma.CmEnabled)) {
                De352GammaApply(a->Pipe.De, srcId, gw, gh, &src->Gamma);
            }
        }
        return s;
    }

    if (out->Kind == DodOutputDp || out->Kind == DodOutputEdp) {
        if (!SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_DP) || !a->Pipe.Dp.Mapped) {
            return STATUS_SUCCESS;
        }
        return DpHwSetDpms(&a->Pipe.Dp, on, srcId, &out->CurrentTiming, phys, pitch);
    }

    if (out->Kind == DodOutputDsi) {
        if (!SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_DSI) || !a->Pipe.Dsi.Mapped) {
            return STATUS_SUCCESS;
        }
        if (!on) out->NeedsInitSeq = true;
        NTSTATUS s = DsiHwSetDpms(&a->Pipe.Dsi, on, srcId, a->Firmware.ReferenceClockHz,
                                  &out->CurrentTiming, phys, pitch);
        if (on && NT_SUCCESS(s)) out->NeedsInitSeq = false;
        return s;
    }

    return STATUS_SUCCESS;
}

void ProbeStageB(Adapter *a)
{
    a->HdmiTargetId = D3DDDI_ID_UNINITIALIZED;
    a->DpTargetId = D3DDDI_ID_UNINITIALIZED;
    a->DsiTargetId = D3DDDI_ID_UNINITIALIZED;
    a->OutputCount = 0u;
    a->SourceCount = 1u;

    /*
     * Before any early return below: StopStageB always stops both, and a
     * stop signals events and takes a mutex. On memory that was only zeroed
     * that is a bugcheck 0xA.
     */
    SunxiGpuBackendInit(&a->Gpu);
    SunxiGpuAccelClientsInit(&a->Accel);

    /* Target 0 is always the firmware GOP output (HDMI on r1/r2). */
    InitOutputSlot(a, 0u, a->Firmware.GopOutput, true);
    a->OutputCount = 1u;

    const ULONG mask = a->FeatureMask;
    const bool enDdc     = SunxiGpuHasFeature(mask, SUNXI_GPU_FEAT_HDMI_DDC_HPD);
    const bool enMode    = SunxiGpuHasFeature(mask, SUNXI_GPU_FEAT_HDMI_MODESET);
    const bool enDp      = SunxiGpuHasFeature(mask, SUNXI_GPU_FEAT_DP);
    const bool enDpAlt   = SunxiGpuHasFeature(mask, SUNXI_GPU_FEAT_DP_ALT);
    const bool enDsi     = SunxiGpuHasFeature(mask, SUNXI_GPU_FEAT_DSI);
    const bool enDual    = SunxiGpuHasFeature(mask, SUNXI_GPU_FEAT_DUAL_DISPLAY);
    const bool enGpuCore = SunxiGpuHasFeature(mask, SUNXI_GPU_FEAT_GPU_CORE);

    const bool needMap = enDdc || enMode || enDp || enDsi || enGpuCore;
    if (!needMap) return;

    DXGK_DEVICE_INFO info = {};
    NTSTATUS s = a->Dxg.DxgkCbGetDeviceInformation(a->Dxg.DeviceHandle, &info);
    if (!NT_SUCCESS(s)) {
        TraceLoggingWrite(SunxiTrace, "DodStageB",
            TraceLoggingString("GetDeviceInfo", "Step"),
            TraceLoggingNTStatus(s, "Status"));
        return;
    }

    const bool mapAll  = enMode || enDp || enDsi;
    const bool mapHdmi = enDdc || mapAll;

    if (mapAll || mapHdmi) {
        s = PipelineMap(&a->Pipe, info.TranslatedResourceList, mapAll, mapHdmi, enDp, enDsi);
        if (!NT_SUCCESS(s)) {
            TraceLoggingWrite(SunxiTrace, "DodStageB",
                TraceLoggingString("PipelineMap", "Step"),
                TraceLoggingNTStatus(s, "Status"));
            return;
        }
        a->WindowsValidated = true;
    }

    /* Pre-allocate hardware cursor buffer for disp0 if HW_CURSOR is enabled. */
    if (SunxiGpuHasFeature(mask, SUNXI_GPU_FEAT_HW_CURSOR) && a->Pipe.MappedAll) {
        (void)De352CursorInit(&a->Sources[0].Cursor);
    }

    /* Optional 3D GPU core backend (strictly gated by SUNXI_GPU_FEAT_GPU_CORE). */
    if (enGpuCore) {
        (void)SunxiGpuBackendStart(&a->Gpu, static_cast<SUNXI_GPU_ARCH>(a->Firmware.GpuArch),
                                   info.TranslatedResourceList, mask);
    }

    /*
     * G2D and Cedar video engine (separate drivers, see gpu_accel_clients.hxx).
     * Watching for them costs nothing when they are absent; registry
     * Parameters\AccelClients = 0 turns it off. After the backend start,
     * which clears a->Gpu.
     */
    if (g_SunxiGpuAccelClients != 0u && g_SunxiDriverObject) {
        SunxiGpuAccelClientsStart(&a->Accel, g_SunxiDriverObject, g_SunxiGpuAccelClients);
    }
    a->Gpu.Accel = &a->Accel;

    /* Append HDMI target if GOP was not HDMI and HDMI is mapped. */
    if (a->HdmiTargetId == D3DDDI_ID_UNINITIALIZED && a->Pipe.MappedHdmi && a->OutputCount < DOD_MAX_OUTPUTS) {
        InitOutputSlot(a, a->OutputCount++, DodOutputHdmi, false);
    }

    /* Configure & register DP / eDP / DP-Alt output if enabled by feature mask and mapped. */
    if (enDp && a->Pipe.Dp.Mapped) {
        ConfigureDpFromFirmware(a);
        a->Pipe.Dp.AltMode = enDpAlt;
        (void)DpHwInitController(&a->Pipe.Dp);

        const DOD_OUTPUT_KIND dpKind = a->Pipe.Dp.IsEdp ? DodOutputEdp : DodOutputDp;
        if (a->DpTargetId == D3DDDI_ID_UNINITIALIZED && a->OutputCount < DOD_MAX_OUTPUTS) {
            InitOutputSlot(a, a->OutputCount++, dpKind, false);
        }

        if (enDpAlt) {
            NTSTATUS altStatus = DpAltClientConnect(&a->DpAlt, a->Firmware.DpTypecPath, OnDpAltChanged, a);
            if (NT_SUCCESS(altStatus)) {
                SUNXI_DP_ALT_STATE initState = {};
                if (NT_SUCCESS(DpAltClientGetState(&a->DpAlt, &initState))) {
                    (void)DpHwApplyAltMode(&a->Pipe.Dp, initState.PinAssignment, initState.Orientation);
                    if (a->DpTargetId < a->OutputCount) {
                        a->Outputs[a->DpTargetId].Connected =
                            (initState.Orientation != SunxiDpAltOrientationNone) &&
                            (initState.HpdHigh != FALSE) &&
                            (initState.PinAssignment != SunxiDpAltPinNone);
                    }
                }
            }
            TraceLoggingWrite(SunxiTrace, "DodStageB",
                TraceLoggingString("DpAltConnect", "Step"),
                TraceLoggingNTStatus(altStatus, "Status"),
                TraceLoggingBoolean(a->DpAlt.Bound, "Bound"));
        }
    }

    /* Configure & register MIPI DSI0 output if enabled by feature mask and mapped. */
    if (enDsi && a->Pipe.Dsi.Mapped) {
        ConfigureDsiFromFirmware(a);
        if (a->DsiTargetId == D3DDDI_ID_UNINITIALIZED && a->OutputCount < DOD_MAX_OUTPUTS) {
            InitOutputSlot(a, a->OutputCount++, DodOutputDsi, false);
        }
    }

    /* Expose 2 VidPN sources (DE352 RTMX0 + RTMX1) only when >= 2 outputs AND DUAL_DISPLAY bit is set. */
    a->SourceCount = (enDual && a->OutputCount > 1u) ? DOD_MAX_SOURCES : 1u;

    /* Start HDMI hotplug & EDID polling if enabled by feature mask. */
    if (enDdc && a->Pipe.MappedHdmi && a->HdmiTargetId < a->OutputCount) {
        SUNXI_HOTPLUG_HANDOFF h = { a->Pipe.Hdmi, a->Pipe.Lengths[3], SUNXI_HOTPLUG_REQUIRED_FLAGS };
        s = SunxiHotplugStart(&a->Hotplug, &h, OnHotplugChanged, a);
        if (!NT_SUCCESS(s)) {
            TraceLoggingWrite(SunxiTrace, "DodStageB",
                TraceLoggingString("HotplugStart", "Step"),
                TraceLoggingNTStatus(s, "Status"));
        }
    }

    RefreshAllOutputModes(a);

    TraceLoggingWrite(SunxiTrace, "DodStageB",
        TraceLoggingString("Ready", "Step"),
        TraceLoggingNTStatus(STATUS_SUCCESS, "Status"),
        TraceLoggingHexUInt32(mask, "FeatureMask"),
        TraceLoggingBoolean(a->Pipe.MappedAll, "MappedAll"),
        TraceLoggingBoolean(a->Pipe.Dp.Mapped, "DpMapped"),
        TraceLoggingBoolean(a->Pipe.Dsi.Mapped, "DsiMapped"),
        TraceLoggingBoolean(a->Gpu.Mapped, "GpuMapped"),
        TraceLoggingBoolean(a->Gpu.Ready, "GpuReady"),
        TraceLoggingBoolean(a->Gpu.FwBooted, "GpuFwBooted"),
        TraceLoggingBoolean(a->Hotplug != nullptr, "HotplugRunning"),
        TraceLoggingUInt32(a->OutputCount, "OutputCount"),
        TraceLoggingUInt32(a->SourceCount, "SourceCount"),
        TraceLoggingUInt32(a->Outputs[0].ModeCount, "Target0ModeCount"));
}

VOID SunxiGpuWddmZcStop();   /* gpu/wddm_render_ddi.hxx */

void StopStageB(Adapter *a)
{
    /* First: the pipelined present worker uses the G2D and BOs stopped below. */
    SunxiGpuWddmZcStop();
    DpAltClientDisconnect(&a->DpAlt);
    /* Before the backend: an engine works on BOs, which the backend stop frees. */
    a->Gpu.Accel = nullptr;
    SunxiGpuAccelClientsStop(&a->Accel);
    SunxiGpuBackendStop(&a->Gpu);
    if (a->Hotplug) {
        SunxiHotplugStop(a->Hotplug);
        a->Hotplug = nullptr;
    }
    PipelineUnmap(&a->Pipe);
    a->WindowsValidated = false;
    for (ULONG i = 0; i < DOD_MAX_OUTPUTS; ++i) {
        a->Outputs[i].EdidGeneration = 0u;
        a->Outputs[i].EdidLength = 0u;
    }
}
