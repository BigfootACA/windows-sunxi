/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "gpu_backend_internal.hxx"

namespace sunxi_gpu_backend {

/* A733 PowerVR BXM-4-64 GPU MMIO window (sun60iw2p1.dtsi:4599-4605) */
constexpr LONGLONG kGpuBaseA733 = 0x01800000LL;
constexpr ULONG    kGpuMinLen   = 0x00080000u; /* 0x8FFFF in DT; allow >= 0x80000 */
constexpr ULONG    kCcbSlotsLog2 = 6u;         /* 64 slots * 64 bytes = 4 KiB */

/* GPU watchdog */
constexpr ULONG    kWatchdogPeriodMs      = 500u;  /* same period as Linux pvr_watchdog_worker */
constexpr ULONG    kReapPeriodTicks       = 4u;    /* exited processes are looked for every 2 s */
constexpr ULONG    kRecoverMaxFailStreak  = 3u;    /* failed hard resets in a row before giving up */
constexpr ULONG    kRecoverRetryMs        = 2000u; /* pause before retrying a failed hard reset */
constexpr ULONG    kJobStallDefaultMs     = 5000u; /* = Mesa's DEVICE_LOST wait (5 s); was 3000 until 1.0.0.180 */

/* The last kFwTraceDumpDwords of the firmware trace, oldest first, 16 a line. */
constexpr ULONG kFwTraceDumpDwords = 1024u;

static void DumpFwTrace(SUNXI_GPU_BACKEND *gpu)
{
    const auto *tb = reinterpret_cast<volatile const PVR_FWIF_TRACEBUF *>(gpu->FwRt.TraceBufCtrl.Cpu);
    const auto *buf = reinterpret_cast<volatile const ULONG *>(gpu->FwRt.TraceBuf0.Cpu);
    if (!tb || !buf || tb->log_type == 0u) return;
    const ULONG size = PVR_FWIF_TRACE_DEFAULT_DWORDS;
    const ULONG wp = tb->tracebuf[0].trace_pointer % size;
    ULONG idx = (wp + size - kFwTraceDumpDwords) % size;
    SunxiGpuLog("SUNXI_GPU[fwtrace]: log_type=0x%lx pointer=%lu dumping %lu dwords from %lu\n",
                static_cast<ULONG>(tb->log_type), wp, kFwTraceDumpDwords, idx);
    for (ULONG i = 0; i < kFwTraceDumpDwords; i += 16u) {
        ULONG d[16];
        for (ULONG k = 0; k < 16u; ++k) d[k] = buf[(idx + k) % size];
        SunxiGpuLog("SUNXI_GPU[fwtrace]: %05lu %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx "
                    "%08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx\n",
                    i, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], d[8], d[9], d[10], d[11], d[12], d[13],
                    d[14], d[15]);
        idx = (idx + 16u) % size;
    }
}

bool ReadCr32(const SUNXI_GPU_BACKEND *gpu, ULONG offset, ULONG *out)
{
    if (!IsLeaseValid(gpu) || !out) return false;
    if (!PvrRegOffsetFits(offset, 4u, gpu->RegLength)) return false;
    *out = READ_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(gpu->RegBase + offset));
    return true;
}

bool WriteCr32(const SUNXI_GPU_BACKEND *gpu, ULONG offset, ULONG val)
{
    if (!IsLeaseValid(gpu)) return false;
    if (!PvrRegOffsetFits(offset, 4u, gpu->RegLength)) return false;
    WRITE_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(gpu->RegBase + offset), val);
    return true;
}

bool ReadCr64(const SUNXI_GPU_BACKEND *gpu, ULONG offset, ULONGLONG *out)
{
    if (!IsLeaseValid(gpu) || !out) return false;
    if (!PvrRegOffsetFits(offset, 8u, gpu->RegLength)) return false;
    const ULONG lo = READ_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(gpu->RegBase + offset));
    const ULONG hi = READ_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(gpu->RegBase + offset + 4u));
    *out = static_cast<ULONGLONG>(lo) | (static_cast<ULONGLONG>(hi) << 32);
    return true;
}

static PVOID AllocUncached4k(SIZE_T bytes, PHYSICAL_ADDRESS *outPa)
{
    PHYSICAL_ADDRESS low = {}, high = {}, boundary = {};
    high.QuadPart = 0xFFFFFFFFFFLL;
    PVOID mem = MmAllocateContiguousMemorySpecifyCache(bytes, low, high, boundary, MmNonCached);
    if (!mem) return nullptr;
    PHYSICAL_ADDRESS pa = MmGetPhysicalAddress(mem);
    if (pa.QuadPart <= 0) {
        MmFreeContiguousMemory(mem);
        return nullptr;
    }
    RtlZeroMemory(mem, bytes);
    KeMemoryBarrier();
    if (outPa) *outPa = pa;
    return mem;
}

static NTSTATUS AllocCcbRings(SUNXI_GPU_BACKEND *gpu)
{
    const SIZE_T ringBytes = static_cast<SIZE_T>(1u << kCcbSlotsLog2) * PVR_CCB_CMD_SLOT_BYTES;
    PHYSICAL_ADDRESS kCtrlPa = {}, kRingPa = {}, fCtrlPa = {}, fRingPa = {};

    gpu->KccbCtrl = static_cast<PVR_CCB_CTRL *>(AllocUncached4k(PVR_MMU_PAGE_SIZE, &kCtrlPa));
    gpu->KccbRingBuf = static_cast<UCHAR *>(AllocUncached4k(ringBytes, &kRingPa));
    gpu->FwccbCtrl = static_cast<PVR_CCB_CTRL *>(AllocUncached4k(PVR_MMU_PAGE_SIZE, &fCtrlPa));
    gpu->FwccbRingBuf = static_cast<UCHAR *>(AllocUncached4k(ringBytes, &fRingPa));

    if (!gpu->KccbCtrl || !gpu->KccbRingBuf || !gpu->FwccbCtrl || !gpu->FwccbRingBuf) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (!PvrCcbInit(&gpu->Kccb, gpu->KccbCtrl, gpu->KccbRingBuf, kCcbSlotsLog2,
                    PVR_CCB_CMD_SLOT_BYTES, 0u, 0u) ||
        !PvrCcbInit(&gpu->Fwccb, gpu->FwccbCtrl, gpu->FwccbRingBuf, kCcbSlotsLog2,
                    PVR_CCB_CMD_SLOT_BYTES, 0u, 0u)) {
        return STATUS_INTERNAL_ERROR;
    }
    return STATUS_SUCCESS;
}

static VOID FreeCcbRings(SUNXI_GPU_BACKEND *gpu)
{
    if (gpu->KccbCtrl)    { MmFreeContiguousMemory(gpu->KccbCtrl);    gpu->KccbCtrl = nullptr; }
    if (gpu->KccbRingBuf) { MmFreeContiguousMemory(gpu->KccbRingBuf); gpu->KccbRingBuf = nullptr; }
    if (gpu->FwccbCtrl)   { MmFreeContiguousMemory(gpu->FwccbCtrl);   gpu->FwccbCtrl = nullptr; }
    if (gpu->FwccbRingBuf){ MmFreeContiguousMemory(gpu->FwccbRingBuf);gpu->FwccbRingBuf = nullptr; }
    RtlZeroMemory(&gpu->Kccb, sizeof(gpu->Kccb));
    RtlZeroMemory(&gpu->Fwccb, sizeof(gpu->Fwccb));
}

/*
 * GPU watchdog thread. Every kWatchdogPeriodMs it
 *  - answers firmware requests that the DPC deferred (free list
 *    reconstruction), so they no longer wait for some process to escape;
 *  - hard-resets the GPU when the oldest job in flight made no progress for
 *    g_SunxiGpuJobStallMs (the oldest job never waits on anything newer, so
 *    no progress means the firmware or the hardware is stuck);
 *  - pings the firmware when a KCCB command timed out, and hard-resets when
 *    the ping is not answered either (Linux: pvr_watchdog_kccb_stalled);
 *  - retries a failed hard reset, up to kRecoverMaxFailStreak times.
 */
/* The freelist grow requests the DPC queued (FlGrowIds), each answered once. */
VOID ServiceFlGrow(SUNXI_GPU_BACKEND *gpu)
{
    if (InterlockedExchange(&gpu->FlGrowPending, 0) == 0) return;
    for (ULONG i = 0; i < ARRAYSIZE(gpu->FlGrowIds); ++i) {
        const LONG id = InterlockedExchange(&gpu->FlGrowIds[i], 0);
        if (id != 0) (void)SunxiGpuSubmitGrowFreeList(gpu, static_cast<ULONG>(id));
    }
}

VOID ServiceFlRecon(SUNXI_GPU_BACKEND *gpu)
{
    if (InterlockedCompareExchange(&gpu->FlReconPending, 0, 1) != 1) return;
    ULONG ids[ARRAYSIZE(gpu->FlReconIds)];
    ULONG cnt = gpu->FlReconCount;
    if (cnt > ARRAYSIZE(ids)) cnt = ARRAYSIZE(ids);
    for (ULONG i = 0; i < cnt; ++i) ids[i] = gpu->FlReconIds[i];
    (void)SunxiGpuSubmitReconstructFreeLists(gpu, ids, cnt);
}

static VOID WatchdogThread(PVOID context)
{
    auto *gpu = static_cast<SUNXI_GPU_BACKEND *>(context);
    LARGE_INTEGER period;
    period.QuadPart = -10000LL * static_cast<LONGLONG>(kWatchdogPeriodMs);

    /*
     * The stall is measured in ticks of this thread, not in wall time: after
     * the board sat in the kernel debugger for minutes the clocks jump, but
     * this loop ran at most once, so a halt is never taken for a hung GPU.
     */
    ULONGLONG lastDone = SunxiGpuSubmitPollFence(gpu);
    ULONG stallTicks = 0u;
    ULONG reapTicks = 0u;
    LONG lastKccbTimeouts = InterlockedCompareExchange(&gpu->FwRt.KccbTimeouts, 0, 0);

    for (;;) {
        PVOID waitObjs[2] = { &gpu->WdStop, &gpu->WdKick };
        const NTSTATUS w = KeWaitForMultipleObjects(2, waitObjs, WaitAny, Executive, KernelMode, FALSE,
                                                    &period, nullptr);
        if (w == STATUS_WAIT_1) {
            /* A firmware request (FREELIST_GROW / FREELISTS_RECONSTRUCTION)
             * is waiting: answer it now. Not a watchdog tick: the stall
             * counting below stays in kWatchdogPeriodMs steps. */
            if (gpu->FwBooted) {
                ServiceFlGrow(gpu);
                ServiceFlRecon(gpu);
            }
            continue;
        }
        if (w != STATUS_TIMEOUT) break;

        const ULONGLONG now = KeQueryInterruptTime();
        const char *why = nullptr;

        if (!gpu->FwBooted) {
            /* Only a firmware that this thread failed to bring back is retried. */
            if (gpu->FwLost && !gpu->DeviceLost &&
                (now - gpu->LastRecoverTime) >= static_cast<ULONGLONG>(kRecoverRetryMs) * 10000ULL) {
                why = "retry";
            }
        } else {
            ServiceFlGrow(gpu);
            ServiceFlRecon(gpu);

            if (InterlockedExchange(&gpu->RecoverRequest, 0) != 0) {
                why = "debug request";
            }

            const ULONGLONG done = SunxiGpuSubmitPollFence(gpu);
            const ULONGLONG next =
                static_cast<ULONGLONG>(InterlockedCompareExchange64(&gpu->NextFenceSeq, 0, 0));
            /*
             * Give back what exited processes left behind. Until 1.0.0.153
             * this happened only when an allocation failed, so four dead
             * processes held 400 MiB while the system had 400 MiB left
             * (1080p desktop). Done while no job is in flight.
             */
            if (!why && done >= next && (++reapTicks % kReapPeriodTicks) == 0u) {
                /* First: a BO that was on screen when its owner exited is pinned until then. */
                SunxiGpuWddmScanoutSweep();
                // Adapter stop clears Accel before draining this worker.
                SunxiGpuAccelDiReap(gpu->Accel);
                const ULONG rSub = SunxiGpuSubmitReapDeadPids(gpu);
                const ULONG rMem = SunxiGpuMemReapDeadPids(&gpu->Mem);
                const ULONGLONG swept = SunxiGpuMemOrphanSweep();
                const ULONGLONG spares = SunxiGpuMemTrimSpares();
                if (spares != 0ULL) {
                    SunxiGpuLog("SUNXI_GPU: %llu KiB of contiguous spares went back unused\n", spares >> 10);
                }
                if (rSub != 0u || rMem != 0u || swept != 0ULL) {
                    SunxiGpuLog(
                        "SUNXI_GPU: exited processes: freed %lu firmware objects, %lu memory objects, %llu KiB of mapped BOs\n",
                        rSub, rMem, swept >> 10);
                }
            }

            if (done >= next || done != lastDone) {
                lastDone = done;
                stallTicks = 0u;
            } else {
                ++stallTicks;
                if (!why && g_SunxiGpuJobStallMs != 0u &&
                    stallTicks >= (g_SunxiGpuJobStallMs + kWatchdogPeriodMs - 1u) / kWatchdogPeriodMs) {
                    why = "job stall";
                }
            }

            if (!why && InterlockedCompareExchange(&gpu->FwRt.KccbTimeouts, 0, 0) != lastKccbTimeouts) {
                /* Some command was not executed in time: is the firmware alive at all? */
                ULONG slot = 0u, rtnVal = 0u;
                KeWaitForSingleObject(&gpu->SubmitLock, Executive, KernelMode, FALSE, nullptr);
                const NTSTATUS ps = SunxiGpuFwHealthCheckPing(
                    &gpu->FwRt, gpu->RegBase, gpu->RegLength, &gpu->PowerClient.Revoked, &slot, &rtnVal);
                KeReleaseMutex(&gpu->SubmitLock, FALSE);
                if (!NT_SUCCESS(ps) && ps != STATUS_DEVICE_NOT_READY) {
                    why = "firmware not responding";
                }
            }
        }

        if (why) {
            (void)SunxiGpuBackendRecover(gpu, why);
            lastDone = SunxiGpuSubmitPollFence(gpu);
            stallTicks = 0u;
        }
        lastKccbTimeouts = InterlockedCompareExchange(&gpu->FwRt.KccbTimeouts, 0, 0);
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID StartWatchdog(SUNXI_GPU_BACKEND *gpu)
{
    if (!gpu || gpu->WdThread) return;
    KeClearEvent(&gpu->WdStop);
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, nullptr, OBJ_KERNEL_HANDLE, nullptr, nullptr);
    HANDLE h = nullptr;
    NTSTATUS s = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, &oa, nullptr, nullptr, WatchdogThread, gpu);
    if (NT_SUCCESS(s)) {
        PVOID obj = nullptr;
        s = ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, &obj, nullptr);
        if (NT_SUCCESS(s)) {
            gpu->WdThread = obj;
        } else {
            /* Cannot wait for it later: stop it now and let it exit by itself. */
            KeSetEvent(&gpu->WdStop, IO_NO_INCREMENT, FALSE);
            ZwWaitForSingleObject(h, FALSE, nullptr);
        }
        ZwClose(h);
    }
    SunxiGpuMemDebugForceRuns((g_SunxiGpuDebugEscapes & 2u) != 0u);
    SunxiGpuLog("SUNXI_GPU: watchdog %s (status 0x%08lx, job stall %lu ms, debug escapes %lu)\n",
                gpu->WdThread ? "started" : "NOT started", static_cast<ULONG>(s),
                g_SunxiGpuJobStallMs, g_SunxiGpuDebugEscapes);
}

static VOID StopWatchdog(SUNXI_GPU_BACKEND *gpu)
{
    if (!gpu || !gpu->WdThread) return;
    KeSetEvent(&gpu->WdStop, IO_NO_INCREMENT, FALSE);
    KeWaitForSingleObject(gpu->WdThread, Executive, KernelMode, FALSE, nullptr);
    ObDereferenceObject(gpu->WdThread);
    gpu->WdThread = nullptr;
}

} // namespace sunxi_gpu_backend

using namespace sunxi_gpu_backend;

ULONG g_SunxiGpuJobStallMs = kJobStallDefaultMs;
ULONG g_SunxiGpuDvfsGovernor = 1u;
/*
 * Parameters\GpuDvfsFloorKhz: the governor does not step below the fastest
 * level at or below this clock while the GPU has any work; only a GPU idle for
 * kGovIdleWindows drops to the lowest level. The firmware runs at the core
 * clock and every job pays its fixed firmware time, so light, bursty loads
 * (the desktop) at 400 MHz paid it nearly twice (issue 12). Default 600 MHz:
 * on the A733 the 400 and 600 MHz OPPs share 800 mV, so the floor raises no
 * voltage. 0 = no floor (the behaviour before 1.0.0.348).
 */
ULONG g_SunxiGpuDvfsFloorKhz = 600000u;
/*
 * Parameters\FwLogType: the firmware trace's log_type (Linux
 * ROGUE_FWIF_LOG_TYPE_*: bit 0 trace on, bits 1-14 groups). 0 (default) =
 * off. When on, a hard reset writes the last entries of the trace to the
 * log as raw dwords ("SUNXI_GPU[fwtrace]"), decoded on the host with the
 * format table of Linux pvr_rogue_fwif_sf.h.
 */
ULONG g_SunxiGpuFwLogType = 0u;
ULONG g_SunxiGpuFwApmLatencyMs = 0u;   /* Parameters\FwApmLatencyMs: idle time before the firmware powers the GPU down (0 = at once) */
ULONG g_SunxiGpuFwCachePolicy = 1u;     /* Parameters\FwCachePolicy, see gpu_fw_boot.cxx */
ULONG g_SunxiGpuFwCtxSwitch = 1u;       /* Parameters\FwCtxSwitch: 0=off, 1=GEOM|FRAG|CDM+FAST, or custom mask */
ULONG g_SunxiGpuWaitBoost = 1u;         /* Parameters\WaitBoost: 0=off, 1=on, see WaitBoostPriority */
ULONG g_SunxiGpuFwHcsDeadlineMs = 0u; /* Parameters\FwHcsDeadlineMs: Hard Context Switch deadline ms (0=off) */
ULONG g_SunxiGpuRuntimePm = 1u;         /* Parameters\GpuRuntimePm: 0=off, 1=PoFx F0/F1 + D3 power-gating */
ULONG g_SunxiGpuIdleSuspendMs = 2000u;  /* Parameters\GpuIdleSuspendMs: idle ms before dropping PoFx active */
ULONG g_SunxiGpuKickWaitExecuted = 0u; /* Parameters\KickWaitExecuted: 1 = a job kick waits until the firmware ran it (old behaviour) */
ULONG g_SunxiGpuScanoutTfbd = 1u;      /* Parameters\GpuScanoutTfbd: 1 = DE352 TFBD compressed scanout enabled */
ULONG g_SunxiGpuScanoutTfbdMaxWidth = 4096u; /* Parameters\GpuScanoutTfbdMaxWidth: <=2560 uses UI0, <=4096 routes to VI0 */
/*
 * Parameters\FwDeadlineMs: max_deadline_ms of every firmware context, the
 * time one job may run on its DM before the firmware's own HWR resets the
 * context as "overrunning" (and asks for its free lists to be rebuilt).
 * 4000 ms (default): just below the KMD job-stall watchdog (GpuJobStallMs,
 * 5000 ms), so a long job (AIO Raymarch SDF at 1080p has frames over 2 s)
 * runs to the end and one that never ends is reset by the firmware before
 * the KMD resets the whole GPU. History: 500 ms until 1.0.0.178 and 2000 ms
 * in 1.0.0.179 killed long fragment jobs; 0 in 1.0.0.180-183 is NOT "no
 * deadline" on this firmware (rogue 36.56.104.183) but "already due": every
 * fragment job still running at the next HWR check (~30 ms) was reset, so
 * frames came out cut short.
 */
ULONG g_SunxiGpuFwDeadlineMs = 4000u;
ULONG g_SunxiGpuDebugEscapes = 0u;

VOID SunxiGpuBackendInit(SUNXI_GPU_BACKEND *gpu)
{
    if (!gpu) return;
    RtlZeroMemory(gpu, sizeof(*gpu));
    KeInitializeMutex(&gpu->SubmitLock, 0);
    /*
     * Last fence handed out. Submit takes InterlockedIncrement64(&NextFenceSeq),
     * so the first job gets 1, and AdvanceCompletedFence walks the one-shot slots
     * from CompletedFenceSeq + 1 = 1. Starting at 1 left fence 1 without a slot:
     * CompletedFenceSeq never moved past 0 and every fence wait failed (1.0.0.27,
     * probe "[FENCE] wait target=7 completed=0", "[CDM] fence ... (FAIL)").
     */
    gpu->NextFenceSeq = 0;
    KeInitializeEvent(&gpu->WdStop, NotificationEvent, FALSE);
    KeInitializeEvent(&gpu->WdKick, SynchronizationEvent, FALSE);
    KeInitializeEvent(&gpu->GovStop, NotificationEvent, FALSE);
    KeInitializeEvent(&gpu->RecoverIdle, NotificationEvent, TRUE);
    KeInitializeSpinLock(&gpu->PmLock);
    KeInitializeEvent(&gpu->PmWorkEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&gpu->PmAwakeEvent, NotificationEvent, TRUE);
    KeInitializeEvent(&gpu->PmStopEvent, NotificationEvent, FALSE);
    SunxiGpuSubmitInit(&gpu->Submit);
}

NTSTATUS SunxiGpuBackendRecover(SUNXI_GPU_BACKEND *gpu, const char *reason)
{
    if (!gpu || !gpu->Mapped || !gpu->FwImage || !gpu->Submit.Initialized) {
        return STATUS_DEVICE_NOT_READY;
    }
    SunxiGpuPmScope pmScope(gpu);
    auto *m = &gpu->Submit;
    const ULONGLONG t0 = KeQueryInterruptTime();

    /*
     * New escapes now wait at the gate. Give the ones already inside up to
     * 0.5 s to leave, so that none of them finds the firmware down halfway
     * through; one that is itself waiting for the stuck GPU (a submit waiting
     * for room, a cleanup retry loop, a KCCB wait) cannot leave, and is
     * serialised by the locks below. Stall detection + this drain + the reset
     * must stay under the 5 s after which Mesa gives a fence up.
     */
    KeClearEvent(&gpu->RecoverIdle);
    InterlockedExchange(&gpu->Recovering, 1);
    /*
     * End every KCCB wait now. Without this a thread reaping dead processes
     * held MmuFlushLock through one 1 s timeout after another (two KCCB
     * commands per context, dozens of contexts after a logoff) while this
     * reset waited for that lock; escapes piled up behind Submit.Lock with
     * the adapter's core resource held shared, and DWM, waiting for it
     * exclusively, froze the desktop until kd broke in ("Possible deadlock",
     * 2026-12-11).
     */
    InterlockedExchange(&gpu->FwRt.AbortWaits, 1);
    /* ... and every FENCE_WAIT sleep: those escapes hold no lock and leave at once. */
    SunxiGpuSubmitWakeFenceWaiters(gpu, true);
    ULONG drainMs = 0u;
    while (InterlockedCompareExchange(&gpu->ActiveEscapes, 0, 0) != 0 && drainMs < 500u) {
        LARGE_INTEGER d;
        d.QuadPart = -10000LL * 5LL;
        KeDelayExecutionThread(KernelMode, FALSE, &d);
        drainMs += 5u;
    }

    /* Same order as every other path: Submit.Lock -> MmuFlushLock -> SubmitLock. */
    KeWaitForSingleObject(&m->Lock, Executive, KernelMode, FALSE, nullptr);
    KeWaitForSingleObject(&m->MmuFlushLock, Executive, KernelMode, FALSE, nullptr);
    KeWaitForSingleObject(&gpu->SubmitLock, Executive, KernelMode, FALSE, nullptr);
    /* Nobody else can reach the KCCB now; the reboot's own ping must wait. */
    InterlockedExchange(&gpu->FwRt.AbortWaits, 0);

    NTSTATUS s = STATUS_DEVICE_NOT_READY;
    ULONG dropped = 0u;
    if (IsLeaseValid(gpu) && gpu->FwRt.PageTable.Cpu) {
        /* What the hardware and the firmware looked like, before it is all reset. */
        ULONGLONG mmuStatus = 0ULL, reqStatus = 0ULL;
        ULONG eventStatus = 0u, irqStatus = 0u;
        (void)ReadCr64(gpu, PVR_CR_BIF_FAULT_BANK0_MMU_STATUS, &mmuStatus);
        (void)ReadCr64(gpu, PVR_CR_BIF_FAULT_BANK0_REQ_STATUS, &reqStatus);
        (void)ReadCr32(gpu, PVR_CR_EVENT_STATUS, &eventStatus);
        (void)ReadCr32(gpu, PVR_CR_MIPS_WRAPPER_IRQ_STATUS, &irqStatus);
        ULONG fwccbW = 0u, fwccbR = 0u;
        if (gpu->FwRt.FwccbCtrl.Cpu) {
            const auto *fc = reinterpret_cast<volatile const PVR_CCB_CTRL *>(gpu->FwRt.FwccbCtrl.Cpu);
            fwccbW = fc->write_offset;
            fwccbR = fc->read_offset;
        }
        /* SunxiGpuLog lines are cut at 255 characters: keep each one short. */
        SunxiGpuLog(
            "SUNXI_GPU: HARD RESET #%lu (%s): fence next=%lld done=%lld kccb_timeouts=%ld\n",
            gpu->RecoverCount + 1u, reason ? reason : "?",
            static_cast<LONGLONG>(gpu->NextFenceSeq), static_cast<LONGLONG>(gpu->CompletedFenceSeq),
            gpu->FwRt.KccbTimeouts);
        SunxiGpuLog(
            "SUNXI_GPU: HARD RESET hw: mmu_fault=0x%llx req=0x%llx event=0x%lx irq=0x%lx fwccb w=%lu r=%lu\n",
            mmuStatus, reqStatus, eventStatus, irqStatus, fwccbW, fwccbR);
        SunxiGpuSubmitDumpDiag(gpu, "hard reset");
        SunxiGpuSubmitDumpInFlight(gpu, "hard reset");
        DumpFwTrace(gpu);

        gpu->FwBooted = false;
        InterlockedIncrement(&m->ResetGen);
        SunxiGpuFwHalt(&gpu->FwRt, gpu->RegBase, gpu->RegLength, &gpu->PowerClient.Revoked);
        dropped = SunxiGpuSubmitResetFwObjects(gpu);
        /* Requests of the old firmware instance are void. */
        InterlockedExchange(&gpu->FlReconPending, 0);
        InterlockedExchange(&gpu->FlGrowPending, 0);
        for (ULONG i = 0; i < ARRAYSIZE(gpu->FlGrowIds); ++i) InterlockedExchange(&gpu->FlGrowIds[i], 0);
        InterlockedExchange(&gpu->ResetPending, 0);

        s = SunxiGpuFwReboot(&gpu->FwRt, gpu->RegBase, gpu->RegLength, gpu->RegPhysBase,
                             &gpu->Profile, gpu->FwImage, gpu->FwImageBytes, &gpu->PowerClient.Revoked);
        if (NT_SUCCESS(s)) {
            ULONG slot = 0u, rtnVal = 0u;
            s = SunxiGpuFwHealthCheckPing(&gpu->FwRt, gpu->RegBase, gpu->RegLength,
                                          &gpu->PowerClient.Revoked, &slot, &rtnVal);
        }
        gpu->FwBooted = NT_SUCCESS(s);
    }

    ++gpu->RecoverCount;
    if (NT_SUCCESS(s)) {
        gpu->RecoverFailStreak = 0u;
        gpu->FwLost = false;
    } else {
        ++gpu->RecoverFailures;
        ++gpu->RecoverFailStreak;
        gpu->FwLost = true;
        if (gpu->RecoverFailStreak >= kRecoverMaxFailStreak) gpu->DeviceLost = true;
    }
    gpu->LastRecoverTime = KeQueryInterruptTime();

    KeReleaseMutex(&gpu->SubmitLock, FALSE);
    KeReleaseMutex(&m->MmuFlushLock, FALSE);
    KeReleaseMutex(&m->Lock, FALSE);

    InterlockedExchange(&gpu->Recovering, 0);
    KeSetEvent(&gpu->RecoverIdle, IO_NO_INCREMENT, FALSE);
    /* The dropped jobs are complete now. */
    SunxiGpuSubmitWakeFenceWaiters(gpu, true);

    SunxiGpuLog(
        "SUNXI_GPU: hard reset #%lu (%s) %s in %llu ms (drain %lu ms): status=0x%08lx dropped=%lu failures=%lu streak=%lu%s\n",
        gpu->RecoverCount, reason ? reason : "?", NT_SUCCESS(s) ? "DONE" : "FAILED",
        (gpu->LastRecoverTime - t0) / 10000ULL, drainMs, static_cast<ULONG>(s), dropped,
        gpu->RecoverFailures, gpu->RecoverFailStreak,
        gpu->DeviceLost ? " -> DEVICE LOST (restart the device)" : "");
    TraceLoggingWrite(SunxiTrace, "GpuHardReset",
        TraceLoggingString(reason ? reason : "?", "Reason"),
        TraceLoggingUInt32(gpu->RecoverCount, "Count"),
        TraceLoggingUInt32(dropped, "DroppedJobs"),
        TraceLoggingBoolean(gpu->FwBooted, "FwBooted"),
        TraceLoggingBoolean(gpu->DeviceLost, "DeviceLost"),
        TraceLoggingNTStatus(s, "Status"));
    return s;
}

BOOLEAN SunxiGpuBackendHasHungWork(SUNXI_GPU_BACKEND *gpu)
{
    if (!gpu || !gpu->Mapped || !gpu->Submit.Initialized) return FALSE;
    if (!gpu->FwBooted || gpu->FwLost) return TRUE;
    const ULONGLONG done = SunxiGpuSubmitPollFence(gpu);
    const ULONGLONG next = static_cast<ULONGLONG>(InterlockedCompareExchange64(&gpu->NextFenceSeq, 0, 0));
    return (next > 0ULL && done < next) ? TRUE : FALSE;
}

NTSTATUS SunxiGpuBackendStart(
    SUNXI_GPU_BACKEND *gpu,
    SUNXI_GPU_ARCH arch,
    PCM_RESOURCE_LIST translated,
    ULONG effectiveFeatureMask)
{
    if (!gpu) return STATUS_INVALID_PARAMETER;
    SunxiGpuBackendInit(gpu);

    /* Never touch GPU MMIO unless SUNXI_GPU_FEAT_GPU_CORE is explicitly enabled. */
    if (!SunxiGpuHasFeature(effectiveFeatureMask, SUNXI_GPU_FEAT_GPU_CORE) ||
        arch == SunxiGpuArchNone ||
        !translated || translated->Count != 1u) {
        return STATUS_SUCCESS;
    }

    const auto &p = translated->List[0].PartialResourceList;
    for (ULONG i = 0; i < p.Count; ++i) {
        const auto &d = p.PartialDescriptors[i];
        if (d.Type == CmResourceTypeMemory &&
            d.u.Memory.Start.QuadPart == kGpuBaseA733 &&
            d.u.Memory.Length >= kGpuMinLen &&
            !(d.Flags & CM_RESOURCE_MEMORY_READ_ONLY) &&
            d.ShareDisposition == CmResourceShareDeviceExclusive) {
            /*
             * Fail-closed rule: acquire a verified PEP GPU_CORE power lease
             * BEFORE mapping or touching 0x01800000.
             */
            NTSTATUS ps = SunxiGpuPowerClientConnect(&gpu->PowerClient);
            TraceLoggingWrite(SunxiTrace, "GpuCoreStart",
                TraceLoggingString("ConnectLease", "Step"),
                TraceLoggingNTStatus(ps, "Status"));
            if (!NT_SUCCESS(ps)) {
                return STATUS_SUCCESS; /* Stay dormant without GPU MMIO */
            }
            SUNXI_GPU_POWER_LEASE lease = {};
            ps = SunxiGpuPowerClientAcquire(&gpu->PowerClient, &lease);
            TraceLoggingWrite(SunxiTrace, "GpuCoreStart",
                TraceLoggingString("AcquireLease", "Step"),
                TraceLoggingUInt32(lease.State, "State"),
                TraceLoggingUInt32(lease.CoreClockHz, "CoreClockHz"),
                TraceLoggingHexUInt64(lease.LeaseToken, "Token"),
                TraceLoggingBoolean(lease.CacheCoherent != FALSE, "CacheCoherent"),
                TraceLoggingNTStatus(ps, "Status"));
            if (!NT_SUCCESS(ps) || !gpu->PowerClient.LeaseHeld) {
                SunxiGpuPowerClientDisconnect(&gpu->PowerClient);
                return STATUS_SUCCESS; /* Fail-closed: no GPU MMIO */
            }

            auto va = static_cast<PUCHAR>(
                MmMapIoSpaceEx(d.u.Memory.Start, d.u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE));
            if (!va) {
                TraceLoggingWrite(SunxiTrace, "GpuCoreStart",
                    TraceLoggingString("MapMmio", "Step"),
                    TraceLoggingHexUInt64(static_cast<ULONGLONG>(d.u.Memory.Start.QuadPart), "PhysBase"),
                    TraceLoggingHexUInt32(d.u.Memory.Length, "Length"),
                    TraceLoggingNTStatus(STATUS_INSUFFICIENT_RESOURCES, "Status"));
                SunxiGpuPowerClientDisconnect(&gpu->PowerClient);
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            gpu->Arch = arch;
            gpu->RegBase = va;
            gpu->RegPhysBase = static_cast<ULONGLONG>(d.u.Memory.Start.QuadPart);
            gpu->RegLength = d.u.Memory.Length;
            gpu->Mapped = true;

            SunxiGpuMemInit(&gpu->Mem);
            NTSTATUS cs = AllocCcbRings(gpu);
            if (!NT_SUCCESS(cs)) {
                TraceLoggingWrite(SunxiTrace, "GpuCoreStart",
                    TraceLoggingString("AllocCcb", "Step"),
                    TraceLoggingNTStatus(cs, "Status"));
                SunxiGpuBackendStop(gpu);
                return cs;
            }

            NTSTATUS as = SunxiGpuBackendAttachPowerLease(gpu, &lease);
            TraceLoggingWrite(SunxiTrace, "GpuCoreStart",
                TraceLoggingString("ProbeBvnc", "Step"),
                TraceLoggingHexUInt64(gpu->Profile.packed_bvnc, "BvncHex"),
                TraceLoggingString(gpu->FwName, "FwName"),
                TraceLoggingBoolean(gpu->Profile.known_profile != 0u, "KnownProfile"),
                TraceLoggingUInt32(gpu->Profile.num_clusters, "NumClusters"),
                TraceLoggingNTStatus(as, "Status"));
            if (!NT_SUCCESS(as)) {
                SunxiGpuBackendStop(gpu);
                return STATUS_SUCCESS;
            }

            /*
             * Attempt runtime firmware boot from \SystemRoot\System32\drivers\sunxi_gpu\<fwName>.
             * Missing firmware leaves GPU in Ready-without-FW state (fail-closed for submissions).
             */
            if (gpu->Arch == SunxiGpuArchPowerVR && gpu->FwName[0] != '\0') {
                UCHAR *fwBuf = nullptr;
                SIZE_T fwBytes = 0u;
                NTSTATUS ls = SunxiGpuLoadFirmwareFile(gpu->FwName, &fwBuf, &fwBytes);
                TraceLoggingWrite(SunxiTrace, "GpuCoreStart",
                    TraceLoggingString("LoadFwFile", "Step"),
                    TraceLoggingString(gpu->FwName, "FwName"),
                    TraceLoggingUInt32(static_cast<ULONG>(fwBytes), "FwBytes"),
                    TraceLoggingNTStatus(ls, "Status"));
                if (NT_SUCCESS(ls) && fwBuf) {
                    NTSTATUS bs = SunxiGpuFwBoot(
                        &gpu->FwRt,
                        gpu->RegBase,
                        gpu->RegLength,
                        gpu->RegPhysBase,
                        &gpu->Profile,
                        gpu->Lease.CoreClockHz,
                        fwBuf,
                        fwBytes,
                        &gpu->PowerClient.Revoked);
                    if (NT_SUCCESS(bs)) {
                        ULONG slot = 0u;
                        ULONG rtnVal = 0u;
                        NTSTATUS hs = SunxiGpuFwHealthCheckPing(
                            &gpu->FwRt,
                            gpu->RegBase,
                            gpu->RegLength,
                            &gpu->PowerClient.Revoked,
                            &slot,
                            &rtnVal);
                        gpu->FwBooted = NT_SUCCESS(hs);
                        if (gpu->FwBooted) {
                            (void)SunxiGpuSubmitAttachFw(gpu);
                        }
                        TraceLoggingWrite(SunxiTrace, "GpuCoreStart",
                            TraceLoggingString("HealthCheck", "Step"),
                            TraceLoggingUInt32(slot, "Slot"),
                            TraceLoggingHexUInt32(rtnVal, "RtnVal"),
                            TraceLoggingBoolean(gpu->FwBooted, "FwBooted"),
                            TraceLoggingNTStatus(hs, "Status"));
                    }
                    TraceLoggingWrite(SunxiTrace, "GpuCoreStart",
                        TraceLoggingString("FwBoot", "Step"),
                        TraceLoggingString(gpu->FwName, "FwName"),
                        TraceLoggingUInt32(gpu->Lease.CoreClockHz, "CoreClockHz"),
                        TraceLoggingBoolean(gpu->FwBooted, "FwBooted"),
                        TraceLoggingNTStatus(bs, "Status"));
                    if (gpu->FwBooted) {
                        /* Kept for the in-place reboot of a hard reset; freed in Stop. */
                        gpu->FwImage = fwBuf;
                        gpu->FwImageBytes = fwBytes;
                        StartWatchdog(gpu);
                        StartGovernor(gpu);
                    } else {
                        ExFreePool(fwBuf);
                    }
                }
            }
            return STATUS_SUCCESS;
        }
    }
    TraceLoggingWrite(SunxiTrace, "GpuCoreStart",
        TraceLoggingString("NoGpuResource", "Step"),
        TraceLoggingHexUInt32(effectiveFeatureMask, "FeatureMask"),
        TraceLoggingNTStatus(STATUS_RESOURCE_DATA_NOT_FOUND, "Status"));
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuBackendAttachPowerLease(
    SUNXI_GPU_BACKEND *gpu,
    const SUNXI_GPU_POWER_LEASE *lease)
{
    if (!gpu || !lease || !gpu->Mapped) return STATUS_DEVICE_NOT_READY;
    if (lease->Size < sizeof(*lease) ||
        lease->Version != SUNXI_GPU_POWER_INTERFACE_VERSION ||
        lease->State != SunxiGpuPowerReady ||
        lease->LeaseToken == 0ULL ||
        lease->CoreClockHz == 0u) {
        return STATUS_DEVICE_POWER_FAILURE;
    }

    gpu->Lease = *lease;
    gpu->PowerLeaseHeld = true;

    if (gpu->Arch == SunxiGpuArchPowerVR) {
        ULONGLONG pbvnc = 0ULL;
        if (!ReadCr64(gpu, PVR_CR_CORE_ID_PBVNC, &pbvnc)) {
            gpu->PowerLeaseHeld = false;
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
        PVR_BVNC bvnc = {};
        if (!PvrDecodePbvncReg(pbvnc, &bvnc)) {
            gpu->PowerLeaseHeld = false;
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
        PvrResolveProfile(&bvnc, &gpu->Profile);
        (void)PvrFormatFirmwareName(&bvnc, gpu->FwName, sizeof(gpu->FwName));
        gpu->Ready = true;
    }
    return STATUS_SUCCESS;
}

VOID SunxiGpuBackendRevokePowerLease(SUNXI_GPU_BACKEND *gpu)
{
    if (!gpu) return;
    gpu->PowerLeaseHeld = false;
    gpu->Ready = false;
    gpu->FwBooted = false;
    RtlZeroMemory(&gpu->Lease, sizeof(gpu->Lease));
    /* Nothing completes any more: FENCE_WAIT sleepers leave their escape now. */
    SunxiGpuSubmitWakeFenceWaiters(gpu, true);
}

VOID SunxiGpuBackendStop(SUNXI_GPU_BACKEND *gpu)
{
    if (!gpu) return;
    /* An escape still asleep in FENCE_WAIT must not hold up the stop. */
    SunxiGpuSubmitWakeFenceWaiters(gpu, true);
    /* Stop Runtime PM worker first so it cannot race teardown. */
    SunxiGpuPmStop(gpu);
    /* The watchdog must be gone before the firmware state it inspects is torn down. */
    StopGovernor(gpu);  /* it takes SubmitLock and talks to the firmware */
    StopWatchdog(gpu);
    if (gpu->FwBooted || gpu->FwRt.PageTable.Cpu) {
        SunxiGpuSubmitDetachFw(gpu);
        SunxiGpuFwStop(&gpu->FwRt, gpu->RegBase, gpu->RegLength, &gpu->PowerClient.Revoked);
    }
    if (gpu->FwImage) {
        ExFreePool(gpu->FwImage);
        gpu->FwImage = nullptr;
        gpu->FwImageBytes = 0u;
    }
    SunxiGpuBackendRevokePowerLease(gpu);
    FreeCcbRings(gpu);
    SunxiGpuSubmitFreeUserFencePage(&gpu->Submit);
    SunxiGpuMemDestroy(&gpu->Mem);
    if (gpu->RegBase) {
        MmUnmapIoSpace(gpu->RegBase, gpu->RegLength);
        gpu->RegBase = nullptr;
        gpu->RegLength = 0u;
    }
    SunxiGpuPowerClientDisconnect(&gpu->PowerClient);
    gpu->Mapped = false;
    gpu->RegPhysBase = 0ULL;
    gpu->Arch = SunxiGpuArchNone;
}

BOOLEAN SunxiGpuBackendInterrupt(SUNXI_GPU_BACKEND *gpu)
{
    if (!gpu || !gpu->Ready || !gpu->PowerLeaseHeld || gpu->Arch != SunxiGpuArchPowerVR) {
        return FALSE;
    }
    ULONG st = 0u;
    if (!ReadCr32(gpu, PVR_CR_MIPS_WRAPPER_IRQ_STATUS, &st)) return FALSE;
    if ((st & PVR_CR_MIPS_WRAPPER_IRQ_EVENT_EN) == 0u) return FALSE;

    (void)WriteCr32(gpu, PVR_CR_MIPS_WRAPPER_IRQ_CLEAR, PVR_CR_MIPS_WRAPPER_IRQ_EVENT_EN);
    InterlockedExchange(&gpu->IrqPending, 1);
    InterlockedIncrement(&gpu->IrqCount);
    return TRUE;
}

VOID SunxiGpuBackendDpc(SUNXI_GPU_BACKEND *gpu)
{
    if (!gpu || !InterlockedExchange(&gpu->IrqPending, 0)) return;

    {
        /* Shows whether the GPU interrupt line is connected at all, and how many DPCs it gets. */
        const LONG n = InterlockedIncrement(&gpu->DpcCount);
        if (n == 1 || (n % 8192) == 0) {
            SunxiGpuLog("SUNXI_GPU: interrupt DPC #%ld (interrupts taken: %ld)\n",
                        n, InterlockedCompareExchange(&gpu->IrqCount, 0, 0));
        }
    }

    (void)SunxiGpuSubmitPollFence(gpu);

    if (gpu->FwBooted && gpu->FwRt.FwccbCtrl.Cpu && gpu->FwRt.FwccbRing.Cpu) {
        auto *ctrl = reinterpret_cast<volatile PVR_CCB_CTRL *>(gpu->FwRt.FwccbCtrl.Cpu);
        const ULONG mask = ctrl->wrap_mask;
        ULONG roff = ctrl->read_offset & mask;
        const ULONG woff = ctrl->write_offset & mask;
        while (roff != woff) {
            const auto *cmd = reinterpret_cast<const PVR_FWIF_KCCB_CMD *>(
                gpu->FwRt.FwccbRing.Cpu + static_cast<SIZE_T>(roff) * gpu->FwRt.FwccbSlotBytes);
            TraceLoggingWrite(SunxiTrace, "GpuFwccb",
                TraceLoggingHexUInt32(cmd->cmd_type, "CmdType"),
                TraceLoggingHexUInt32(cmd->kccb_flags, "Flags"),
                TraceLoggingUInt32(roff, "Slot"));
            /*
             * Firmware-to-host requests (freelist grow, context reset, ...)
             * were only traced to ETW; a job waiting on an unanswered one
             * never completes and Mesa reports VK_ERROR_DEVICE_LOST.
             */
            {
                static volatile LONG s_fwccbLogs = 0;
                const LONG n = InterlockedIncrement(&s_fwccbLogs);
                const auto *w = reinterpret_cast<const ULONG *>(cmd);
                if (n <= 64 || (n % 256) == 0) {
                    SunxiGpuLog(
                        "SUNXI_GPU: FWCCB #%ld slot %lu type 0x%08lx words %08lx %08lx %08lx %08lx %08lx %08lx %08lx\n",
                        n, roff, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
                }
                /* FREELISTS_RECONSTRUCTION: {cmd_type, fwccb_flags, count,
                 * hwr_counter, ids[]} (Linux rogue_fwif_fwccb_cmd_freelists_
                 * reconstruction_data). Until 1.0.0.179 the hwr_counter was
                 * taken for the first ID: that "freelist" failed and the last
                 * real one was never answered, so the firmware held the
                 * geometry and fragment DMs for good after its own HWR.
                 * Rebuilding takes locks and a KCCB round trip, so hand it to
                 * PASSIVE_LEVEL (watchdog thread, start of SunxiGpuBackendEscape). */
                if (w[0] == PVR_FWCCB_CMD_ROGUE_FREELISTS_RECONSTRUCTION) {
                    ULONG cnt = w[2];
                    if (cnt > ARRAYSIZE(gpu->FlReconIds)) cnt = ARRAYSIZE(gpu->FlReconIds);
                    const ULONG maxWords = gpu->FwRt.FwccbSlotBytes / sizeof(ULONG);
                    if (4u + cnt > maxWords) cnt = (maxWords > 4u) ? (maxWords - 4u) : 0u;
                    for (ULONG i = 0; i < cnt; ++i) gpu->FlReconIds[i] = w[4u + i];
                    gpu->FlReconCount = cnt;
                    InterlockedExchange(&gpu->FlReconPending, 1);
                    KeSetEvent(&gpu->WdKick, IO_NO_INCREMENT, FALSE);
                }
                /* FREELIST_GROW: {cmd_type, fwccb_flags, freelist_id}. The
                 * geometry pass waits for the answer: wake the watchdog
                 * thread, which grows the list at PASSIVE_LEVEL. */
                if (w[0] == PVR_FWCCB_CMD_ROGUE_FREELIST_GROW && w[2] != 0u) {
                    bool queued = false;
                    for (ULONG i = 0; i < ARRAYSIZE(gpu->FlGrowIds) && !queued; ++i) {
                        queued = InterlockedCompareExchange(&gpu->FlGrowIds[i], static_cast<LONG>(w[2]), 0) == 0 ||
                                 static_cast<ULONG>(gpu->FlGrowIds[i]) == w[2];
                    }
                    InterlockedExchange(&gpu->FlGrowPending, 1);
                    KeSetEvent(&gpu->WdKick, IO_NO_INCREMENT, FALSE);
                }
                /* CONTEXT_RESET_NOTIFICATION: {cmd_type, fwccb_flags, ctx_id,
                 * reason, dm, job_ref, flags}. The firmware dropped work and
                 * errors its UFOs; make them SIGNALED so later fences (ours
                 * and firmware GEOM->FRAG waits) do not block forever. */
                if (w[0] == PVR_FWCCB_CMD_ROGUE_CONTEXT_RESET_NOTIFICATION) {
                    const ULONG scrubbed = SunxiGpuSubmitScrubErroredSyncs(gpu);
                    InterlockedExchange(&gpu->ResetPending, 1);
                    SunxiGpuLog(
                        "SUNXI_GPU: context reset ctx=0x%lx reason=%lu dm=%lu job=%lu flags=0x%lx; %lu errored syncs signalled\n",
                        w[2], w[3], w[4], w[5], w[6], scrubbed);
                }
            }
            roff = (roff + 1u) & mask;
            ctrl->read_offset = roff;
        }
    }

    /* Jobs completed (or were scrubbed just above): wake the FENCE_WAIT sleepers. */
    SunxiGpuSubmitWakeFenceWaiters(gpu, false);
}
