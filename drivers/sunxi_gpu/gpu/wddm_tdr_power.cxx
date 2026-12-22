/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "wddm_render_internal.hxx"

namespace sunxi_wddm {

static NTSTATUS WddmUpdateVsyncInterruptMask(
    Adapter *a,
    const DXGK_INTERRUPT_TYPE type,
    const ULONG vidPnSourceId,
    const bool enable)
{
    if (!a || InterlockedCompareExchange(&a->VsyncTimerInit, 0, 0) == 0) {
        return STATUS_SUCCESS;
    }

    ULONG typeIdx = 0u;
    if (type == DXGK_INTERRUPT_CRTC_VSYNC) typeIdx = 0u;
    else if (type == DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY) typeIdx = 1u;
    else if (type == DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2) typeIdx = 2u;
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_9)
    else if (type == DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY3) typeIdx = 3u;
#endif
    else return STATUS_SUCCESS;

    const ULONG maxSources = (a->SourceCount > 0u && a->SourceCount <= DOD_MAX_SOURCES) ? a->SourceCount : 1u;
    LONG bitMask = 0;
    if (vidPnSourceId == D3DDDI_ID_ALL) {
        bitMask = static_cast<LONG>((1u << maxSources) - 1u);
    } else if (vidPnSourceId < maxSources) {
        bitMask = (1L << vidPnSourceId);
    } else {
        return STATUS_INVALID_PARAMETER;
    }

    LONG prevType = 0, newType = 0;
    do {
        prevType = InterlockedCompareExchange(&g_VsyncTypeMask[typeIdx], 0, 0);
        newType = enable ? (prevType | bitMask) : (prevType & ~bitMask);
    } while (InterlockedCompareExchange(&g_VsyncTypeMask[typeIdx], newType, prevType) != prevType);

    const LONG m2 = InterlockedCompareExchange(&g_VsyncTypeMask[2], 0, 0);
    const LONG m3 = InterlockedCompareExchange(&g_VsyncTypeMask[3], 0, 0);
    InterlockedExchange(&g_VsyncMpo2Enabled, ((m2 | m3) != 0) ? 1 : 0);

    const LONG newMask = InterlockedCompareExchange(&g_VsyncTypeMask[0], 0, 0) |
                         InterlockedCompareExchange(&g_VsyncTypeMask[1], 0, 0) | m2 | m3;
    InterlockedExchange(&g_VsyncSourceMask, newMask);
    if (type != DXGK_INTERRUPT_CRTC_VSYNC) {
        MpoTraceRecord(
            3u,
            (static_cast<ULONG>(type) & 0xFFFFu) | (enable ? 0x10000u : 0u) | ((static_cast<ULONG>(newMask) & 0xFFu) << 24),
            static_cast<ULONG>(vidPnSourceId),
            g_MpoLayers[0][0].PresentId,
            g_MpoLayers[0][1].PresentId);
    }

    if (newMask != 0) {
        const LONG wasEnabled = InterlockedExchange(&a->VsyncEnabled, 1);
        if (!wasEnabled) {
            LARGE_INTEGER due = {};
            due.QuadPart = -160000LL; /* ~16 ms (60 Hz) */
            KeSetTimerEx(&a->VsyncTimer, due, 16, &a->VsyncDpc);
        }
        if (!enable && (typeIdx == 2u || typeIdx == 3u)) {
            bool hasPendingMpo = false;
            for (ULONG s = 0u; s < maxSources; ++s) {
                if (InterlockedCompareExchange(&g_MpoFlipPending[s], 0, 0) != 0) hasPendingMpo = true;
            }
            if (hasPendingMpo) {
                KeInsertQueueDpc(&a->VsyncDpc, nullptr, nullptr);
            }
        }
    } else {
        InterlockedExchange(&a->VsyncEnabled, 0);
        KeCancelTimer(&a->VsyncTimer);
        /* Flush any pending MPO or non-MPO flip notification so no DXGRESOURCE::m_Rundown stays pinned. */
        bool hasPending = false;
        for (ULONG s = 0u; s < maxSources; ++s) {
            if (InterlockedCompareExchange(&g_MpoFlipPending[s], 0, 0) != 0 ||
                InterlockedCompareExchange(&g_NonMpoFlipPending[s], 0, 0) != 0) {
                hasPending = true;
            }
        }
        if (hasPending) {
            KeInsertQueueDpc(&a->VsyncDpc, nullptr, nullptr);
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmControlInterrupt(HANDLE hAdapter, const DXGK_INTERRUPT_TYPE type, BOOLEAN enable)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a) return STATUS_INVALID_PARAMETER;

    if (InterlockedIncrement(&g_LogCtrlIntCount) <= 16) {
        TraceLoggingWrite(SunxiTrace, "WddmCtrlInt",
            TraceLoggingUInt32(static_cast<ULONG>(type), "Type"),
            TraceLoggingBoolean(enable != FALSE, "Enable"));
    }

    return WddmUpdateVsyncInterruptMask(a, type, D3DDDI_ID_ALL, enable != FALSE);
}

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_7)
NTSTATUS APIENTRY WddmControlInterrupt3(HANDLE hAdapter, const DXGKARG_CONTROLINTERRUPT3 *p)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a || !p) return STATUS_INVALID_PARAMETER;

    const LONG callNum = InterlockedIncrement(&g_StatCtrlInt3Calls);
    const bool isVsync =
        (p->InterruptType == DXGK_INTERRUPT_CRTC_VSYNC ||
         p->InterruptType == DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY ||
         p->InterruptType == DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_9)
         || p->InterruptType == DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY3
#endif
        );
    const bool enable = isVsync
        ? (p->CrtcVsyncState == DXGK_VSYNC_ENABLE)
        : (p->InterruptState == DXGK_INTERRUPT_ENABLE);

    if (callNum <= 24) {
        TraceLoggingWrite(SunxiTrace, "WddmCtrlInt3",
            TraceLoggingUInt32(static_cast<ULONG>(p->InterruptType), "Type"),
            TraceLoggingUInt32(p->VidPnSourceId, "SourceId"),
            TraceLoggingUInt32(isVsync ? static_cast<ULONG>(p->CrtcVsyncState)
                                       : static_cast<ULONG>(p->InterruptState), "State"),
            TraceLoggingBoolean(enable, "Enable"));
    }

    if (isVsync) {
        return WddmUpdateVsyncInterruptMask(a, p->InterruptType, p->VidPnSourceId, enable);
    }
    return STATUS_SUCCESS;
}
#endif

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_6)
NTSTATUS APIENTRY WddmCollectDiagnosticInfo(
    PDEVICE_OBJECT physicalDeviceObject,
    DXGKARG_COLLECTDIAGNOSTICINFO *p)
{
    UNREFERENCED_PARAMETER(physicalDeviceObject);
    if (!p) return STATUS_INVALID_PARAMETER;
    InterlockedIncrement(&g_StatDiagInfoCalls);

    auto *a = static_cast<Adapter *>(p->hAdapter);
    (void)RtlStringCbCopyA(p->BucketingString, sizeof(p->BucketingString), "SUNXI_GPU_PVR_BXM464");
    (void)RtlStringCbPrintfA(
        p->DescriptionString, sizeof(p->DescriptionString),
        "SunxiGPU WDDM=0x%04lx Type=%u Fw=%u HwOff=%ld",
        static_cast<ULONG>(g_ActiveWddmVersion),
        static_cast<ULONG>(p->Type),
        (a && a->Gpu.FwBooted) ? 1u : 0u,
        a ? InterlockedCompareExchange(&a->Gpu.PmHwOff, 0, 0) : 0L);

    if (p->pBuffer && p->BufferSizeIn > 0u) {
        char *dst = static_cast<char *>(p->pBuffer);
        size_t rem = 0;
        NTSTATUS fmtSt = RtlStringCbPrintfExA(
            dst, p->BufferSizeIn, nullptr, &rem, 0u,
            "SUNXI_GPU_DIAG wddm=0x%04lx ddi=0x%lx type=%u started=%u d0=%u "
            "bvnc=0x%llx fw=%u lease=%u pm_en=%u pm_off=%ld clk=%llu temp_dk=%lu "
            "mpo_flips=%ld mpo_multi=%ld ctrl3=%ld\n",
            static_cast<ULONG>(g_ActiveWddmVersion),
            g_ActiveDdiVersion,
            static_cast<ULONG>(p->Type),
            (a && a->Started) ? 1u : 0u,
            (a && a->AdapterD0) ? 1u : 0u,
            (a && a->Gpu.Ready) ? a->Gpu.Profile.packed_bvnc : 0ULL,
            (a && a->Gpu.FwBooted) ? 1u : 0u,
            (a && a->Gpu.PowerLeaseHeld) ? 1u : 0u,
            (a && a->Gpu.PmEnabled) ? 1u : 0u,
            a ? InterlockedCompareExchange(&a->Gpu.PmHwOff, 0, 0) : 0L,
            a ? GpuCoreClockHz(a) : 0ULL,
            SunxiGpuThermalReadDeciK(),
            InterlockedCompareExchange(&g_StatMpoFlips, 0, 0),
            InterlockedCompareExchange(&g_StatMpoMultiFlips, 0, 0),
            InterlockedCompareExchange(&g_StatCtrlInt3Calls, 0, 0));
        if (NT_SUCCESS(fmtSt) && rem <= p->BufferSizeIn) {
            p->BufferSizeOut = static_cast<UINT>(p->BufferSizeIn - rem);
        } else {
            p->BufferSizeOut = p->BufferSizeIn;
        }
    } else {
        p->BufferSizeOut = 0u;
    }

    SunxiGpuLog("SUNXI_KMD: CollectDiagnosticInfo type=%u out=%u\n",
                static_cast<ULONG>(p->Type), p->BufferSizeOut);
    return STATUS_SUCCESS;
}
#endif

NTSTATUS APIENTRY WddmGetScanLine(HANDLE hAdapter, DXGKARG_GETSCANLINE *p)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a || !p) return STATUS_INVALID_PARAMETER;

    const ULONG vActive = (a->Sources[0].Layout.height > 0u) ? a->Sources[0].Layout.height : 1080u;
    const ULONG vTotal = vActive + 45u;
    LARGE_INTEGER freq = {};
    LARGE_INTEGER now = KeQueryPerformanceCounter(&freq);
    ULONG line = 0u;
    if (freq.QuadPart > 0LL) {
        ULONGLONG ticksPerFrame = static_cast<ULONGLONG>(freq.QuadPart) / 60ULL;
        if (ticksPerFrame > 0ULL) {
            ULONGLONG rem = static_cast<ULONGLONG>(now.QuadPart) % ticksPerFrame;
            line = static_cast<ULONG>((rem * vTotal) / ticksPerFrame);
        }
    }
    p->InVerticalBlank = (line >= vActive) ? TRUE : FALSE;
    p->ScanLine = (line < vActive) ? line : 0u;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmResetFromTimeout(HANDLE hAdapter)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a) return STATUS_INVALID_PARAMETER;
    InterlockedExchange(&g_WddmInReset, 1);
    DumpWddmAndGpuDiag(a, "ResetFromTimeout", 0xFFFFFFFFu);
    TrackDrop(~0u);
    VidSchDropNode(~0u);
    ZcDropNode(~0u);
    for (ULONG i = 0u; i < kWddmEngineNodeCount; ++i) {
        InterlockedExchange(&a->NodeLastSubmitted[i], 0);
        InterlockedExchange(&a->NodeLastCompleted[i], 0);
        InterlockedExchange(&a->PreemptPending[i], 0);
        InterlockedExchange(&a->PreemptInProgress[i], 0);
    }
    for (ULONG i = 0u; i < DOD_MAX_SOURCES; ++i) {
        InterlockedExchange(&g_WddmFlipAddrValid[i], 0);
        InterlockedExchange64(&g_WddmFlipAddr[i], 0);
    }
    NTSTATUS recSt = STATUS_SUCCESS;
    if (a->Gpu.Mapped && a->Gpu.Submit.Initialized) {
        if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
            recSt = SunxiGpuBackendRecover(&a->Gpu, "WddmResetFromTimeout");
        } else {
            InterlockedExchange(&a->Gpu.RecoverRequest, 1);
            KeSetEvent(&a->Gpu.WdKick, IO_NO_INCREMENT, FALSE);
        }
    }
    TraceLoggingWrite(SunxiTrace, "WddmRender",
        TraceLoggingString("ResetFromTimeout", "Step"),
        TraceLoggingBoolean(a->Gpu.FwBooted, "FwBooted"),
        TraceLoggingNTStatus(recSt, "RecoverStatus"));
    return NT_SUCCESS(recSt) ? STATUS_SUCCESS : recSt;
}

NTSTATUS APIENTRY WddmRestartFromTimeout(HANDLE hAdapter)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    SunxiGpuLog("SUNXI_KMD: RestartFromTimeout fw=%u\n", (a && a->Gpu.FwBooted) ? 1u : 0u);
    if (!a) return STATUS_INVALID_PARAMETER;
    if (a->Gpu.Mapped && a->Gpu.Submit.Initialized && !a->Gpu.FwBooted) {
        (void)SunxiGpuBackendRecover(&a->Gpu, "WddmRestartFromTimeout");
    }
    if (a->Started && a->AdapterD0 && a->Pipe.MappedAll && a->Pipe.De) {
        for (ULONG sid = 0u; sid < a->SourceCount; ++sid) {
            const SourceSlot &src = a->Sources[sid];
            if (src.Committed) {
                (void)ReapplySourcePlanes(a, sid);
                const ULONG gw = src.TargetWidth ? src.TargetWidth : src.Layout.width;
                const ULONG gh = src.TargetHeight ? src.TargetHeight : src.Layout.height;
                if (gw > 0u && gh > 0u) {
                    De352GammaApply(a->Pipe.De, sid, gw, gh, &src.Gamma);
                }
            }
        }
    }
    InterlockedExchange(&g_WddmInReset, 0);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmCollectDbgInfo(HANDLE hAdapter, const DXGKARG_COLLECTDBGINFO *p)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    SunxiGpuLog(
        "SUNXI_KMD: CollectDbgInfo reason=0x%lx bufSize=%Iu\n",
        p ? p->Reason : 0u, p ? p->BufferSize : 0u);
    DumpWddmAndGpuDiag(a, "CollectDbgInfo", 0xFFFFFFFFu);
    return STATUS_SUCCESS;
}

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM3_2)
NTSTATUS APIENTRY WddmCollectDbgInfo2(HANDLE hAdapter, DXGKARG_COLLECTDBGINFO2 *p)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    InterlockedIncrement(&g_StatDbgInfo2Calls);
    SunxiGpuLog(
        "SUNXI_KMD: CollectDbgInfo2 reason=0x%lx tdrType=%u payload=%u bufSize=%Iu\n",
        p ? p->Reason : 0u,
        p ? static_cast<ULONG>(p->TdrType) : 0u,
        p ? p->TdrPayloadSize : 0u,
        p ? p->BufferSize : 0u);
    DumpWddmAndGpuDiag(a, "CollectDbgInfo2", 0xFFFFFFFFu);
    if (p && p->pBuffer && p->BufferSize > 0u) {
        (void)RtlStringCbPrintfA(
            static_cast<char *>(p->pBuffer), p->BufferSize,
            "SUNXI_GPU_DBG2 wddm=0x%04lx reason=0x%lx tdr=%u fw=%u lease=%u clk=%llu\n",
            static_cast<ULONG>(g_ActiveWddmVersion),
            p->Reason,
            static_cast<ULONG>(p->TdrType),
            (a && a->Gpu.FwBooted) ? 1u : 0u,
            (a && a->Gpu.PowerLeaseHeld) ? 1u : 0u,
            a ? GpuCoreClockHz(a) : 0ULL);
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmNotifyContextPriorityChange(
    HANDLE hAdapter,
    const DXGKARG_NOTIFYCONTEXTPRIORITYCHANGE *p)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!p || !p->hContext) return STATUS_INVALID_PARAMETER;
    auto *ctx = static_cast<WddmContext *>(p->hContext);
    ctx->SchedulingPriority = p->SchedulingPriority;
    ctx->InProcessPriority = p->InProcessPriority;
    const LONG n = InterlockedIncrement(&g_StatCtxPrioCalls);
    if (n <= 16) {
        SunxiGpuLog("SUNXI_KMD: NotifyContextPriorityChange node=%lu prio=%d inProc=%d\n",
                    ctx->NodeOrdinal, p->SchedulingPriority, p->InProcessPriority);
    }
    return STATUS_SUCCESS;
}
#endif

NTSTATUS APIENTRY WddmQueryDependentEngineGroup(
    HANDLE hAdapter,
    DXGKARG_QUERYDEPENDENTENGINEGROUP *p)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!p) return STATUS_INVALID_PARAMETER;
    p->DependentNodeOrdinalMask = (p->NodeOrdinal < 64u) ? (1ULL << p->NodeOrdinal) : 0ULL;
    DumpWddmAndGpuDiag(a, "QueryDepEngine", p->NodeOrdinal);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmQueryEngineStatus(
    HANDLE hAdapter,
    DXGKARG_QUERYENGINESTATUS *p)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!p) return STATUS_INVALID_PARAMETER;
    p->EngineStatus.Value = 0u;
    p->EngineStatus.Responsive = 1u;
    DumpWddmAndGpuDiag(a, "QueryEngineStatus", p->NodeOrdinal);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmResetEngine(
    HANDLE hAdapter,
    DXGKARG_RESETENGINE *p)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a || !p) return STATUS_INVALID_PARAMETER;
    const ULONG node = p->NodeOrdinal;
    const ULONG lastSub = (node < kWddmEngineNodeCount)
        ? static_cast<ULONG>(InterlockedCompareExchange(&a->NodeLastSubmitted[node], 0, 0))
        : 0u;
    const ULONG lastDone = (node < kWddmEngineNodeCount)
        ? static_cast<ULONG>(InterlockedCompareExchange(&a->NodeLastCompleted[node], 0, 0))
        : 0u;
    /* Per WDDM spec: 0 if no DMA packet was aborted in flight. */
    p->LastAbortedFenceId = (lastDone != lastSub) ? lastSub : 0u;
    if (node < kWddmEngineNodeCount) {
        TrackDrop(node);
        VidSchDropNode(node);
        ZcDropNode(node);
        InterlockedExchange(&a->PreemptPending[node], 0);
        InterlockedExchange(&a->PreemptInProgress[node], 0);
        InterlockedExchange(&a->NodeLastCompleted[node], static_cast<LONG>(lastSub));
    }
    RecordWddmTrace(2u, node, p->EngineOrdinal, p->LastAbortedFenceId, lastDone, lastSub);
    DumpWddmAndGpuDiag(a, "ResetEngine", node);
    if ((p->LastAbortedFenceId != 0u || SunxiGpuBackendHasHungWork(&a->Gpu)) &&
        a->Gpu.Mapped && a->Gpu.Submit.Initialized) {
        if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
            (void)SunxiGpuBackendRecover(&a->Gpu, "WddmResetEngine");
        } else {
            InterlockedExchange(&a->Gpu.RecoverRequest, 1);
            KeSetEvent(&a->Gpu.WdKick, IO_NO_INCREMENT, FALSE);
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmCancelCommand(
    HANDLE hAdapter,
    const DXGKARG_CANCELCOMMAND *p)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    SunxiGpuLog(
        "SUNXI_KMD: CancelCommand ctx=%p\n", p ? p->hContext : nullptr);
    DumpWddmAndGpuDiag(a, "CancelCommand", 0xFFFFFFFFu);
    return STATUS_SUCCESS;
}

/*
 * Required from DDI interface 0x5008 on: without them DXGKRNL refuses the
 * adapter right after the PHYSICALADAPTERCAPS query. The PowerVR firmware
 * timestamps are not wired up, so GPU time is the performance counter
 * (the history buffer precision QAI already says 64 bits).
 */
NTSTATUS APIENTRY WddmCalibrateGpuClock(
    HANDLE hAdapter,
    UINT32 nodeOrdinal,
    UINT32 engineOrdinal,
    DXGKARG_CALIBRATEGPUCLOCK *p)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(engineOrdinal);
    if (!p || nodeOrdinal >= kWddmEngineNodeCount) return STATUS_INVALID_PARAMETER;
    LARGE_INTEGER freq = {};
    const ULONGLONG now = static_cast<ULONGLONG>(KeQueryPerformanceCounter(&freq).QuadPart);
    p->GpuFrequency = static_cast<ULONGLONG>(freq.QuadPart);
    p->GpuClockCounter = now;
    p->CpuClockCounter = now;
    return STATUS_SUCCESS;
}

VOID APIENTRY WddmSetStablePowerState(HANDLE hAdapter, const DXGKARG_SETSTABLEPOWERSTATE *p)
{
    /*
     * Not honoured: the DVFS governor (gpu_backend.cxx GovernorThread, with
     * levels from sunxi_pep) keeps changing the core clock while a profiler
     * asks for a stable one. Pinning it would mean pausing the governor at a
     * fixed level for as long as p->Enabled; not done yet. GPU time stamps are
     * the performance counter (WddmCalibrateGpuClock), so they stay valid.
     */
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(p);
}

NTSTATUS APIENTRY WddmSetPowerComponentFState(
    IN_CONST_HANDLE DriverContext,
    UINT ComponentIndex,
    UINT FState)
{
    auto *a = static_cast<Adapter *>(DriverContext);
    if (!a) return STATUS_INVALID_PARAMETER;
    if (ComponentIndex == 0u) {
        return SunxiGpuPmOnSetFState(&a->Gpu, FState);
    }
    /* Monitor components only expose F0; synchronous no-op. */
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmPowerRuntimeControlRequest(
    IN_CONST_HANDLE DriverContext,
    IN LPCGUID PowerControlCode,
    IN OPTIONAL PVOID InBuffer,
    IN SIZE_T InBufferSize,
    OUT OPTIONAL PVOID OutBuffer,
    IN SIZE_T OutBufferSize,
    OUT OPTIONAL PSIZE_T BytesReturned)
{
    UNREFERENCED_PARAMETER(DriverContext);
    UNREFERENCED_PARAMETER(PowerControlCode);
    UNREFERENCED_PARAMETER(InBuffer);
    UNREFERENCED_PARAMETER(InBufferSize);
    UNREFERENCED_PARAMETER(OutBuffer);
    UNREFERENCED_PARAMETER(OutBufferSize);
    if (BytesReturned) *BytesReturned = 0u;
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS APIENTRY WddmPowerRuntimeSetDeviceHandle(
    IN_CONST_HANDLE DriverContext,
    IN HANDLE PoDeviceHandle)
{
    auto *a = static_cast<Adapter *>(DriverContext);
    if (!a) return STATUS_INVALID_PARAMETER;
    SunxiGpuPmSetPoFxRegistered(&a->Gpu, PoDeviceHandle != nullptr);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmSetPowerState(
    IN_CONST_PVOID MiniportDeviceContext,
    IN ULONG HardwareUid,
    IN DEVICE_POWER_STATE DevicePowerState,
    IN POWER_ACTION ActionType)
{
    auto *a = static_cast<Adapter *>(MiniportDeviceContext);
    if (!a || !g_DodSetPowerState) return STATUS_INVALID_PARAMETER;

    if (HardwareUid == DISPLAY_ADAPTER_HW_ID && DevicePowerState > PowerDeviceD0) {
        /* Entering adapter D3: cleanly drain and power-gate GPU_CORE before display teardown. */
        SunxiGpuPmSuspendForD3(&a->Gpu);
        return g_DodSetPowerState(MiniportDeviceContext, HardwareUid, DevicePowerState, ActionType);
    }

    NTSTATUS st = g_DodSetPowerState(MiniportDeviceContext, HardwareUid, DevicePowerState, ActionType);
    if (NT_SUCCESS(st) && HardwareUid == DISPLAY_ADAPTER_HW_ID && DevicePowerState == PowerDeviceD0) {
        /* Returning to D0: resume GPU_CORE + warm-boot MIPS FW (TransitionTo_F0_OnDx = 1). */
        SunxiGpuPmResumeFromD3(&a->Gpu);
    }
    return st;
}

NTSTATUS APIENTRY WddmGetNodeMetadata(
    HANDLE hAdapter,
    UINT nodeOrdinal,
    DXGKARG_GETNODEMETADATA *p)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!p || nodeOrdinal >= kWddmEngineNodeCount) return STATUS_INVALID_PARAMETER;
    /* Only write WDDM 1.3 fields on 1.3; on WDDM 2.0+ GpuMmu mode also set GpuMmuSupported
     * so DXGKRNL permits D3DKMTCreateContextVirtual on every execution node (0/1/2). */
    RtlZeroMemory(p->FriendlyName, sizeof(p->FriendlyName));
    p->Flags.Value = 0u;
    if (GpuMmuActive()) {
        p->GpuMmuSupported = TRUE;
        p->IoMmuSupported = FALSE;
    }
    const WCHAR *name = L"3D";
    if (nodeOrdinal == 0u) {
        p->EngineType = DXGK_ENGINE_TYPE_3D;
        name = L"3D";
    } else if (nodeOrdinal == 1u) {
        p->EngineType = DXGK_ENGINE_TYPE_OTHER;
        name = L"Compute";
    } else if (nodeOrdinal == 2u) {
        p->EngineType = DXGK_ENGINE_TYPE_COPY;
        name = L"Copy";
    } else if (nodeOrdinal == 3u) {
        p->EngineType = DXGK_ENGINE_TYPE_VIDEO_DECODE;
        name = L"Video Decode";
    } else if (nodeOrdinal == 4u) {
        p->EngineType = DXGK_ENGINE_TYPE_VIDEO_PROCESSING;
        name = L"Video Processing";
    } else {
        p->EngineType = DXGK_ENGINE_TYPE_VIDEO_ENCODE;
        name = L"Video Encode";
    }
    for (ULONG i = 0u; name[i] != L'\0' && i + 1u < DXGK_MAX_METADATA_NAME_LENGTH; ++i) {
        p->FriendlyName[i] = name[i];
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmNotifySurpriseRemoval(
    PVOID miniportDeviceContext,
    DXGK_SURPRISE_REMOVAL_TYPE removalType)
{
    UNREFERENCED_PARAMETER(miniportDeviceContext);
    UNREFERENCED_PARAMETER(removalType);
    return STATUS_SUCCESS;
}

} // namespace sunxi_wddm
