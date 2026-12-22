#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
extern "C" {
#include "pvr_fw_mips.h"
}

struct SUNXI_GPU_BACKEND;

/*
 * Windows WDM PowerVR MIPS Firmware Runtime Loader & Boot Engine.
 *
 * Loads rogue_<B>.<V>.<N>.<C>_v1.fw at runtime from (in priority order):
 *   1. DriverStore package directory alongside sunxi_gpu.sys (Service ImagePath)
 *   2. Parameters\FirmwareDirectory (populated with %13% by sunxi_gpu.inf)
 *   3. Legacy fallback \SystemRoot\System32\drivers\sunxi_gpu\<fw_name>
 * (never embedded in sunxi_gpu.sys; fail-closed if absent or BVNC mismatch).
 */

struct SUNXI_GPU_FW_MEM {
    UCHAR *Cpu;
    PHYSICAL_ADDRESS Phys;
    ULONG Size;
    ULONG FwOffset;
    ULONG FwAddr;
};

struct SUNXI_GPU_FW_RUNTIME {
    bool Booted;
    ULONG CoreClockHz;
    ULONG CoreCount;
    ULONG PhysBusWidth;
    ULONG NextDynOffset;
    ULONG KccbSlotCount;
    ULONG KccbSlotBytes;
    ULONG FwccbSlotCount;
    ULONG FwccbSlotBytes;
    /* KCCB commands the firmware did not execute in time (kept across an in-place reboot). */
    volatile LONG KccbTimeouts;
    /*
     * Set by the hard reset before it takes the submit locks: KCCB commands
     * are not queued and running KCCB waits end at once, so a thread that
     * holds a submit lock while it waits for the dead firmware (cleanups of
     * dead processes, MMU flushes) lets the reset in instead of timing out
     * command after command.
     */
    volatile LONG AbortWaits;

    /* 4096-page (16 MiB) dynamic MIPS FW heap occupancy bitmap (1 bit per 4 KiB page) */
    ULONG DynPageBitmap[128];
    ULONG DynPagesPeak;         /* most object pages in use at once (statistics) */

    /* MIPS 16 KiB page table (4 x 4 KiB pages) */
    SUNXI_GPU_FW_MEM PageTable;

    /* ELF sections */
    SUNXI_GPU_FW_MEM Code;
    SUNXI_GPU_FW_MEM Data;
    SUNXI_GPU_FW_MEM CoreCode;
    SUNXI_GPU_FW_MEM CoreData;
    ULONG BootCodeOff;
    ULONG BootDataOff;
    ULONG ExcCodeOff;
    ULONG StackOff;

    /* Config heap objects (0xC0FD0000 / 0xC0FE0000 / 0xC0FF0000) */
    SUNXI_GPU_FW_MEM ConnCtl;
    SUNXI_GPU_FW_MEM OsInit;
    SUNXI_GPU_FW_MEM SysInit;

    /* Dynamic FW heap objects (0xC0100000+) */
    SUNXI_GPU_FW_MEM KccbCtrl;
    SUNXI_GPU_FW_MEM KccbRing;
    SUNXI_GPU_FW_MEM KccbRtn;
    SUNXI_GPU_FW_MEM FwccbCtrl;
    SUNXI_GPU_FW_MEM FwccbRing;
    SUNXI_GPU_FW_MEM HwrInfo;
    SUNXI_GPU_FW_MEM SysData;
    SUNXI_GPU_FW_MEM OsData;
    SUNXI_GPU_FW_MEM RuntimeCfg;
    SUNXI_GPU_FW_MEM TraceBufCtrl;
    SUNXI_GPU_FW_MEM TraceBuf0;
    SUNXI_GPU_FW_MEM TraceBuf1;
    SUNXI_GPU_FW_MEM GpuUtilFwcb;
    SUNXI_GPU_FW_MEM FaultPage;
    SUNXI_GPU_FW_MEM PowerSync;
    SUNXI_GPU_FW_MEM MmuCacheSync;
};

NTSTATUS SunxiGpuLoadFirmwareFile(
    const char *fwFilename,
    UCHAR **outBuf,
    SIZE_T *outBytes);

NTSTATUS SunxiGpuFwBoot(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    ULONGLONG regPhysBase,
    const PVR_CORE_PROFILE *prof,
    ULONG coreClockHz,
    const UCHAR *fwBytes,
    SIZE_T fwSize,
    volatile LONG *revokedFlag);

/*
 * Hard reset support. SunxiGpuFwHalt holds the core in soft reset and marks
 * the runtime not booted, without freeing anything. SunxiGpuFwReboot then
 * boots the same image again in place: the page table and every firmware
 * heap allocation (the firmware's own and the client objects) keep their
 * addresses; the caller re-initialises the client objects in between.
 * A failed reboot leaves the core halted and the memory allocated.
 */
VOID SunxiGpuFwHalt(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    volatile LONG *revokedFlag);

NTSTATUS SunxiGpuFwReboot(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    ULONGLONG regPhysBase,
    const PVR_CORE_PROFILE *prof,
    const UCHAR *fwBytes,
    SIZE_T fwSize,
    volatile LONG *revokedFlag);

NTSTATUS SunxiGpuFwAllocObj(
    SUNXI_GPU_FW_RUNTIME *rt,
    ULONG sizeBytes,
    bool uncached,
    SUNXI_GPU_FW_MEM *out);

VOID SunxiGpuFwFreeObj(
    SUNXI_GPU_FW_RUNTIME *rt,
    SUNXI_GPU_FW_MEM *mem);

/* Pages of the firmware heap that objects can use: in use now, and in all. */
VOID SunxiGpuFwGetHeapPages(
    const SUNXI_GPU_FW_RUNTIME *rt,
    ULONG *outUsed,
    ULONG *outTotal);

typedef enum _SUNXI_KCCB_WAIT_MODE {
    SunxiKccbWaitNone      = 0,
    SunxiKccbWaitExecuted  = 1, /* Wait for KCCB read_offset + kccb_cmds_executed (HEALTH_CHECK, KICK) */
    SunxiKccbWaitRtnSlot   = 2, /* Wait for rtn[slot] & PVR_KCCB_RTN_CMD_EXECUTED (MMUCACHE, CLEANUP) */
    SunxiKccbWaitPowerSync = 3, /* Clear *PowerSync and wait for *PowerSync != 0 (POW_OFF) */
} SUNXI_KCCB_WAIT_MODE;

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
    ULONG *outRtnVal);

NTSTATUS SunxiGpuFwPowerOff(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    volatile LONG *revokedFlag);

NTSTATUS SunxiGpuFwForcedIdle(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    volatile LONG *revokedFlag,
    bool cancel);

NTSTATUS SunxiGpuFwPowerStop(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    const PVR_CORE_PROFILE *prof,
    volatile LONG *revokedFlag);

NTSTATUS SunxiGpuFwWarmStart(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    const PVR_CORE_PROFILE *prof,
    ULONG coreClockHz,
    volatile LONG *revokedFlag);

bool SunxiGpuFwIsKccbIdle(const SUNXI_GPU_FW_RUNTIME *rt);
ULONG SunxiGpuFwReadPowState(const SUNXI_GPU_FW_RUNTIME *rt);

NTSTATUS SunxiGpuFwHealthCheckPing(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    volatile LONG *revokedFlag,
    ULONG *outSlot,
    ULONG *outRtnVal);

/* Change the firmware trace's log_type at run time (KCCB LOGTYPE_UPDATE). */
NTSTATUS SunxiGpuFwSetLogType(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    volatile LONG *revokedFlag,
    ULONG logType);

/*
 * The core clock changed (GPU DVFS): store it in the runtime config (the
 * firmware's timer-tick base) and rt->CoreClockHz (used by an in-place
 * reboot), then send KCCB CORECLKSPEEDCHANGE. Caller holds SubmitLock.
 */
NTSTATUS SunxiGpuFwCoreClockChanged(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    volatile LONG *revokedFlag,
    ULONG coreClockHz);

VOID SunxiGpuFwStop(
    SUNXI_GPU_FW_RUNTIME *rt,
    PUCHAR regBase,
    ULONG regLength,
    volatile LONG *revokedFlag);

/*
 * Opt-in end-to-end MIPS firmware boot & KCCB HEALTH_CHECK self-test
 * (Parameters\GpuFwBootSelfTest == 1). Strictly acquires PEP lease first.
 */
VOID SunxiGpuRunFwBootSelfTest(SUNXI_GPU_BACKEND *gpu, PCM_RESOURCE_LIST translated);
