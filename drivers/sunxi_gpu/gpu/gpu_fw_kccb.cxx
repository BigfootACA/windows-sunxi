/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "gpu_fw_boot_internal.hxx"

namespace sunxi_gpu_fw_boot {

static constexpr ULONG kPingTimeoutMs = 1000u;

/* Created only on a slow, synchronous MMU invalidation. The timer is
 * private to this submitter and cannot outlive the call, including aborts. */
class MmuPollTimer {
public:
    ~MmuPollTimer()
    {
        if (timer) ExDeleteTimer(timer, TRUE, TRUE, nullptr);
    }

    bool WaitOneMs()
    {
        if (KeGetCurrentIrql() != PASSIVE_LEVEL) return false;
        if (!timer) timer = ExAllocateTimer(nullptr, nullptr, EX_TIMER_HIGH_RESOLUTION);
        if (!timer) return false;
        ExSetTimer(timer, -10000LL, 0, nullptr);
        KeWaitForSingleObject(timer, Executive, KernelMode, FALSE, nullptr);
        return true;
    }

private:
    PEX_TIMER timer = nullptr;
};

static bool PollCr32Eq(
    PUCHAR regBase,
    ULONG regLength,
    ULONG offset,
    ULONG mask,
    ULONG expected,
    ULONG timeoutMs,
    volatile LONG *revokedFlag,
    ULONG *outLast)
{
    const ULONGLONG deadline = KeQueryInterruptTime() + static_cast<ULONGLONG>(timeoutMs) * 10000ULL;
    ULONG spins = 0u;
    ULONG val = 0u;
    for (;;) {
        bool ok = true;
        val = Rd32Safe(regBase, regLength, offset, revokedFlag, &ok);
        if (!ok) {
            if (outLast) *outLast = val;
            return false;
        }
        if ((val & mask) == expected) {
            if (outLast) *outLast = val;
            return true;
        }
        if (KeQueryInterruptTime() >= deadline) {
            if (outLast) *outLast = val;
            return false;
        }
        if (spins < 500u) {
            KeStallExecutionProcessor(10u);
            ++spins;
        } else {
            DelayMs(1u);
        }
    }
}

static bool PollCr64Eq(
    PUCHAR regBase,
    ULONG regLength,
    ULONG offset,
    ULONGLONG mask,
    ULONGLONG expected,
    ULONG timeoutMs,
    volatile LONG *revokedFlag,
    ULONGLONG *outLast)
{
    const ULONGLONG deadline = KeQueryInterruptTime() + static_cast<ULONGLONG>(timeoutMs) * 10000ULL;
    ULONG spins = 0u;
    ULONGLONG val = 0ULL;
    for (;;) {
        bool ok = true;
        val = Rd64Safe(regBase, regLength, offset, revokedFlag, &ok);
        if (!ok) {
            if (outLast) *outLast = val;
            return false;
        }
        if ((val & mask) == expected) {
            if (outLast) *outLast = val;
            return true;
        }
        if (KeQueryInterruptTime() >= deadline) {
            if (outLast) *outLast = val;
            return false;
        }
        if (spins < 500u) {
            KeStallExecutionProcessor(10u);
            ++spins;
        } else {
            DelayMs(1u);
        }
    }
}

static NTSTATUS HwStartMipsCore(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    const PVR_CORE_PROFILE *prof,
    volatile LONG *revokedFlag)
{
    bool ok = true;
    const ULONGLONG resetMask = PVR_CR_SOFT_RESET_PBE2_XE_MASK;

    const ULONG mc = Rd32Safe(regBase, regLength, PVR_CR_MULTICORE_SYSTEM, revokedFlag, &ok);
    rt->CoreCount = (ok && (mc & ~PVR_CR_MULTICORE_SYSTEM_MASK) == 0u && mc > 0u) ? mc : 1u;

    if (prof->has_sys_bus_secure_reset) {
        Wr32Safe(regBase, regLength, PVR_CR_SYS_BUS_SECURE, 0u, revokedFlag, &ok);
        (void)Rd32Safe(regBase, regLength, PVR_CR_SYS_BUS_SECURE, revokedFlag, &ok);
    }

    const bool hasReset2 = (prof->has_xe_tpu2 != 0u);

    Wr64Safe(regBase, regLength, PVR_CR_SOFT_RESET, resetMask, revokedFlag, &ok);
    if (hasReset2) {
        Wr64Safe(regBase, regLength, PVR_CR_SOFT_RESET2, PVR_CR_SOFT_RESET2_MASK, revokedFlag, &ok);
    }
    (void)Rd64Safe(regBase, regLength, PVR_CR_SOFT_RESET, revokedFlag, &ok);
    if (hasReset2) {
        (void)Rd64Safe(regBase, regLength, PVR_CR_SOFT_RESET2, revokedFlag, &ok);
    }

    Wr64Safe(regBase, regLength, PVR_CR_SOFT_RESET, resetMask ^ PVR_CR_SOFT_RESET_RASCALDUSTS, revokedFlag, &ok);
    if (hasReset2) {
        Wr64Safe(regBase, regLength, PVR_CR_SOFT_RESET2, 0ULL, revokedFlag, &ok);
    }
    (void)Rd64Safe(regBase, regLength, PVR_CR_SOFT_RESET, revokedFlag, &ok);
    if (hasReset2) {
        (void)Rd64Safe(regBase, regLength, PVR_CR_SOFT_RESET2, revokedFlag, &ok);
    }

    Wr64Safe(regBase, regLength, PVR_CR_SOFT_RESET, PVR_CR_SOFT_RESET_GARTEN, revokedFlag, &ok);
    if (hasReset2) {
        Wr64Safe(regBase, regLength, PVR_CR_SOFT_RESET2, 0ULL, revokedFlag, &ok);
    }
    (void)Rd64Safe(regBase, regLength, PVR_CR_SOFT_RESET, revokedFlag, &ok);
    if (hasReset2) {
        (void)Rd64Safe(regBase, regLength, PVR_CR_SOFT_RESET2, revokedFlag, &ok);
    }

    ULONG slc = (Rd32Safe(regBase, regLength, PVR_CR_SLC_CTRL_MISC, revokedFlag, &ok) &
                 PVR_CR_SLC_CTRL_MISC_PSG_HAZARD) |
                PVR_CR_SLC_CTRL_MISC_PVR_HASH1;
    if (prof->slc_cache_line_bytes < 128u) {
        slc |= PVR_CR_SLC_CTRL_MISC_BYPASS_BC;
    }
    Wr32Safe(regBase, regLength, PVR_CR_SLC_CTRL_MISC, slc, revokedFlag, &ok);

    const ULONGLONG bootCodePa = static_cast<ULONGLONG>(rt->Code.Phys.QuadPart) + rt->BootCodeOff;
    const ULONGLONG bootDataPa = static_cast<ULONGLONG>(rt->Data.Phys.QuadPart) + rt->BootDataOff;
    const ULONGLONG excCodePa  = static_cast<ULONGLONG>(rt->Code.Phys.QuadPart) + rt->ExcCodeOff;
    const ULONGLONG remapMask  = 0x000000FFFFFFF000ULL;

    Wr32Safe(regBase, regLength, PVR_CR_MIPS_WRAPPER_CONFIG,
             (PVR_MIPS_REGISTERS_VBASE >> 16) | PVR_MIPS_WRAPPER_CFG_MICROMIPS, revokedFlag, &ok);

    Wr64Safe(regBase, regLength, PVR_CR_MIPS_ADDR_REMAP1_CONFIG1,
             PVR_MIPS_BOOT_REMAP_IN | PVR_CR_MIPS_REMAP_ENABLE, revokedFlag, &ok);
    Wr64Safe(regBase, regLength, PVR_CR_MIPS_ADDR_REMAP1_CONFIG2,
             (bootCodePa & remapMask) | PVR_MIPS_REMAP_LOG2_SIZE, revokedFlag, &ok);

    if (prof->has_brn63553) {
        Wr64Safe(regBase, regLength, PVR_CR_MIPS_ADDR_REMAP5_CONFIG1, PVR_CR_MIPS_REMAP_ENABLE, revokedFlag, &ok);
        Wr64Safe(regBase, regLength, PVR_CR_MIPS_ADDR_REMAP5_CONFIG2,
                 (bootCodePa & remapMask) | PVR_MIPS_REMAP_LOG2_SIZE, revokedFlag, &ok);
    }

    Wr64Safe(regBase, regLength, PVR_CR_MIPS_ADDR_REMAP2_CONFIG1,
             PVR_MIPS_DATA_REMAP_IN | PVR_CR_MIPS_REMAP_ENABLE, revokedFlag, &ok);
    Wr64Safe(regBase, regLength, PVR_CR_MIPS_ADDR_REMAP2_CONFIG2,
             (bootDataPa & remapMask) | PVR_MIPS_REMAP_LOG2_SIZE, revokedFlag, &ok);

    Wr64Safe(regBase, regLength, PVR_CR_MIPS_ADDR_REMAP3_CONFIG1,
             PVR_MIPS_CODE_REMAP_IN | PVR_CR_MIPS_REMAP_ENABLE, revokedFlag, &ok);
    Wr64Safe(regBase, regLength, PVR_CR_MIPS_ADDR_REMAP3_CONFIG2,
             (excCodePa & remapMask) | PVR_MIPS_REMAP_LOG2_SIZE, revokedFlag, &ok);

    Wr64Safe(regBase, regLength, PVR_CR_MTS_GARTEN_WRAPPER_CONFIG, 0ULL, revokedFlag, &ok);
    Wr32Safe(regBase, regLength, PVR_CR_MIPS_DEBUG_CONFIG, 0u, revokedFlag, &ok);
    Wr64Safe(regBase, regLength, PVR_CR_AXI_ACE_LITE_CONFIG, PVR_CR_AXI_ACE_OUTER_CACHE_VAL, revokedFlag, &ok);

    if (!ok) return STATUS_DEVICE_POWER_FAILURE;

    KeStallExecutionProcessor(5u);
    Wr64Safe(regBase, regLength, PVR_CR_SOFT_RESET, 0ULL, revokedFlag, &ok);
    (void)Rd64Safe(regBase, regLength, PVR_CR_SOFT_RESET, revokedFlag, &ok);
    KeStallExecutionProcessor(5u);
    return ok ? STATUS_SUCCESS : STATUS_DEVICE_POWER_FAILURE;
}

} // namespace sunxi_gpu_fw_boot

NTSTATUS SunxiGpuFwSendKccbCmd(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    volatile LONG *revokedFlag,
    const VOID *cmdBytes,
    ULONG cmdLen,
    ULONG waitMs,
    SUNXI_KCCB_WAIT_MODE waitMode,
    ULONG *outSlot,
    ULONG *outRtnVal)
{
    using namespace sunxi_gpu_fw_boot;

    if (!rt || !rt->Booted || !regBase || !cmdBytes || cmdLen == 0u ||
        cmdLen > rt->KccbSlotBytes || IsRevoked(revokedFlag) ||
        InterlockedCompareExchange(&rt->AbortWaits, 0, 0) != 0) {
        return STATUS_DEVICE_NOT_READY;
    }

    auto *ctrl   = reinterpret_cast<volatile PVR_CCB_CTRL *>(rt->KccbCtrl.Cpu);
    auto *rtn    = reinterpret_cast<volatile ULONG *>(rt->KccbRtn.Cpu);
    auto *osdata = reinterpret_cast<volatile const PVR_FWIF_OSDATA *>(rt->OsData.Cpu);
    auto *psync  = reinterpret_cast<volatile ULONG *>(rt->PowerSync.Cpu);

    const ULONG slot = ctrl->write_offset & ctrl->wrap_mask;
    const ULONG next = (slot + 1u) & ctrl->wrap_mask;
    const bool ringFull = next == (ctrl->read_offset & ctrl->wrap_mask);
    if (ringFull) {
        /*
         * Full ring (kicks no longer wait for the firmware, so a burst can
         * fill it): wait for the firmware to take a command, spinning first.
         */
        const ULONGLONG roomDeadline = KeQueryInterruptTime() + static_cast<ULONGLONG>(waitMs ? waitMs : 1u) * 10000ULL;
        ULONG roomSpins = 0u;
        while (next == (ctrl->read_offset & ctrl->wrap_mask)) {
            if (IsRevoked(revokedFlag)) return STATUS_DEVICE_POWER_FAILURE;
            if (InterlockedCompareExchange(&rt->AbortWaits, 0, 0) != 0) return STATUS_CANCELLED;
            if (KeQueryInterruptTime() >= roomDeadline) {
                InterlockedIncrement(&rt->KccbTimeouts);
                return STATUS_DEVICE_BUSY;
            }
            if (roomSpins < 100u) {
                ++roomSpins;
                KeStallExecutionProcessor(5u);
            } else {
                DelayMs(1u);
            }
            KeMemoryBarrier();
        }
    }

    const ULONG cmdsBefore = osdata->kccb_cmds_executed;
    if (waitMode == SunxiKccbWaitPowerSync && psync) {
        *psync = 0u;
    }

    UCHAR *cmdDst = rt->KccbRing.Cpu + static_cast<SIZE_T>(slot) * rt->KccbSlotBytes;
    RtlZeroMemory(cmdDst, rt->KccbSlotBytes);
    RtlCopyMemory(cmdDst, cmdBytes, cmdLen);
    rtn[slot] = PVR_KCCB_RTN_NO_RESPONSE;

    KeMemoryBarrier();
    ctrl->write_offset = next;
    KeMemoryBarrier();

    bool ok = true;
    Wr32Safe(regBase, regLength, PVR_CR_MTS_SCHEDULE, PVR_MTS_SCHEDULE_DM_GP, revokedFlag, &ok);
    KeMemoryBarrier();
    if (!ok) return STATUS_DEVICE_POWER_FAILURE;

    /*
     * Bounded by the interrupt-time clock: DelayMs(1) sleeps at least one
     * clock tick (2 ms here) and much longer under load, so counting loop
     * passes stretched a 1 s wait to several seconds.
     */
    const ULONGLONG deadline = KeQueryInterruptTime() + static_cast<ULONGLONG>(waitMs) * 10000ULL;
    /*
     * An idle firmware takes a command within tens of microseconds, while
     * DelayMs(1) costs a whole clock tick with the caller's locks held: every
     * job kick paid that, one after another across all processes. Poll for a
     * short while first and only sleep when the firmware is busy.
     */
    constexpr ULONG kSpinPolls = 100u;  /* x 5 us = 500 us */
    ULONG command = 0;
    if (waitMode == SunxiKccbWaitRtnSlot && cmdLen >= sizeof(command))
        RtlCopyMemory(&command, cmdBytes, sizeof(command));
    const bool mmu = command == PVR_KCCB_CMD_MMUCACHE;
    MmuPollTimer timer;
    ULONG extra = 0, timerWaits = 0, fallbacks = 0;
    ULONGLONG extraStart = 0;
    ULONG spins = 0u;
    ULONG rtnVal = 0u;
    ULONG executedGrace = 0u;
    bool completed = (waitMode == SunxiKccbWaitNone || waitMs == 0u);
    while (!completed && KeQueryInterruptTime() < deadline) {
        if (IsRevoked(revokedFlag)) return STATUS_DEVICE_POWER_FAILURE;
        if (InterlockedCompareExchange(&rt->AbortWaits, 0, 0) != 0) {
            /* A hard reset is waiting for the lock this caller holds. */
            if (outSlot) *outSlot = slot;
            if (outRtnVal) *outRtnVal = rtn[slot];
            return STATUS_CANCELLED;
        }
        KeMemoryBarrier();
        rtnVal = rtn[slot];
        const bool kccbPopped =
            ((ctrl->read_offset & ctrl->wrap_mask) == next) &&
            (osdata->kccb_cmds_executed != cmdsBefore);
        if (waitMode == SunxiKccbWaitRtnSlot) {
            if ((rtnVal & PVR_KCCB_RTN_CMD_EXECUTED) != 0u) {
                completed = true;
            } else if (kccbPopped) {
                /*
                 * If FW already popped the slot & incremented kccb_cmds_executed,
                 * allow a 20 ms grace window for rtn[slot] to land before accepting
                 * command completion (diagnostic ETW logs raw RtnVal). Counted
                 * in sleeping passes only.
                 */
                if (mmu ? (timerWaits || fallbacks) : spins >= kSpinPolls) executedGrace += 1u;
                if (executedGrace >= 20u) {
                    completed = true;
                }
            }
        } else if (waitMode == SunxiKccbWaitPowerSync) {
            completed = (psync && (*psync != 0u)) || ((rtnVal & PVR_KCCB_RTN_CMD_EXECUTED) != 0u);
        } else {
            completed = ((rtnVal & PVR_KCCB_RTN_CMD_EXECUTED) != 0u) || kccbPopped;
        }
        if (completed) break;
        if (spins < kSpinPolls) {
            ++spins;
            KeStallExecutionProcessor(5u);
        } else if (mmu) {
            /* Bound the extension by both the number of stalls and elapsed
             * time. Keep the checks at the top of the loop on every pass. */
            if (extra < 40u && timerWaits == 0 && fallbacks == 0) {
                ULONGLONG qpc;
                const ULONGLONG now = KeQueryInterruptTimePrecise(&qpc);
                if (!extra) extraStart = now;
                if (now - extraStart < 1950ULL) {
                    ++extra;
                    KeStallExecutionProcessor(5u);
                    continue;
                }
            }
            if (timer.WaitOneMs()) ++timerWaits;
            else {
                ++fallbacks;
                DelayMs(1u);
            }
        } else {
            DelayMs(1u);
        }
    }

    if (mmu && (ringFull || extra || timerWaits || fallbacks)) {
        TraceLoggingWrite(SunxiTrace, "GpuMmuWait",
            TraceLoggingUInt32(slot, "Slot"), TraceLoggingBool(ringFull, "RingFull"),
            TraceLoggingUInt32(extra, "ExtraSpins"), TraceLoggingUInt32(timerWaits, "TimerWaits"),
            TraceLoggingUInt32(fallbacks, "Fallbacks"), TraceLoggingHexUInt32(rtnVal, "RtnVal"));
    }

    if (outSlot) *outSlot = slot;
    if (outRtnVal) *outRtnVal = rtnVal;

    if (!completed && (waitMode == SunxiKccbWaitExecuted || waitMode == SunxiKccbWaitRtnSlot)) {
        /* The GPU watchdog pings the firmware when this moves (dead firmware -> hard reset). */
        InterlockedIncrement(&rt->KccbTimeouts);
    }
    return completed ? STATUS_SUCCESS : STATUS_IO_TIMEOUT;
}

NTSTATUS SunxiGpuFwPowerOff(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    volatile LONG *revokedFlag)
{
    using namespace sunxi_gpu_fw_boot;

    if (!rt || !rt->Booted || !regBase || IsRevoked(revokedFlag)) return STATUS_DEVICE_NOT_READY;
    PVR_FWIF_KCCB_CMD cmd = {};
    if (!PvrFwKccbBuildPowOff(&cmd, sizeof(cmd), true)) return STATUS_INTERNAL_ERROR;
    ULONG slot = 0u, rtnVal = 0u;
    NTSTATUS s = SunxiGpuFwSendKccbCmd(
        rt, regBase, regLength, revokedFlag,
        &cmd, sizeof(cmd), 250u, SunxiKccbWaitPowerSync, &slot, &rtnVal);
    TraceLoggingWrite(SunxiTrace, "GpuFwBoot",
        TraceLoggingString("PowerOff", "Step"),
        TraceLoggingUInt32(slot, "Slot"),
        TraceLoggingHexUInt32(rtnVal, "RtnVal"),
        TraceLoggingNTStatus(s, "Status"));
    return s;
}

NTSTATUS SunxiGpuFwForcedIdle(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    volatile LONG *revokedFlag,
    bool cancel)
{
    using namespace sunxi_gpu_fw_boot;

    if (!rt || !rt->Booted || !regBase || IsRevoked(revokedFlag)) return STATUS_DEVICE_NOT_READY;
    PVR_FWIF_KCCB_CMD cmd = {};
    if (!PvrFwKccbBuildPowForcedIdle(&cmd, sizeof(cmd),
            cancel ? PVR_POW_CANCEL_FORCED_IDLE : PVR_POW_FORCE_IDLE)) {
        return STATUS_INTERNAL_ERROR;
    }
    ULONG slot = 0u, rtnVal = 0u;
    NTSTATUS s = SunxiGpuFwSendKccbCmd(
        rt, regBase, regLength, revokedFlag,
        &cmd, sizeof(cmd), 250u, SunxiKccbWaitPowerSync, &slot, &rtnVal);
    TraceLoggingWrite(SunxiTrace, "GpuFwBoot",
        TraceLoggingString(cancel ? "CancelForcedIdle" : "ForcedIdle", "Step"),
        TraceLoggingUInt32(slot, "Slot"),
        TraceLoggingHexUInt32(rtnVal, "RtnVal"),
        TraceLoggingNTStatus(s, "Status"));
    return s;
}

NTSTATUS SunxiGpuFwPowerStop(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    const PVR_CORE_PROFILE *prof,
    volatile LONG *revokedFlag)
{
    using namespace sunxi_gpu_fw_boot;

    if (!rt || !regBase || !prof || IsRevoked(revokedFlag)) return STATUS_DEVICE_NOT_READY;

    bool ok = true;
    /* Clear MTS DM associations before idle polling (Linux pvr_fw_stop). */
    Wr32Safe(regBase, regLength, PVR_CR_MTS_INTCTX_THREAD0_DM_ASSOC, 0u, revokedFlag, &ok);
    Wr32Safe(regBase, regLength, PVR_CR_MTS_BGCTX_THREAD0_DM_ASSOC, 0u, revokedFlag, &ok);
    if (!ok) return STATUS_DEVICE_POWER_FAILURE;

    ULONG last32 = 0u;
    ULONGLONG last64 = 0ULL;
    const ULONG pollMs = 200u;
    ULONG failStep = 0u;

    if (!PollCr32Eq(regBase, regLength, PVR_CR_BIF_STATUS_MMU, PVR_CR_BIF_STATUS_MMU_MASK, 0u, pollMs, revokedFlag, &last32)) {
        failStep = 1u;
    } else if (!PollCr32Eq(regBase, regLength, PVR_CR_BIFPM_STATUS_MMU, PVR_CR_BIF_STATUS_MMU_MASK, 0u, pollMs, revokedFlag, &last32)) {
        failStep = 2u;
    } else if (!PollCr32Eq(regBase, regLength, PVR_CR_BIFPM_READS_EXT_STATUS, PVR_CR_BIFPM_READS_EXT_MASK, 0u, pollMs, revokedFlag, &last32)) {
        failStep = 3u;
    } else if (!PollCr64Eq(regBase, regLength, PVR_CR_SLC_STATUS1, PVR_CR_SLC_STATUS1_MASK, 0ULL, pollMs, revokedFlag, &last64)) {
        failStep = 4u;
    } else if (prof->layout_mars > 0u) {
        const ULONG marsMask = PVR_CR_MARS_IDLE_CPU_EN | PVR_CR_MARS_IDLE_MH_SYSARB0_EN;
        if (!PollCr32Eq(regBase, regLength, PVR_CR_MARS_IDLE, marsMask, marsMask, pollMs, revokedFlag, &last32)) {
            failStep = 5u;
        }
    }

    if (failStep != 0u) {
        TraceLoggingWrite(SunxiTrace, "GpuFwBoot",
            TraceLoggingString("PowerStopFail", "Step"),
            TraceLoggingUInt32(failStep, "FailStep"),
            TraceLoggingHexUInt32(last32, "Last32"),
            TraceLoggingHexUInt64(last64, "Last64"));
        return STATUS_IO_TIMEOUT;
    }

    /*
     * Do NOT assert PVR_CR_SOFT_RESET here before sunxi_pep drops PPU_DOMAIN6:
     * resetting the core re-asserts QACTIVE/DEVACTIVE on A733 PCK-600 domain 6,
     * causing DomainSet(PPU_DOMAIN6, PPU_OFF) to time out with CorePwsr=0x8.
     * sunxi_pep PowerDown() drops PPU_DOMAIN6 while MARS is idle, gates GPU0_CLK,
     * and then asserts GPU0_BGR hardware reset.
     */
    rt->Booted = false;
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuFwWarmStart(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    const PVR_CORE_PROFILE *prof,
    ULONG coreClockHz,
    volatile LONG *revokedFlag)
{
    using namespace sunxi_gpu_fw_boot;

    if (!rt || !rt->PageTable.Cpu || !rt->SysInit.Cpu || !rt->RuntimeCfg.Cpu ||
        !regBase || !prof || IsRevoked(revokedFlag)) {
        return STATUS_DEVICE_NOT_READY;
    }

    if (coreClockHz != 0u) {
        rt->CoreClockHz = coreClockHz;
        auto *rcfg = reinterpret_cast<volatile PVR_FWIF_RUNTIME_CFG *>(rt->RuntimeCfg.Cpu);
        rcfg->core_clock_speed = coreClockHz;
    }

    auto *sysinit = reinterpret_cast<volatile PVR_FWIF_SYSINIT *>(rt->SysInit.Cpu);
    if (coreClockHz != 0u) {
        sysinit->initial_core_clock_speed = coreClockHz;
    }
    sysinit->firmware_started = 0u;

    auto *bootStagePtr = reinterpret_cast<volatile ULONG *>(
        rt->Data.Cpu + rt->BootDataOff + PVR_MIPS_BOOT_STAGE_OFFSET);
    *bootStagePtr = 0u;
    KeMemoryBarrier();

    NTSTATUS s = HwStartMipsCore(rt, regBase, regLength, prof, revokedFlag);
    if (!NT_SUCCESS(s)) {
        return s;
    }

    /* Fast spin for the first 20 ms (typical MIPS warm boot is ~1 ms), then sleep 1 ms. */
    LARGE_INTEGER qpf = {};
    const LONGLONG q0 = KeQueryPerformanceCounter(&qpf).QuadPart;
    const ULONGLONG t0 = KeQueryInterruptTime();
    const ULONGLONG deadline = t0 + static_cast<ULONGLONG>(kBootTimeoutMs) * 10000ULL;
    ULONG spins = 0u;
    ULONG started = 0u;
    for (;;) {
        if (IsRevoked(revokedFlag)) return STATUS_DEVICE_POWER_FAILURE;
        KeMemoryBarrier();
        started = sysinit->firmware_started;
        if (started != 0u) break;
        if (KeQueryInterruptTime() >= deadline) break;
        if (spins < 400u) {
            KeStallExecutionProcessor(50u);
            ++spins;
        } else {
            DelayMs(1u);
        }
    }

    const LONGLONG q1 = KeQueryPerformanceCounter(nullptr).QuadPart;
    const ULONG elapsedUs = (qpf.QuadPart > 0)
        ? static_cast<ULONG>((q1 - q0) * 1000000LL / qpf.QuadPart)
        : 0u;
    if (started == 0u) {
        TraceLoggingWrite(SunxiTrace, "GpuFwBoot",
            TraceLoggingString("WarmStartTimeout", "Step"),
            TraceLoggingUInt32(*bootStagePtr, "BootStage"),
            TraceLoggingUInt32(elapsedUs, "ElapsedUs"));
        SunxiGpuFwHalt(rt, regBase, regLength, revokedFlag);
        return STATUS_IO_TIMEOUT;
    }

    rt->Booted = true;
    TraceLoggingWrite(SunxiTrace, "GpuFwBoot",
        TraceLoggingString("WarmStartOk", "Step"),
        TraceLoggingUInt32(elapsedUs, "ElapsedUs"),
        TraceLoggingUInt32(rt->CoreClockHz, "CoreClockHz"));
    return STATUS_SUCCESS;
}

bool SunxiGpuFwIsKccbIdle(const SUNXI_GPU_FW_RUNTIME *rt)
{
    if (!rt || !rt->KccbCtrl.Cpu) return true;
    const auto *ctrl = reinterpret_cast<volatile const PVR_CCB_CTRL *>(rt->KccbCtrl.Cpu);
    return (ctrl->read_offset & ctrl->wrap_mask) == (ctrl->write_offset & ctrl->wrap_mask);
}

ULONG SunxiGpuFwReadPowState(const SUNXI_GPU_FW_RUNTIME *rt)
{
    if (!rt || !rt->SysData.Cpu) return PVR_FWIF_POW_OFF;
    return *reinterpret_cast<volatile const ULONG *>(rt->SysData.Cpu + PVR_FWIF_SYSDATA_POW_STATE_OFF);
}

NTSTATUS SunxiGpuFwHealthCheckPing(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    volatile LONG *revokedFlag,
    ULONG *outSlot,
    ULONG *outRtnVal)
{
    using namespace sunxi_gpu_fw_boot;

    if (!rt || !rt->Booted || !regBase || IsRevoked(revokedFlag)) return STATUS_DEVICE_NOT_READY;

    UCHAR cmdSlot[PVR_FW_KCCB_CMD_BYTES] = {};
    PvrMipsBuildHealthCheckCmd(cmdSlot, sizeof(cmdSlot));

    ULONG slot = 0u;
    ULONG rtnVal = 0u;
    const NTSTATUS st = SunxiGpuFwSendKccbCmd(
        rt, regBase, regLength, revokedFlag,
        cmdSlot, sizeof(cmdSlot), kPingTimeoutMs, SunxiKccbWaitExecuted, &slot, &rtnVal);

    if (outSlot) *outSlot = slot;
    if (outRtnVal) *outRtnVal = rtnVal;

    const auto *ctrl = reinterpret_cast<volatile const PVR_CCB_CTRL *>(rt->KccbCtrl.Cpu);
    const ULONG kRoff = ctrl->read_offset;
    const ULONG kWoff = ctrl->write_offset;
    const auto *osdata = reinterpret_cast<volatile const PVR_FWIF_OSDATA *>(rt->OsData.Cpu);
    const ULONG cmdsExecuted = osdata->kccb_cmds_executed;
    TraceLoggingWrite(SunxiTrace, "GpuFwBoot",
        TraceLoggingString("HealthCheckPing", "Step"),
        TraceLoggingUInt32(slot, "Slot"),
        TraceLoggingHexUInt32(rtnVal, "RtnVal"),
        TraceLoggingUInt32(kRoff, "KccbReadOff"),
        TraceLoggingUInt32(kWoff, "KccbWriteOff"),
        TraceLoggingUInt32(cmdsExecuted, "KccbCmdsExecuted"),
        TraceLoggingNTStatus(st, "Status"));
    return st;
}

NTSTATUS SunxiGpuFwCoreClockChanged(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    volatile LONG *revokedFlag,
    ULONG coreClockHz)
{
    using namespace sunxi_gpu_fw_boot;

    if (!rt || !rt->Booted || !regBase || coreClockHz == 0u || IsRevoked(revokedFlag)) return STATUS_DEVICE_NOT_READY;

    rt->CoreClockHz = coreClockHz;
    if (rt->RuntimeCfg.Cpu) {
        auto *rcfg = reinterpret_cast<volatile PVR_FWIF_RUNTIME_CFG *>(rt->RuntimeCfg.Cpu);
        rcfg->core_clock_speed = coreClockHz;
        KeMemoryBarrier();
    }

    /* Linux pvr_rogue_fwif.h: ROGUE_FWIF_KCCB_CMD_CORECLKSPEEDCHANGE = 204,
     * cmd_data (8-byte aligned, offset 8) = struct { u32 new_clock_speed; }. */
    constexpr ULONG kCmdCoreClkSpeedChange = 204u | PVR_FWIF_CMD_MAGIC_SHIFTED;
    UCHAR cmdSlot[PVR_FW_KCCB_CMD_BYTES] = {};
    RtlCopyMemory(cmdSlot, &kCmdCoreClkSpeedChange, sizeof(ULONG));
    RtlCopyMemory(cmdSlot + 8, &coreClockHz, sizeof(ULONG));

    ULONG slot = 0u, rtnVal = 0u;
    const NTSTATUS st = SunxiGpuFwSendKccbCmd(
        rt, regBase, regLength, revokedFlag,
        cmdSlot, sizeof(cmdSlot), kPingTimeoutMs, SunxiKccbWaitExecuted, &slot, &rtnVal);
    TraceLoggingWrite(SunxiTrace, "GpuFwCoreClock",
        TraceLoggingUInt32(coreClockHz, "CoreClockHz"),
        TraceLoggingUInt32(slot, "Slot"),
        TraceLoggingHexUInt32(rtnVal, "RtnVal"),
        TraceLoggingNTStatus(st, "Status"));
    return st;
}

NTSTATUS SunxiGpuFwSetLogType(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    volatile LONG *revokedFlag,
    ULONG logType)
{
    using namespace sunxi_gpu_fw_boot;

    if (!rt || !rt->Booted || !regBase || !rt->TraceBufCtrl.Cpu || IsRevoked(revokedFlag)) return STATUS_DEVICE_NOT_READY;

    auto *tbuf = reinterpret_cast<volatile PVR_FWIF_TRACEBUF *>(rt->TraceBufCtrl.Cpu);
    tbuf->log_type = logType;
    KeMemoryBarrier();

    /* Linux pvr_fw_trace.c update_logtype: ROGUE_FWIF_KCCB_CMD_LOGTYPE_UPDATE = 206, no data. */
    constexpr ULONG kCmdLogTypeUpdate = 206u | PVR_FWIF_CMD_MAGIC_SHIFTED;
    UCHAR cmdSlot[PVR_FW_KCCB_CMD_BYTES] = {};
    RtlCopyMemory(cmdSlot, &kCmdLogTypeUpdate, sizeof(ULONG));

    ULONG slot = 0u, rtnVal = 0u;
    const NTSTATUS st = SunxiGpuFwSendKccbCmd(
        rt, regBase, regLength, revokedFlag,
        cmdSlot, sizeof(cmdSlot), kPingTimeoutMs, SunxiKccbWaitExecuted, &slot, &rtnVal);
    TraceLoggingWrite(SunxiTrace, "GpuFwLogType",
        TraceLoggingHexUInt32(logType, "LogType"),
        TraceLoggingUInt32(slot, "Slot"),
        TraceLoggingHexUInt32(rtnVal, "RtnVal"),
        TraceLoggingNTStatus(st, "Status"));
    return st;
}
