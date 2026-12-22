/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "gpu_submit_internal.hxx"

namespace sunxi_gpu_submit {

static ULONG MapUapiDmToCccbCmd(ULONG dm, ULONG flags)
{
    switch (dm) {
    case SunxiGpuDmGeom:   return PVR_CCCB_CMD_GEOM;
    case SunxiGpuDmFrag:   return (flags & SUNXI_GPU_SUBMIT_FLAG_FRAG_PR) ? PVR_CCCB_CMD_FRAG_PR : PVR_CCCB_CMD_FRAG;
    case SunxiGpuDmCdm:    return PVR_CCCB_CMD_CDM;
    case SunxiGpuDmTdm:    return PVR_CCCB_CMD_TQ_TDM;
    case SunxiGpuDmTq3d:   return PVR_CCCB_CMD_TQ_3D;
    default:               return 0u;
    }
}

static inline bool ReadFenceSlot(const SUNXI_GPU_SUBMIT_MGR *m, ULONG slot, ULONGLONG seq, ULONG *value)
{
    if (FenceGeneration(m, slot) != seq) return false;
    const ULONG state = *FenceSlotPtr(m, slot);
    FenceSlotBarrier();
    const ULONGLONG after = FenceGeneration(m, slot);
    if (after != seq) {
        static volatile LONG changes;
        if (InterlockedIncrement(&changes) <= 16)
            SunxiGpuLog("SUNXI_GPU: slot %lu changed from %llu to %llu during checkpoint read\n",
                        slot, seq, after);
        return false;
    }
    *value = state;
    return true;
}

/*
 * GPU share: jobs (cur, done] were just seen complete (any IRQL up to DISPATCH).
 * Each is charged the time since max(its submit, the previous completion), to
 * the process that submitted it; every 2 s the totals go to ETW.
 */
static VOID ShareAccount(SUNXI_GPU_BACKEND *gpu, ULONGLONG cur, ULONGLONG done)
{
    auto *m = &gpu->Submit;
    /* QPC ticks: KeQueryInterruptTimePrecise faults on this board (GPU 233/234 bugchecked 0x3B in it). */
    LARGE_INTEGER freq;
    const LONGLONG now = KeQueryPerformanceCounter(&freq).QuadPart;
    KIRQL irql;
    KeAcquireSpinLock(&m->ShareLock, &irql);
    if (!m->ShareWindowStart) m->ShareWindowStart = now;
    for (ULONGLONG s = cur + 1ULL; s <= done && s - cur <= kSunxiGpuFenceSlotCount; ++s) {
        const ULONG slot = static_cast<ULONG>(s & (kSunxiGpuFenceSlotCount - 1u));
        const LONGLONG start = max(m->FenceSlotSubmitAt[slot], m->ShareLastDone);
        const LONGLONG busy = now > start ? now - start : 0;
        m->ShareLastDone = now;
        const HANDLE pid = m->FenceSlotPid[slot];
        ULONG i = 0;
        while (i < ARRAYSIZE(m->Share) && m->Share[i].Pid && m->Share[i].Pid != pid) ++i;
        if (i == ARRAYSIZE(m->Share)) i = ARRAYSIZE(m->Share) - 1u;   /* the last entry takes the rest */
        if (!m->Share[i].Pid) m->Share[i].Pid = pid;
        m->Share[i].Jobs++;
        m->Share[i].Busy += busy;
        const UCHAR dm = m->FenceSlotDm[slot] < 6u ? m->FenceSlotDm[slot] : 0u;
        m->ShareByDm[dm]++;
        m->ShareBusyByDm[dm] += busy;
    }
    bool log = freq.QuadPart && now - m->ShareWindowStart >= 2 * freq.QuadPart;   /* 2 s */
    decltype(m->Share) snap;
    ULONG byDm[6];
    LONGLONG busyDm[6];
    LONGLONG window = now - m->ShareWindowStart;
    if (log) {
        RtlCopyMemory(&snap, &m->Share, sizeof(snap));
        RtlZeroMemory(&m->Share, sizeof(m->Share));
        RtlCopyMemory(byDm, m->ShareByDm, sizeof(byDm));
        RtlCopyMemory(busyDm, m->ShareBusyByDm, sizeof(busyDm));
        RtlZeroMemory(m->ShareByDm, sizeof(m->ShareByDm));
        RtlZeroMemory(m->ShareBusyByDm, sizeof(m->ShareBusyByDm));
        m->ShareWindowStart = now;
    }
    KeReleaseSpinLock(&m->ShareLock, irql);
    if (log && window > 0) {
        /* Jobs by kind, with their mean charged time in us (render = combined geom+frag). */
        SunxiGpuLog("SUNXI_KMD: GPU jobs by kind over the window: render %lu (%lld us), frag %lu (%lld us), "
                    "compute %lu (%lld us), transfer %lu (%lld us), tq3d %lu (%lld us)\n",
                    byDm[1], byDm[1] ? busyDm[1] * 1000000 / freq.QuadPart / byDm[1] : 0,
                    byDm[2], byDm[2] ? busyDm[2] * 1000000 / freq.QuadPart / byDm[2] : 0,
                    byDm[3], byDm[3] ? busyDm[3] * 1000000 / freq.QuadPart / byDm[3] : 0,
                    byDm[4], byDm[4] ? busyDm[4] * 1000000 / freq.QuadPart / byDm[4] : 0,
                    byDm[5], byDm[5] ? busyDm[5] * 1000000 / freq.QuadPart / byDm[5] : 0);
        LONGLONG total = 0;
        for (const auto &e : snap) total += e.Busy;
        SunxiGpuLog("SUNXI_KMD: GPU share over %lld ms: busy %lld%%; pid %lu %lu jobs %lld%%, pid %lu %lu jobs %lld%%, "
                    "pid %lu %lu jobs %lld%%, pid %lu %lu jobs %lld%%\n",
                    window * 1000 / freq.QuadPart, total * 100 / window,
                    HandleToULong(snap[0].Pid), snap[0].Jobs, snap[0].Busy * 100 / window,
                    HandleToULong(snap[1].Pid), snap[1].Jobs, snap[1].Busy * 100 / window,
                    HandleToULong(snap[2].Pid), snap[2].Jobs, snap[2].Busy * 100 / window,
                    HandleToULong(snap[3].Pid), snap[3].Jobs, snap[3].Busy * 100 / window);
    }
}

ULONGLONG AdvanceCompletedFence(SUNXI_GPU_BACKEND *gpu)
{
    auto *m = &gpu->Submit;
    ULONGLONG done = static_cast<ULONGLONG>(ReadAcquire64(&gpu->CompletedFenceSeq));
    const ULONGLONG lastSub = static_cast<ULONGLONG>(ReadAcquire64(&gpu->NextFenceSeq));
    if (!m->FencePage.Cpu) return done;

    KeMemoryBarrier();
    ULONGLONG next = done + 1ULL;
    while (next <= lastSub) {
        const ULONG slot = static_cast<ULONG>(next & (kSunxiGpuFenceSlotCount - 1u));
        ULONG v;
        if (!ReadFenceSlot(m, slot, next, &v)) break;
        if (v == PVR_SYNC_STATE_ERRORED) {
            /* After a hardware recovery the firmware errors the checkpoints
             * of the work it dropped. Treat them as completed (the job is
             * gone) and make them SIGNALED so firmware fences waiting on
             * them proceed; otherwise every later fence stalls forever. */
            *FenceSlotPtr(m, slot) = PVR_SYNC_STATE_SIGNALED;
            InterlockedIncrement(&gpu->ErroredSyncs);
            SunxiGpuLog(
                "SUNXI_GPU: fence %llu (slot %lu) errored by firmware recovery; completed\n",
                next, slot);
        } else if (v != PVR_SYNC_STATE_SIGNALED) {
            break;
        }
        done = next;
        ++next;
    }

    /* Monotonically advance CompletedFenceSeq without regressing. */
    for (;;) {
        const LONG64 cur = InterlockedCompareExchange64(&gpu->CompletedFenceSeq, 0, 0);
        if (static_cast<ULONGLONG>(cur) >= done) {
            done = static_cast<ULONGLONG>(cur);
            break;
        }
        if (InterlockedCompareExchange64(&gpu->CompletedFenceSeq, static_cast<LONG64>(done), cur) == cur) {
            ShareAccount(gpu, static_cast<ULONGLONG>(cur), done);
            break;
        }
    }
    return done;
}

static bool IsFenceAlreadySignaled(SUNXI_GPU_BACKEND *gpu, ULONGLONG fenceSeq)
{
    if (fenceSeq == 0ULL) return true;
    const ULONGLONG done = AdvanceCompletedFence(gpu);
    if (fenceSeq <= done) return true;

    const auto *m = &gpu->Submit;
    if (!m->FencePage.Cpu) return false;
    const ULONG slot = static_cast<ULONG>(fenceSeq & (kSunxiGpuFenceSlotCount - 1u));
    ULONG v;
    if (ReadFenceSlot(m, slot, fenceSeq, &v)) {
        return v == PVR_SYNC_STATE_SIGNALED || v == PVR_SYNC_STATE_ERRORED;
    }
    return false;
}

struct FENCE_WAITER {
    LIST_ENTRY Link;
    ULONGLONG Seq;
    KEVENT Event;
};

/* Whether a fence completed, given the completed sequence number. Any IRQL. */
static bool FenceDone(const SUNXI_GPU_SUBMIT_MGR *m, ULONGLONG done, ULONGLONG seq)
{
    if (seq == 0ULL || seq <= done) return true;
    if (!m->FencePage.Cpu) return false;
    const ULONG slot = static_cast<ULONG>(seq & (kSunxiGpuFenceSlotCount - 1u));
    ULONG v;
    if (!ReadFenceSlot(m, slot, seq, &v)) return false;
    return v == PVR_SYNC_STATE_SIGNALED || v == PVR_SYNC_STATE_ERRORED;
}

} // namespace sunxi_gpu_submit

using namespace sunxi_gpu_submit;

ULONG SunxiGpuSubmitScrubErroredSyncs(SUNXI_GPU_BACKEND *gpu)
{
    /* Firmware recovery (context reset) errors the UFOs of dropped work,
     * including GEOM->FRAG hand-off slots that only firmware fences wait on.
     * Turn every errored checkpoint into SIGNALED so nothing waits forever. */
    if (!gpu || !gpu->Submit.FencePage.Cpu) return 0u;
    auto *m = &gpu->Submit;
    ULONG n = 0u;
    for (ULONG s = 0; s < kSunxiGpuFenceSlotCount; ++s) {
        if (*FenceSlotPtr(m, s) == PVR_SYNC_STATE_ERRORED) {
            *FenceSlotPtr(m, s) = PVR_SYNC_STATE_SIGNALED;
            ++n;
        }
    }
    for (ULONG s = 0; s < kSunxiGpuGfSlotCount; ++s) {
        if (*GfSlotPtr(m, s) == PVR_SYNC_STATE_ERRORED) {
            *GfSlotPtr(m, s) = PVR_SYNC_STATE_SIGNALED;
            ++n;
        }
    }
    if (n) {
        KeMemoryBarrier();
        InterlockedAdd(&gpu->ErroredSyncs, static_cast<LONG>(n));
    }
    return n;
}

ULONG SunxiGpuSubmitPeekFence(SUNXI_GPU_BACKEND *gpu, ULONGLONG fenceSeq)
{
    if (!gpu || !gpu->Submit.FencePage.Cpu) return 0xFFFFFFFFu;
    const ULONG slot = static_cast<ULONG>(fenceSeq & (kSunxiGpuFenceSlotCount - 1u));
    return *FenceSlotPtr(&gpu->Submit, slot);
}

VOID SunxiGpuSubmitInit(SUNXI_GPU_SUBMIT_MGR *mgr)
{
    if (!mgr) return;
    RtlZeroMemory(mgr, sizeof(*mgr));
    KeInitializeMutex(&mgr->Lock, 0);
    KeInitializeMutex(&mgr->MmuFlushLock, 0);
    KeInitializeSpinLock(&mgr->FenceWaitLock);
    InitializeListHead(&mgr->FenceWaiters);
    mgr->NextFreeListHandle = 1u;
    mgr->NextHwrtHandle = 1u;
    mgr->NextJobRef = 1u;
    mgr->Initialized = true;
}

NTSTATUS SunxiGpuSubmitAttachFw(SUNXI_GPU_BACKEND *gpu)
{
    if (!gpu || !gpu->Submit.Initialized) return STATUS_INVALID_PARAMETER;
    if (!IsFwReady(gpu)) return STATUS_DEVICE_NOT_READY;

    KeWaitForSingleObject(&gpu->Submit.Lock, Executive, KernelMode, FALSE, nullptr);
    NTSTATUS s = STATUS_SUCCESS;
    if (!gpu->Submit.FencePage.Cpu) {
        s = SunxiGpuFwAllocObj(&gpu->FwRt, PVR_MIPS_PAGE_SIZE, true, &gpu->Submit.FencePage);
        if (NT_SUCCESS(s)) {
            RtlZeroMemory(gpu->Submit.FencePage.Cpu, PVR_MIPS_PAGE_SIZE);
            SunxiGpuSubmitMarkMmuDirty(gpu, PVR_MMU_CACHE_FLAG_ALL);
        }
    }
    KeReleaseMutex(&gpu->Submit.Lock, FALSE);

    if (NT_SUCCESS(s)) {
        (void)SunxiGpuSubmitFlushMmu(gpu);
    }
    return s;
}

VOID SunxiGpuSubmitMarkMmuDirty(SUNXI_GPU_BACKEND *gpu, ULONG cacheFlags)
{
    if (!gpu || !gpu->Submit.Initialized || cacheFlags == 0u) return;
    InterlockedOr(&gpu->Submit.PendingMmuFlushFlags, static_cast<LONG>(cacheFlags));
}

NTSTATUS SunxiGpuSubmitFlushMmu(SUNXI_GPU_BACKEND *gpu, bool wait)
{
    if (!gpu || !gpu->Submit.Initialized) return STATUS_INVALID_PARAMETER;
    if (!IsFwReady(gpu)) return STATUS_SUCCESS;

    /*
     * expej serialize-mmu-flush.patch:
     * Hold MmuFlushLock from reading PendingMmuFlushFlags until KCCB_CMD_MMUCACHE
     * completes so no concurrent submitter can overtake an in-flight TLB flush.
     */
    KeWaitForSingleObject(&gpu->Submit.MmuFlushLock, Executive, KernelMode, FALSE, nullptr);

    const ULONG flags = static_cast<ULONG>(
        InterlockedExchange(&gpu->Submit.PendingMmuFlushFlags, 0));
    if (flags == 0u) {
        KeReleaseMutex(&gpu->Submit.MmuFlushLock, FALSE);
        return STATUS_SUCCESS;
    }

    PVR_FWIF_KCCB_CMD cmd = {};
    if (!PvrFwKccbBuildMmuCache(&cmd, sizeof(cmd), flags, gpu->FwRt.MmuCacheSync.FwAddr, 0u)) {
        KeReleaseMutex(&gpu->Submit.MmuFlushLock, FALSE);
        return STATUS_INTERNAL_ERROR;
    }

    ULONG slot = 0u, rtn = 0u;
    KeWaitForSingleObject(&gpu->SubmitLock, Executive, KernelMode, FALSE, nullptr);
    NTSTATUS s = SunxiGpuFwSendKccbCmd(
        &gpu->FwRt, gpu->RegBase, gpu->RegLength, &gpu->PowerClient.Revoked,
        &cmd, sizeof(cmd), kKccbWaitTimeoutMs, wait ? SunxiKccbWaitRtnSlot : SunxiKccbWaitNone, &slot, &rtn);
    KeReleaseMutex(&gpu->SubmitLock, FALSE);

    if (!NT_SUCCESS(s)) {
        /* Restore dirty flags so a subsequent call retries. */
        InterlockedOr(&gpu->Submit.PendingMmuFlushFlags, static_cast<LONG>(flags));
    }

    KeReleaseMutex(&gpu->Submit.MmuFlushLock, FALSE);

    const auto *kctrl = reinterpret_cast<volatile const PVR_CCB_CTRL *>(gpu->FwRt.KccbCtrl.Cpu);
    const ULONG kRoff = kctrl->read_offset;
    const ULONG kWoff = kctrl->write_offset;
    const auto *osdata = reinterpret_cast<volatile const PVR_FWIF_OSDATA *>(gpu->FwRt.OsData.Cpu);
    const ULONG cmdsExec = osdata->kccb_cmds_executed;
    const auto *rtnArr = reinterpret_cast<volatile const ULONG *>(gpu->FwRt.KccbRtn.Cpu);
    const ULONG rtn0 = rtnArr[0];
    const ULONG rtn1 = rtnArr[1];
    const ULONG rtn2 = rtnArr[2];
    const ULONG mmuSyncVal = *reinterpret_cast<volatile const ULONG *>(gpu->FwRt.MmuCacheSync.Cpu);

    TraceLoggingWrite(SunxiTrace, "GpuSubmit",
        TraceLoggingString("MmuFlush", "Step"),
        TraceLoggingHexUInt32(flags, "CacheFlags"),
        TraceLoggingUInt32(slot, "Slot"),
        TraceLoggingHexUInt32(rtn, "RtnVal"),
        TraceLoggingUInt32(kRoff, "KccbReadOff"),
        TraceLoggingUInt32(kWoff, "KccbWriteOff"),
        TraceLoggingUInt32(cmdsExec, "KccbCmdsExecuted"),
        TraceLoggingHexUInt32(rtn0, "Rtn0"),
        TraceLoggingHexUInt32(rtn1, "Rtn1"),
        TraceLoggingHexUInt32(rtn2, "Rtn2"),
        TraceLoggingHexUInt32(mmuSyncVal, "MmuSyncVal"),
        TraceLoggingNTStatus(s, "Status"));
    return s;
}

NTSTATUS SunxiGpuSubmitJob(
    SUNXI_GPU_BACKEND *gpu,
    const SUNXI_GPU_ESC_SUBMIT *req,
    const uint64_t *extraWaits,
    ULONG extraWaitCount,
    const UCHAR *cmdPayload,
    ULONG cmdBytes,
    const UCHAR *fragPayload,
    ULONG fragBytes,
    ULONGLONG *outSignalFence)
{
    return SunxiGpuSubmitJobForPid(
        gpu, nullptr, req, extraWaits, extraWaitCount,
        cmdPayload, cmdBytes, fragPayload, fragBytes, outSignalFence);
}

NTSTATUS SunxiGpuSubmitJobForPid(
    SUNXI_GPU_BACKEND *gpu,
    HANDLE callerPid,
    const SUNXI_GPU_ESC_SUBMIT *req,
    const uint64_t *extraWaits,
    ULONG extraWaitCount,
    const UCHAR *cmdPayload,
    ULONG cmdBytes,
    const UCHAR *fragPayload,
    ULONG fragBytes,
    ULONGLONG *outSignalFence)
{
    if (!gpu || !req || !outSignalFence) return STATUS_INVALID_PARAMETER;
    if (extraWaitCount > SUNXI_GPU_SUBMIT_MAX_WAITS || (extraWaitCount && !extraWaits)) return STATUS_INVALID_PARAMETER;
    SunxiGpuPmScope pmScope(gpu);
    if (!NT_SUCCESS(pmScope.Status)) return pmScope.Status;
    if (!IsFwReady(gpu)) return STATUS_DEVICE_NOT_READY;
    /* One FENCE command for wait_fence and the wait list (header and UFOs). */
    const ULONG waitListBytes = extraWaitCount ? 48u + 8u * (extraWaitCount + 1u) : 0u;
    const LONGLONG tEntry = KeQueryPerformanceCounter(nullptr).QuadPart;

    /* Ensure FW fence UFO page is allocated. */
    if (!gpu->Submit.FencePage.Cpu) {
        NTSTATUS as = SunxiGpuSubmitAttachFw(gpu);
        if (!NT_SUCCESS(as)) return as;
    }

    /* Flush any pending MMU / FW-heap mappings before kicking GPU. Waited
     * for, as Linux pvr_mmu_flush_exec does (it always waits for the
     * MMUCACHE command, even from pvr_submit_jobs); only the kick itself
     * does not wait. */
    NTSTATUS fs = SunxiGpuSubmitFlushMmu(gpu);
    if (!NT_SUCCESS(fs)) return fs;
    const LONGLONG tFlushed = KeQueryPerformanceCounter(nullptr).QuadPart;
    LONGLONG tLocked = 0;

    auto *m = &gpu->Submit;
    const bool combined = ((req->flags & SUNXI_GPU_SUBMIT_FLAG_COMBINED_GEOM_FRAG) != 0u);
    const bool waitOnFrag = combined && ((req->flags & SUNXI_GPU_SUBMIT_FLAG_WAIT_ON_FRAG) != 0u);
    /* BATCH (validated by the escape): cmdBytes holds commands of req->frag_bytes each. */
    const ULONG batchCmdBytes = ((req->flags & SUNXI_GPU_SUBMIT_FLAG_BATCH) != 0u && !combined) ? req->frag_bytes : 0u;
    const ULONG batchHeaderBytes = batchCmdBytes ? (cmdBytes / batchCmdBytes) * 48u : 0u;
    const bool fragPrOnly = ((req->flags & SUNXI_GPU_SUBMIT_FLAG_FRAG_PR) != 0u);

    SUNXI_GPU_FW_CTX_OBJ *ctx = nullptr;
    SUNXI_GPU_FW_QUEUE *singleQ = nullptr;
    ULONG singleCccbType = 0u;
    ULONG hwrtCleanupFw = 0u;
    ULONG hwrtDataFw = 0u;
    SUNXI_GPU_FW_HWRT_OBJ *hwrtObj = nullptr;
    ULONG hwrtIdx = 0u;
    LONG resetGen = 0;
    const ULONGLONG busyStart = KeQueryInterruptTime();

    /*
     * This loop is left holding Submit.Lock with room for the job, or by a
     * return. "No room" means that a client CCB is full or that the next
     * one-shot checkpoint slot still belongs to a job in flight. That used to
     * fail the submit at once, and Mesa turns every failed submit into
     * VK_ERROR_DEVICE_LOST. Room comes back when the GPU catches up or, if it
     * is hung, when the watchdog hard-resets it, so wait for that (bounded).
     */
    for (;;) {
        const char *busyWhy = nullptr;
        KeWaitForSingleObject(&m->Lock, Executive, KernelMode, FALSE, nullptr);

        ctx = FindCtx(m, req->ctx_handle);
        if (!ctx) {
            KeReleaseMutex(&m->Lock, FALSE);
            return STATUS_NOT_FOUND;
        }
        if (!OwnedByCaller(ctx->OwnerPid, "context", ctx->CtxHandle, callerPid)) {
            KeReleaseMutex(&m->Lock, FALSE);
            return STATUS_ACCESS_DENIED;
        }
        if (ctx->Faulty) {
            /* Banned after repeated hard resets with its jobs in flight: the process gets DEVICE_LOST. */
            KeReleaseMutex(&m->Lock, FALSE);
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
        /* The commands below go into client CCBs that a hard reset rewinds. */
        resetGen = InterlockedCompareExchange(&m->ResetGen, 0, 0);

        hwrtCleanupFw = 0u;
        hwrtDataFw = 0u;
        hwrtObj = nullptr;
        if (req->hwrt_handle != 0u) {
            auto *hwrt = FindHwrt(m, req->hwrt_handle);
            if (!hwrt) {
                KeReleaseMutex(&m->Lock, FALSE);
                return STATUS_NOT_FOUND;
            }
            if (!OwnedByCaller(hwrt->OwnerPid, "HWRT", hwrt->Handle, callerPid)) {
                KeReleaseMutex(&m->Lock, FALSE);
                return STATUS_ACCESS_DENIED;
            }
            const ULONG idx = req->hwrt_index & 1u;
            hwrtObj = hwrt;
            hwrtIdx = idx;
            hwrtDataFw = hwrt->Data[idx].FwAddr;
            hwrtCleanupFw = hwrtDataFw + FIELD_OFFSET(PVR_FWIF_HWRTDATA, cleanup_state);
        }

        /* Validate CCCB capacity BEFORE allocating a fence sequence number. */
        singleQ = nullptr;
        singleCccbType = 0u;
        if (combined) {
            if (ctx->CtxType != 1u || !ctx->Primary.Active || !ctx->Secondary.Active) {
                KeReleaseMutex(&m->Lock, FALSE);
                return STATUS_INVALID_PARAMETER;
            }
            const ULONG geomNeed = cmdBytes + 200u + (waitOnFrag ? 0u : waitListBytes);
            const ULONG fragNeed = fragBytes + 200u + (waitOnFrag ? waitListBytes + 32u : 0u);
            if (!PvrCccbCmdSeqFits(&ctx->Primary.Writer, geomNeed) ||
                !PvrCccbCmdSeqFits(&ctx->Secondary.Writer, fragNeed)) {
                busyWhy = "client CCB full";
            }
        } else {
            singleQ = (req->dm == SunxiGpuDmFrag && ctx->CtxType == 1u) ? &ctx->Secondary : &ctx->Primary;
            singleCccbType = MapUapiDmToCccbCmd(req->dm, req->flags);
            if (!singleQ || !singleQ->Active || singleCccbType == 0u) {
                KeReleaseMutex(&m->Lock, FALSE);
                return STATUS_INVALID_PARAMETER;
            }
            if (!PvrCccbCmdSeqFits(&singleQ->Writer, cmdBytes + 160u + waitListBytes + batchHeaderBytes)) {
                busyWhy = "client CCB full";
            }
        }

        /* Ensure the next per-job one-shot UFO slot is free (never clobber an in-flight job). */
        if (!busyWhy) {
            const ULONGLONG candFence =
                static_cast<ULONGLONG>(ReadAcquire64(&gpu->NextFenceSeq)) + 1ULL;
            const ULONG candSlot = static_cast<ULONG>(candFence & (kSunxiGpuFenceSlotCount - 1u));
            (void)AdvanceCompletedFence(gpu);
            if (m->FenceSlotSeq[candSlot] != 0ULL && *FenceSlotPtr(m, candSlot) != PVR_SYNC_STATE_SIGNALED &&
                *FenceSlotPtr(m, candSlot) != PVR_SYNC_STATE_ERRORED) {
                busyWhy = "checkpoint slot in flight";
            }
        }

        if (!busyWhy) {
            tLocked = KeQueryPerformanceCounter(nullptr).QuadPart;
            break; /* Submit.Lock held */
        }

        KeReleaseMutex(&m->Lock, FALSE);
        const ULONGLONG waited = (KeQueryInterruptTime() - busyStart) / 10000ULL;
        if (waited >= kSubmitBusyWaitMs || !IsFwReady(gpu)) {
            SunxiGpuLog("SUNXI_KMD: SubmitJob BUSY (%s) ctx=%lu after %llu ms, fence next=%lld done=%lld\n",
                        busyWhy, req->ctx_handle, waited,
                        static_cast<LONGLONG>(gpu->NextFenceSeq), static_cast<LONGLONG>(gpu->CompletedFenceSeq));
            return STATUS_DEVICE_BUSY;
        }
        DelayMsShort(2u);
    }

    /* Check if wait_fence is still in-flight; only emit HW FENCE against its dedicated one-shot slot. */
    ULONG waitUfoFw = 0u;
    if (req->wait_fence != 0ULL && !IsFenceAlreadySignaled(gpu, req->wait_fence)) {
        const ULONG wslot = static_cast<ULONG>(req->wait_fence & (kSunxiGpuFenceSlotCount - 1u));
        if (FenceGeneration(m, wslot) == req->wait_fence) {
            waitUfoFw = FenceSlotFwAddr(m, wslot);
        }
    }

    /*
     * The wait list: fences of other firmware queues, which complete out of
     * order with this one. The user-mode driver used to wait on the CPU when
     * a job depended on more than one; now they become UFO checks in one
     * FENCE command, together with wait_fence.
     */
    uint32_t waitUfos[SUNXI_GPU_SUBMIT_MAX_WAITS + 1u];
    ULONG waitUfoCount = 0u;
    if (extraWaitCount) {
        if (waitUfoFw != 0u) waitUfos[waitUfoCount++] = waitUfoFw;
        for (ULONG i = 0u; i < extraWaitCount; ++i) {
            const ULONGLONG f = extraWaits[i];
            if (f == 0ULL || f == req->wait_fence || IsFenceAlreadySignaled(gpu, f)) continue;
            const ULONG fslot = static_cast<ULONG>(f & (kSunxiGpuFenceSlotCount - 1u));
            if (FenceGeneration(m, fslot) != f) continue;
            const ULONG ufo = FenceSlotFwAddr(m, fslot);
            bool dup = false;
            for (ULONG k = 0u; k < waitUfoCount; ++k) dup |= waitUfos[k] == ufo;
            if (!dup) waitUfos[waitUfoCount++] = ufo;
        }
        waitUfoFw = 0u;   /* emitted with the list below */
    }

    /*
     * A render job's geometry phase writes the parameter buffer of its HWRT
     * data, and its fragment phase reads it. The user-mode driver alternates
     * between the two HWRT data of a target and, like on Linux, leaves it to
     * the kernel driver to keep the third render off the first one's HWRT
     * data until that has been rasterised (the Linux driver has a reservation
     * object per HWRT data). Without it, three or more renders queued without
     * waiting in between hung the GPU: geometry N+2 ran while fragment N was
     * still pending on the same data (job stall, hard reset; g1-d3d-jobtime
     * "flush", 1.0.0.140).
     */
    ULONG rtWaitUfoFw = 0u;
    ULONGLONG rtWaitFence = 0ULL;
    if (combined && hwrtObj) {
        const ULONGLONG prev = hwrtObj->LastJobFence[hwrtIdx];
        if (prev != 0ULL && (waitOnFrag || prev != req->wait_fence) && !IsFenceAlreadySignaled(gpu, prev)) {
            const ULONG pslot = static_cast<ULONG>(prev & (kSunxiGpuFenceSlotCount - 1u));
            if (FenceGeneration(m, pslot) == prev) {
                rtWaitUfoFw = FenceSlotFwAddr(m, pslot);
                rtWaitFence = prev;
            }
        }
    }

    const ULONG jobRef = m->NextJobRef++;
    const ULONGLONG sigFence = static_cast<ULONGLONG>(InterlockedIncrement64(&gpu->NextFenceSeq));
    const ULONG sigSlot = static_cast<ULONG>(sigFence & (kSunxiGpuFenceSlotCount - 1u));
    const ULONG jobUfoFw = FenceSlotFwAddr(m, sigSlot);
    *FenceSlotPtr(m, sigSlot) = PVR_SYNC_STATE_ACTIVE;
    m->FenceSlotCtx[sigSlot] = req->ctx_handle;
    m->FenceSlotHwrt[sigSlot] = req->hwrt_handle;
    m->FenceSlotSubmitAt[sigSlot] = KeQueryPerformanceCounter(nullptr).QuadPart;
    m->FenceSlotDm[sigSlot] = static_cast<UCHAR>(req->dm < 6u ? req->dm : 0u);
    m->FenceSlotPid[sigSlot] = PsGetCurrentProcessId();
    PublishFenceSlot(m, sigSlot, sigFence);

    PVR_FWIF_KCCB_CMD kcmd = {};
    NTSTATUS s = STATUS_SUCCESS;

    if (combined) {
        const ULONG gfSlot = (m->GeomToFragSeq++) % kSunxiGpuGfSlotCount;
        const ULONG gfUfoFw = GfSlotFwAddr(m, gfSlot);
        *GfSlotPtr(m, gfSlot) = PVR_SYNC_STATE_ACTIVE;
        KeMemoryBarrier();

        if (!waitOnFrag) {
            if (waitUfoFw != 0u) {
                (void)PvrCccbAppendFence(&ctx->Primary.Writer, waitUfoFw, PVR_SYNC_STATE_SIGNALED, false);
            }
            if (waitUfoCount != 0u) {
                (void)PvrCccbAppendFences(&ctx->Primary.Writer, waitUfos, waitUfoCount, PVR_SYNC_STATE_SIGNALED, false);
            }
        }
        if (rtWaitUfoFw != 0u) {
            (void)PvrCccbAppendFence(&ctx->Primary.Writer, rtWaitUfoFw, PVR_SYNC_STATE_SIGNALED, false);
            const ULONG n = ++m->StatRtDataWaits;
            if (n <= 4u || (n % 4096u) == 0u) {
                SunxiGpuLog("SUNXI_GPU: job %llu waits for job %llu on HWRT %lu data %lu (%lu such waits)\n",
                            sigFence, rtWaitFence, req->hwrt_handle, hwrtIdx, n);
            }
        }
        if (hwrtObj) hwrtObj->LastJobFence[hwrtIdx] = sigFence;
        if (cmdBytes > 0u) {
            UCHAR patchedGeom[1024];
            const UCHAR *srcGeom = cmdPayload;
            if (hwrtDataFw != 0u && cmdBytes >= 8u && cmdBytes <= sizeof(patchedGeom)) {
                RtlCopyMemory(patchedGeom, cmdPayload, cmdBytes);
                *reinterpret_cast<ULONG *>(patchedGeom + 4u) = hwrtDataFw;
                srcGeom = patchedGeom;
            }
            (void)PvrCccbAppendCmd(&ctx->Primary.Writer, PVR_CCCB_CMD_GEOM, req->ext_job_ref, jobRef, srcGeom, cmdBytes);
        }
        (void)PvrCccbAppendUpdate(&ctx->Primary.Writer, gfUfoFw, PVR_SYNC_STATE_SIGNALED);
        const ULONG geomWoff = PvrCccbFinishSeq(&ctx->Primary.Writer);

        const ULONG fragCmdType = fragPrOnly ? PVR_CCCB_CMD_FRAG_PR : PVR_CCCB_CMD_FRAG;
        if (waitOnFrag && (waitUfoFw != 0u || waitUfoCount != 0u)) {
            uint32_t fragUfos[SUNXI_GPU_SUBMIT_MAX_WAITS + 2u];
            ULONG fragUfoCount = 0u;
            fragUfos[fragUfoCount++] = gfUfoFw;
            if (waitUfoFw != 0u) {
                fragUfos[fragUfoCount++] = waitUfoFw;
            }
            for (ULONG i = 0u; i < waitUfoCount; ++i) {
                fragUfos[fragUfoCount++] = waitUfos[i];
            }
            (void)PvrCccbAppendFences(&ctx->Secondary.Writer, fragUfos, fragUfoCount, PVR_SYNC_STATE_SIGNALED, false);
        } else {
            (void)PvrCccbAppendFence(&ctx->Secondary.Writer, gfUfoFw, PVR_SYNC_STATE_SIGNALED, false);
        }
        if (fragBytes > 0u) {
            UCHAR patchedFrag[1024];
            const UCHAR *srcFrag = fragPayload;
            if (hwrtDataFw != 0u && fragBytes >= 8u && fragBytes <= sizeof(patchedFrag)) {
                RtlCopyMemory(patchedFrag, fragPayload, fragBytes);
                *reinterpret_cast<ULONG *>(patchedFrag + 4u) = hwrtDataFw;
                srcFrag = patchedFrag;
            }
            (void)PvrCccbAppendCmd(&ctx->Secondary.Writer, fragCmdType, req->ext_job_ref, jobRef, srcFrag, fragBytes);
        }
        (void)PvrCccbAppendUpdate(&ctx->Secondary.Writer, jobUfoFw, PVR_SYNC_STATE_SIGNALED);
        const ULONG fragWoff = PvrCccbFinishSeq(&ctx->Secondary.Writer);

        KeMemoryBarrier();
        PvrFwKccbBuildCombinedGeomFragKick(
            &kcmd, sizeof(kcmd),
            ctx->CtxObj.FwAddr + ctx->Primary.CtxOffset, geomWoff, ctx->Primary.Writer.wrap_mask,
            ctx->CtxObj.FwAddr + ctx->Secondary.CtxOffset, fragWoff, ctx->Secondary.Writer.wrap_mask,
            hwrtCleanupFw, fragPrOnly);
    } else {
        if (waitUfoFw != 0u) {
            (void)PvrCccbAppendFence(&singleQ->Writer, waitUfoFw, PVR_SYNC_STATE_SIGNALED, fragPrOnly);
        }
        if (waitUfoCount != 0u) {
            (void)PvrCccbAppendFences(&singleQ->Writer, waitUfos, waitUfoCount, PVR_SYNC_STATE_SIGNALED, fragPrOnly);
        }
        if (batchCmdBytes != 0u) {
            /* One command after the other; the firmware runs a queue's commands in order. */
            for (ULONG off = 0u; off + batchCmdBytes <= cmdBytes; off += batchCmdBytes) {
                (void)PvrCccbAppendCmd(&singleQ->Writer, singleCccbType, req->ext_job_ref, jobRef,
                                       cmdPayload + off, batchCmdBytes);
            }
        } else if (cmdBytes > 0u) {
            UCHAR patchedCmd[1024];
            const UCHAR *srcCmd = cmdPayload;
            if (hwrtDataFw != 0u &&
                (singleCccbType == PVR_CCCB_CMD_GEOM || singleCccbType == PVR_CCCB_CMD_FRAG || singleCccbType == PVR_CCCB_CMD_FRAG_PR) &&
                cmdBytes >= 8u && cmdBytes <= sizeof(patchedCmd)) {
                RtlCopyMemory(patchedCmd, cmdPayload, cmdBytes);
                *reinterpret_cast<ULONG *>(patchedCmd + 4u) = hwrtDataFw;
                srcCmd = patchedCmd;
            }
            (void)PvrCccbAppendCmd(&singleQ->Writer, singleCccbType, req->ext_job_ref, jobRef, srcCmd, cmdBytes);
        } else {
            (void)PvrCccbAppendCmd(&singleQ->Writer, PVR_CCCB_CMD_NULL, req->ext_job_ref, jobRef, nullptr, 0u);
        }
        (void)PvrCccbAppendUpdate(&singleQ->Writer, jobUfoFw, PVR_SYNC_STATE_SIGNALED);
        const ULONG woff = PvrCccbFinishSeq(&singleQ->Writer);

        KeMemoryBarrier();
        /* expej hwrt-cleanup-accounting.patch: omit HWRT cleanup-ctl on standalone FRAG_PR. */
        const ULONG kickCleanup = (singleCccbType == PVR_CCCB_CMD_FRAG_PR) ? 0u : hwrtCleanupFw;
        PvrFwKccbBuildKick(
            &kcmd, sizeof(kcmd),
            ctx->CtxObj.FwAddr + singleQ->CtxOffset, woff, singleQ->Writer.wrap_mask, kickCleanup);
    }

    const LONGLONG tBuilt = KeQueryPerformanceCounter(nullptr).QuadPart;
    KeReleaseMutex(&m->Lock, FALSE);

    ULONG kslot = 0u, rtn = 0u;
    /* Time spent waiting for the kick lock and for the firmware to take the kick (ETW). */
    LARGE_INTEGER qpf;
    const LONGLONG tLock = KeQueryPerformanceCounter(&qpf).QuadPart;
    KeWaitForSingleObject(&gpu->SubmitLock, Executive, KernelMode, FALSE, nullptr);
    const LONGLONG tKick = KeQueryPerformanceCounter(nullptr).QuadPart;
    if (InterlockedCompareExchange(&m->ResetGen, 0, 0) != resetGen) {
        /*
         * A hard reset ran between building the commands and this kick: the
         * client CCBs were rewound and this job's checkpoint was completed as
         * dropped with the rest of the work in flight. Do not kick stale
         * offsets; the caller gets the (already signalled) fence like every
         * other job that was lost in the reset.
         */
        KeReleaseMutex(&gpu->SubmitLock, FALSE);
        *outSignalFence = sigFence;
        SunxiGpuLog("SUNXI_GPU: submit ctx=%lu fence=%llu dropped by a concurrent hard reset\n",
                    req->ctx_handle, sigFence);
        return STATUS_SUCCESS;
    }
    s = SunxiGpuFwSendKccbCmd(
        &gpu->FwRt, gpu->RegBase, gpu->RegLength, &gpu->PowerClient.Revoked,
        &kcmd, sizeof(kcmd), kKccbWaitTimeoutMs,
        /*
         * As the Linux pvr driver: ring the doorbell and return. Waiting for
         * the firmware to run the kick cost a firmware round trip per job,
         * and a whole 2 ms clock tick (with SubmitLock held) whenever the
         * firmware was busy past the 500 us spin: 240-430 us per submit on
         * average. Completion is tracked by the job's fence; a full KCCB
         * still waits for room in SunxiGpuFwSendKccbCmd.
         */
        g_SunxiGpuKickWaitExecuted ? SunxiKccbWaitExecuted : SunxiKccbWaitNone, &kslot, &rtn);
    const LONGLONG tDone = KeQueryPerformanceCounter(nullptr).QuadPart;
    KeReleaseMutex(&gpu->SubmitLock, FALSE);
    InterlockedIncrement64(&m->StatSubN);
    InterlockedAdd64(&m->StatSubBytes, static_cast<LONG64>(cmdBytes) + fragBytes);
    InterlockedAdd64(&m->StatSubFlushQpc, tFlushed - tEntry);
    InterlockedAdd64(&m->StatSubLockQpc, tLocked - tFlushed);
    InterlockedAdd64(&m->StatSubBuildQpc, tBuilt - tLocked);
    InterlockedAdd64(&m->StatSubKickQpc, tDone - tBuilt);
    InterlockedAdd64(&m->StatSubTotalQpc, KeQueryPerformanceCounter(nullptr).QuadPart - tEntry);
    const ULONG lockUs = static_cast<ULONG>(((tKick - tLock) * 1000000LL) / qpf.QuadPart);
    const ULONG kickUs = static_cast<ULONG>(((tDone - tKick) * 1000000LL) / qpf.QuadPart);

    if (NT_SUCCESS(s)) {
        *outSignalFence = sigFence;
    } else {
        /* Never stall CompletedFenceSeq if the KCCB kick itself failed. */
        *FenceSlotPtr(m, sigSlot) = PVR_SYNC_STATE_SIGNALED;
        KeMemoryBarrier();
        SunxiGpuSubmitWakeFenceWaiters(gpu, false);
        SunxiGpuLog(
            "SUNXI_KMD: SubmitJob KCCB FAILED st=0x%08lx ctx=%lu dm=%lu sig=%llu kslot=%lu rtn=0x%lx\n",
            static_cast<ULONG>(s), req->ctx_handle, req->dm, sigFence, kslot, rtn);
    }

    TraceLoggingWrite(SunxiTrace, "GpuSubmit",
        TraceLoggingString(combined ? "CombinedKick" : "Kick", "Step"),
        TraceLoggingUInt32(req->ctx_handle, "CtxHandle"),
        TraceLoggingUInt32(req->dm, "Dm"),
        TraceLoggingUInt32(cmdBytes, "CmdBytes"),
        TraceLoggingUInt32(fragBytes, "FragBytes"),
        TraceLoggingUInt64(sigFence, "SignalFence"),
        TraceLoggingUInt32(kslot, "KccbSlot"),
        TraceLoggingHexUInt32(rtn, "KccbRtn"),
        TraceLoggingUInt32(lockUs, "LockUs"),
        TraceLoggingUInt32(kickUs, "KickUs"),
        TraceLoggingNTStatus(s, "Status"));
    return s;
}

ULONGLONG SunxiGpuSubmitPollFence(SUNXI_GPU_BACKEND *gpu)
{
    if (!gpu || !gpu->Submit.Initialized) return 0ULL;
    return AdvanceCompletedFence(gpu);
}

VOID SunxiGpuSubmitQueryFence(
    SUNXI_GPU_BACKEND *gpu,
    ULONGLONG fenceSeq,
    ULONGLONG *outCompleted,
    BOOLEAN *outSignaled)
{
    if (!gpu || !gpu->Submit.Initialized) {
        if (outCompleted) *outCompleted = 0ULL;
        if (outSignaled) *outSignaled = FALSE;
        return;
    }
    const ULONGLONG done = AdvanceCompletedFence(gpu);
    BOOLEAN sig = (fenceSeq == 0ULL || fenceSeq <= done) ? TRUE : FALSE;
    if (!sig && gpu->Submit.FencePage.Cpu) {
        const ULONG slot = static_cast<ULONG>(fenceSeq & (kSunxiGpuFenceSlotCount - 1u));
        ULONG value;
        if (ReadFenceSlot(&gpu->Submit, slot, fenceSeq, &value) && value == PVR_SYNC_STATE_SIGNALED) {
            sig = TRUE;
        }
    }
    if (outCompleted) *outCompleted = done;
    if (outSignaled) *outSignaled = sig;
}

VOID SunxiGpuSubmitWakeFenceWaiters(SUNXI_GPU_BACKEND *gpu, bool all)
{
    if (!gpu || !gpu->Submit.Initialized) return;
    auto *m = &gpu->Submit;
    const ULONGLONG done = AdvanceCompletedFence(gpu);

    KIRQL irql;
    KeAcquireSpinLock(&m->FenceWaitLock, &irql);
    for (LIST_ENTRY *e = m->FenceWaiters.Flink; e != &m->FenceWaiters; e = e->Flink) {
        auto *w = CONTAINING_RECORD(e, FENCE_WAITER, Link);
        if (all || FenceDone(m, done, w->Seq)) {
            KeSetEvent(&w->Event, IO_NO_INCREMENT, FALSE);
        }
    }
    KeReleaseSpinLock(&m->FenceWaitLock, irql);
}

VOID SunxiGpuSubmitWaitFence(
    SUNXI_GPU_BACKEND *gpu,
    ULONGLONG fenceSeq,
    ULONG timeoutMs,
    ULONGLONG *outCompleted,
    BOOLEAN *outSignaled)
{
    ULONGLONG done = 0ULL;
    BOOLEAN sig = FALSE;
    SunxiGpuSubmitQueryFence(gpu, fenceSeq, &done, &sig);
    if (outCompleted) *outCompleted = done;
    if (outSignaled) *outSignaled = sig;
    if (sig || timeoutMs == 0u || !gpu || !gpu->Submit.Initialized) return;
    /* A hard reset waits for the escapes to leave: do not sleep through one. */
    if (!IsFwReady(gpu) || InterlockedCompareExchange(&gpu->Recovering, 0, 0) != 0) return;
    if (timeoutMs > SUNXI_GPU_FENCE_WAIT_MAX_MS) timeoutMs = SUNXI_GPU_FENCE_WAIT_MAX_MS;

    auto *m = &gpu->Submit;

    /*
     * Bounded read-only single-slot spin (up to 200 us) before sleeping on
     * KEVENT: polls only this fence's checkpoint slot and CompletedFenceSeq
     * with pure read-only acquire loads (zero exclusive atomics or barriers
     * bouncing cache lines against SubmitJob/ISR), avoiding thread sleep +
     * DPC wakeup latency on short renders without heating CPU cores.
     */
    if (m->FencePage.Cpu && timeoutMs > 0u) {
        const ULONG waitSlot = static_cast<ULONG>(fenceSeq & (kSunxiGpuFenceSlotCount - 1u));
        const volatile ULONG *slotPtr = FenceSlotPtr(m, waitSlot);
        LARGE_INTEGER qpf = {};
        const LONGLONG tStart = KeQueryPerformanceCounter(&qpf).QuadPart;
        const LONGLONG spinTicks = (qpf.QuadPart > 0) ? (qpf.QuadPart * 200LL) / 1000000LL : 0LL;
        while (spinTicks > 0LL) {
            const ULONGLONG curDone = static_cast<ULONGLONG>(ReadAcquire64(&gpu->CompletedFenceSeq));
            const ULONG v = ReadULongAcquire(slotPtr);
            if (fenceSeq <= curDone ||
                (FenceGeneration(m, waitSlot) == fenceSeq &&
                 (v == PVR_SYNC_STATE_SIGNALED || v == PVR_SYNC_STATE_ERRORED))) {
                done = AdvanceCompletedFence(gpu);
                if (outCompleted) *outCompleted = done;
                if (outSignaled) *outSignaled = TRUE;
                return;
            }
            if (!IsFwReady(gpu) || ReadAcquire(&gpu->Recovering) != 0) {
                done = static_cast<ULONGLONG>(ReadAcquire64(&gpu->CompletedFenceSeq));
                if (outCompleted) *outCompleted = done;
                if (outSignaled) *outSignaled = FALSE;
                return;
            }
            if ((KeQueryPerformanceCounter(nullptr).QuadPart - tStart) >= spinTicks) {
                break;
            }
            YieldProcessor();
            YieldProcessor();
            YieldProcessor();
            YieldProcessor();
        }
    }

    FENCE_WAITER w;
    w.Seq = fenceSeq;
    KeInitializeEvent(&w.Event, NotificationEvent, FALSE);

    KIRQL irql;
    KeAcquireSpinLock(&m->FenceWaitLock, &irql);
    InsertTailList(&m->FenceWaiters, &w.Link);
    KeReleaseSpinLock(&m->FenceWaitLock, irql);

    /*
     * Look again now that this thread is on the list: the fence may have
     * completed, and its interrupt been handled, or a hard reset or a device
     * stop may have woken everybody, just before.
     */
    NTSTATUS ws = STATUS_SUCCESS;
    if (!FenceDone(m, AdvanceCompletedFence(gpu), fenceSeq) && IsFwReady(gpu) &&
        InterlockedCompareExchange(&gpu->Recovering, 0, 0) == 0) {
        LARGE_INTEGER timeout;
        timeout.QuadPart = -10000LL * static_cast<LONGLONG>(timeoutMs);
        ws = KeWaitForSingleObject(&w.Event, Executive, KernelMode, FALSE, &timeout);
    }

    KeAcquireSpinLock(&m->FenceWaitLock, &irql);
    RemoveEntryList(&w.Link);
    KeReleaseSpinLock(&m->FenceWaitLock, irql);

    SunxiGpuSubmitQueryFence(gpu, fenceSeq, &done, &sig);
    if (outCompleted) *outCompleted = done;
    if (outSignaled) *outSignaled = sig;
    if (ws == STATUS_TIMEOUT && sig) {
        /* Completed, yet nothing woke this thread: no interrupt for the completion? */
        const LONG n = InterlockedIncrement(&m->FenceWaitMissed);
        if (n <= 8 || (n % 1024) == 0) {
            SunxiGpuLog("SUNXI_GPU: fence %llu completed without a wake-up (%ld so far)\n", fenceSeq, n);
        }
    }
}
