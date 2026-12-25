/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "gpu_backend_internal.hxx"

namespace sunxi_gpu_backend {

/*
 * GPU DVFS governor. Every kGovSampleMs it samples whether a job is in
 * flight (submitted fence not yet completed); every kGovWindowSamples it
 * turns that into a busy share and picks a level:
 *  - busy >= kGovUpPct: the top level at once (sunxi_pep caps it to what the
 *    GPU rail grants and raises the rail; the next window asks again);
 *  - busy < kGovDownPct for kGovDownWindows windows: one level down;
 *  - nothing in flight for kGovIdleWindows windows: the lowest level.
 * A level change that moved the clock is told to the firmware under
 * SubmitLock, so no kick races the KCCB command.
 */
constexpr ULONG kGovSampleMs      = 10u;
constexpr ULONG kGovWindowSamples = 3u;     /* 30 ms windows for snappier ramp-up (#78) */
constexpr ULONG kGovUpPct         = 40u;
constexpr ULONG kGovDownPct       = 25u;
constexpr ULONG kGovDownWindows   = 12u;    /* 360 ms step-down hysteresis (reduces 30/60Hz ping-pong) */
constexpr ULONG kGovIdleWindows   = 35u;    /* 1050 ms idle drop to lowest level */
constexpr ULONGLONG kGovBurstJobs = 6ULL;   /* immediate burst ramp threshold (>= 600 jobs/s) */

/* Ask sunxi_pep for level; tell the firmware a changed clock. Returns the running level. */
static ULONG GovernorApply(SUNXI_GPU_BACKEND *gpu, ULONG level, ULONG busyPct)
{
    SUNXI_GPU_POWER_CLIENT *pc = &gpu->PowerClient;
    SUNXI_GPU_PERF_INFO info = {};
    ULONG hz = 0u;
    NTSTATUS fs = STATUS_SUCCESS;
    const ULONG oldHz = gpu->FwRt.CoreClockHz;

    KeWaitForSingleObject(&gpu->SubmitLock, Executive, KernelMode, FALSE, nullptr);
    NTSTATUS s = STATUS_DEVICE_NOT_READY;
    if (gpu->FwBooted && gpu->PowerLeaseHeld && InterlockedCompareExchange(&gpu->Recovering, 0, 0) == 0) {
        s = pc->SetPerformance(pc->Iface.Header.Context, gpu->Lease.LeaseToken, level, &hz);
        if (NT_SUCCESS(s) && hz != 0u && hz != oldHz) {
            gpu->Lease.CoreClockHz = hz;
            fs = SunxiGpuFwCoreClockChanged(&gpu->FwRt, gpu->RegBase, gpu->RegLength, &pc->Revoked, hz);
            gpu->DvfsChanges++;
        }
    }
    KeReleaseMutex(&gpu->SubmitLock, FALSE);

    (void)pc->QueryPerformance(pc->Iface.Header.Context, &info);
    if (hz != oldHz || !NT_SUCCESS(s) || !NT_SUCCESS(fs)) {
        TraceLoggingWrite(SunxiTrace, "GpuDvfsLevel",
            TraceLoggingUInt32(level, "WantLevel"),
            TraceLoggingUInt32(info.CurrentLevel, "Level"),
            TraceLoggingUInt32(info.GrantedLevel, "GrantedLevel"),
            TraceLoggingUInt32(busyPct, "BusyPct"),
            TraceLoggingUInt32(oldHz, "FromHz"),
            TraceLoggingUInt32(hz, "ToHz"),
            TraceLoggingNTStatus(s, "Status"),
            TraceLoggingNTStatus(fs, "FwStatus"),
            TraceLoggingUInt32(gpu->DvfsChanges, "Changes"));
    }
    return info.CurrentLevel;
}

static VOID GovernorThread(PVOID context)
{
    auto *gpu = static_cast<SUNXI_GPU_BACKEND *>(context);
    const ULONG top = gpu->Perf.LevelCount - 1u;
    LARGE_INTEGER period;
    period.QuadPart = -10000LL * static_cast<LONGLONG>(kGovSampleMs);
    ULONG want = top, running = gpu->Perf.CurrentLevel;
    ULONG samples = 0u, busy = 0u, consecBusy = 0u, low = 0u, idle = 0u;
    bool hadSubmitInWin = false;
    ULONGLONG lastFence = static_cast<ULONGLONG>(ReadAcquire64(&gpu->NextFenceSeq));
    /* Lowest level while there is work: the fastest at or below GpuDvfsFloorKhz. */
    ULONG floor = 0u;
    for (ULONG i = 0u; g_SunxiGpuDvfsFloorKhz != 0u && i <= top; ++i) {
        if (gpu->Perf.LevelKhz[i] <= g_SunxiGpuDvfsFloorKhz) floor = i;
    }

    bool wasSuspended = false;
    for (;;) {
        const NTSTATUS w = KeWaitForSingleObject(&gpu->GovStop, Executive, KernelMode, FALSE, &period);
        if (w != STATUS_TIMEOUT) break;
        if (!gpu->FwBooted || InterlockedCompareExchange(&gpu->PmHwOff, 0, 0) != 0 ||
            InterlockedCompareExchange(&gpu->Recovering, 0, 0) != 0) {
            samples = busy = consecBusy = 0u;
            hadSubmitInWin = false;
            wasSuspended = true;
            continue;
        }
        if (wasSuspended) {
            wasSuspended = false;
            lastFence = static_cast<ULONGLONG>(ReadAcquire64(&gpu->NextFenceSeq));
            SUNXI_GPU_PERF_INFO info = {};
            if (NT_SUCCESS(gpu->PowerClient.QueryPerformance(gpu->PowerClient.Iface.Header.Context, &info)) &&
                info.LevelCount > 0u) {
                running = info.CurrentLevel;
                want = running;
            }
        }
        const ULONGLONG done = SunxiGpuSubmitPollFence(gpu);
        const ULONGLONG next = static_cast<ULONGLONG>(ReadAcquire64(&gpu->NextFenceSeq));
        const ULONGLONG jobsInTick = (next >= lastFence) ? (next - lastFence) : 0ULL;
        const bool submitted = (jobsInTick != 0ULL);
        if (submitted) {
            lastFence = next;
            hadSubmitInWin = true;
        }
        /* Count a 10 ms tick as busy if work is in-flight OR a synchronous burst
         * (>= 4 jobs/10 ms = >= 400 jobs/s) completed between poll samples (#12/#78). */
        const bool tickBusy = (done < next || jobsInTick >= 4ULL);
        if (tickBusy) {
            ++busy;
            ++consecBusy;
        } else {
            consecBusy = 0u;
        }
        /* Immediate fast-boost on heavy burst (>= 6 jobs/10 ms) or 2 consecutive
         * busy ticks (20 ms), cutting cold-start ramp latency from 40+ ms to 10-20 ms (#78). */
        if ((jobsInTick >= kGovBurstJobs || consecBusy >= 2u) && running < top) {
            want = SunxiGpuThermalLimit(top, top);
            if (want != running) running = GovernorApply(gpu, want, 100u);
            idle = low = 0u;
        } else if ((done < next || submitted) && running < floor) {
            /* Immediate wakeup from idle clock (< floor) as soon as new work arrives,
             * instead of paying 30-100 ms of slow MIPS firmware ticks at 400 MHz. */
            want = SunxiGpuThermalLimit(floor, top);
            if (want != running) running = GovernorApply(gpu, want, 100u);
            idle = low = 0u;
        }
        if (++samples < kGovWindowSamples) continue;

        const ULONG pct = busy * 100u / samples;
        const bool activeWin = (pct != 0u) || hadSubmitInWin;
        samples = busy = 0u;
        hadSubmitInWin = false;
        if (pct >= kGovUpPct) {
            want = top;
            low = idle = 0u;
        } else {
            idle = !activeWin ? idle + 1u : 0u;
            low = pct < kGovDownPct ? low + 1u : 0u;
            if (idle >= kGovIdleWindows) {
                want = 0u;
            } else if (low >= kGovDownWindows && want > floor) {
                const ULONG base = running < want ? running : want;  /* from where it actually runs */
                want = base > floor + 1u ? base - 1u : floor;
                low = 0u;
            }
            /* Any work at all: not below the floor (the firmware runs at the core clock). */
            if (activeWin && want < floor) want = floor;
        }
        /* Also re-ask while a faster level waits for the rail. */
        want = SunxiGpuThermalLimit(want, top);   /* GPU channel above 90 C: cap (gpu_thermal.hxx) */
        if (want != running) running = GovernorApply(gpu, want, pct);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

VOID StartGovernor(SUNXI_GPU_BACKEND *gpu)
{
    if (!gpu || gpu->GovThread || !g_SunxiGpuDvfsGovernor) return;
    SUNXI_GPU_POWER_CLIENT *pc = &gpu->PowerClient;
    if (!pc->QueryPerformance || !pc->SetPerformance) return;
    RtlZeroMemory(&gpu->Perf, sizeof(gpu->Perf));
    if (!NT_SUCCESS(pc->QueryPerformance(pc->Iface.Header.Context, &gpu->Perf)) || gpu->Perf.LevelCount < 2u) {
        SunxiGpuLog("SUNXI_GPU: no GPU DVFS (%lu levels)\n", gpu->Perf.LevelCount);
        return;
    }
    KeClearEvent(&gpu->GovStop);
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, nullptr, OBJ_KERNEL_HANDLE, nullptr, nullptr);
    HANDLE h = nullptr;
    NTSTATUS s = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, &oa, nullptr, nullptr, GovernorThread, gpu);
    if (NT_SUCCESS(s)) {
        PVOID obj = nullptr;
        s = ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, &obj, nullptr);
        if (NT_SUCCESS(s)) {
            gpu->GovThread = obj;
        } else {
            KeSetEvent(&gpu->GovStop, IO_NO_INCREMENT, FALSE);
            ZwWaitForSingleObject(h, FALSE, nullptr);
        }
        ZwClose(h);
    }
    SunxiGpuLog("SUNXI_GPU: DVFS governor %s, %lu levels %lu..%lu kHz, level %lu\n",
                gpu->GovThread ? "started" : "NOT started", gpu->Perf.LevelCount,
                gpu->Perf.LevelKhz[0], gpu->Perf.LevelKhz[gpu->Perf.LevelCount - 1u], gpu->Perf.CurrentLevel);
}

VOID StopGovernor(SUNXI_GPU_BACKEND *gpu)
{
    if (!gpu || !gpu->GovThread) return;
    KeSetEvent(&gpu->GovStop, IO_NO_INCREMENT, FALSE);
    KeWaitForSingleObject(gpu->GovThread, Executive, KernelMode, FALSE, nullptr);
    ObDereferenceObject(gpu->GovThread);
    gpu->GovThread = nullptr;
    SunxiGpuThermalClose();  /* the governor thread was its only user */
}

static BOOLEAN NTAPI PmIsrBarrierCb(PVOID)
{
    return TRUE;
}

static bool PmCanSuspendNow(SUNXI_GPU_BACKEND *gpu)
{
    if (!gpu || !gpu->FwBooted || !gpu->PowerLeaseHeld) return false;
    if (InterlockedCompareExchange(&gpu->PmHwOff, 0, 0) != 0) return false;
    if (InterlockedCompareExchange(&gpu->PmUseRefs, 0, 0) != 0) return false;
    if (InterlockedCompareExchange(&gpu->Recovering, 0, 0) != 0) return false;
    if (InterlockedCompareExchange(&gpu->FlGrowPending, 0, 0) != 0) return false;
    if (InterlockedCompareExchange(&gpu->FlReconPending, 0, 0) != 0) return false;
    if (InterlockedCompareExchange(&gpu->ResetPending, 0, 0) != 0) return false;
    const ULONGLONG done = SunxiGpuSubmitPollFence(gpu);
    const ULONGLONG next = static_cast<ULONGLONG>(InterlockedCompareExchange64(&gpu->NextFenceSeq, 0, 0));
    if (done < next) return false;
    if (!SunxiGpuFwIsKccbIdle(&gpu->FwRt)) return false;
    return true;
}

/* Caller holds gpu->SubmitLock at PASSIVE_LEVEL. */
static NTSTATUS PmSuspendHwLocked(SUNXI_GPU_BACKEND *gpu, const char *why)
{
    if (!gpu || InterlockedCompareExchange(&gpu->PmHwOff, 0, 0) != 0) return STATUS_SUCCESS;
    if (!gpu->FwBooted || !gpu->PowerLeaseHeld) return STATUS_DEVICE_NOT_READY;

    LARGE_INTEGER qpf = {};
    const LONGLONG q0 = KeQueryPerformanceCounter(&qpf).QuadPart;
    NTSTATUS s = SunxiGpuFwForcedIdle(&gpu->FwRt, gpu->RegBase, gpu->RegLength, &gpu->PowerClient.Revoked, false);
    if (!NT_SUCCESS(s)) {
        ++gpu->PmFailCount;
        SunxiGpuLog("SUNXI_GPU: PM suspend (%s) FORCED_IDLE failed 0x%08lx\n", why, static_cast<ULONG>(s));
        return s;
    }

    s = SunxiGpuFwPowerOff(&gpu->FwRt, gpu->RegBase, gpu->RegLength, &gpu->PowerClient.Revoked);
    if (!NT_SUCCESS(s)) {
        (void)SunxiGpuFwForcedIdle(&gpu->FwRt, gpu->RegBase, gpu->RegLength, &gpu->PowerClient.Revoked, true);
        ++gpu->PmFailCount;
        SunxiGpuLog("SUNXI_GPU: PM suspend (%s) POW_OFF failed 0x%08lx\n", why, static_cast<ULONG>(s));
        return s;
    }

    s = SunxiGpuFwPowerStop(&gpu->FwRt, gpu->RegBase, gpu->RegLength, &gpu->Profile, &gpu->PowerClient.Revoked);
    if (!NT_SUCCESS(s)) {
        /* FW already accepted POW_OFF; fall back to soft-reset halt before releasing lease. */
        SunxiGpuFwHalt(&gpu->FwRt, gpu->RegBase, gpu->RegLength, &gpu->PowerClient.Revoked);
        ++gpu->PmFailCount;
        SunxiGpuLog("SUNXI_GPU: PM suspend (%s) PowerStop timeout 0x%08lx (halted)\n", why, static_cast<ULONG>(s));
    }

    /*
     * Block ISR MMIO accesses BEFORE releasing the PEP lease (clock/domain gate):
     * clear FwBooted + PowerLeaseHeld, set PmHwOff, and synchronize with the ISR.
     */
    gpu->PmLastCoreClockHz = gpu->Lease.CoreClockHz ? gpu->Lease.CoreClockHz : gpu->PmLastCoreClockHz;
    gpu->FwBooted = false;
    gpu->PowerLeaseHeld = false;
    InterlockedExchange(&gpu->PmHwOff, 1);
    KeMemoryBarrier();
    if (gpu->PmSyncExec && gpu->PmDxgHandle) {
        BOOLEAN dummy = FALSE;
        (void)gpu->PmSyncExec(gpu->PmDxgHandle, PmIsrBarrierCb, nullptr, 0u, &dummy);
    }

    SunxiGpuPowerClientRelease(&gpu->PowerClient);

    const LONGLONG q1 = KeQueryPerformanceCounter(nullptr).QuadPart;
    const ULONGLONG t1 = KeQueryInterruptTime();
    gpu->PmOffStartTime = t1;
    gpu->PmLastSuspendUs = (qpf.QuadPart > 0)
        ? static_cast<ULONG>((q1 - q0) * 1000000LL / qpf.QuadPart)
        : 0u;
    ++gpu->PmSuspendCount;

    if (gpu->PmSuspendCount <= 8u || (gpu->PmSuspendCount % 64u) == 0u) {
        SunxiGpuLog("SUNXI_GPU: PM suspend #%lu (%s) -> GPU_CORE OFF in %lu us\n",
                    gpu->PmSuspendCount, why, gpu->PmLastSuspendUs);
    }
    TraceLoggingWrite(SunxiTrace, "GpuRuntimePm",
        TraceLoggingString("Suspend", "Step"),
        TraceLoggingString(why, "Reason"),
        TraceLoggingUInt32(gpu->PmSuspendCount, "SuspendCount"),
        TraceLoggingUInt32(gpu->PmLastSuspendUs, "ElapsedUs"));
    return STATUS_SUCCESS;
}

/* Caller holds gpu->SubmitLock at PASSIVE_LEVEL. */
static NTSTATUS PmResumeHwLocked(SUNXI_GPU_BACKEND *gpu, const char *why)
{
    if (!gpu || InterlockedCompareExchange(&gpu->PmHwOff, 0, 0) == 0) return STATUS_SUCCESS;
    LARGE_INTEGER qpf = {};
    const LONGLONG q0 = KeQueryPerformanceCounter(&qpf).QuadPart;

    SUNXI_GPU_POWER_LEASE lease = {};
    NTSTATUS s = SunxiGpuPowerClientAcquire(&gpu->PowerClient, &lease);
    if (!NT_SUCCESS(s) || !gpu->PowerClient.LeaseHeld) {
        ++gpu->PmFailCount;
        SunxiGpuLog("SUNXI_GPU: PM resume (%s) AcquireLease failed 0x%08lx\n", why, static_cast<ULONG>(s));
        return NT_SUCCESS(s) ? STATUS_DEVICE_POWER_FAILURE : s;
    }

    gpu->Lease = lease;
    gpu->PmLastCoreClockHz = lease.CoreClockHz;
    gpu->PowerLeaseHeld = true;
    KeMemoryBarrier();

    s = SunxiGpuFwWarmStart(&gpu->FwRt, gpu->RegBase, gpu->RegLength, &gpu->Profile,
                            lease.CoreClockHz, &gpu->PowerClient.Revoked);
    if (!NT_SUCCESS(s) && gpu->FwImage && gpu->FwImageBytes > 0u) {
        SunxiGpuLog("SUNXI_GPU: PM resume (%s) WarmStart failed 0x%08lx; falling back to in-place reboot\n",
                    why, static_cast<ULONG>(s));
        ++gpu->PmFailCount;
        s = SunxiGpuFwReboot(&gpu->FwRt, gpu->RegBase, gpu->RegLength, gpu->RegPhysBase,
                             &gpu->Profile, gpu->FwImage, gpu->FwImageBytes, &gpu->PowerClient.Revoked);
    }

    if (!NT_SUCCESS(s)) {
        ++gpu->PmFailCount;
        SunxiGpuLog("SUNXI_GPU: PM resume (%s) FAILED 0x%08lx\n", why, static_cast<ULONG>(s));
        return s;
    }

    InterlockedExchange(&gpu->PmHwOff, 0);
    gpu->FwBooted = true;
    const LONGLONG q1 = KeQueryPerformanceCounter(nullptr).QuadPart;
    const ULONGLONG t1 = KeQueryInterruptTime();
    if (gpu->PmOffStartTime != 0ULL && t1 > gpu->PmOffStartTime) {
        gpu->PmTotalOffUs += (t1 - gpu->PmOffStartTime) / 10ULL;
    }
    gpu->PmOffStartTime = 0ULL;
    gpu->PmLastActivityTime = t1;
    gpu->PmLastResumeUs = (qpf.QuadPart > 0)
        ? static_cast<ULONG>((q1 - q0) * 1000000LL / qpf.QuadPart)
        : 0u;
    ++gpu->PmResumeCount;

    if (gpu->PmResumeCount <= 8u || (gpu->PmResumeCount % 64u) == 0u) {
        SunxiGpuLog("SUNXI_GPU: PM resume #%lu (%s) -> GPU_CORE ON in %lu us (%lu MHz)\n",
                    gpu->PmResumeCount, why, gpu->PmLastResumeUs, lease.CoreClockHz / 1000000u);
    }
    TraceLoggingWrite(SunxiTrace, "GpuRuntimePm",
        TraceLoggingString("Resume", "Step"),
        TraceLoggingString(why, "Reason"),
        TraceLoggingUInt32(gpu->PmResumeCount, "ResumeCount"),
        TraceLoggingUInt32(gpu->PmLastResumeUs, "ElapsedUs"),
        TraceLoggingUInt32(lease.CoreClockHz, "CoreClockHz"));
    return STATUS_SUCCESS;
}

static VOID PmWorkerThread(PVOID context)
{
    auto *gpu = static_cast<SUNXI_GPU_BACKEND *>(context);
    PVOID objs[2] = { &gpu->PmStopEvent, &gpu->PmWorkEvent };
    LARGE_INTEGER period;
    period.QuadPart = -10000LL * 50LL; /* 50 ms idle check cadence */

    for (;;) {
        const NTSTATUS w = KeWaitForMultipleObjects(2u, objs, WaitAny, Executive, KernelMode, FALSE, &period, nullptr);
        if (w == STATUS_WAIT_0) break;

        /* 1. Drain any pending PoFx F-state transition first. */
        for (;;) {
            KIRQL irql;
            bool hasWork = false;
            ULONG targetF = 0u;
            KeAcquireSpinLock(&gpu->PmLock, &irql);
            if (InterlockedCompareExchange(&gpu->PmTransitionPending, 0, 0) != 0) {
                hasWork = true;
                targetF = static_cast<ULONG>(InterlockedCompareExchange(&gpu->PmPendingFState, 0, 0));
                InterlockedExchange(&gpu->PmTransitionPending, 0);
            }
            KeReleaseSpinLock(&gpu->PmLock, irql);
            if (!hasWork) break;

            if (targetF != 0u) {
                /* F0 -> F1: power-gate GPU_CORE OFF if genuinely idle. */
                KeWaitForSingleObject(&gpu->SubmitLock, Executive, KernelMode, FALSE, nullptr);
                if (PmCanSuspendNow(gpu)) {
                    (void)PmSuspendHwLocked(gpu, "PoFx F1");
                }
                KeReleaseMutex(&gpu->SubmitLock, FALSE);

                KeAcquireSpinLock(&gpu->PmLock, &irql);
                InterlockedExchange(&gpu->PmCurrentFState, static_cast<LONG>(targetF));
                KeReleaseSpinLock(&gpu->PmLock, irql);

                if (gpu->PmCompleteFState && gpu->PmDxgHandle) {
                    gpu->PmCompleteFState(gpu->PmDxgHandle, 0u);
                }
            } else {
                /* F1 -> F0: power-gate GPU_CORE ON + warm-resume MIPS FW. */
                if (InterlockedCompareExchange(&gpu->PmHwOff, 0, 0) != 0) {
                    KeWaitForSingleObject(&gpu->SubmitLock, Executive, KernelMode, FALSE, nullptr);
                    (void)PmResumeHwLocked(gpu, "PoFx F0");
                    KeReleaseMutex(&gpu->SubmitLock, FALSE);
                }

                KeAcquireSpinLock(&gpu->PmLock, &irql);
                InterlockedExchange(&gpu->PmCurrentFState, 0);
                KeSetEvent(&gpu->PmAwakeEvent, IO_NO_INCREMENT, FALSE);
                KeReleaseSpinLock(&gpu->PmLock, irql);

                if (gpu->PmCompleteFState && gpu->PmDxgHandle) {
                    gpu->PmCompleteFState(gpu->PmDxgHandle, 0u);
                }
            }
        }

        /* 2. Drop PoFx active ref after g_SunxiGpuIdleSuspendMs of true GPU idleness. */
        if (InterlockedCompareExchange(&gpu->PmPoFxRegistered, 0, 0) != 0 &&
            InterlockedCompareExchange(&gpu->PmPoFxActive, 0, 0) != 0 &&
            InterlockedCompareExchange(&gpu->PmCurrentFState, 0, 0) == 0 &&
            PmCanSuspendNow(gpu)) {
            const ULONGLONG now = KeQueryInterruptTime();
            const ULONGLONG idleUs = (now > gpu->PmLastActivityTime) ? ((now - gpu->PmLastActivityTime) / 10ULL) : 0ULL;
            const ULONGLONG threshUs = static_cast<ULONGLONG>(g_SunxiGpuIdleSuspendMs ? g_SunxiGpuIdleSuspendMs : 50u) * 1000ULL;
            if (idleUs >= threshUs) {
                KIRQL irql;
                bool dropIdle = false;
                KeAcquireSpinLock(&gpu->PmLock, &irql);
                if (InterlockedCompareExchange(&gpu->PmPoFxActive, 0, 0) != 0 &&
                    InterlockedCompareExchange(&gpu->PmUseRefs, 0, 0) == 0 &&
                    InterlockedCompareExchange(&gpu->PmTransitionPending, 0, 0) == 0 &&
                    InterlockedCompareExchange(&gpu->PmCurrentFState, 0, 0) == 0 &&
                    static_cast<ULONGLONG>(InterlockedCompareExchange64(&gpu->CompletedFenceSeq, 0, 0)) >=
                    static_cast<ULONGLONG>(InterlockedCompareExchange64(&gpu->NextFenceSeq, 0, 0))) {
                    InterlockedExchange(&gpu->PmPoFxActive, 0);
                    dropIdle = true;
                }
                KeReleaseSpinLock(&gpu->PmLock, irql);
                if (dropIdle && gpu->PmSetIdle && gpu->PmDxgHandle) {
                    gpu->PmSetIdle(gpu->PmDxgHandle, 0u);
                }
            }
        }
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

} // namespace sunxi_gpu_backend

using namespace sunxi_gpu_backend;

VOID SunxiGpuPmBindAndStart(
    SUNXI_GPU_BACKEND *gpu,
    HANDLE dxgHandle,
    VOID (NTAPI *setActive)(HANDLE, ULONG),
    VOID (NTAPI *setIdle)(HANDLE, ULONG),
    VOID (NTAPI *completeFState)(HANDLE, ULONG),
    NTSTATUS (NTAPI *syncExec)(HANDLE, BOOLEAN (NTAPI *)(PVOID), PVOID, ULONG, PBOOLEAN))
{
    if (!gpu || !g_SunxiGpuRuntimePm || !gpu->Mapped || !gpu->FwBooted || !gpu->PowerClient.Bound) {
        return;
    }
    if (!dxgHandle || !setActive || !setIdle || !completeFState) {
        return;
    }

    gpu->PmDxgHandle = dxgHandle;
    gpu->PmSetActive = setActive;
    gpu->PmSetIdle = setIdle;
    gpu->PmCompleteFState = completeFState;
    gpu->PmSyncExec = syncExec;
    gpu->PmLastCoreClockHz = gpu->Lease.CoreClockHz;
    gpu->PmLastActivityTime = KeQueryInterruptTime();
    InterlockedExchange(&gpu->PmCurrentFState, 0);
    InterlockedExchange(&gpu->PmPendingFState, 0);
    InterlockedExchange(&gpu->PmTransitionPending, 0);
    InterlockedExchange(&gpu->PmHwOff, 0);
    InterlockedExchange(&gpu->PmPoFxActive, 0);
    InterlockedExchange(&gpu->PmUseRefs, 0);
    KeSetEvent(&gpu->PmAwakeEvent, IO_NO_INCREMENT, FALSE);
    KeClearEvent(&gpu->PmStopEvent);

    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, nullptr, OBJ_KERNEL_HANDLE, nullptr, nullptr);
    HANDLE h = nullptr;
    NTSTATUS s = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, &oa, nullptr, nullptr, PmWorkerThread, gpu);
    if (NT_SUCCESS(s)) {
        PVOID obj = nullptr;
        s = ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, &obj, nullptr);
        if (NT_SUCCESS(s)) {
            gpu->PmThread = obj;
            gpu->PmEnabled = true;
        } else {
            KeSetEvent(&gpu->PmStopEvent, IO_NO_INCREMENT, FALSE);
            ZwWaitForSingleObject(h, FALSE, nullptr);
        }
        ZwClose(h);
    }

    SunxiGpuLog("SUNXI_GPU: Runtime PM %s (idle=%lu ms, st=0x%08lx)\n",
                gpu->PmEnabled ? "enabled" : "NOT enabled", g_SunxiGpuIdleSuspendMs, static_cast<ULONG>(s));
}

VOID SunxiGpuPmStop(SUNXI_GPU_BACKEND *gpu)
{
    if (!gpu) return;
    const bool registered = InterlockedExchange(&gpu->PmPoFxRegistered, 0) != 0;
    gpu->PmEnabled = false;
    KeSetEvent(&gpu->PmAwakeEvent, IO_NO_INCREMENT, FALSE);
    if (gpu->PmThread) {
        KeSetEvent(&gpu->PmStopEvent, IO_NO_INCREMENT, FALSE);
        KeWaitForSingleObject(gpu->PmThread, Executive, KernelMode, FALSE, nullptr);
        ObDereferenceObject(gpu->PmThread);
        gpu->PmThread = nullptr;
    }
    /* Complete any straggling pending transition cleanly before teardown. */
    if (InterlockedExchange(&gpu->PmTransitionPending, 0) != 0 && registered && gpu->PmCompleteFState &&
        gpu->PmDxgHandle) {
        gpu->PmCompleteFState(gpu->PmDxgHandle, 0u);
    }
    /*
     * Only forget a held PoFx active ref, never hand it back here: by
     * DxgkDdiStopDevice dxgkrnl has stopped the adapter's power components,
     * and DxgkCbSetPowerComponentIdle then bugchecks 0x113 (0x17), seen when
     * the driver was updated while the desktop kept the GPU active.
     */
    InterlockedExchange(&gpu->PmPoFxActive, 0);
    gpu->PmDxgHandle = nullptr;
    gpu->PmSetActive = nullptr;
    gpu->PmSetIdle = nullptr;
    gpu->PmCompleteFState = nullptr;
    gpu->PmSyncExec = nullptr;
}

VOID SunxiGpuPmSetPoFxRegistered(SUNXI_GPU_BACKEND *gpu, bool registered)
{
    if (!gpu) return;
    if (registered) {
        gpu->PmLastActivityTime = KeQueryInterruptTime();
        InterlockedExchange(&gpu->PmPoFxRegistered, 1);
        SunxiGpuLog("SUNXI_GPU: PoFx device handle registered (Runtime PM active)\n");
    } else {
        /* The active ref went with the registration: no idle call for it. */
        KIRQL irql;
        KeAcquireSpinLock(&gpu->PmLock, &irql);
        InterlockedExchange(&gpu->PmPoFxRegistered, 0);
        InterlockedExchange(&gpu->PmPoFxActive, 0);
        KeReleaseSpinLock(&gpu->PmLock, irql);
        KeSetEvent(&gpu->PmAwakeEvent, IO_NO_INCREMENT, FALSE);
    }
}

NTSTATUS SunxiGpuPmOnSetFState(SUNXI_GPU_BACKEND *gpu, ULONG fState)
{
    if (!gpu || !gpu->PmEnabled || !gpu->PmThread) {
        /* If PM worker isn't running, complete synchronously so PoFx never stalls. */
        if (gpu && gpu->PmCompleteFState && gpu->PmDxgHandle) {
            gpu->PmCompleteFState(gpu->PmDxgHandle, 0u);
        }
        return STATUS_SUCCESS;
    }

    KIRQL irql;
    KeAcquireSpinLock(&gpu->PmLock, &irql);
    if (fState != 0u) {
        KeClearEvent(&gpu->PmAwakeEvent);
    }
    InterlockedExchange(&gpu->PmPendingFState, static_cast<LONG>(fState));
    InterlockedExchange(&gpu->PmTransitionPending, 1);
    KeReleaseSpinLock(&gpu->PmLock, irql);

    KeSetEvent(&gpu->PmWorkEvent, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuPmGet(SUNXI_GPU_BACKEND *gpu)
{
    if (!gpu || !gpu->PmEnabled) return STATUS_SUCCESS;

    KIRQL irql;
    bool needActivate = false;
    KeAcquireSpinLock(&gpu->PmLock, &irql);
    InterlockedIncrement(&gpu->PmUseRefs);
    if (InterlockedCompareExchange(&gpu->PmPoFxRegistered, 0, 0) != 0 &&
        InterlockedCompareExchange(&gpu->PmPoFxActive, 1, 0) == 0) {
        needActivate = true;
    }
    KeReleaseSpinLock(&gpu->PmLock, irql);

    if (needActivate && gpu->PmSetActive && gpu->PmDxgHandle) {
        gpu->PmSetActive(gpu->PmDxgHandle, 0u);
    }

    /* Wait until F0 transition finishes and GPU_CORE + MIPS FW are awake. */
    KeWaitForSingleObject(&gpu->PmAwakeEvent, Executive, KernelMode, FALSE, nullptr);

    /*
     * Belt-and-suspenders: if PmHwOff is still set (e.g. PoFx wasn't registered yet
     * or D3 left HW off), wake directly under SubmitLock.
     */
    if (InterlockedCompareExchange(&gpu->PmHwOff, 0, 0) != 0) {
        KeWaitForSingleObject(&gpu->SubmitLock, Executive, KernelMode, FALSE, nullptr);
        NTSTATUS rs = PmResumeHwLocked(gpu, "DirectWake");
        KeReleaseMutex(&gpu->SubmitLock, FALSE);
        if (!NT_SUCCESS(rs)) {
            SunxiGpuPmPut(gpu);
            return rs;
        }
    }

    gpu->PmLastActivityTime = KeQueryInterruptTime();
    return STATUS_SUCCESS;
}

VOID SunxiGpuPmPut(SUNXI_GPU_BACKEND *gpu)
{
    if (!gpu || !gpu->PmEnabled) return;
    gpu->PmLastActivityTime = KeQueryInterruptTime();
    InterlockedDecrement(&gpu->PmUseRefs);
}

VOID SunxiGpuPmNoteActivity(SUNXI_GPU_BACKEND *gpu)
{
    if (!gpu) return;
    gpu->PmLastActivityTime = KeQueryInterruptTime();
}

VOID SunxiGpuPmSuspendForD3(SUNXI_GPU_BACKEND *gpu)
{
    if (!gpu || !gpu->Mapped || !gpu->PowerClient.Bound) return;
    /* Give in-flight GPU work up to 500 ms to drain cleanly before D3 power-gate. */
    for (ULONG waited = 0u; waited < 500u; waited += 5u) {
        const ULONGLONG done = SunxiGpuSubmitPollFence(gpu);
        const ULONGLONG next = static_cast<ULONGLONG>(ReadAcquire64(&gpu->NextFenceSeq));
        if (done >= next && SunxiGpuFwIsKccbIdle(&gpu->FwRt)) break;
        LARGE_INTEGER d;
        d.QuadPart = -10000LL * 5LL;
        KeDelayExecutionThread(KernelMode, FALSE, &d);
    }

    KIRQL irql;
    KeAcquireSpinLock(&gpu->PmLock, &irql);
    KeClearEvent(&gpu->PmAwakeEvent);
    KeReleaseSpinLock(&gpu->PmLock, irql);

    KeWaitForSingleObject(&gpu->SubmitLock, Executive, KernelMode, FALSE, nullptr);
    if (gpu->FwBooted && gpu->PowerLeaseHeld && InterlockedCompareExchange(&gpu->PmHwOff, 0, 0) == 0) {
        (void)PmSuspendHwLocked(gpu, "D3");
    }
    KeReleaseMutex(&gpu->SubmitLock, FALSE);
}

VOID SunxiGpuPmResumeFromD3(SUNXI_GPU_BACKEND *gpu)
{
    if (!gpu || !gpu->Mapped || !gpu->PowerClient.Bound) return;
    KeWaitForSingleObject(&gpu->SubmitLock, Executive, KernelMode, FALSE, nullptr);
    if (InterlockedCompareExchange(&gpu->PmHwOff, 0, 0) != 0) {
        (void)PmResumeHwLocked(gpu, "D0");
    }
    KeReleaseMutex(&gpu->SubmitLock, FALSE);

    KIRQL irql;
    KeAcquireSpinLock(&gpu->PmLock, &irql);
    InterlockedExchange(&gpu->PmCurrentFState, 0);
    KeSetEvent(&gpu->PmAwakeEvent, IO_NO_INCREMENT, FALSE);
    KeReleaseSpinLock(&gpu->PmLock, irql);
}
