/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "wddm_render_internal.hxx"

namespace sunxi_wddm {

/*
 * Tracking packets (SUNXI_GPU_TRACK_CMD, sunxi_gpu_uapi.h): DXGKRNL's engine
 * time is how long a node's DMA packets stay submitted and not completed, and
 * the jobs of SunxiGpuEscSubmit never reach it. A tracking packet is held
 * until its GPU sequence completes. Per node, the packets held are a FIFO in
 * submission (= fence) order; g_TrackBarrier is the DXGKRNL fence of the
 * oldest one, and no completion at or after it is reported (the same clamp
 * as g_ZcBarrier). Released from the miniport DPC after a GPU interrupt
 * (SunxiGpuWddmTrackDpc) and from the 10 ms fence timer; a packet held longer
 * than kTrackMaxHoldMs is released anyway, before the OS timeout detection.
 */
constexpr ULONG kTrackSlots = 64u;               /* held packets per node */
constexpr ULONGLONG kTrackMaxHoldMs = 1500u;

struct TrackEntry {
    ULONG Fence;          /* DXGKRNL SubmissionFenceId */
    ULONG PrevFence;      /* NodeLastSubmitted right before Fence (never synthesize Fence-1 across preempt gaps) */
    ULONGLONG GpuSeq;     /* PowerVR fence sequence (0 when ReleaseAt != 0) */
    ULONGLONG ReleaseAt;  /* KeQueryInterruptTime deadline for DURATION_US packets (0 for GPU fence packets) */
    ULONGLONG At;         /* KeQueryInterruptTime when held */
};

struct TrackRing {
    TrackEntry E[kTrackSlots];
    ULONG Head, Count;
};

TrackRing g_Track[kWddmEngineNodeCount];
KSPIN_LOCK g_TrackLock;                                  /* zero = released */
volatile LONG64 g_TrackBarrier[kWddmEngineNodeCount];    /* packed (PrevFence << 32) | Fence of oldest held packet, 0 = none */
volatile LONG g_TrackPending;                            /* packets held, all nodes */
volatile LONG64 g_TrackStat[4];                          /* held, released by GPU, released by timeout, not held (ring full) */

struct WddmSyncNotifyCtx {
    Adapter *Owner;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA Notify;
    ULONG ReportedFence;
    BOOLEAN UseLatestSubmitted; /* DMA_COMPLETED: take the fence from the adapter's NodeLastSubmitted under the lock */
    BOOLEAN SetSubmittedFence;  /* DMA_COMPLETED: record SubmissionFenceId into NodeLastSubmitted under the lock */
};

volatile LONG g_WddmStaleCompletionSkips = 0;
volatile LONG g_WddmInReset = 0; /* 1 between WddmResetFromTimeout and WddmRestartFromTimeout (blocks 0x119/0x10) */

BOOLEAN WddmSyncNotifyThunk(PVOID ctx)
{
    auto *c = static_cast<WddmSyncNotifyCtx *>(ctx);
    if (!c || !c->Owner || !c->Owner->Dxg.DxgkCbNotifyInterrupt) return FALSE;
    if (InterlockedCompareExchange(&g_WddmInReset, 0, 0) != 0) return FALSE;

    if (c->Notify.InterruptType == DXGK_INTERRUPT_DMA_COMPLETED) {
        const ULONG node = c->Notify.DmaCompleted.NodeOrdinal;
        if (node < kWddmEngineNodeCount) {
            if (c->SetSubmittedFence) {
                InterlockedExchange(&c->Owner->NodeLastSubmitted[node],
                                    static_cast<LONG>(c->Notify.DmaCompleted.SubmissionFenceId));
            }
            if (InterlockedCompareExchange(&c->Owner->PreemptInProgress[node], 0, 0) != 0) {
                c->ReportedFence =
                    static_cast<ULONG>(InterlockedCompareExchange(&c->Owner->NodeLastCompleted[node], 0, 0));
                return TRUE;
            }
            /*
             * Runs serialised by DxgkCbSynchronizeExecution. The fence timer
             * DPC used to read the last submitted fence before taking the
             * lock: a WddmSubmitCommand for fence N+1 could complete in
             * between and the DPC then reported N after N+1, which dxgkrnl
             * rejects with bugcheck 0x119/1 (seen with an uncapped D3D11
             * app: 0xA18 reported after 0xA19). Read it here instead, and
             * never report a fence older than the last one reported.
             */
            if (c->UseLatestSubmitted) {
                c->Notify.DmaCompleted.SubmissionFenceId =
                    static_cast<ULONG>(InterlockedCompareExchange(&c->Owner->NodeLastSubmitted[node], 0, 0));
            }
            /*
             * A deferred zero-copy present still copying: nothing at or after
             * its fence is done. Clamp to the recorded PrevFence (never
             * barrier - 1u, which synthesizes a preempted/nonexistent fence ID
             * after DMA_PREEMPTED and triggers bugcheck 0x119 (1, F-1, F)).
             */
            const ULONGLONG zb = static_cast<ULONGLONG>(InterlockedCompareExchange64(&g_ZcBarrier[node], 0, 0));
            if (zb) {
                const ULONG barrier = static_cast<ULONG>(zb & 0xFFFFFFFFu);
                const ULONG prevB = static_cast<ULONG>(zb >> 32);
                if (static_cast<LONG>(c->Notify.DmaCompleted.SubmissionFenceId - barrier) >= 0) {
                    c->Notify.DmaCompleted.SubmissionFenceId = prevB;
                }
            }
            /* A WDDM native VidSch job queued for PASSIVE_LEVEL KCCB submission (#70). */
            const ULONGLONG vb = static_cast<ULONGLONG>(InterlockedCompareExchange64(&g_VidSchBarrier[node], 0, 0));
            if (vb) {
                const ULONG vbar = static_cast<ULONG>(vb & 0xFFFFFFFFu);
                const ULONG prevV = static_cast<ULONG>(vb >> 32);
                if (static_cast<LONG>(c->Notify.DmaCompleted.SubmissionFenceId - vbar) >= 0) {
                    c->Notify.DmaCompleted.SubmissionFenceId = prevV;
                }
            }
            /* A tracking packet whose GPU job runs: the same (g_TrackBarrier). */
            const ULONGLONG trb = static_cast<ULONGLONG>(InterlockedCompareExchange64(&g_TrackBarrier[node], 0, 0));
            if (trb) {
                const ULONG tb = static_cast<ULONG>(trb & 0xFFFFFFFFu);
                const ULONG prevT = static_cast<ULONG>(trb >> 32);
                if (static_cast<LONG>(c->Notify.DmaCompleted.SubmissionFenceId - tb) >= 0) {
                    c->Notify.DmaCompleted.SubmissionFenceId = prevT;
                }
            }
            /*
             * Task 11 (0x119 (1, 0x12, 0x12) right after an adapter start):
             * never report a fence this adapter has not submitted, and do not
             * report the same fence again (the 10 ms timer used to re-report
             * the last fence while idle).
             */
            const ULONG lastSub =
                static_cast<ULONG>(InterlockedCompareExchange(&c->Owner->NodeLastSubmitted[node], 0, 0));
            if (lastSub == 0u ||
                static_cast<LONG>(c->Notify.DmaCompleted.SubmissionFenceId - lastSub) > 0) {
                c->Notify.DmaCompleted.SubmissionFenceId = lastSub;
            }
            const ULONG fence = c->Notify.DmaCompleted.SubmissionFenceId;
            const ULONG prev = static_cast<ULONG>(InterlockedCompareExchange(&c->Owner->NodeLastCompleted[node], 0, 0));
            if (fence == 0u || static_cast<LONG>(fence - prev) <= 0) {  /* never equal, never older (0x119/1: (1,0x12,0x12), (1,0x5482,0x5484)) */
                InterlockedIncrement(&g_WddmStaleCompletionSkips);
                c->ReportedFence = prev;
                return TRUE;
            }
            InterlockedExchange(&c->Owner->NodeLastCompleted[node], static_cast<LONG>(fence));
        }
        c->ReportedFence = c->Notify.DmaCompleted.SubmissionFenceId;
    } else if (c->Notify.InterruptType == DXGK_INTERRUPT_DMA_PREEMPTED) {
        const ULONG node = c->Notify.DmaPreempted.NodeOrdinal;
        const UINT lastDone = (node < kWddmEngineNodeCount)
            ? static_cast<UINT>(InterlockedCompareExchange(&c->Owner->NodeLastCompleted[node], 0, 0))
            : 0u;
        if (node < kWddmEngineNodeCount) {
            /*
             * Task 11 / 0x119 (1, 0x2C9, 0x2CA): VidSch cancels every fence
             * after LastCompletedFenceId. Roll NodeLastSubmitted back to
             * lastDone atomically under DxgkCbSynchronizeExecution so the
             * fence timer / TrackAdvance / ZcWorker can never report a
             * preempted fence later.
             */
            InterlockedExchange(&c->Owner->NodeLastSubmitted[node], static_cast<LONG>(lastDone));
            InterlockedExchange(&c->Owner->PreemptInProgress[node], 0);
        }
        c->Notify.DmaPreempted.LastCompletedFenceId = lastDone;
        c->ReportedFence = lastDone;
    }

    c->Owner->Dxg.DxgkCbNotifyInterrupt(c->Owner->Dxg.DeviceHandle, &c->Notify);
    if (c->Owner->Dxg.DxgkCbQueueDpc) {
        c->Owner->Dxg.DxgkCbQueueDpc(c->Owner->Dxg.DeviceHandle);
    }
    return TRUE;
}

BOOLEAN WddmNotifyInterruptSync(Adapter *a, const DXGKARGCB_NOTIFY_INTERRUPT_DATA &notify, ULONG *outReportedFence,
                                 BOOLEAN useLatestSubmitted, BOOLEAN setSubmittedFence)
{
    if (!a || !a->Started || !a->Dxg.DxgkCbNotifyInterrupt ||
        InterlockedCompareExchange(&g_WddmInReset, 0, 0) != 0) {
        SunxiGpuLog(
            "SUNXI_KMD: WddmNotifyInterruptSync SKIPPED started=%u inReset=%ld type=%u\n",
            (a && a->Started) ? 1u : 0u,
            InterlockedCompareExchange(&g_WddmInReset, 0, 0),
            static_cast<ULONG>(notify.InterruptType));
        return FALSE;
    }

    WddmSyncNotifyCtx ctx = {};
    ctx.Owner = a;
    ctx.Notify = notify;
    ctx.UseLatestSubmitted = useLatestSubmitted;
    ctx.SetSubmittedFence = setSubmittedFence;

    BOOLEAN syncRet = FALSE;
    if (a->Dxg.DxgkCbSynchronizeExecution) {
        NTSTATUS st = a->Dxg.DxgkCbSynchronizeExecution(
            a->Dxg.DeviceHandle,
            WddmSyncNotifyThunk,
            &ctx,
            0u,
            &syncRet);
        if (NT_SUCCESS(st) && syncRet) {
            if (outReportedFence) *outReportedFence = ctx.ReportedFence;
            return TRUE;
        }
        SunxiGpuLog(
            "SUNXI_KMD: DxgkCbSynchronizeExecution fallback st=0x%08lx ret=%u type=%u\n",
            static_cast<ULONG>(st), syncRet ? 1u : 0u, static_cast<ULONG>(notify.InterruptType));
    }

    /* Fallback if no hardware IRQ vector is connected on the PDO. */
    WddmSyncNotifyThunk(&ctx);
    if (outReportedFence) *outReportedFence = ctx.ReportedFence;
    return TRUE;
}

/*
 * Task 11: a preemption request that came while a deferred zero-copy present
 * was queued on the node is reported only now: first everything submitted as
 * completed, then DMA_PREEMPTED with LastCompletedFenceId = that fence (filled
 * in the thunk), so nothing counts as preempted. Called by ZcWorker when the
 * node's queue is empty, and by WddmPreemptCommand when it lost that race.
 */
VOID ZcFlushPreempt(Adapter *a, ULONG node)
{
    if (!a || node >= kWddmEngineNodeCount) return;
    if (InterlockedCompareExchange(&g_WddmInReset, 0, 0) != 0) {
        InterlockedExchange(&a->PreemptPending[node], 0);
        return;
    }
    if (InterlockedExchange(&a->PreemptPending[node], 0) == 0) return;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA done = {};
    done.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
    done.DmaCompleted.NodeOrdinal = node;
    (void)WddmNotifyInterruptSync(a, done, nullptr, TRUE);
    InterlockedExchange(&a->PreemptInProgress[node], 1);
    TrackDrop(node);
    DXGKARGCB_NOTIFY_INTERRUPT_DATA notify = {};
    notify.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
    notify.DmaPreempted.PreemptionFenceId = static_cast<UINT>(InterlockedCompareExchange(&a->PreemptFence[node], 0, 0));
    notify.DmaPreempted.NodeOrdinal = node;
    notify.DmaPreempted.EngineOrdinal = static_cast<UINT>(InterlockedCompareExchange(&a->PreemptEngine[node], 0, 0));
    notify.DmaPreempted.LastCompletedFenceId = 0u; /* filled in the thunk */
    ULONG reportedDone = 0u;
    if (!WddmNotifyInterruptSync(a, notify, &reportedDone)) {
        InterlockedExchange(&a->PreemptInProgress[node], 0);
    }
    RecordWddmTrace(3u, node, notify.DmaPreempted.EngineOrdinal, notify.DmaPreempted.PreemptionFenceId, reportedDone, 0u);
    SunxiGpuLog("SUNXI_KMD: deferred preempt node=%lu preFence=%lu lastDone=%lu (after zero-copy queue)\n",
                node, notify.DmaPreempted.PreemptionFenceId, reportedDone);
}

/*
 * SubmitCommand of a tracking packet (any IRQL up to DISPATCH): hold fence
 * until GPU sequence gpuSeq completes (flags == 0) or for duration gpuSeq us
 * (flags & SUNXI_GPU_TRACK_FLAG_DURATION_US). Called before the node's last
 * submitted fence moves to it. False = not held (complete it as usual).
 */
bool TrackHold(Adapter *a, ULONG node, ULONG fence, ULONG flags, ULONGLONG gpuSeq, ULONG prevFence)
{
    if (node >= kWddmEngineNodeCount || fence == 0u || gpuSeq == 0ULL) return false;
    const bool byDuration = (flags & SUNXI_GPU_TRACK_FLAG_DURATION_US) != 0u;
    ULONGLONG holdUs = 0ULL;
    if (byDuration) {
        holdUs = (gpuSeq < 100ULL) ? 100ULL : (gpuSeq > 500000ULL ? 500000ULL : gpuSeq);
    } else {
        if (gpuSeq <= static_cast<ULONGLONG>(InterlockedCompareExchange64(&a->Gpu.CompletedFenceSeq, 0, 0))) return false;
        /* Not a job submitted yet (a stale or bad record): it would only wait for the timeout. */
        if (gpuSeq > static_cast<ULONGLONG>(InterlockedCompareExchange64(&a->Gpu.NextFenceSeq, 0, 0))) return false;
    }
    bool held = false;
    const ULONGLONG now = KeQueryInterruptTime();
    const ULONGLONG releaseAt = byDuration ? (now + holdUs * 10ULL) : 0ULL;
    KIRQL irql;
    KeAcquireSpinLock(&g_TrackLock, &irql);
    TrackRing &r = g_Track[node];
    if (r.Count < kTrackSlots) {
        TrackEntry &e = r.E[(r.Head + r.Count) % kTrackSlots];
        e.Fence = fence;
        e.PrevFence = prevFence;
        e.GpuSeq = byDuration ? 0ULL : gpuSeq;
        e.ReleaseAt = releaseAt;
        e.At = now;
        if (r.Count++ == 0u) InterlockedExchange64(&g_TrackBarrier[node], PackFenceBarrier(fence, prevFence));
        InterlockedIncrement(&g_TrackPending);
        held = true;
    }
    KeReleaseSpinLock(&g_TrackLock, irql);
    if (held && byDuration && InterlockedCompareExchange(&a->TrackDurationTimerInit, 0, 0) != 0) {
        LARGE_INTEGER due = {};
        due.QuadPart = -static_cast<LONGLONG>(holdUs * 10ULL);
        KeSetTimer(&a->TrackDurationTimer, due, &a->TrackDurationDpc);
    }
    InterlockedIncrement64(&g_TrackStat[held ? 0 : 3]);
    return held;
}

/* Forget every held packet (timeout reset, preemption of the node, adapter stop). node = ~0u: all. */
VOID TrackDrop(ULONG node)
{
    KIRQL irql;
    KeAcquireSpinLock(&g_TrackLock, &irql);
    for (ULONG n = 0u; n < kWddmEngineNodeCount; ++n) {
        if (node != ~0u && n != node) continue;
        InterlockedAdd(&g_TrackPending, -static_cast<LONG>(g_Track[n].Count));
        g_Track[n].Head = g_Track[n].Count = 0u;
        InterlockedExchange64(&g_TrackBarrier[n], 0LL);
    }
    KeReleaseSpinLock(&g_TrackLock, irql);
}

/*
 * Release the held packets whose GPU job completed (or that waited too long)
 * and report the node's completions again (DISPATCH_LEVEL: the miniport DPC,
 * the fence timer DPC). Nothing to do costs one read.
 */
VOID TrackAdvance(Adapter *a)
{
    if (!a || InterlockedCompareExchange(&g_TrackPending, 0, 0) == 0) return;
    const ULONGLONG done = SunxiGpuSubmitPollFence(&a->Gpu);
    const ULONGLONG now = KeQueryInterruptTime();
    bool released[kWddmEngineNodeCount] = {};
    LONG byGpu = 0, byTimeout = 0;
    ULONGLONG nextDurationAt = 0ULL;
    KIRQL irql;
    KeAcquireSpinLock(&g_TrackLock, &irql);
    for (ULONG n = 0u; n < kWddmEngineNodeCount; ++n) {
        TrackRing &r = g_Track[n];
        while (r.Count) {
            const TrackEntry &e = r.E[r.Head];
            if (e.ReleaseAt != 0ULL) {
                if (now >= e.ReleaseAt) {
                    ++byGpu;
                } else {
                    if (nextDurationAt == 0ULL || e.ReleaseAt < nextDurationAt) nextDurationAt = e.ReleaseAt;
                    break;
                }
            } else if (e.GpuSeq <= done) {
                ++byGpu;
            } else if (now - e.At >= kTrackMaxHoldMs * 10000ULL) {
                ++byTimeout;
            } else {
                break;
            }
            r.Head = (r.Head + 1u) % kTrackSlots;
            --r.Count;
            released[n] = true;
        }
        if (released[n]) {
            InterlockedExchange64(&g_TrackBarrier[n],
                r.Count ? PackFenceBarrier(r.E[r.Head].Fence, r.E[r.Head].PrevFence) : 0LL);
        }
    }
    KeReleaseSpinLock(&g_TrackLock, irql);
    if (nextDurationAt != 0ULL && InterlockedCompareExchange(&a->TrackDurationTimerInit, 0, 0) != 0) {
        const ULONGLONG rem = (nextDurationAt > now) ? (nextDurationAt - now) : 1000ULL;
        LARGE_INTEGER due = {};
        due.QuadPart = -static_cast<LONGLONG>(rem);
        KeSetTimer(&a->TrackDurationTimer, due, &a->TrackDurationDpc);
    }
    if (!byGpu && !byTimeout) return;
    InterlockedAdd(&g_TrackPending, -(byGpu + byTimeout));
    InterlockedAdd64(&g_TrackStat[1], byGpu);
    if (byTimeout) {
        static volatile LONG s_log = 0;
        const LONG64 total = InterlockedAdd64(&g_TrackStat[2], byTimeout);
        if (InterlockedIncrement(&s_log) <= 8) {
            SunxiGpuLog("SUNXI_KMD: %ld tracking packet(s) released after %llu ms without their GPU job "
                        "(GPU done %llu; held %lld, by GPU %lld, by timeout %lld, not held %lld)\n",
                        byTimeout, kTrackMaxHoldMs, done, InterlockedCompareExchange64(&g_TrackStat[0], 0, 0),
                        InterlockedCompareExchange64(&g_TrackStat[1], 0, 0), total,
                        InterlockedCompareExchange64(&g_TrackStat[3], 0, 0));
        }
    }
    for (ULONG n = 0u; n < kWddmEngineNodeCount; ++n) {
        if (!released[n]) continue;
        DXGKARGCB_NOTIFY_INTERRUPT_DATA notify = {};
        notify.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
        notify.DmaCompleted.NodeOrdinal = n;
        (void)WddmNotifyInterruptSync(a, notify, nullptr, TRUE);
    }
}

VOID WddmTrackDurationDpcRoutine(PKDPC, PVOID deferredCtx, PVOID, PVOID)
{
    auto *a = static_cast<Adapter *>(deferredCtx);
    if (!a || !a->Started || !a->AdapterD0) return;
    TrackAdvance(a);
}

VOID WddmStartFenceTimer(Adapter *a)
{
    if (!a || !a->Started || !InterlockedCompareExchange(&a->FenceTimerInit, 0, 0)) return;
    InterlockedIncrement(&a->FenceSubmitGen);
    InterlockedExchange(&a->FenceIdleTicks, 0);
    if (InterlockedCompareExchange(&a->FenceTimerRunning, 1, 0) == 0) {
        LARGE_INTEGER due = {};
        due.QuadPart = -100000LL; /* 10 ms */
        KeSetTimerEx(&a->FenceTimer, due, 10, &a->FenceDpc);
    }
}

VOID WddmFenceDpcRoutine(PKDPC, PVOID deferredCtx, PVOID, PVOID)
{
    auto *a = static_cast<Adapter *>(deferredCtx);
    if (!a || !a->Started || !a->AdapterD0) return;

    const LONG genBefore = InterlockedCompareExchange(&a->FenceSubmitGen, 0, 0);
    /* Tracking packets whose GPU job finished without an interrupt DPC seeing it. */
    TrackAdvance(a);
    for (ULONG n = 0u; n < kWddmEngineNodeCount; ++n) {
        const ULONG lastSub = static_cast<ULONG>(InterlockedCompareExchange(&a->NodeLastSubmitted[n], 0, 0));
        if (lastSub != 0u) {
            DXGKARGCB_NOTIFY_INTERRUPT_DATA notify = {};
            notify.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
            notify.DmaCompleted.SubmissionFenceId = lastSub;
            notify.DmaCompleted.NodeOrdinal = n;
            notify.DmaCompleted.EngineOrdinal = 0u;
            (void)WddmNotifyInterruptSync(a, notify, nullptr, TRUE);
        }
    }

    /* Held tracking or VidSch packets keep the timer going: it releases them when no interrupt does. */
    LONG idle = 0;
    if (InterlockedCompareExchange(&g_TrackPending, 0, 0) != 0 ||
        InterlockedCompareExchange(&g_VidSchPending, 0, 0) != 0) {
        InterlockedExchange(&a->FenceIdleTicks, 0);
    } else {
        idle = InterlockedIncrement(&a->FenceIdleTicks);
    }
    if (idle >= 100) { /* ~1.0 s with no new submissions */
        KeCancelTimer(&a->FenceTimer);
        InterlockedExchange(&a->FenceTimerRunning, 0);
        if (InterlockedCompareExchange(&a->FenceSubmitGen, 0, 0) != genBefore) {
            /* A submission raced with timer stop; re-arm immediately. */
            WddmStartFenceTimer(a);
        }
    }
}

VOID WddmVsyncDpcRoutine(PKDPC, PVOID deferredCtx, PVOID, PVOID)
{
    auto *a = static_cast<Adapter *>(deferredCtx);
    if (!a || !a->Started || !a->AdapterD0) return;
    const bool vsyncOn = (InterlockedCompareExchange(&a->VsyncEnabled, 0, 0) != 0);

    if (vsyncOn) InterlockedIncrement(&g_StatVsyncs);
    const LONG srcMask = InterlockedCompareExchange(&g_VsyncSourceMask, 0, 0);
    const ULONG maxSources = (a->SourceCount > 0u && a->SourceCount <= DOD_MAX_SOURCES) ? a->SourceCount : 1u;
    for (ULONG s = 0u; s < maxSources; ++s) {
        const bool pendingMpoFlip = (InterlockedExchange(&g_MpoFlipPending[s], 0) != 0);
        const bool pendingNonMpoFlip = (InterlockedExchange(&g_NonMpoFlipPending[s], 0) != 0);
        const bool sourceOn = vsyncOn && (srcMask != 0 ? ((srcMask & (1L << s)) != 0) : (s == 0u));
        if (!sourceOn && !pendingMpoFlip && !pendingNonMpoFlip) continue;

        ULONG targetId = s;
        for (ULONG o = 0u; o < a->OutputCount; ++o) {
            if (a->Outputs[o].BoundSource == s) {
                targetId = o;
                break;
            }
        }

        if (pendingMpoFlip ||
            (!pendingNonMpoFlip &&
             (InterlockedCompareExchange(&g_VsyncMpo2Enabled, 0, 0) != 0 ||
              InterlockedCompareExchange(&g_MpoActive[s], 0, 0) != 0))) {
            DXGK_MULTIPLANE_OVERLAY_VSYNC_INFO2 infos[kMpoMaxPlanes] = {};
            ULONG count = 0u;
            for (ULONG l = 0u; l < kMpoMaxPlanes; ++l) {
                if (g_MpoLayers[s][l].Seen) {
                    infos[count].LayerIndex = l;
                    infos[count].PresentId = g_MpoLayers[s][l].PresentId;
                    infos[count].Flags.Value = 0u;
                    ++count;
                }
            }
            if (count == 0u) {
                infos[0].LayerIndex = 0u;
                infos[0].PresentId = 0ULL;
                infos[0].Flags.Value = 0u;
                count = 1u;
            }
            DXGKARGCB_NOTIFY_INTERRUPT_DATA notify = {};
            notify.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2;
            notify.CrtcVsyncWithMultiPlaneOverlay2.VidPnTargetId = targetId;
            notify.CrtcVsyncWithMultiPlaneOverlay2.PhysicalAdapterMask = 1u;
            notify.CrtcVsyncWithMultiPlaneOverlay2.MultiPlaneOverlayVsyncInfoCount = count;
            notify.CrtcVsyncWithMultiPlaneOverlay2.pMultiPlaneOverlayVsyncInfo = infos;
            if (s == 0u && pendingMpoFlip) {
                MpoTraceRecord(
                    2u,
                    count | (vsyncOn ? 0x100u : 0u) | (pendingMpoFlip ? 0x10000u : 0u) | ((static_cast<ULONG>(srcMask) & 0xFFu) << 24),
                    (count > 0u ? (infos[0].LayerIndex & 0xFFu) : 0xFFu) |
                        ((count > 1u ? (infos[1].LayerIndex & 0xFFu) : 0xFFu) << 8) |
                        ((count > 2u ? (infos[2].LayerIndex & 0xFFu) : 0xFFu) << 16),
                    count > 0u ? infos[0].PresentId : 0ULL,
                    count > 1u ? infos[1].PresentId : 0ULL);
            }
            WddmNotifyInterruptSync(a, notify);
            if (!pendingNonMpoFlip) continue;
        }
        if (!sourceOn && !pendingNonMpoFlip) continue;

        DXGKARGCB_NOTIFY_INTERRUPT_DATA notify = {};
        notify.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
        notify.CrtcVsync.VidPnTargetId = targetId;
        const LONG flipValid = InterlockedCompareExchange(&g_WddmFlipAddrValid[s], 0, 0);
        const LONG64 flipAddr = InterlockedCompareExchange64(&g_WddmFlipAddr[s], 0, 0);
        notify.CrtcVsync.PhysicalAddress.QuadPart = flipValid ? flipAddr :
            static_cast<LONGLONG>(a->Sources[s].ActivePhys ? a->Sources[s].ActivePhys : a->Firmware.Base);
        if (s == 0u &&
            InterlockedExchange64(&g_LogVsyncAddr, notify.CrtcVsync.PhysicalAddress.QuadPart) !=
                notify.CrtcVsync.PhysicalAddress.QuadPart &&
            InterlockedIncrement(&g_LogVsyncDbg) <= 24) {
            SunxiGpuLog(
                "SUNXI_KMD: Vsync reports addr=0x%llx (%s)\n",
                static_cast<ULONGLONG>(notify.CrtcVsync.PhysicalAddress.QuadPart),
                flipValid ? "flip PrimaryAddress" : "fallback ActivePhys/GOP");
        }
        WddmNotifyInterruptSync(a, notify);
    }
}

/*
 * WDDM native VidSch async submission queue (#70):
 * D3DKMTSubmitCommand -> WddmSubmitCommandVirtual (<= DISPATCH_LEVEL) enqueues
 * SUNXI_WDDM_VIDSCH_PRIV into this 64-slot non-paged ring and sets
 * g_VidSchBarrier[node]. VidSchWorkerThread (PASSIVE_LEVEL) submits each job
 * via SunxiGpuSubmitJobForPid under SunxiGpuPmScope, then atomically hands off
 * the fence barrier to TrackHold (real PowerVR IRQ -> DXGK_INTERRUPT_DMA_COMPLETED).
 */
constexpr ULONG kVidSchSlots = 64u;
struct VidSchJob {
    Adapter *A;
    HANDLE OwnerPid;
    ULONG Node;
    ULONG Fence;
    ULONG PrevFence;
    ULONG Bytes;
    ULONGLONG QueuedAt;
    VOID *HwqFenceCpuVa;
    UINT64 HwqFenceId;
    UCHAR Data[SUNXI_WDDM_VIDSCH_PRIV_MAX];
};

VidSchJob *g_VidSchJobs = nullptr;
ULONG g_VidSchHead = 0u;
ULONG g_VidSchCount = 0u;
KSPIN_LOCK g_VidSchLock = 0;
KEVENT g_VidSchWork;
volatile LONG g_VidSchInit = 0;   /* 0=stopped, 1=starting, 2=running */
volatile LONG g_VidSchStop = 0;
PVOID g_VidSchThread = nullptr;
volatile LONG64 g_VidSchBarrier[kWddmEngineNodeCount] = {};
volatile LONG g_VidSchPending = 0;
volatile LONG g_VidSchActiveContexts = 0;
volatile LONG64 g_VidSchSubmitted[kWddmEngineNodeCount] = {};
volatile LONG64 g_VidSchCompleted[kWddmEngineNodeCount] = {};
volatile LONG64 g_VidSchFailed[kWddmEngineNodeCount] = {};
volatile LONG64 g_VidSchDrops = 0;
volatile LONG64 g_VidSchWaitUs = 0;

VOID VidSchSetBarrierLocked(ULONG node)
{
    if (node >= kWddmEngineNodeCount) return;
    ULONG b = 0u;
    ULONG prev = 0u;
    if (g_VidSchJobs) {
        for (ULONG i = 0u; i < g_VidSchCount; ++i) {
            const VidSchJob &j = g_VidSchJobs[(g_VidSchHead + i) % kVidSchSlots];
            if (j.Node == node) {
                b = j.Fence;
                prev = j.PrevFence;
                break;
            }
        }
    }
    InterlockedExchange64(&g_VidSchBarrier[node], PackFenceBarrier(b, prev));
}

VOID VidSchWorkerThread(PVOID)
{
    for (;;) {
        KeWaitForSingleObject(&g_VidSchWork, Executive, KernelMode, FALSE, nullptr);
        for (;;) {
            KIRQL irql;
            KeAcquireSpinLock(&g_VidSchLock, &irql);
            VidSchJob *j = (g_VidSchJobs && g_VidSchCount) ? &g_VidSchJobs[g_VidSchHead] : nullptr;
            KeReleaseSpinLock(&g_VidSchLock, irql);
            if (!j) break;

            Adapter *a = j->A;
            const ULONG node = j->Node;
            const bool dropped = (node >= kWddmEngineNodeCount);
            const ULONG fence = j->Fence;
            const ULONG prevFence = j->PrevFence;
            const ULONGLONG queuedAt = j->QueuedAt;
            VOID *hwqFenceCpuVa = j->HwqFenceCpuVa;
            const UINT64 hwqFenceId = j->HwqFenceId;
            NTSTATUS st = dropped ? STATUS_CANCELLED : STATUS_INVALID_PARAMETER;
            ULONGLONG gpuSeq = 0ULL;

            if (!dropped && !InterlockedCompareExchange(&g_VidSchStop, 0, 0) &&
                InterlockedCompareExchange(&g_WddmInReset, 0, 0) == 0 &&
                a && a->Started && a->Gpu.Submit.Initialized &&
                j->Bytes >= sizeof(SUNXI_WDDM_VIDSCH_PRIV) &&
                j->Bytes <= SUNXI_WDDM_VIDSCH_PRIV_MAX) {
                const auto *vp = reinterpret_cast<const SUNXI_WDDM_VIDSCH_PRIV *>(j->Data);
                const SUNXI_GPU_ESC_SUBMIT *r = &vp->req;
                const SIZE_T reqBytes = j->Bytes - static_cast<SIZE_T>(FIELD_OFFSET(SUNXI_WDDM_VIDSCH_PRIV, req));
                const bool hasWaits = (r->flags & SUNXI_GPU_SUBMIT_FLAG_WAIT_LIST) != 0u;
                const SIZE_T hdrBytes = sizeof(SUNXI_GPU_ESC_SUBMIT) + (hasWaits ? sizeof(SUNXI_GPU_ESC_WAIT_LIST) : 0u);
                const bool batch = (r->flags & SUNXI_GPU_SUBMIT_FLAG_BATCH) != 0u;
                bool valid = true;
                if (batch && ((r->flags & SUNXI_GPU_SUBMIT_FLAG_COMBINED_GEOM_FRAG) != 0u ||
                              r->frag_bytes == 0u || r->frag_bytes > 4096u ||
                              r->cmd_bytes == 0u || (r->cmd_bytes % r->frag_bytes) != 0u ||
                              r->cmd_bytes > SUNXI_GPU_SUBMIT_BATCH_MAX_BYTES ||
                              (r->cmd_bytes / r->frag_bytes) > SUNXI_GPU_SUBMIT_BATCH_MAX_CMDS)) {
                    valid = false;
                }
                const SIZE_T payloadNeeded = static_cast<SIZE_T>(r->cmd_bytes) +
                    (batch ? 0u : static_cast<SIZE_T>(r->frag_bytes));
                if (valid && ((!batch && (r->cmd_bytes > 4096u || r->frag_bytes > 4096u)) ||
                              reqBytes < hdrBytes + payloadNeeded)) {
                    valid = false;
                }
                const auto *reqBase = reinterpret_cast<const UCHAR *>(r);
                const SUNXI_GPU_ESC_WAIT_LIST *waits = (valid && hasWaits)
                    ? reinterpret_cast<const SUNXI_GPU_ESC_WAIT_LIST *>(reqBase + sizeof(*r))
                    : nullptr;
                if (waits && waits->count > SUNXI_GPU_SUBMIT_MAX_WAITS) {
                    valid = false;
                }
                if (valid) {
                    const UCHAR *base = reqBase + hdrBytes;
                    const UCHAR *cmdPtr = (r->cmd_bytes > 0u) ? base : nullptr;
                    const UCHAR *fragPtr = (!batch && r->frag_bytes > 0u) ? (base + r->cmd_bytes) : nullptr;
                    SunxiGpuPmScope pmScope(&a->Gpu);
                    if (NT_SUCCESS(pmScope.Status)) {
                        st = SunxiGpuSubmitJobForPid(
                            &a->Gpu, j->OwnerPid, r,
                            waits ? waits->fences : nullptr, waits ? waits->count : 0u,
                            cmdPtr, r->cmd_bytes, fragPtr, batch ? 0u : r->frag_bytes, &gpuSeq);
                    } else {
                        st = pmScope.Status;
                    }
                }
            }

            const ULONGLONG nowIt = KeQueryInterruptTime();
            if (nowIt >= queuedAt) {
                InterlockedAdd64(&g_VidSchWaitUs, static_cast<LONG64>((nowIt - queuedAt) / 10ULL));
            }
            if (node < kWddmEngineNodeCount) {
                if (NT_SUCCESS(st)) InterlockedIncrement64(&g_VidSchCompleted[node]);
                else InterlockedIncrement64(&g_VidSchFailed[node]);
            }

            /* Atomic handoff: TrackHold FIRST (only if not dropped by ResetEngine/TDR),
             * then pop ring & advance g_VidSchBarrier[node]. For HwQueue jobs, wait for
             * the PowerVR fence before signaling the 64-bit HwQueue progress fence. */
            if (hwqFenceCpuVa && !dropped && NT_SUCCESS(st) && gpuSeq != 0ULL && a && a->Started &&
                !InterlockedCompareExchange(&g_VidSchStop, 0, 0) &&
                InterlockedCompareExchange(&g_WddmInReset, 0, 0) == 0) {
                ULONGLONG doneSeq = 0ULL;
                BOOLEAN sig = FALSE;
                for (ULONG attempt = 0u; attempt < 8u && !sig; ++attempt) {
                    SunxiGpuSubmitWaitFence(&a->Gpu, gpuSeq, SUNXI_GPU_FENCE_WAIT_MAX_MS, &doneSeq, &sig);
                    if (InterlockedCompareExchange(&g_VidSchStop, 0, 0) != 0 ||
                        InterlockedCompareExchange(&g_WddmInReset, 0, 0) != 0) break;
                }
            }
            bool held = false;
            bool inReset = (InterlockedCompareExchange(&g_WddmInReset, 0, 0) != 0);
            if (!hwqFenceCpuVa && !dropped && !inReset && NT_SUCCESS(st) && gpuSeq != 0ULL && a && a->Started &&
                !InterlockedCompareExchange(&g_VidSchStop, 0, 0)) {
                KIRQL irqlChk;
                KeAcquireSpinLock(&g_VidSchLock, &irqlChk);
                const bool okBeforeTrack = (g_VidSchCount > 0u && g_VidSchJobs &&
                                            g_VidSchJobs[g_VidSchHead].Node < kWddmEngineNodeCount);
                KeReleaseSpinLock(&g_VidSchLock, irqlChk);
                if (okBeforeTrack && InterlockedCompareExchange(&g_WddmInReset, 0, 0) == 0) {
                    held = TrackHold(a, node, fence, 0u, gpuSeq, prevFence);
                }
            }

            KIRQL irql2;
            KeAcquireSpinLock(&g_VidSchLock, &irql2);
            const bool stillValid = (g_VidSchCount > 0u && g_VidSchJobs &&
                                     g_VidSchJobs[g_VidSchHead].Node < kWddmEngineNodeCount);
            if (g_VidSchCount > 0u) {
                g_VidSchHead = (g_VidSchHead + 1u) % kVidSchSlots;
                --g_VidSchCount;
            }
            if (!dropped && !hwqFenceCpuVa) VidSchSetBarrierLocked(node);
            KeReleaseSpinLock(&g_VidSchLock, irql2);
            InterlockedDecrement(&g_VidSchPending);

            inReset = inReset || (InterlockedCompareExchange(&g_WddmInReset, 0, 0) != 0);
            if (held && (!stillValid || inReset) && node < kWddmEngineNodeCount) {
                TrackDrop(node);
            }
            const bool notifyOk = !dropped && stillValid && !inReset;
            if (hwqFenceCpuVa) {
                HwqAdvanceFenceCpuVa(hwqFenceCpuVa, hwqFenceId);
                if (notifyOk && a && a->Started && node < kWddmEngineNodeCount) {
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_2)
                    DXGKARGCB_NOTIFY_INTERRUPT_DATA notify = {};
                    notify.InterruptType = DXGK_INTERRUPT_MONITORED_FENCE_SIGNALED;
                    notify.MonitoredFenceSignaled.NodeOrdinal = node;
                    notify.MonitoredFenceSignaled.EngineOrdinal = 0u;
                    (void)WddmNotifyInterruptSync(a, notify);
#endif
                }
            } else if (notifyOk && a && a->Started && !held && node < kWddmEngineNodeCount) {
                DXGKARGCB_NOTIFY_INTERRUPT_DATA notify = {};
                notify.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
                notify.DmaCompleted.NodeOrdinal = node;
                (void)WddmNotifyInterruptSync(a, notify, nullptr, TRUE);
            }
            if (!hwqFenceCpuVa && notifyOk && a && a->Started && node < kWddmEngineNodeCount &&
                InterlockedCompareExchange64(&g_VidSchBarrier[node], 0, 0) == 0 &&
                InterlockedCompareExchange64(&g_ZcBarrier[node], 0, 0) == 0) {
                ZcFlushPreempt(a, node);
            }
        }
        if (InterlockedCompareExchange(&g_VidSchStop, 0, 0)) break;
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

bool VidSchEnsureWorker()
{
    if (InterlockedCompareExchange(&g_VidSchInit, 0, 0) == 2) return true;
    if (InterlockedCompareExchange(&g_VidSchInit, 1, 0) != 0) {
        return InterlockedCompareExchange(&g_VidSchInit, 0, 0) == 2;
    }
    if (!g_VidSchJobs) {
        g_VidSchJobs = static_cast<VidSchJob *>(
            ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(VidSchJob) * kVidSchSlots, kWddmPoolTag));
        if (!g_VidSchJobs) {
            InterlockedExchange(&g_VidSchInit, 0);
            return false;
        }
    }
    g_VidSchHead = 0u;
    g_VidSchCount = 0u;
    for (ULONG n = 0u; n < kWddmEngineNodeCount; ++n) InterlockedExchange64(&g_VidSchBarrier[n], 0LL);
    InterlockedExchange(&g_VidSchPending, 0);
    KeInitializeEvent(&g_VidSchWork, SynchronizationEvent, FALSE);
    InterlockedExchange(&g_VidSchStop, 0);
    HANDLE h = nullptr;
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, nullptr, OBJ_KERNEL_HANDLE, nullptr, nullptr);
    if (!NT_SUCCESS(PsCreateSystemThread(&h, THREAD_ALL_ACCESS, &oa, nullptr, nullptr, VidSchWorkerThread, nullptr))) {
        ExFreePoolWithTag(g_VidSchJobs, kWddmPoolTag);
        g_VidSchJobs = nullptr;
        InterlockedExchange(&g_VidSchInit, 0);
        return false;
    }
    PVOID obj = nullptr;
    (void)ObReferenceObjectByHandle(h, SYNCHRONIZE, nullptr, KernelMode, &obj, nullptr);
    ZwClose(h);
    g_VidSchThread = obj;
    InterlockedExchange(&g_VidSchInit, 2);
    return true;
}

bool VidSchEnqueue(Adapter *a, HANDLE ownerPid, ULONG node, ULONG fence, ULONG prevFence,
                   const VOID *privData, ULONG privBytes,
                   VOID *hwqFenceCpuVa, UINT64 hwqFenceId)
{
    if (!a || !privData || node >= kWddmEngineNodeCount || (!hwqFenceCpuVa && fence == 0u) ||
        privBytes < sizeof(SUNXI_WDDM_VIDSCH_PRIV) || privBytes > SUNXI_WDDM_VIDSCH_PRIV_MAX) {
        return false;
    }
    if (InterlockedCompareExchange(&g_VidSchInit, 0, 0) != 2 ||
        InterlockedCompareExchange(&g_VidSchStop, 0, 0) != 0) {
        return false;
    }
    bool queued = false;
    KIRQL irql;
    KeAcquireSpinLock(&g_VidSchLock, &irql);
    if (g_VidSchJobs && g_VidSchCount < kVidSchSlots && !InterlockedCompareExchange(&g_VidSchStop, 0, 0)) {
        VidSchJob &j = g_VidSchJobs[(g_VidSchHead + g_VidSchCount) % kVidSchSlots];
        j.A = a;
        j.OwnerPid = ownerPid;
        j.Node = node;
        j.Fence = fence;
        j.PrevFence = prevFence;
        j.Bytes = privBytes;
        j.QueuedAt = KeQueryInterruptTime();
        j.HwqFenceCpuVa = hwqFenceCpuVa;
        j.HwqFenceId = hwqFenceId;
        RtlCopyMemory(j.Data, privData, privBytes);
        ++g_VidSchCount;
        if (!hwqFenceCpuVa) VidSchSetBarrierLocked(node);
        InterlockedIncrement(&g_VidSchPending);
        queued = true;
    }
    KeReleaseSpinLock(&g_VidSchLock, irql);
    if (queued) {
        InterlockedIncrement64(&g_VidSchSubmitted[node]);
        KeSetEvent(&g_VidSchWork, IO_NO_INCREMENT, FALSE);
    } else {
        InterlockedIncrement64(&g_VidSchDrops);
        InterlockedIncrement64(&g_VidSchFailed[node]);
    }
    return queued;
}

VOID VidSchDropNode(ULONG node)
{
    KIRQL irql;
    KeAcquireSpinLock(&g_VidSchLock, &irql);
    if (g_VidSchJobs) {
        for (ULONG i = 0u; i < g_VidSchCount; ++i) {
            VidSchJob &j = g_VidSchJobs[(g_VidSchHead + i) % kVidSchSlots];
            if (node == ~0u || j.Node == node) {
                j.Node = kWddmEngineNodeCount;
                j.Fence = 0u;
            }
        }
    }
    if (node == ~0u) {
        for (ULONG n = 0u; n < kWddmEngineNodeCount; ++n) {
            InterlockedExchange64(&g_VidSchBarrier[n], 0LL);
        }
    } else if (node < kWddmEngineNodeCount) {
        VidSchSetBarrierLocked(node);
    }
    KeReleaseSpinLock(&g_VidSchLock, irql);
}

VOID VidSchStopWorker()
{
    if (InterlockedCompareExchange(&g_VidSchInit, 0, 0) != 2) return;
    InterlockedExchange(&g_VidSchStop, 1);
    KeSetEvent(&g_VidSchWork, IO_NO_INCREMENT, FALSE);
    if (g_VidSchThread) {
        KeWaitForSingleObject(g_VidSchThread, Executive, KernelMode, FALSE, nullptr);
        ObDereferenceObject(g_VidSchThread);
        g_VidSchThread = nullptr;
    }
    KIRQL irql;
    KeAcquireSpinLock(&g_VidSchLock, &irql);
    g_VidSchHead = 0u;
    g_VidSchCount = 0u;
    for (ULONG n = 0u; n < kWddmEngineNodeCount; ++n) InterlockedExchange64(&g_VidSchBarrier[n], 0LL);
    VidSchJob *ring = g_VidSchJobs;
    g_VidSchJobs = nullptr;
    KeReleaseSpinLock(&g_VidSchLock, irql);
    InterlockedExchange(&g_VidSchPending, 0);
    if (ring) ExFreePoolWithTag(ring, kWddmPoolTag);
    InterlockedExchange(&g_VidSchInit, 0);
}

} // namespace sunxi_wddm
