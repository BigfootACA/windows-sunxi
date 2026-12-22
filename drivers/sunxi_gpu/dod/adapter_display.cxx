/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "adapter_internal.hxx"
#include "../gpu/wddm_render_ddi.hxx"

NTSTATUS ReapplySourcePlanes(Adapter *a, ULONG sourceId)
{
    if (!a || !a->Pipe.MappedAll || !a->Pipe.De || sourceId >= a->SourceCount) {
        return STATUS_DEVICE_NOT_READY;
    }
    const SourceSlot &src = a->Sources[sourceId];
    const ULONG outW = src.Layout.width ? src.Layout.width : a->GopTiming.width;
    const ULONG outH = src.Layout.height ? src.Layout.height : a->GopTiming.height;
    const ULONGLONG priPhys = src.ActivePhys ? src.ActivePhys : a->Firmware.Base;
    const ULONG priPitch = src.Layout.pitch ? src.Layout.pitch : a->Firmware.Pitch;

    const bool enPlanes = SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_PLANES);
    const bool enCursor = SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_CURSOR);

    /* When WDDM MPO is active on this source, src.Overlays[] holds the complete
     * DE352 plane list (including Layer 0 on UI0 with its exact Z-order and alpha). */
    if (g_SunxiWddmMpo != 0u && src.OverlayCount > 0u) {
        DE352_PLANE_DESC planes[DE352_MAX_PLANES_PER_DISP] = {};
        ULONG count = (src.OverlayCount > DE352_MAX_PLANES_PER_DISP) ? DE352_MAX_PLANES_PER_DISP : src.OverlayCount;
        for (ULONG i = 0u; i < count; ++i) planes[i] = src.Overlays[i];
        if (sourceId == 0u && enCursor && count < DE352_MAX_PLANES_PER_DISP &&
            src.Cursor.Allocated && src.Cursor.HasShape && src.Cursor.Visible &&
            src.Cursor.Width > 0u && src.Cursor.Height > 0u && src.Cursor.Phys.QuadPart > 0) {
            DE352_PLANE_DESC &cur = planes[count++];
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
        DE352_PLANE_PLAN plan = {};
        if (De352PlanPlanes(sourceId, outW, outH, planes, count, &plan)) {
            De352HwApplyPlanePlan(a->Pipe.De, &plan);
            return STATUS_SUCCESS;
        }
    }

    return De352ComposeSourcePlanes(
        a->Pipe.De,
        sourceId,
        outW,
        outH,
        priPhys,
        priPitch,
        enPlanes ? src.Overlays : nullptr,
        enPlanes ? src.OverlayCount : 0u,
        enCursor ? &src.Cursor : nullptr,
        src.ActiveTfbc16x4 && (sourceId == 0u),
        src.ActiveTfbcRgba ? De352FmtXbgr8888 : De352FmtXrgb8888);
}

static int CancelCopy(void *ctx)
{
    auto *a = static_cast<Adapter *>(ctx);
    return !a->Started || !a->AdapterD0;
}

static bool SourceHasActiveOutput(const Adapter *a, ULONG sourceId)
{
    for (ULONG i = 0; i < a->OutputCount; ++i) {
        if (a->Outputs[i].BoundSource == sourceId && a->Outputs[i].DpmsOn) return true;
    }
    return (sourceId == 0u && a->OutputCount > 0u && a->Outputs[0].DpmsOn);
}

static NTSTATUS CopyFrame(Adapter *a, const DXGKARG_PRESENT_DISPLAYONLY *p)
{
    if (p->VidPnSourceId >= a->SourceCount || p->BytesPerPixel != 4 || p->Flags.Rotate ||
        p->Pitch <= 0 || !p->pSource ||
        (!p->pMoves && p->NumMoves) || (!p->pDirtyRect && p->NumDirtyRects)) {
        return STATUS_INVALID_PARAMETER;
    }
    SourceSlot &dst = a->Sources[p->VidPnSourceId];
    if (!a->AdapterD0 || !SourceHasActiveOutput(a, p->VidPnSourceId) ||
        !dst.Visible || !dst.Committed || !dst.Pixels) {
        return STATUS_SUCCESS;
    }

    DOD_LAYOUT src = dst.Layout;
    src.pitch = static_cast<UINT>(p->Pitch);
    size_t size = 0;
    if (DodSurfaceSize(src, &size) != DodOk) return STATUS_INVALID_PARAMETER;
    static_assert(sizeof(RECT) == sizeof(DOD_RECT), "rect ABI");
    const auto *dirty = reinterpret_cast<const DOD_RECT *>(p->pDirtyRect);
    for (ULONG i = 0; i < p->NumDirtyRects; ++i) {
        if (!DodRectValid(src, dirty + i)) return STATUS_INVALID_PARAMETER;
    }
    for (ULONG i = 0; i < p->NumMoves; ++i) {
        const auto &m = p->pMoves[i];
        const auto *r = reinterpret_cast<const DOD_RECT *>(&m.DestRect);
        if (!DodRectValid(src, r) || m.SourcePoint.x < 0 || m.SourcePoint.y < 0 ||
            static_cast<ULONG>(m.SourcePoint.x) > src.width - static_cast<ULONG>(r->right - r->left) ||
            static_cast<ULONG>(m.SourcePoint.y) > src.height - static_cast<ULONG>(r->bottom - r->top)) {
            return STATUS_INVALID_PARAMETER;
        }
    }
    for (ULONG i = 0; i < p->NumMoves; ++i) {
        const auto *r = reinterpret_cast<const DOD_RECT *>(&p->pMoves[i].DestRect);
        if (DodCopyRects(dst.Pixels, dst.Bytes, dst.Layout, static_cast<const BYTE *>(p->pSource), size, src, r, 1, CancelCopy, a) != DodOk) {
            return STATUS_CANCELLED;
        }
    }
    int copied = DodCopyRects(dst.Pixels, dst.Bytes, dst.Layout, static_cast<const BYTE *>(p->pSource), size, src, dirty, p->NumDirtyRects, CancelCopy, a);
    KeMemoryBarrier();
    if (copied == DodOk && InterlockedCompareExchange(&dst.PresentLogged, 1, 0) == 0) {
        TraceLoggingWrite(SunxiTrace, "DodPresentFirst",
            TraceLoggingUInt32(p->VidPnSourceId, "SourceId"),
            TraceLoggingUInt32(dst.Layout.width, "Width"),
            TraceLoggingUInt32(dst.Layout.height, "Height"),
            TraceLoggingUInt32(static_cast<ULONG>(p->Pitch), "SrcPitch"),
            TraceLoggingUInt32(p->NumMoves, "NumMoves"),
            TraceLoggingUInt32(p->NumDirtyRects, "NumDirtyRects"));
    }
    return copied == DodOk ? STATUS_SUCCESS : STATUS_CANCELLED;
}

namespace sunxi_dod_adapter {

NTSTATUS NTAPI Relations(PVOID context, DXGK_CHILD_DESCRIPTOR *children, ULONG bytes)
{
    if (!children) return STATUS_INVALID_PARAMETER;

    auto a = static_cast<Adapter *>(context);
    LifecycleGuard guard(a);
    if (!a->Started) return STATUS_DEVICE_NOT_READY;
    if (bytes < (a->OutputCount + 1u) * sizeof(*children)) return STATUS_BUFFER_TOO_SMALL;

    RtlZeroMemory(children, bytes);
    for (ULONG i = 0; i < a->OutputCount; ++i) {
        const OutputSlot &out = a->Outputs[i];
        auto &c = children[i];
        c.ChildDeviceType = TypeVideoOutput;
        c.ChildUid = i;
        c.AcpiUid = out.AcpiUid;
        c.ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness = D3DKMDT_MOA_NONE;
        c.ChildCapabilities.Type.VideoOutput.SupportsSdtvModes = FALSE;

        switch (out.Kind) {
        case DodOutputHdmi:
            c.ChildCapabilities.HpdAwareness =
                a->HpdActive ? HpdAwarenessInterruptible : HpdAwarenessAlwaysConnected;
            c.ChildCapabilities.Type.VideoOutput.InterfaceTechnology = D3DKMDT_VOT_HDMI;
            break;
        case DodOutputDp:
            c.ChildCapabilities.HpdAwareness = HpdAwarenessInterruptible;
            c.ChildCapabilities.Type.VideoOutput.InterfaceTechnology = D3DKMDT_VOT_DISPLAYPORT_EXTERNAL;
            break;
        case DodOutputEdp:
            c.ChildCapabilities.HpdAwareness = HpdAwarenessAlwaysConnected;
            c.ChildCapabilities.Type.VideoOutput.InterfaceTechnology = D3DKMDT_VOT_DISPLAYPORT_EMBEDDED;
            break;
        case DodOutputDsi:
            c.ChildCapabilities.HpdAwareness = HpdAwarenessAlwaysConnected;
            c.ChildCapabilities.Type.VideoOutput.InterfaceTechnology = D3DKMDT_VOT_INTERNAL;
            break;
        }
    }

    TraceLoggingWrite(SunxiTrace, "DodRelations",
        TraceLoggingUInt32(a->OutputCount, "OutputCount"),
        TraceLoggingUInt32(a->SourceCount, "SourceCount"),
        TraceLoggingNTStatus(STATUS_SUCCESS, "Status"));
    return STATUS_SUCCESS;
}

NTSTATUS NTAPI StatusChild(PVOID context, DXGK_CHILD_STATUS *child, BOOLEAN)
{
    if (!child) return STATUS_INVALID_PARAMETER;
    if (child->Type != StatusConnection) return STATUS_NOT_SUPPORTED;

    auto a = static_cast<Adapter *>(context);
    LifecycleGuard guard(a);
    if (!a->Started) return STATUS_DEVICE_NOT_READY;
    if (child->ChildUid >= a->OutputCount) return STATUS_INVALID_PARAMETER;

    OutputSlot &out = a->Outputs[child->ChildUid];
    NTSTATUS status = STATUS_SUCCESS;

    if (out.Kind == DodOutputHdmi) {
        if (!a->HpdActive) {
            child->HotPlug.Connected = TRUE;
        } else if (!a->Hotplug) {
            status = STATUS_DEVICE_NOT_READY;
        } else {
            SUNXI_HOTPLUG_SNAPSHOT snapshot = {};
            status = SunxiHotplugSnapshot(a->Hotplug, &snapshot);
            if (NT_SUCCESS(status)) {
                out.Connected = snapshot.connected;
                child->HotPlug.Connected = snapshot.connected ? TRUE : FALSE;
            }
        }
    } else if (out.Kind == DodOutputDp) {
        if (a->Pipe.Dp.AltMode && a->DpAlt.Bound) {
            child->HotPlug.Connected = out.Connected ? TRUE : FALSE;
        } else if (a->Pipe.Dp.Mapped) {
            out.Connected = DpHwGetHpdState(&a->Pipe.Dp);
            child->HotPlug.Connected = out.Connected ? TRUE : FALSE;
        } else {
            child->HotPlug.Connected = out.IsGopOutput ? TRUE : FALSE;
        }
    } else {
        /* eDP and MIPI DSI panels are always connected. */
        out.Connected = true;
        child->HotPlug.Connected = TRUE;
    }

    TraceLoggingWrite(SunxiTrace, "DodChildStatus",
        TraceLoggingUInt32(child->ChildUid, "ChildUid"),
        TraceLoggingUInt32(static_cast<ULONG>(out.Kind), "Kind"),
        TraceLoggingBoolean(NT_SUCCESS(status) && child->HotPlug.Connected != FALSE, "Connected"),
        TraceLoggingNTStatus(status, "Status"));
    return status;
}

NTSTATUS NTAPI Descriptor(PVOID context, ULONG uid, DXGK_DEVICE_DESCRIPTOR *descriptor)
{
    if (!descriptor || !descriptor->DescriptorBuffer || !descriptor->DescriptorLength) {
        return STATUS_INVALID_PARAMETER;
    }

    auto a = static_cast<Adapter *>(context);
    SUNXI_HOTPLUG *hotplug = nullptr;
    NTSTATUS status = STATUS_DEVICE_NOT_READY;

    KeEnterCriticalRegion();
    {
        LifecycleGuard guard(a);
        if (!a->Started) {
            status = STATUS_DEVICE_NOT_READY;
        } else if (uid >= a->OutputCount) {
            status = STATUS_INVALID_PARAMETER;
        } else {
            OutputSlot &out = a->Outputs[uid];
            if (out.Kind == DodOutputHdmi) {
                if (!a->HpdActive) {
                    status = STATUS_GRAPHICS_CHILD_DESCRIPTOR_NOT_SUPPORTED;
                } else if (a->Hotplug && SunxiHotplugReference(a->Hotplug)) {
                    hotplug = a->Hotplug;
                }
            } else if (out.Kind == DodOutputDp || out.Kind == DodOutputEdp) {
                if (!a->Pipe.Dp.Mapped) {
                    status = STATUS_GRAPHICS_CHILD_DESCRIPTOR_NOT_SUPPORTED;
                } else {
                    if (out.EdidLength == 0u && out.Connected) {
                        SIZE_T len = 0u;
                        if (NT_SUCCESS(DpHwReadEdid(&a->Pipe.Dp, out.Edid, sizeof(out.Edid), &len))) {
                            out.EdidLength = len;
                        }
                    }
                    if (out.EdidLength < 128u) {
                        status = STATUS_GRAPHICS_CHILD_DESCRIPTOR_NOT_SUPPORTED;
                    } else if (descriptor->DescriptorOffset >= out.EdidLength) {
                        status = STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA;
                    } else {
                        const SIZE_T avail = out.EdidLength - descriptor->DescriptorOffset;
                        const SIZE_T copyLen = (descriptor->DescriptorLength < avail)
                                                   ? descriptor->DescriptorLength
                                                   : avail;
                        RtlCopyMemory(descriptor->DescriptorBuffer,
                                      out.Edid + descriptor->DescriptorOffset,
                                      copyLen);
                        if (copyLen < descriptor->DescriptorLength) {
                            RtlZeroMemory(static_cast<UCHAR *>(descriptor->DescriptorBuffer) + copyLen,
                                          descriptor->DescriptorLength - copyLen);
                        }
                        status = STATUS_SUCCESS;
                    }
                }
            } else {
                /* MIPI DSI has no EDID; monitor modes come from RecommendMonitorModes. */
                status = STATUS_GRAPHICS_CHILD_DESCRIPTOR_NOT_SUPPORTED;
            }
        }
    }
    if (hotplug) {
        status = SunxiHotplugReadDescriptor(hotplug, descriptor->DescriptorOffset,
                                            descriptor->DescriptorLength, descriptor->DescriptorBuffer);
        SunxiHotplugDereference(hotplug);
    }
    KeLeaveCriticalRegion();
    return status;
}

NTSTATUS APIENTRY Caps(HANDLE ctx, const DXGKARG_QUERYADAPTERINFO *q)
{
    auto *a = static_cast<Adapter *>(ctx);
    if (q->Type == DXGKQAITYPE_DRIVERCAPS && q->OutputDataSize >= sizeof(DXGK_DRIVERCAPS)) {
        auto c = static_cast<DXGK_DRIVERCAPS *>(q->pOutputData);
        RtlZeroMemory(c, sizeof(*c));
        c->WDDMVersion = DXGKDDI_WDDMv1_2;
        c->HighestAcceptableAddress.QuadPart = -1;
        c->SupportNonVGA = TRUE;
        if (a && SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_CURSOR) && a->Pipe.MappedAll) {
            c->MaxPointerWidth = DE352_MAX_CURSOR_DIM;
            c->MaxPointerHeight = DE352_MAX_CURSOR_DIM;
            c->PointerCaps.Monochrome = 1;
            c->PointerCaps.Color = 1;
            c->PointerCaps.MaskedColor = 1;
        }
        if (a && a->Pipe.MappedAll) {
            c->GammaRampCaps.Gamma_Rgb256x3x16 = 1;
        }
        return STATUS_SUCCESS;
    }
    if (q->Type == DXGKQAITYPE_DISPLAY_DRIVERCAPS_EXTENSION &&
        q->OutputDataSize >= sizeof(DXGK_DISPLAY_DRIVERCAPS_EXTENSION)) {
        auto ext = static_cast<DXGK_DISPLAY_DRIVERCAPS_EXTENSION *>(q->pOutputData);
        RtlZeroMemory(ext, q->OutputDataSize);
        ext->VirtualModeSupport = 1;
        return STATUS_SUCCESS;
    }
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS APIENTRY Visibility(HANDLE ctx, const DXGKARG_SETVIDPNSOURCEVISIBILITY *v)
{
    auto *a = static_cast<Adapter *>(ctx);
    if (v->VidPnSourceId == D3DDDI_ID_ALL) {
        for (ULONG s = 0; s < a->SourceCount; ++s) {
            InterlockedExchange(&a->Sources[s].Visible, v->Visible ? 1 : 0);
        }
        return STATUS_SUCCESS;
    }
    if (v->VidPnSourceId >= a->SourceCount) return STATUS_INVALID_PARAMETER;
    InterlockedExchange(&a->Sources[v->VidPnSourceId].Visible, v->Visible ? 1 : 0);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY Present(HANDLE ctx, const DXGKARG_PRESENT_DISPLAYONLY *p)
{
    auto a = static_cast<Adapter *>(ctx);
    if (!a->Started || !a->AdapterD0 || !ExAcquireRundownProtection(&a->Access)) return STATUS_DEVICE_NOT_READY;
    NTSTATUS s;
    __try {
        s = CopyFrame(a, p);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        s = GetExceptionCode();
    }
    ExReleaseRundownProtection(&a->Access);
    return s;
}

NTSTATUS APIENTRY Pointer(HANDLE ctx, const DXGKARG_SETPOINTERPOSITION *p)
{
    auto *a = static_cast<Adapter *>(ctx);
    if (!a || !p) return STATUS_INVALID_PARAMETER;
    if (!SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_CURSOR) || !a->Pipe.MappedAll) {
        return p->Flags.Visible ? STATUS_NOT_SUPPORTED : STATUS_SUCCESS;
    }
    if (p->VidPnSourceId >= a->SourceCount) return STATUS_INVALID_PARAMETER;
    if (p->VidPnSourceId != 0u) {
        return p->Flags.Visible ? STATUS_NOT_SUPPORTED : STATUS_SUCCESS;
    }

    LifecycleGuard guard(a);
    SourceSlot &src = a->Sources[0];
    if (src.ActiveRotation != D3DKMDT_VPPR_IDENTITY &&
        src.ActiveRotation != D3DKMDT_VPPR_UNINITIALIZED) {
        if (src.Cursor.Visible) {
            DXGKARG_SETPOINTERPOSITION hide = *p;
            hide.Flags.Visible = 0;
            De352CursorSetPosition(&src.Cursor, &hide);
            if (a->Started && a->AdapterD0) (void)ReapplySourcePlanes(a, 0u);
        }
        return p->Flags.Visible ? STATUS_NOT_SUPPORTED : STATUS_SUCCESS;
    }
    De352CursorSetPosition(&src.Cursor, p);

    if (!a->Started || !a->AdapterD0) return STATUS_SUCCESS;

    NTSTATUS s = ReapplySourcePlanes(a, 0u);
    if (NT_SUCCESS(s) && p->Flags.Visible && InterlockedCompareExchange(&src.CursorLogged, 1, 0) == 0) {
        TraceLoggingWrite(SunxiTrace, "DodHwCursor",
            TraceLoggingString("FirstVisible", "Event"),
            TraceLoggingInt32(p->X, "X"),
            TraceLoggingInt32(p->Y, "Y"),
            TraceLoggingUInt32(src.Cursor.Width, "Width"),
            TraceLoggingUInt32(src.Cursor.Height, "Height"));
    }
    return s;
}

NTSTATUS APIENTRY Shape(HANDLE ctx, const DXGKARG_SETPOINTERSHAPE *s)
{
    auto *a = static_cast<Adapter *>(ctx);
    if (!a || !s) return STATUS_INVALID_PARAMETER;
    if (!SunxiGpuHasFeature(a->FeatureMask, SUNXI_GPU_FEAT_HW_CURSOR) || !a->Pipe.MappedAll) {
        return STATUS_NOT_SUPPORTED;
    }
    if (s->VidPnSourceId >= a->SourceCount) return STATUS_INVALID_PARAMETER;
    if (s->VidPnSourceId != 0u) return STATUS_NOT_SUPPORTED;

    LifecycleGuard guard(a);
    SourceSlot &src = a->Sources[0];
    if (src.ActiveRotation != D3DKMDT_VPPR_IDENTITY &&
        src.ActiveRotation != D3DKMDT_VPPR_UNINITIALIZED) {
        return STATUS_NOT_SUPPORTED;
    }
    if (!src.Cursor.Allocated) {
        NTSTATUS initStatus = De352CursorInit(&src.Cursor);
        if (!NT_SUCCESS(initStatus)) return initStatus;
    }

    NTSTATUS st = De352CursorSetShape(&src.Cursor, s);
    if (!NT_SUCCESS(st)) return st;

    if (a->Started && a->AdapterD0 && src.Cursor.Visible) {
        st = ReapplySourcePlanes(a, 0u);
    }
    return st;
}

NTSTATUS APIENTRY Recommend(HANDLE, const DXGKARG_RECOMMENDFUNCTIONALVIDPN *)
{
    TraceLoggingWrite(SunxiTrace, "DodRecommendVidPn",
        TraceLoggingNTStatus(STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN, "Status"));
    return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
}

NTSTATUS APIENTRY PathCaps(HANDLE ctx, DXGKARG_QUERYVIDPNHWCAPABILITY *p)
{
    auto *a = static_cast<Adapter *>(ctx);
    if (p->SourceId >= a->SourceCount || p->TargetId >= a->OutputCount) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(&p->VidPnHWCaps, sizeof(p->VidPnHWCaps));
    if (a->RenderDriverMode) {
        p->VidPnHWCaps.DriverRotation = 1u;
    }
    return STATUS_SUCCESS;
}

/* Bugcheck display runs without pageable services or dynamic allocation. */
NTSTATUS SystemEnable(PVOID ctx, D3DDDI_VIDEO_PRESENT_TARGET_ID target,
    PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS, UINT *width, UINT *height, D3DDDIFORMAT *format)
{
    auto a = static_cast<Adapter *>(ctx);
    const SourceSlot &src0 = a->Sources[0];
    const bool mon0 = (a->OutputCount > 0u) && a->Outputs[0].DpmsOn;
    if (!a->Started || !src0.Pixels || !a->AdapterD0 || !mon0 ||
        (target != 0 && target != D3DDDI_ID_UNINITIALIZED)) {
        return STATUS_DEVICE_NOT_READY;
    }
    *width = src0.Layout.width;
    *height = src0.Layout.height;
    *format = a->Post.ColorFormat;
    return STATUS_SUCCESS;
}

VOID SystemWrite(PVOID ctx, PVOID source, UINT width, UINT height, UINT pitch, UINT x, UINT y)
{
    auto a = static_cast<Adapter *>(ctx);
    const SourceSlot &src0 = a->Sources[0];
    const bool mon0 = (a->OutputCount > 0u) && a->Outputs[0].DpmsOn;
    if (!a->Started || !a->AdapterD0 || !mon0 || !src0.Pixels || !source ||
        x > src0.Layout.width || y > src0.Layout.height ||
        width > src0.Layout.width - x || height > src0.Layout.height - y || width > pitch / 4u) {
        return;
    }
    for (UINT row = 0; row < height; ++row) {
        SIZE_T out = static_cast<SIZE_T>(y + row) * src0.Layout.pitch + static_cast<SIZE_T>(x) * 4u;
        RtlCopyMemory(src0.Pixels + out, static_cast<BYTE *>(source) + static_cast<SIZE_T>(row) * pitch,
                      static_cast<SIZE_T>(width) * 4u);
    }
    KeMemoryBarrier();
}

} // namespace sunxi_dod_adapter
