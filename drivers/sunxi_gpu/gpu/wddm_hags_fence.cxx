/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "wddm_render_internal.hxx"

namespace sunxi_wddm {

/*
 * ============================================================================
 * WDDM 2.7+/3.2 HAGS Hardware Contexts & Hardware Queues + Native GPU Fence (#82)
 * ============================================================================
 */
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_2)
NTSTATUS APIENTRY WddmCreateHwContext(
    IN_CONST_HANDLE hDevice,
    INOUT_PDXGKARG_CREATEHWCONTEXT p)
{
    auto *dev = static_cast<WddmDevice *>(hDevice);
    if (!dev || !dev->Owner || !p) return STATUS_INVALID_PARAMETER;
    auto *hc = static_cast<WddmHwContext *>(
        ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(WddmHwContext), kWddmPoolTag));
    if (!hc) return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(hc, sizeof(*hc));

    hc->Magic = kWddmHwCtxMagic;
    hc->Device = dev;
    hc->OwnerPid = PsGetCurrentProcessId();
    hc->NodeOrdinal = (p->NodeOrdinal < kWddmEngineNodeCount) ? p->NodeOrdinal : 0u;
    hc->EngineAffinity = p->EngineAffinity;
    hc->Flags = p->Flags.Value;
    hc->DxgkHwContext = p->hHwContext;

    if (p->pPrivateDriverData && p->PrivateDriverDataSize >= sizeof(SUNXI_WDDM_VIDSCH_CTX_PRIV)) {
        const auto *cp = static_cast<const SUNXI_WDDM_VIDSCH_CTX_PRIV *>(p->pPrivateDriverData);
        if (cp->magic == SUNXI_WDDM_VIDSCH_CTX_MAGIC && cp->version == 1u) {
            if (VidSchEnsureWorker()) {
                hc->IsVidSchSubmit = true;
                InterlockedIncrement(&g_VidSchActiveContexts);
            }
        }
    }

    p->ContextCaps.Value = 0u;
    p->ContextCaps.UseIoMmu = 0u;
    p->hHwContext = hc;

    const LONG n = InterlockedIncrement(&g_StatHwCtxCreated);
    InterlockedIncrement(&g_StatHwCtxActive);
    if (n <= 16) {
        SunxiGpuLog("SUNXI_KMD: CreateHwContext #%ld hc=%p node=%lu flags=0x%lx vidsch=%u\n",
                    n, hc, hc->NodeOrdinal, hc->Flags, hc->IsVidSchSubmit ? 1u : 0u);
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmDestroyHwContext(IN_CONST_HANDLE hHwContext)
{
    if (hHwContext) {
        auto *hc = static_cast<WddmHwContext *>(hHwContext);
        if (hc->Magic == kWddmHwCtxMagic) {
            if (hc->IsVidSchSubmit) InterlockedDecrement(&g_VidSchActiveContexts);
            InterlockedDecrement(&g_StatHwCtxActive);
            hc->Magic = 0u;
        }
        ExFreePoolWithTag(hHwContext, kWddmPoolTag);
    }
    return STATUS_SUCCESS;
}

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM3_1)
template <typename T>
inline auto GetCreateHwQueueNativeFence(const T *arg, int) -> decltype(arg->hHwQueueNativeProgressFence)
{
    return arg->hHwQueueNativeProgressFence;
}
inline HANDLE GetCreateHwQueueNativeFence(const void *, long) { return nullptr; }
#endif

NTSTATUS APIENTRY WddmCreateHwQueue(
    IN_CONST_HANDLE hHwContext,
    INOUT_PDXGKARG_CREATEHWQUEUE p)
{
    auto *hc = static_cast<WddmHwContext *>(hHwContext);
    if (!hc || hc->Magic != kWddmHwCtxMagic || !p) return STATUS_INVALID_PARAMETER;
    auto *hq = static_cast<WddmHwQueue *>(
        ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(WddmHwQueue), kWddmPoolTag));
    if (!hq) return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(hq, sizeof(*hq));

    hq->Magic = kWddmHwQueueMagic;
    hq->HwContext = hc;
    hq->DxgkHwQueue = p->hHwQueue;
    hq->Flags = p->Flags.Value;
    hq->ProgressFenceCpuRo = p->HwQueueProgressFenceCPUVirtualAddress;
    hq->ProgressFenceGpuVa = p->HwQueueProgressFenceGPUVirtualAddress;
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM3_1)
    hq->NativeProgressFence = GetCreateHwQueueNativeFence(p, 0);
#endif
    p->hHwQueue = hq;

    const LONG n = InterlockedIncrement(&g_StatHwQueueCreated);
    InterlockedIncrement(&g_StatHwQueueActive);
    if (n <= 16) {
        SunxiGpuLog("SUNXI_KMD: CreateHwQueue #%ld hq=%p node=%lu flags=0x%lx nativeFence=%p\n",
                    n, hq, hc->NodeOrdinal, hq->Flags, hq->NativeProgressFence);
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmDestroyHwQueue(IN_CONST_HANDLE hHwQueue)
{
    if (hHwQueue) {
        auto *hq = static_cast<WddmHwQueue *>(hHwQueue);
        if (hq->Magic == kWddmHwQueueMagic) {
            InterlockedDecrement(&g_StatHwQueueActive);
            hq->Magic = 0u;
        }
        ExFreePoolWithTag(hHwQueue, kWddmPoolTag);
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmSubmitCommandToHwQueue(
    IN_CONST_HANDLE hAdapter,
    IN_CONST_PDXGKARG_SUBMITCOMMANDTOHWQUEUE p)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a || !p || !p->hHwQueue) return STATUS_INVALID_PARAMETER;
    auto *hq = static_cast<WddmHwQueue *>(p->hHwQueue);
    if (hq->Magic != kWddmHwQueueMagic || !hq->HwContext) return STATUS_INVALID_PARAMETER;
    WddmHwContext *hc = hq->HwContext;
    const ULONG node = (hc->NodeOrdinal < kWddmEngineNodeCount) ? hc->NodeOrdinal : 0u;

    InterlockedIncrement64(&g_StatHwqSubmits);
    InterlockedIncrement(&g_WddmNodeSubmitCount[node]);
    InterlockedExchange64(&hq->LastProgressFence, static_cast<LONG64>(p->HwQueueProgressFenceId));

    bool deferred = false;

    /* 1. Deferred zero-copy present (ZcPresentPriv) */
    if (p->pDmaBufferPrivateData && p->DmaBufferPrivateDataSize >= sizeof(ZcPresentPriv)) {
        auto *zp = static_cast<ZcPresentPriv *>(p->pDmaBufferPrivateData);
        if (zp->Magic == kZcPrivMagic) {
            zp->Magic = 0u;
            if (ZcSubmit(zp->Job, node, 0u, 0u, p->HwQueueProgressFenceCpuVa, p->HwQueueProgressFenceId)) {
                deferred = true;
            } else {
                ZcDropJob(zp->Job);
            }
        }
    }

    /* 2. Blt-model present fallback */
    WddmRunPresentBlt(a, p->pDmaBufferPrivateData, p->DmaBufferPrivateDataSize);

    /* 3. SignalMonitoredFence private record */
    if (p->pDmaBufferPrivateData && p->DmaBufferPrivateDataSize >= sizeof(HwqSignalPriv)) {
        auto *sp = static_cast<HwqSignalPriv *>(p->pDmaBufferPrivateData);
        if (sp->Magic == kHwqSignalPrivMagic) {
            sp->Magic = 0u;
            HwqAdvanceFenceCpuVa(sp->CpuVa, sp->Value);
        }
    }

    /* 4. Native VidSch PowerVR submission via HwQueue */
    if (!deferred && !p->Flags.NullRendering && hc->IsVidSchSubmit &&
        p->pDmaBufferPrivateData && p->DmaBufferPrivateDataSize >= sizeof(SUNXI_WDDM_VIDSCH_PRIV)) {
        auto *vp = static_cast<SUNXI_WDDM_VIDSCH_PRIV *>(p->pDmaBufferPrivateData);
        if (vp->magic == SUNXI_WDDM_VIDSCH_PRIV_MAGIC &&
            vp->total_bytes >= sizeof(SUNXI_WDDM_VIDSCH_PRIV) &&
            vp->total_bytes <= p->DmaBufferPrivateDataSize &&
            vp->total_bytes <= SUNXI_WDDM_VIDSCH_PRIV_MAX) {
            if (VidSchEnqueue(a, hc->OwnerPid, node, 0u, 0u, vp, vp->total_bytes,
                              p->HwQueueProgressFenceCpuVa, p->HwQueueProgressFenceId)) {
                vp->magic = 0u;
                deferred = true;
            }
        }
    }

    if (!deferred) {
        HwqAdvanceFenceCpuVa(p->HwQueueProgressFenceCpuVa, p->HwQueueProgressFenceId);
        DXGKARGCB_NOTIFY_INTERRUPT_DATA notify = {};
        notify.InterruptType = DXGK_INTERRUPT_MONITORED_FENCE_SIGNALED;
        notify.MonitoredFenceSignaled.NodeOrdinal = node;
        notify.MonitoredFenceSignaled.EngineOrdinal = 0u;
        (void)WddmNotifyInterruptSync(a, notify);
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmSwitchToHwContextList(
    IN_CONST_HANDLE hAdapter,
    IN_CONST_PDXGKARG_SWITCHTOHWCONTEXTLIST p)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(p);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmResetHwEngine(
    IN_CONST_HANDLE hAdapter,
    INOUT_PDXGKARG_RESETHWENGINE p)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a || !p) return STATUS_INVALID_PARAMETER;
    InterlockedIncrement(&g_StatResetHwEngineCalls);
    const ULONG node = p->NodeOrdinal;
    if (node < kWddmEngineNodeCount) {
        TrackDrop(node);
        VidSchDropNode(node);
        ZcDropNode(node);
    }
    if (SunxiGpuBackendHasHungWork(&a->Gpu) && a->Gpu.Mapped && a->Gpu.Submit.Initialized) {
        if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
            (void)SunxiGpuBackendRecover(&a->Gpu, "WddmResetHwEngine");
        } else {
            InterlockedExchange(&a->Gpu.RecoverRequest, 1);
            KeSetEvent(&a->Gpu.WdKick, IO_NO_INCREMENT, FALSE);
        }
    }
    return STATUS_SUCCESS;
}
#endif

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_3)
NTSTATUS APIENTRY WddmUpdateHwContextState(
    IN_CONST_HANDLE hAdapter,
    IN_CONST_PDXGKARG_UPDATEHWCONTEXTSTATE p)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a || !p) return STATUS_INVALID_PARAMETER;
    ULONG node = 0u;
    if (p->hHwContext) {
        auto *hc = static_cast<WddmHwContext *>(p->hHwContext);
        if (hc->Magic == kWddmHwCtxMagic) {
            hc->SwitchFence = p->ContextSwitchFence;
            hc->SchedulingPriority = static_cast<INT>(p->Priority);
            node = (hc->NodeOrdinal < kWddmEngineNodeCount) ? hc->NodeOrdinal : 0u;
        }
    }
    if (p->ContextSwitchFence != 0ULL) {
        DXGKARGCB_NOTIFY_INTERRUPT_DATA notify = {};
        notify.InterruptType = DXGK_INTERRUPT_HWCONTEXTLIST_SWITCH_COMPLETED;
        notify.HwContextListSwitchCompleted.NodeOrdinal = node;
        notify.HwContextListSwitchCompleted.EngineOrdinal = 0u;
        notify.HwContextListSwitchCompleted.ContextSwitchFence = p->ContextSwitchFence;
        (void)WddmNotifyInterruptSync(a, notify);
    }
    return STATUS_SUCCESS;
}
#endif

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_4)
NTSTATUS APIENTRY WddmSetSchedulingLogBuffer(
    IN_CONST_HANDLE hAdapter,
    IN_CONST_PDXGKARG_SETSCHEDULINGLOGBUFFER p)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(p);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmSetupPriorityBands(
    IN_CONST_HANDLE hAdapter,
    IN_CONST_PDXGKARG_SETUPPRIORITYBANDS p)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!p) return STATUS_INVALID_PARAMETER;
    InterlockedIncrement(&g_StatPriorityBandCalls);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmNotifyFocusPresent(IN_CONST_HANDLE hAdapter)
{
    UNREFERENCED_PARAMETER(hAdapter);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmSetContextSchedulingProperties(
    IN_CONST_HANDLE hAdapter,
    IN_CONST_PDXGKARG_SETCONTEXTSCHEDULINGPROPERTIES p)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!p) return STATUS_INVALID_PARAMETER;
    InterlockedIncrement(&g_StatSchedPropCalls);
    if (p->hContext) {
        auto *hc = static_cast<WddmHwContext *>(p->hContext);
        if (hc->Magic == kWddmHwCtxMagic) {
            hc->PriorityBand = static_cast<UINT>(p->priorityBand);
            hc->RealtimePriority = p->realtimeBandPriorityLevel;
            hc->InProcessPriority = p->inProcessPriority;
            hc->Quantum = p->quantum;
            hc->GracePeriod = p->gracePeriodSamePriority;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmSuspendContext(
    IN_CONST_HANDLE hAdapter,
    IN_CONST_PDXGKARG_SUSPENDCONTEXT p)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a || !p) return STATUS_INVALID_PARAMETER;
    InterlockedIncrement(&g_StatSuspendCtxCalls);
    HANDLE osCtxHandle = p->hContext;
    if (p->hContext) {
        auto *hc = static_cast<WddmHwContext *>(p->hContext);
        if (hc->Magic == kWddmHwCtxMagic) {
            hc->Suspended = true;
            hc->SuspendFence = p->contextSuspendFence;
            if (hc->DxgkHwContext) osCtxHandle = hc->DxgkHwContext;
        }
    }
    DXGKARGCB_NOTIFY_INTERRUPT_DATA notify = {};
    notify.InterruptType = DXGK_INTERRUPT_SUSPEND_CONTEXT_COMPLETED;
    notify.SuspendContextCompleted.hContext = osCtxHandle;
    notify.SuspendContextCompleted.ContextSuspendFence = p->contextSuspendFence;
    (void)WddmNotifyInterruptSync(a, notify);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmResumeContext(
    IN_CONST_HANDLE hAdapter,
    IN_CONST_PDXGKARG_RESUMECONTEXT p)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!p) return STATUS_INVALID_PARAMETER;
    if (p->hContext) {
        auto *hc = static_cast<WddmHwContext *>(p->hContext);
        if (hc->Magic == kWddmHwCtxMagic) {
            hc->Suspended = false;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmResumeHwEngine(
    IN_CONST_HANDLE hAdapter,
    INOUT_PDXGKARG_RESUMEHWENGINE p)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(p);
    return STATUS_SUCCESS;
}
#endif

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_5)
NTSTATUS APIENTRY WddmSignalMonitoredFence(
    IN_CONST_HANDLE hContext,
    INOUT_PDXGKARG_SIGNALMONITOREDFENCE p)
{
    UNREFERENCED_PARAMETER(hContext);
    if (!p) return STATUS_INVALID_PARAMETER;
    InterlockedIncrement64(&g_StatHwqSignals);
    if (p->pDmaBufferPrivateData && p->DmaBufferPrivateDataSize >= sizeof(HwqSignalPriv)) {
        auto *sp = static_cast<HwqSignalPriv *>(p->pDmaBufferPrivateData);
        sp->Magic = kHwqSignalPrivMagic;
        sp->CpuVa = p->MonitoredFenceCpuVa;
        sp->Value = p->MonitoredFenceValue;
    } else if (p->MonitoredFenceCpuVa) {
        HwqAdvanceFenceCpuVa(p->MonitoredFenceCpuVa, p->MonitoredFenceValue);
    }
    if (p->pDmaBuffer && p->DmaSize >= 16u) {
        RtlZeroMemory(p->pDmaBuffer, 16u);
        p->pDmaBuffer = static_cast<UCHAR *>(p->pDmaBuffer) + 16u;
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmPresentToHwQueue(
    IN_CONST_HANDLE hHwQueue,
    INOUT_PDXGKARG_PRESENT pPresent)
{
    auto *hq = static_cast<WddmHwQueue *>(hHwQueue);
    if (!hq || hq->Magic != kWddmHwQueueMagic || !hq->HwContext || !pPresent) {
        return STATUS_INVALID_PARAMETER;
    }
    InterlockedIncrement64(&g_StatHwqPresents);
    return WddmPresent(hq->HwContext, pPresent);
}
#endif

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM3_1)
NTSTATUS APIENTRY WddmCreateNativeFence(
    IN_CONST_HANDLE hAdapter,
    INOUT_PDXGKARG_CREATENATIVEFENCE p)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a || !p) return STATUS_INVALID_PARAMETER;
    auto *nf = static_cast<WddmNativeFence *>(
        ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(WddmNativeFence), kWddmPoolTag));
    if (!nf) return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(nf, sizeof(*nf));

    nf->Magic = kWddmNativeFenceMagic;
    nf->Owner = a;
    nf->DxgkGlobalHandle = p->hGlobalNativeFence;
    nf->Type = static_cast<ULONG>(p->Type);
    p->hGlobalNativeFence = nf;

    const LONG n = InterlockedIncrement(&g_StatNfCreated);
    InterlockedIncrement(&g_StatNfActive);
    if (n <= 16) {
        SunxiGpuLog("SUNXI_KMD: CreateNativeFence #%ld nf=%p dxgk=%p type=%lu\n",
                    n, nf, nf->DxgkGlobalHandle, nf->Type);
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmDestroyNativeFence(
    INOUT_PDXGKARG_DESTROYNATIVEFENCE p)
{
    if (!p || !p->hGlobalNativeFence) return STATUS_INVALID_PARAMETER;
    auto *nf = static_cast<WddmNativeFence *>(p->hGlobalNativeFence);
    if (nf->Magic == kWddmNativeFenceMagic) {
        InterlockedDecrement(&g_StatNfActive);
        nf->Magic = 0u;
    }
    ExFreePoolWithTag(nf, kWddmPoolTag);
    return STATUS_SUCCESS;
}

static VOID NativeFenceFireInterrupt(Adapter *a, HANDLE *handles, UINT count)
{
    if (!a || !a->Started) return;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA notify = {};
    notify.InterruptType = DXGK_INTERRUPT_NATIVE_FENCE_SIGNALED;
    notify.NativeFenceSignaled.NodeOrdinal = 0u;
    notify.NativeFenceSignaled.EngineOrdinal = 0u;
    notify.NativeFenceSignaled.SignaledNativeFenceCount = count;
    notify.NativeFenceSignaled.pSignaledNativeFenceArray = count ? handles : nullptr;
    (void)WddmNotifyInterruptSync(a, notify);
    InterlockedIncrement64(&g_StatNfInterruptsSignaled);
}

NTSTATUS APIENTRY WddmUpdateMonitoredValues(
    IN_CONST_PDXGKARG_UPDATEMONITOREDVALUES p)
{
    if (!p) return STATUS_INVALID_PARAMETER;
    HANDLE signaled[16] = {};
    UINT sigCount = 0u;
    bool overflow = false;
    Adapter *a = nullptr;

    for (UINT i = 0u; i < p->NumFences; ++i) {
        auto *nf = static_cast<WddmNativeFence *>(p->NativeFenceArray ? p->NativeFenceArray[i] : nullptr);
        if (!nf || nf->Magic != kWddmNativeFenceMagic) continue;
        a = nf->Owner;
        const UINT64 monVal = p->UpdatedValueArray ? p->UpdatedValueArray[i] : 0ULL;
        VOID *monVa = p->MonitoredValueKernelCpuVa ? p->MonitoredValueKernelCpuVa[i] : nullptr;
        if (monVa) {
            nf->MonitoredCpuVa = static_cast<volatile LONG64 *>(monVa);
            InterlockedExchange64(nf->MonitoredCpuVa, static_cast<LONG64>(monVal));
        }
        InterlockedExchange64(&nf->MonitoredValue, static_cast<LONG64>(monVal));
        InterlockedIncrement64(&g_StatNfMonitoredUpdates);

        UINT64 curVal = static_cast<UINT64>(InterlockedCompareExchange64(&nf->CurrentValue, 0LL, 0LL));
        if (nf->CurrentCpuVa) {
            const UINT64 memCur = static_cast<UINT64>(InterlockedCompareExchange64(nf->CurrentCpuVa, 0LL, 0LL));
            if (memCur > curVal) curVal = memCur;
        }
        if (curVal >= monVal) {
            if (sigCount < ARRAYSIZE(signaled)) signaled[sigCount++] = nf->DxgkGlobalHandle;
            else overflow = true;
        }
    }
    KeMemoryBarrier();
    if (a && (sigCount > 0u || overflow)) {
        NativeFenceFireInterrupt(a, overflow ? nullptr : signaled, overflow ? 0u : sigCount);
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmUpdateCurrentValuesFromCpu(
    IN_CONST_PDXGKARG_UPDATECURRENTVALUESFROMCPU p)
{
    if (!p) return STATUS_INVALID_PARAMETER;
    HANDLE signaled[16] = {};
    UINT sigCount = 0u;
    bool overflow = false;
    Adapter *a = nullptr;

    for (UINT i = 0u; i < p->NumFences; ++i) {
        auto *nf = static_cast<WddmNativeFence *>(p->NativeFenceArray ? p->NativeFenceArray[i] : nullptr);
        if (!nf || nf->Magic != kWddmNativeFenceMagic) continue;
        a = nf->Owner;
        const UINT64 newVal = p->UpdatedValueArray ? p->UpdatedValueArray[i] : 0ULL;
        VOID *curVa = p->CurrentValueKernelCpuVa ? p->CurrentValueKernelCpuVa[i] : nullptr;
        if (curVa) {
            nf->CurrentCpuVa = static_cast<volatile LONG64 *>(curVa);
            if (!p->Flags.NotificationOnly) {
                HwqAdvanceFenceCpuVa(curVa, newVal);
            }
        }
        if (!p->Flags.NotificationOnly) {
            InterlockedExchange64(&nf->CurrentValue, static_cast<LONG64>(newVal));
        }
        InterlockedIncrement64(&g_StatNfCpuCurrentUpdates);

        UINT64 monVal = static_cast<UINT64>(InterlockedCompareExchange64(&nf->MonitoredValue, 0LL, 0LL));
        if (nf->MonitoredCpuVa) {
            monVal = static_cast<UINT64>(InterlockedCompareExchange64(nf->MonitoredCpuVa, 0LL, 0LL));
        }
        if (p->Flags.AlwaysSignaled || p->Flags.NotificationOnly || newVal >= monVal) {
            if (sigCount < ARRAYSIZE(signaled)) signaled[sigCount++] = nf->DxgkGlobalHandle;
            else overflow = true;
        }
    }
    KeMemoryBarrier();
    if (a && (sigCount > 0u || overflow)) {
        NativeFenceFireInterrupt(a, overflow ? nullptr : signaled, overflow ? 0u : sigCount);
    }
    return STATUS_SUCCESS;
}
#endif

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM3_2)
NTSTATUS APIENTRY WddmOpenNativeFence(
    IN_CONST_HANDLE hAdapter,
    INOUT_PDXGKARG_OPENNATIVEFENCE p)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!p || !p->hGlobalNativeFence) return STATUS_INVALID_PARAMETER;
    auto *globalNf = static_cast<WddmNativeFence *>(p->hGlobalNativeFence);
    if (globalNf->Magic != kWddmNativeFenceMagic) return STATUS_INVALID_PARAMETER;

    auto *localNf = static_cast<WddmLocalNativeFence *>(
        ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(WddmLocalNativeFence), kWddmPoolTag));
    if (!localNf) return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(localNf, sizeof(*localNf));
    localNf->Magic = kWddmLocalNativeFenceMagic;
    localNf->Global = globalNf;
    localNf->DxgkLocalHandle = p->hLocalNativeFence;
    localNf->Device = static_cast<WddmDevice *>(p->hDevice);
    localNf->CurrentGpuVa = p->CurrentValueGpuVa;
    localNf->MonitoredGpuVa = p->MonitoredValueGpuVa;
    InterlockedIncrement(&globalNf->OpenCount);
    InterlockedIncrement(&g_StatNfOpened);
    p->hLocalNativeFence = localNf;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmCloseNativeFence(
    IN_CONST_HANDLE hAdapter,
    INOUT_PDXGKARG_CLOSENATIVEFENCE p)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!p || !p->hLocalNativeFence) return STATUS_INVALID_PARAMETER;
    auto *localNf = static_cast<WddmLocalNativeFence *>(p->hLocalNativeFence);
    if (localNf->Magic == kWddmLocalNativeFenceMagic) {
        if (localNf->Global && localNf->Global->Magic == kWddmNativeFenceMagic) {
            InterlockedDecrement(&localNf->Global->OpenCount);
        }
        localNf->Magic = 0u;
    }
    ExFreePoolWithTag(localNf, kWddmPoolTag);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmSetNativeFenceLogBuffer(
    IN_CONST_PDXGKARG_SETNATIVEFENCELOGBUFFER p)
{
    if (!p) return STATUS_INVALID_PARAMETER;
    if (p->hHwQueue) {
        auto *hq = static_cast<WddmHwQueue *>(p->hHwQueue);
        if (hq->Magic == kWddmHwQueueMagic) {
            hq->LogBufferCpuVa = p->LogBufferCpuVa;
            hq->LogBufferEntries = p->NumberOfEntries;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmUpdateNativeFenceLogs(
    IN_CONST_PDXGKARG_UPDATENATIVEFENCELOGS p)
{
    UNREFERENCED_PARAMETER(p);
    return STATUS_SUCCESS;
}

/* WDDM 3.2 Feature Interface (GUID_WDDM_INTERFACE_FEATURE) */
static constexpr GUID kGuidWddmInterfaceFeature = {
    0x94bb3993u, 0xc6c3u, 0x4da7u, { 0x89, 0x49, 0xa1, 0x13, 0x82, 0x32, 0xe7, 0x59 }
};

VOID WddmFeatureIfRef(PVOID Context) { UNREFERENCED_PARAMETER(Context); }
VOID WddmFeatureIfDeref(PVOID Context) { UNREFERENCED_PARAMETER(Context); }

NTSTATUS APIENTRY WddmQueryFeatureSupport(
    IN_CONST_HANDLE hAdapter,
    INOUT_PDXGKARG_QUERYFEATURESUPPORT pArgs)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pArgs) return STATUS_INVALID_PARAMETER;
    InterlockedIncrement(&g_StatFeatureQueries);
    pArgs->MinSupportedVersion = 0u;
    pArgs->MaxSupportedVersion = 0u;
    pArgs->SupportedByDriver = FALSE;
    pArgs->SupportedOnCurrentConfig = FALSE;

    if (pArgs->FeatureId == DXGK_FEATURE_HWSCH) {
        InterlockedIncrement(&g_StatFeatureHwSchQueries);
        pArgs->MinSupportedVersion = DXGK_FEATURE_HWSCH_VERSION;
        pArgs->MaxSupportedVersion = DXGK_FEATURE_HWSCH_VERSION;
        pArgs->SupportedByDriver = TRUE;
        pArgs->SupportedOnCurrentConfig = HagsActive() ? TRUE : FALSE;
    } else if (pArgs->FeatureId == DXGK_FEATURE_NATIVE_FENCE) {
        InterlockedIncrement(&g_StatFeatureNfQueries);
        pArgs->MinSupportedVersion = DXGK_FEATURE_NATIVE_FENCE_VERSION_INITIAL;
        pArgs->MaxSupportedVersion = DXGK_FEATURE_NATIVE_FENCE_VERSION;
        pArgs->SupportedByDriver = TRUE;
        pArgs->SupportedOnCurrentConfig = NativeFenceActive() ? TRUE : FALSE;
    }
    return STATUS_SUCCESS;
}

#ifdef DXGKDDI_FEATURE_INTERFACE_VERSION_2
NTSTATUS APIENTRY WddmQueryFeatureSupport2(
    IN_CONST_HANDLE hAdapter,
    INOUT_PDXGKARG_QUERYFEATURESUPPORT2 pArgs)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!pArgs) return STATUS_INVALID_PARAMETER;
    InterlockedIncrement(&g_StatFeatureQueries);
    pArgs->MinSupportedVersion = 0u;
    pArgs->MaxSupportedVersion = 0u;
    pArgs->SupportedByDriver = 0u;
    pArgs->SupportedOnCurrentConfig = 0u;
    pArgs->Experimental = 0u;

    if (pArgs->FeatureId == DXGK_FEATURE_HWSCH) {
        InterlockedIncrement(&g_StatFeatureHwSchQueries);
        pArgs->MinSupportedVersion = DXGK_FEATURE_HWSCH_VERSION;
        pArgs->MaxSupportedVersion = DXGK_FEATURE_HWSCH_VERSION;
        pArgs->SupportedByDriver = 1u;
        pArgs->SupportedOnCurrentConfig = HagsActive() ? 1u : 0u;
    } else if (pArgs->FeatureId == DXGK_FEATURE_NATIVE_FENCE) {
        InterlockedIncrement(&g_StatFeatureNfQueries);
        pArgs->MinSupportedVersion = DXGK_FEATURE_NATIVE_FENCE_VERSION_INITIAL;
        pArgs->MaxSupportedVersion = DXGK_FEATURE_NATIVE_FENCE_VERSION;
        pArgs->SupportedByDriver = 1u;
        pArgs->SupportedOnCurrentConfig = NativeFenceActive() ? 1u : 0u;
    }
    return STATUS_SUCCESS;
}
#endif

NTSTATUS APIENTRY WddmQueryFeatureInterface(
    IN_CONST_HANDLE hAdapter,
    INOUT_PDXGKARG_QUERYFEATUREINTERFACE pArgs)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pArgs);
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS APIENTRY WddmQueryInterface(
    IN_CONST_PVOID MiniportDeviceContext,
    IN_PQUERY_INTERFACE QueryInterface)
{
    if (!QueryInterface || !QueryInterface->InterfaceType || !QueryInterface->Interface) {
        return STATUS_INVALID_PARAMETER;
    }
    if (RtlEqualMemory(QueryInterface->InterfaceType, &kGuidWddmInterfaceFeature, sizeof(GUID))) {
#ifdef DXGKDDI_FEATURE_INTERFACE_VERSION_2
        if (QueryInterface->Version >= DXGKDDI_FEATURE_INTERFACE_VERSION_2 &&
            QueryInterface->Size >= sizeof(DXGKDDI_FEATURE_INTERFACE_2)) {
            auto *fi = reinterpret_cast<DXGKDDI_FEATURE_INTERFACE_2 *>(QueryInterface->Interface);
            RtlZeroMemory(fi, sizeof(*fi));
            fi->Size = sizeof(*fi);
            fi->Version = DXGKDDI_FEATURE_INTERFACE_VERSION_2;
            fi->Context = const_cast<PVOID>(MiniportDeviceContext);
            fi->InterfaceReference = WddmFeatureIfRef;
            fi->InterfaceDereference = WddmFeatureIfDeref;
            fi->QueryFeatureSupport = WddmQueryFeatureSupport;
            fi->QueryFeatureInterface = WddmQueryFeatureInterface;
            fi->QueryFeatureSupport2 = WddmQueryFeatureSupport2;
            return STATUS_SUCCESS;
        }
#endif
#ifdef DXGKDDI_FEATURE_INTERFACE_VERSION_1
        constexpr USHORT kFeatureIfVer1 = DXGKDDI_FEATURE_INTERFACE_VERSION_1;
#else
        constexpr USHORT kFeatureIfVer1 = 1u;
#endif
        if (QueryInterface->Version == kFeatureIfVer1 &&
            QueryInterface->Size >= sizeof(DXGKDDI_FEATURE_INTERFACE)) {
            auto *fi = reinterpret_cast<DXGKDDI_FEATURE_INTERFACE *>(QueryInterface->Interface);
            RtlZeroMemory(fi, sizeof(*fi));
            fi->Size = sizeof(*fi);
            fi->Version = kFeatureIfVer1;
            fi->Context = const_cast<PVOID>(MiniportDeviceContext);
            fi->InterfaceReference = WddmFeatureIfRef;
            fi->InterfaceDereference = WddmFeatureIfDeref;
            fi->QueryFeatureSupport = WddmQueryFeatureSupport;
            fi->QueryFeatureInterface = WddmQueryFeatureInterface;
            return STATUS_SUCCESS;
        }
        return STATUS_BUFFER_TOO_SMALL;
    }
    static const GUID kGuidSunxiHdmiAudioInterface = {
        0x7b82c3e1, 0x9f42, 0x4d5a, { 0xa6, 0xb8, 0x1c, 0x3e, 0x9f, 0x40, 0x71, 0x10 }
    };
    if (RtlEqualMemory(QueryInterface->InterfaceType, &kGuidSunxiHdmiAudioInterface, sizeof(GUID))) {
        auto *a = static_cast<Adapter *>(const_cast<PVOID>(MiniportDeviceContext));
        if (!a || !a->Started) return STATUS_DEVICE_NOT_READY;
        return SunxiHdmiAudioProviderQueryInterface(
            &a->HdmiAudio,
            QueryInterface->InterfaceType,
            QueryInterface->Size,
            QueryInterface->Version,
            QueryInterface->Interface);
    }
    return STATUS_NOT_SUPPORTED;
}
#endif

} // namespace sunxi_wddm
