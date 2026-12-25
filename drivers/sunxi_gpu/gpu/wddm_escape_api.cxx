/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "wddm_render_internal.hxx"

namespace sunxi_wddm {

VOID RecordWddmTrace(ULONG kind, ULONG node, ULONG engine, ULONG fenceId, ULONG auxFence, ULONG flags)
{
    const ULONG idx = static_cast<ULONG>(InterlockedIncrement(&g_WddmTraceWriteIdx) - 1) & (kWddmTraceRingSize - 1u);
    g_WddmTraceRing[idx].Kind = kind;
    g_WddmTraceRing[idx].Node = node;
    g_WddmTraceRing[idx].Engine = engine;
    g_WddmTraceRing[idx].FenceId = fenceId;
    g_WddmTraceRing[idx].AuxFence = auxFence;
    g_WddmTraceRing[idx].Flags = flags;
}

VOID DumpWddmAndGpuDiag(Adapter *a, const char *reason, ULONG extraNode)
{
    SunxiGpuLog(
        "SUNXI_KMD[%s]: node=%lu sub=[%lu,%lu,%lu] done=[%lu,%lu,%lu] cnt=[%lu,%lu,%lu] pre=[%lu,%lu,%lu]\n",
        reason ? reason : "diag",
        extraNode,
        static_cast<ULONG>(InterlockedCompareExchange(&FenceSub(a)[0], 0, 0)),
        static_cast<ULONG>(InterlockedCompareExchange(&FenceSub(a)[1], 0, 0)),
        static_cast<ULONG>(InterlockedCompareExchange(&FenceSub(a)[2], 0, 0)),
        static_cast<ULONG>(InterlockedCompareExchange(&FenceDone(a)[0], 0, 0)),
        static_cast<ULONG>(InterlockedCompareExchange(&FenceDone(a)[1], 0, 0)),
        static_cast<ULONG>(InterlockedCompareExchange(&FenceDone(a)[2], 0, 0)),
        static_cast<ULONG>(InterlockedCompareExchange(&g_WddmNodeSubmitCount[0], 0, 0)),
        static_cast<ULONG>(InterlockedCompareExchange(&g_WddmNodeSubmitCount[1], 0, 0)),
        static_cast<ULONG>(InterlockedCompareExchange(&g_WddmNodeSubmitCount[2], 0, 0)),
        static_cast<ULONG>(InterlockedCompareExchange(&g_WddmNodePreemptCount[0], 0, 0)),
        static_cast<ULONG>(InterlockedCompareExchange(&g_WddmNodePreemptCount[1], 0, 0)),
        static_cast<ULONG>(InterlockedCompareExchange(&g_WddmNodePreemptCount[2], 0, 0)));

    const ULONG widx = static_cast<ULONG>(InterlockedCompareExchange(&g_WddmTraceWriteIdx, 0, 0));
    const ULONG count = (widx < 16u) ? widx : 16u;
    for (ULONG i = 0u; i < count; ++i) {
        const ULONG idx = (widx - count + i) & (kWddmTraceRingSize - 1u);
        const WddmTraceEntry &e = g_WddmTraceRing[idx];
        SunxiGpuLog(
            "SUNXI_KMD[%s]:  #%lu kind=%lu node=%lu eng=%lu fence=%lu aux=%lu flags=0x%lx\n",
            reason ? reason : "diag",
            widx - count + i, e.Kind, e.Node, e.Engine, e.FenceId, e.AuxFence, e.Flags);
    }
    if (a) {
        SunxiGpuSubmitDumpDiag(&a->Gpu, reason);
    }
}

} // namespace sunxi_wddm

using namespace sunxi_wddm;

/* Miniport DPC, after the GPU interrupt's fence work: release tracking packets whose job completed. */
VOID SunxiGpuWddmTrackDpc(Adapter *a)
{
    if (a && a->RenderDriverMode && a->Started) TrackAdvance(a);
}

/* gpu_bo.cxx (BO export / import): did process pid create or open the allocation of token? */
bool SunxiGpuWddmShareAllowed(ULONGLONG token, HANDLE pid)
{
    return ShareAclAllowed(token, pid);
}

/*
 * SUNXI_WDDM_SHARE_ESC_WRITE / _READ from DxgkDdiEscape (dod/adapter.cxx).
 * The result goes in esc->status and the escape itself succeeds, so DXGKRNL
 * copies the private data (status, generation) back to the caller.
 */
/* Device stop, before the accelerators and the backend go: no pipelined present copy may run on. */
VOID SunxiGpuWddmZcStop()
{
    VidSchStopWorker();
    ZcStopWorker();
}

VOID SunxiGpuWddmVidSchStop()
{
    VidSchStopWorker();
}

NTSTATUS SunxiGpuWddmQueryVidSchStats(PVOID buf, ULONG bytes)
{
    if (!buf || bytes < sizeof(SUNXI_GPU_ESC_VIDSCH_STATS)) return STATUS_BUFFER_TOO_SMALL;
    auto *st = static_cast<SUNXI_GPU_ESC_VIDSCH_STATS *>(buf);
    if (st->hdr.magic != SUNXI_GPU_UAPI_MAGIC ||
        st->hdr.version != SUNXI_GPU_UAPI_VERSION ||
        st->hdr.op != SunxiGpuEscVidSchStats) {
        return STATUS_INVALID_PARAMETER;
    }
    st->worker_running = (InterlockedCompareExchange(&g_VidSchInit, 0, 0) == 2) ? 1u : 0u;
    const LONG act = InterlockedCompareExchange(&g_VidSchActiveContexts, 0, 0);
    st->active_contexts = (act > 0) ? static_cast<uint32_t>(act) : 0u;
    const ULONG legacyNodes = (kWddmEngineNodeCount < 5u) ? kWddmEngineNodeCount : 5u;
    for (ULONG n = 0u; n < legacyNodes; ++n) {
        st->submitted[n] = static_cast<uint64_t>(InterlockedCompareExchange64(&g_VidSchSubmitted[n], 0, 0));
        st->completed[n] = static_cast<uint64_t>(InterlockedCompareExchange64(&g_VidSchCompleted[n], 0, 0));
        st->failed[n] = static_cast<uint64_t>(InterlockedCompareExchange64(&g_VidSchFailed[n], 0, 0));
    }
    st->queue_full_drops = static_cast<uint64_t>(InterlockedCompareExchange64(&g_VidSchDrops, 0, 0));
    st->total_wait_us = static_cast<uint64_t>(InterlockedCompareExchange64(&g_VidSchWaitUs, 0, 0));
    st->hdr.status = STATUS_SUCCESS;
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuWddmQueryNodeStats(PVOID buf, ULONG bytes)
{
    if (!buf || bytes < sizeof(SUNXI_GPU_ESC_NODE_STATS)) return STATUS_BUFFER_TOO_SMALL;
    auto *st = static_cast<SUNXI_GPU_ESC_NODE_STATS *>(buf);
    if (st->hdr.magic != SUNXI_GPU_UAPI_MAGIC ||
        st->hdr.version != SUNXI_GPU_UAPI_VERSION ||
        st->hdr.op != SunxiGpuEscNodeStats) {
        return STATUS_INVALID_PARAMETER;
    }
    st->node_count = kWddmEngineNodeCount;
    st->wddm_version = static_cast<uint32_t>(g_ActiveWddmVersion);
    st->ddi_version = g_ActiveDdiVersion;
    st->hw_queue_packet_cap = (g_ActiveWddmVersion >= DXGKDDI_WDDMv2_3) ? 8u : 0u;
    st->sched_flags = SUNXI_NODE_SCHED_FLAG_MULTI_ENGINE |
                      SUNXI_NODE_SCHED_FLAG_PREEMPT |
                      SUNXI_NODE_SCHED_FLAG_CANCEL |
                      SUNXI_NODE_SCHED_FLAG_VSYNC_POWERSAVE |
                      ((InterlockedCompareExchange(&g_VidSchInit, 0, 0) == 2) ? SUNXI_NODE_SCHED_FLAG_VIDSCH : 0u) |
                      ((st->hw_queue_packet_cap >= 8u) ? SUNXI_NODE_SCHED_FLAG_HW_QUEUE_DEPTH8 : 0u) |
                      ((g_ActiveWddmVersion >= DXGKDDI_WDDMv3_2) ? SUNXI_NODE_SCHED_FLAG_WDDM32 : 0u) |
                      (HagsActive() ? SUNXI_NODE_SCHED_FLAG_HAGS : 0u) |
                      (NativeFenceActive() ? SUNXI_NODE_SCHED_FLAG_NATIVE_FENCE : 0u);
    st->reserved = 0u;
    const ULONG cnt = (kWddmEngineNodeCount < SUNXI_WDDM_MAX_NODES) ? kWddmEngineNodeCount : SUNXI_WDDM_MAX_NODES;
    for (ULONG n = 0u; n < SUNXI_WDDM_MAX_NODES; ++n) {
        if (n < cnt) {
            st->wddm_submits[n] = static_cast<uint64_t>(static_cast<ULONG>(InterlockedCompareExchange(&g_WddmNodeSubmitCount[n], 0, 0)));
            st->wddm_preempts[n] = static_cast<uint64_t>(static_cast<ULONG>(InterlockedCompareExchange(&g_WddmNodePreemptCount[n], 0, 0)));
            st->vidsch_sub[n] = static_cast<uint64_t>(InterlockedCompareExchange64(&g_VidSchSubmitted[n], 0, 0));
            st->vidsch_cmp[n] = static_cast<uint64_t>(InterlockedCompareExchange64(&g_VidSchCompleted[n], 0, 0));
            st->vidsch_fail[n] = static_cast<uint64_t>(InterlockedCompareExchange64(&g_VidSchFailed[n], 0, 0));
        } else {
            st->wddm_submits[n] = st->wddm_preempts[n] = 0ULL;
            st->vidsch_sub[n] = st->vidsch_cmp[n] = st->vidsch_fail[n] = 0ULL;
        }
    }
    st->hdr.status = STATUS_SUCCESS;
    return STATUS_SUCCESS;
}

bool SunxiGpuWddm32SchedExtSupported()
{
    return (g_ActiveWddmVersion >= DXGKDDI_WDDMv3_2) && (HagsActive() || NativeFenceActive());
}

NTSTATUS SunxiGpuWddmQuerySchedExtStats(PVOID buf, ULONG bytes)
{
    if (!buf || bytes < sizeof(SUNXI_GPU_ESC_SCHED_EXT_STATS)) return STATUS_BUFFER_TOO_SMALL;
    auto *st = static_cast<SUNXI_GPU_ESC_SCHED_EXT_STATS *>(buf);
    if (st->hdr.magic != SUNXI_GPU_UAPI_MAGIC ||
        st->hdr.version != SUNXI_GPU_UAPI_VERSION ||
        st->hdr.op != SunxiGpuEscSchedExtStats) {
        return STATUS_INVALID_PARAMETER;
    }
    st->wddm_version = static_cast<uint32_t>(g_ActiveWddmVersion);
    st->ddi_version = g_ActiveDdiVersion;
    st->hags_enabled = (HagsActive() ? 1u : 0u) | (g_OsHwSchEnabled ? 2u : 0u);
    st->native_fence_enabled = (NativeFenceActive() ? 1u : 0u) | (g_OsNativeFenceEnabled ? 2u : 0u);
    st->feature_queries = static_cast<uint32_t>(InterlockedCompareExchange(&g_StatFeatureQueries, 0, 0));
    st->feature_hwsch_queries = static_cast<uint32_t>(InterlockedCompareExchange(&g_StatFeatureHwSchQueries, 0, 0));
    st->feature_nf_queries = static_cast<uint32_t>(InterlockedCompareExchange(&g_StatFeatureNfQueries, 0, 0));
    st->hw_ctx_created = static_cast<uint32_t>(InterlockedCompareExchange(&g_StatHwCtxCreated, 0, 0));
    st->hw_ctx_active = static_cast<uint32_t>(InterlockedCompareExchange(&g_StatHwCtxActive, 0, 0));
    st->hw_queue_created = static_cast<uint32_t>(InterlockedCompareExchange(&g_StatHwQueueCreated, 0, 0));
    st->hw_queue_active = static_cast<uint32_t>(InterlockedCompareExchange(&g_StatHwQueueActive, 0, 0));
    st->suspend_ctx_calls = static_cast<uint32_t>(InterlockedCompareExchange(&g_StatSuspendCtxCalls, 0, 0));
    st->priority_band_calls = static_cast<uint32_t>(InterlockedCompareExchange(&g_StatPriorityBandCalls, 0, 0));
    st->sched_prop_calls = static_cast<uint32_t>(InterlockedCompareExchange(&g_StatSchedPropCalls, 0, 0));
    st->reset_hw_engine_calls = static_cast<uint32_t>(InterlockedCompareExchange(&g_StatResetHwEngineCalls, 0, 0));
    st->nf_created = static_cast<uint32_t>(InterlockedCompareExchange(&g_StatNfCreated, 0, 0));
    st->nf_active = static_cast<uint32_t>(InterlockedCompareExchange(&g_StatNfActive, 0, 0));
    st->nf_opened = static_cast<uint32_t>(InterlockedCompareExchange(&g_StatNfOpened, 0, 0));
    st->dbg_info2_calls = static_cast<uint32_t>(InterlockedCompareExchange(&g_StatDbgInfo2Calls, 0, 0));
    st->ctx_prio_calls = static_cast<uint32_t>(InterlockedCompareExchange(&g_StatCtxPrioCalls, 0, 0));
    st->hw_queue_submits = static_cast<uint64_t>(InterlockedCompareExchange64(&g_StatHwqSubmits, 0, 0));
    st->hw_queue_presents = static_cast<uint64_t>(InterlockedCompareExchange64(&g_StatHwqPresents, 0, 0));
    st->hw_queue_signals = static_cast<uint64_t>(InterlockedCompareExchange64(&g_StatHwqSignals, 0, 0));
    st->nf_monitored_updates = static_cast<uint64_t>(InterlockedCompareExchange64(&g_StatNfMonitoredUpdates, 0, 0));
    st->nf_cpu_current_updates = static_cast<uint64_t>(InterlockedCompareExchange64(&g_StatNfCpuCurrentUpdates, 0, 0));
    st->nf_interrupts_signaled = static_cast<uint64_t>(InterlockedCompareExchange64(&g_StatNfInterruptsSignaled, 0, 0));
    st->hdr.status = STATUS_SUCCESS;
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuWddmShareEscape(Adapter *a, PVOID buf, ULONG bytes)
{
    if (!buf || bytes < sizeof(SUNXI_WDDM_SHARE_ESC)) return STATUS_INVALID_PARAMETER;
    auto *esc = static_cast<SUNXI_WDDM_SHARE_ESC *>(buf);
    NTSTATUS st;
    sunxi_u32_t extraReply = 0u;
    if (!g_ShareInit) {
        st = STATUS_DEVICE_NOT_READY;
    } else if (esc->op == SUNXI_WDDM_SHARE_ESC_QUERY) {
        st = (esc->version == SUNXI_WDDM_SHARE_ESC_VERSION && esc->share_token) ? STATUS_SUCCESS
                                                                                : STATUS_INVALID_PARAMETER;
        /* pitch 1: the next present of this token is pipelined after GPU sequence user_ptr;
         * pitch 2: the same, and the GPU drew it into GPU-written target `height` itself;
         * pitch 3: flip-model producer published asynchronously with GPU sequence user_ptr;
         * pitch 4: flip-model consumer queries latest producer PublishSeq into user_ptr;
         * pitch 5: only the reply bits, no change to the present state of the token, once GDI finished
         * what it was asked to draw into the surface. */
        if (NT_SUCCESS(st) && esc->pitch == 5u) ZcWaitGdi(esc->share_token, 250u);
        if (NT_SUCCESS(st) && g_SunxiZeroCopy && esc->pitch != 5u) {
            if (esc->pitch == 3u && ScanoutIsActiveMpo(esc->share_token)) {
                extraReply |= SUNXI_WDDM_SHARE_REPLY_MPO_SCANOUT;
            } else {
                ExAcquireFastMutex(&g_ShareLock);
                if (esc->pitch == 3u) {
                    if (ZcAsync *z = ZcAsyncFind(esc->share_token, true)) {
                        z->PublishSeq = esc->user_ptr;
                    }
                } else if (esc->pitch == 4u) {
                    ZcAsync *z = ZcAsyncFind(esc->share_token, false);
                    esc->user_ptr = z ? z->PublishSeq : 0ULL;
                } else {
                    const bool piped = esc->pitch == 1u || esc->pitch == 2u;
                    if (ZcAsync *z = ZcAsyncFind(esc->share_token, piped)) {
                        z->WaitSeq = piped ? esc->user_ptr : 0u;
                        z->On = piped;
                        z->GpuWrote = esc->pitch == 2u;
                        z->GpuDstId = esc->pitch == 2u ? esc->height : 0u;
                        if (!piped) z->PublishSeq = 0u; /* sync present completed on CPU */
                        if (ZcGpuDstNews(z)) extraReply |= SUNXI_WDDM_SHARE_REPLY_GPU_DST;
                    }
                }
                ExReleaseFastMutex(&g_ShareLock);
            }
        }
    } else if (esc->op == SUNXI_WDDM_SHARE_ESC_GPUDST || esc->op == SUNXI_WDDM_SHARE_ESC_GDIPAGES) {
        st = (esc->version == SUNXI_WDDM_SHARE_ESC_VERSION && esc->share_token)
                 ? ZcGpuDstEscape(a, esc, esc->op == SUNXI_WDDM_SHARE_ESC_GDIPAGES)
                 : STATUS_INVALID_PARAMETER;
        esc->status = static_cast<sunxi_u32_t>(st);
        return STATUS_SUCCESS;
    } else if (esc->op == SUNXI_WDDM_SHARE_ESC_WAITCOPY) {
        st = (esc->version == SUNXI_WDDM_SHARE_ESC_VERSION && esc->share_token) ? STATUS_SUCCESS
                                                                                : STATUS_INVALID_PARAMETER;
        if (NT_SUCCESS(st)) ZcWaitCopies(esc->share_token, 250u);
        esc->status = static_cast<sunxi_u32_t>(st);
        return STATUS_SUCCESS;
    } else if (esc->version != SUNXI_WDDM_SHARE_ESC_VERSION || !esc->share_token ||
               esc->height == 0u || esc->height > 16384u ||
               esc->row_bytes == 0u || esc->row_bytes > 65536u ||
               esc->pitch < esc->row_bytes || esc->pitch > 262144u) {
        st = STATUS_INVALID_PARAMETER;
    } else if (esc->op == SUNXI_WDDM_SHARE_ESC_WRITE) {
        st = esc->user_ptr ? ShareWrite(esc) : STATUS_INVALID_PARAMETER;
    } else if (esc->op == SUNXI_WDDM_SHARE_ESC_READ) {
        st = ShareRead(esc);
    } else {
        st = STATUS_INVALID_PARAMETER;
    }
    esc->status = static_cast<sunxi_u32_t>(st);
    esc->reserved = SUNXI_WDDM_SHARE_REPLY_BLT_FROM_STORE |
                    ShareZcReply(esc->share_token, esc->op == SUNXI_WDDM_SHARE_ESC_QUERY && esc->pitch == 3u) | extraReply;
    /* QUERY runs at every present of an exported surface: keep it out of the log. */
    if (esc->op == SUNXI_WDDM_SHARE_ESC_QUERY) return STATUS_SUCCESS;
    {
        /* Every ~1500 share escapes (about half a minute of desktop): who holds GPU memory. */
        static volatile LONG s_usageTick = 0;
        if (a && (InterlockedIncrement(&s_usageTick) % 1500) == 1) {
            SunxiGpuMemLogUsage(&a->Gpu.Mem, "share");
            SunxiGpuLog(
                "SUNXI_KMD: share store %llu MiB\n", static_cast<ULONGLONG>(g_ShareBytes >> 20));
        }
    }
    if (InterlockedIncrement(&g_LogShareDbg) <= 48 || !NT_SUCCESS(st)) {
        SunxiGpuLog(
            "SUNXI_KMD: share %s token=0x%llx %lux%lu gen=%lu st=0x%08lx store=%llu\n",
            esc->op == SUNXI_WDDM_SHARE_ESC_WRITE ? "write" :
                (esc->user_ptr ? "read" : "peek"),
            esc->share_token, esc->row_bytes, esc->height, esc->generation,
            static_cast<ULONG>(st), static_cast<ULONGLONG>(g_ShareBytes));
    }
    return STATUS_SUCCESS;
}

/*
 * SunxiGpuEscScanoutBind from DxgkDdiEscape (dod/adapter.cxx). Like the
 * share escapes it always completes; the result is in hdr.status.
 */
NTSTATUS SunxiGpuWddmScanoutEscape(Adapter *a, PVOID buf, ULONG bytes)
{
    if (!a || !buf || bytes < sizeof(SUNXI_GPU_ESC_SCANOUT_BIND)) return STATUS_INVALID_PARAMETER;
    auto *r = static_cast<SUNXI_GPU_ESC_SCANOUT_BIND *>(buf);
    if (r->hdr.magic != SUNXI_GPU_UAPI_MAGIC || r->hdr.version != SUNXI_GPU_UAPI_VERSION) {
        return STATUS_INVALID_PARAMETER;
    }
    NTSTATUS st = STATUS_SUCCESS;
    r->on_screen = 0u;
    if (!r->key) {
        st = STATUS_INVALID_PARAMETER;
    } else if (r->bo_handle == 0u) {
        r->on_screen = ScanoutUnbind(a, r->key, PsGetCurrentProcessId()) ? 1u : 0u;
    } else {
        st = ScanoutBind(a, r);
    }
    r->hdr.status = static_cast<uint32_t>(st);
    return STATUS_SUCCESS;
}

/* The GPU watchdog thread, every few seconds (gpu_backend.cxx): PASSIVE_LEVEL. */
VOID SunxiGpuWddmScanoutSweep()
{
    Adapter *a = g_ScanoutAdapter;
    if (a) ScanoutSweep(a);
}

bool SunxiGpuWddmMpoSupported()
{
    return MpoActive();
}

VOID SunxiGpuWddmMpoGetStats(ULONG *outDiag, ULONG *outChecks, ULONG *outCheckNo, ULONG *outFlips, ULONG *outMultiFlips,
                             ULONG *outRejectCode, ULONG *outRejectAux)
{
    if (outDiag) {
        *outDiag = (g_DriverCapsDiag & 0xFFFF00FFu) |
                   ((static_cast<ULONG>(InterlockedCompareExchange(&g_StatMpoCapsCalls, 0, 0)) & 0xFFu) << 8);
    }
    if (outChecks) *outChecks = static_cast<ULONG>(InterlockedCompareExchange(&g_StatMpoChecks, 0, 0));
    if (outCheckNo) *outCheckNo = static_cast<ULONG>(InterlockedCompareExchange(&g_StatMpoCheckNo, 0, 0));
    if (outFlips) *outFlips = static_cast<ULONG>(InterlockedCompareExchange(&g_StatMpoFlips, 0, 0));
    if (outMultiFlips) *outMultiFlips = static_cast<ULONG>(InterlockedCompareExchange(&g_StatMpoMultiFlips, 0, 0));
    if (outRejectCode) *outRejectCode = g_LastMpoRejectCode;
    if (outRejectAux) *outRejectAux = g_LastMpoRejectAux;
}

bool SunxiGpuWddmVidMmBoSupported()
{
    return GpuMmuActive() && g_ShareInit;
}

NTSTATUS SunxiGpuWddmCreateBoFromVidMm(
    SUNXI_GPU_MEM_MGR *mem,
    ULONGLONG token,
    SIZE_T sizeBytes,
    ULONG flags,
    ULONG *outHandle,
    ULONGLONG *outPhys)
{
    if (!mem || !token || !sizeBytes || !outHandle || !GpuMmuActive() || !g_ShareInit) {
        return STATUS_INVALID_PARAMETER;
    }
    const SIZE_T aligned = (sizeBytes + (PAGE_SIZE - 1u)) & ~static_cast<SIZE_T>(PAGE_SIZE - 1u);
    const ULONG wantPages = static_cast<ULONG>(aligned >> PAGE_SHIFT);
    if (!wantPages || wantPages > 0x4000u) return STATUS_INVALID_PARAMETER;

    PPFN_NUMBER pfnCopy = static_cast<PPFN_NUMBER>(
        ExAllocatePool2(POOL_FLAG_NON_PAGED, wantPages * sizeof(PFN_NUMBER), kWddmPoolTag));
    if (!pfnCopy) return STATUS_INSUFFICIENT_RESOURCES;

    const HANDLE callerPid = PsGetCurrentProcessId();
    NTSTATUS st = STATUS_NOT_FOUND;
    ExAcquireFastMutex(&g_ShareLock);
    WddmAllocation *alloc = MesaVidMmFindLocked(token);
    if (alloc && alloc->Magic == kWddmAllocMagic &&
        (alloc->Flags & SUNXI_WDDM_ALLOC_MESA_BO) &&
        alloc->MesaOwnerPid == callerPid &&
        alloc->MesaBoHandle == 0u &&
        alloc->PtePfns &&
        alloc->PteTotalPages == wantPages &&
        alloc->PteValidPages == wantPages) {
        RtlCopyMemory(pfnCopy, alloc->PtePfns, wantPages * sizeof(PFN_NUMBER));
        st = STATUS_SUCCESS;
    }
    ExReleaseFastMutex(&g_ShareLock);

    if (!NT_SUCCESS(st)) {
        ExFreePoolWithTag(pfnCopy, kWddmPoolTag);
        return st;
    }

    for (ULONG p = 0u; p < wantPages; ++p) {
        const ULONGLONG pa = static_cast<ULONGLONG>(pfnCopy[p]) << PAGE_SHIFT;
        if (pa == 0ULL || pa >= PVR_MMU_VA_MAX) {
            ExFreePoolWithTag(pfnCopy, kWddmPoolTag);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }

    ULONG boHandle = 0u;
    ULONGLONG pa0 = 0ULL;
    st = SunxiGpuBoCreateFromVidMm(mem, pfnCopy, wantPages, flags, token, &boHandle, &pa0);
    ExFreePoolWithTag(pfnCopy, kWddmPoolTag);
    if (!NT_SUCCESS(st)) return st;

    bool attached = false;
    ExAcquireFastMutex(&g_ShareLock);
    WddmAllocation *recheck = MesaVidMmFindLocked(token);
    if (recheck && recheck->Magic == kWddmAllocMagic &&
        recheck->MesaOwnerPid == callerPid &&
        recheck->MesaBoHandle == 0u &&
        recheck->PtePfns &&
        recheck->PteTotalPages == wantPages &&
        recheck->PteValidPages == wantPages) {
        recheck->MesaBoHandle = boHandle;
        attached = true;
    }
    ExReleaseFastMutex(&g_ShareLock);

    if (!attached) {
        (void)SunxiGpuBoDestroy(mem, boHandle);
        return STATUS_NOT_FOUND;
    }

    static volatile LONG s_vidmmBoLog = 0;
    const LONG n = InterlockedIncrement(&s_vidmmBoLog);
    if (n <= 12 || (n & 511) == 0) {
        SunxiGpuLog("SUNXI_KMD: VidMmBoCreate #%ld handle=%lu tok=0x%llx pages=%lu pa0=0x%llx\n",
                    n, boHandle, token, wantPages, pa0);
    }
    *outHandle = boHandle;
    if (outPhys) *outPhys = pa0;
    return STATUS_SUCCESS;
}

VOID SunxiGpuWddmDetachVidMmBo(ULONGLONG token, ULONG boHandle)
{
    if (!token || !boHandle || !g_ShareInit) return;
    ExAcquireFastMutex(&g_ShareLock);
    WddmAllocation *alloc = MesaVidMmFindLocked(token);
    if (alloc && alloc->Magic == kWddmAllocMagic && alloc->MesaBoHandle == boHandle) {
        alloc->MesaBoHandle = 0u;
    }
    ExReleaseFastMutex(&g_ShareLock);
}
