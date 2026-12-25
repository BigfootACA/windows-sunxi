#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include "sunxi_gpu_power_interface.h"
#include "gpu_bo.hxx"
#include "gpu_power_client.hxx"
#include "gpu_fw_boot.hxx"
#include "gpu_submit.hxx"
extern "C" {
#include "pvr_regs.h"
#include "pvr_bvnc.h"
#include "pvr_fw.h"
#include "pvr_ccb.h"
#include "sunxi_gpu_uapi.h"
}

typedef enum _SUNXI_GPU_ARCH {
    SunxiGpuArchNone    = 0,
    SunxiGpuArchPowerVR = 1, /* A733 / T736: Imagination BXM-4-64 (Rogue/Volcanic) */
    SunxiGpuArchMali    = 2, /* A523 / T527: Arm Mali G57 */
} SUNXI_GPU_ARCH;

struct SUNXI_GPU_ACCEL_CLIENTS;

struct SUNXI_GPU_BACKEND {
    SUNXI_GPU_ARCH Arch;
    PUCHAR RegBase;
    ULONGLONG RegPhysBase;
    ULONG RegLength;
    bool Mapped;
    bool PowerLeaseHeld;
    bool Ready;
    bool FwBooted;

    SUNXI_GPU_POWER_CLIENT PowerClient;
    SUNXI_GPU_POWER_LEASE Lease;
    SUNXI_GPU_FW_RUNTIME FwRt;
    PVR_CORE_PROFILE Profile;
    char FwName[32];

    /* Uncached KCCB / FWCCB shared rings */
    PVR_CCB_CTRL *KccbCtrl;
    UCHAR *KccbRingBuf;
    PVR_CCB_CTRL *FwccbCtrl;
    UCHAR *FwccbRingBuf;
    PVR_CCB_RING Kccb;
    PVR_CCB_RING Fwccb;
    KMUTEX SubmitLock;

    volatile LONG64 NextFenceSeq;
    volatile LONG64 CompletedFenceSeq;
    /* FWCCB FREELISTS_RECONSTRUCTION seen in the DPC; answered at PASSIVE. */
    volatile LONG FlReconPending;
    volatile LONG ErroredSyncs;     /* UFO checkpoints errored by FW recovery */
    volatile LONG ResetPending;     /* FWCCB context reset seen; scrub at PASSIVE */
    ULONG FlReconCount;
    ULONG FlReconIds[16];
    /* FWCCB FREELIST_GROW seen in the DPC (one freelist id each); answered at
     * PASSIVE by the watchdog thread, which the DPC wakes with WdKick. */
    volatile LONG FlGrowPending;
    volatile LONG FlGrowIds[8];     /* 0 = free slot */
    volatile LONG IrqPending;
    volatile LONG IrqCount;         /* GPU interrupts taken by the ISR */
    volatile LONG DpcCount;         /* DPCs that found one pending */

    /*
     * GPU watchdog (hang detection and hard reset). The GPU work arrives
     * through private escapes, so dxgkrnl never sees a stuck job and TDR
     * never fires; without this a hung GPU needed a reboot of the board.
     */
    UCHAR *FwImage;                 /* firmware file, kept to reboot it in place */
    SIZE_T FwImageBytes;
    KEVENT WdStop;
    KEVENT WdKick;                  /* a firmware request waits (FlGrow / FlRecon) */
    PVOID WdThread;                 /* referenced thread object, nullptr when not running */
    /*
     * GPU DVFS governor (power interface v2): samples whether a job is in
     * flight every few ms and asks sunxi_pep for a faster or slower level;
     * after a clock change it tells the firmware (runtime cfg + KCCB
     * CORECLKSPEEDCHANGE).
     */
    KEVENT GovStop;
    PVOID GovThread;                /* referenced thread object, nullptr when not running */
    SUNXI_GPU_PERF_INFO Perf;       /* levels, read when the governor starts */
    ULONG DvfsChanges;              /* clock changes told to the firmware */
    volatile LONG RecoverRequest;   /* DEBUG_RECOVER escape: hard reset at the next tick */
    ULONG RecoverCount;             /* hard resets since the adapter started */
    ULONG RecoverFailures;          /* hard resets whose firmware reboot failed */
    ULONG RecoverFailStreak;        /* failed in a row; the watchdog gives up at kRecoverMaxFailStreak */
    ULONGLONG LastRecoverTime;      /* KeQueryInterruptTime() at the end of the last hard reset */
    bool FwLost;                    /* the firmware was running and a hard reset could not bring it back */
    bool DeviceLost;                /* gave up: only a device restart helps */
    /*
     * Escapes wait out a hard reset instead of seeing "firmware not ready"
     * (which Mesa turns into VK_ERROR_DEVICE_LOST): an escape counts itself
     * in ActiveEscapes, and if Recovering is set it backs out and waits for
     * RecoverIdle; the reset sets Recovering and lets ActiveEscapes drain.
     */
    volatile LONG Recovering;
    volatile LONG ActiveEscapes;
    KEVENT RecoverIdle;             /* signalled while no hard reset is running */

    SUNXI_GPU_MEM_MGR Mem;
    SUNXI_GPU_SUBMIT_MGR Submit;

    /*
     * G2D and video engine clients (gpu_accel_clients.hxx). They belong to the
     * adapter, which sets this after SunxiGpuBackendStart (that clears the
     * whole structure); nullptr = no accelerators.
     */
    SUNXI_GPU_ACCEL_CLIENTS *Accel;

    /*
     * WDDM Runtime Power Management (PoFx Component 0 = PowerVR_GPU_Core F0/F1
     * + D3 suspend/resume via sunxi_pep power lease + MIPS FW warm boot).
     */
    HANDLE PmDxgHandle;
    VOID (NTAPI *PmSetActive)(HANDLE, ULONG);
    VOID (NTAPI *PmSetIdle)(HANDLE, ULONG);
    VOID (NTAPI *PmCompleteFState)(HANDLE, ULONG);
    NTSTATUS (NTAPI *PmSyncExec)(HANDLE, BOOLEAN (NTAPI *)(PVOID), PVOID, ULONG, PBOOLEAN);
    KSPIN_LOCK PmLock;
    KEVENT PmWorkEvent;             /* SynchronizationEvent: wakes PmWorker on F-state request */
    KEVENT PmAwakeEvent;            /* NotificationEvent: signaled while GPU is awake in F0 */
    KEVENT PmStopEvent;             /* NotificationEvent: stops PmWorker */
    PVOID PmThread;
    bool PmEnabled;
    volatile LONG PmPoFxRegistered; /* 1 after DxgkDdiPowerRuntimeSetDeviceHandle(non-NULL) */
    volatile LONG PmPoFxActive;     /* 1 = holding a DxgkCbSetPowerComponentActive ref */
    volatile LONG PmUseRefs;        /* in-flight host callers requiring GPU HW/FW awake */
    volatile LONG PmCurrentFState;  /* 0 = F0 (active), 1 = F1 (idle/power-gated) */
    volatile LONG PmPendingFState;  /* target F-state requested by WddmSetPowerComponentFState */
    volatile LONG PmTransitionPending; /* 1 while async F-state transition awaits completion */
    volatile LONG PmHwOff;          /* 1 while GPU_CORE lease is released (PCK_GPU/PLL OFF) */
    ULONG PmLastCoreClockHz;        /* cached clock while PmHwOff == 1 */
    ULONGLONG PmLastActivityTime;   /* KeQueryInterruptTime() of last GPU submit / PmPut */
    ULONGLONG PmOffStartTime;       /* KeQueryInterruptTime() when GPU entered PmHwOff */
    ULONGLONG PmTotalOffUs;         /* cumulative microseconds spent hardware power-gated */
    ULONG PmSuspendCount;           /* successful F0 -> F1 hardware power-gates */
    ULONG PmResumeCount;            /* successful F1 -> F0 warm resumes */
    ULONG PmFailCount;              /* failed suspend/resume attempts */
    ULONG PmLastSuspendUs;          /* duration of last F0 -> F1 power-gate (us) */
    ULONG PmLastResumeUs;           /* duration of last F1 -> F0 warm resume (us) */
};

/* Registry Parameters\GpuJobStallMs: no-progress time that triggers a hard reset (0 = check off). */
extern ULONG g_SunxiGpuJobStallMs;
/* Parameters\GpuDvfsGovernor: 0 = keep the level the lease powered up at (no GPU DVFS). */
extern ULONG g_SunxiGpuDvfsGovernor;
extern ULONG g_SunxiGpuFwDeadlineMs;   /* Parameters\FwDeadlineMs: firmware context max_deadline_ms */
extern ULONG g_SunxiGpuFwLogType;   /* Parameters\FwLogType: firmware trace log_type, 0 = off */
extern ULONG g_SunxiGpuFwApmLatencyMs;   /* Parameters\FwApmLatencyMs: firmware active power management latency */
extern ULONG g_SunxiGpuFwCachePolicy;    /* Parameters\FwCachePolicy: bit 0 firmware code, bit 1 firmware data cached (MIPS) */
extern ULONG g_SunxiGpuFwCtxSwitch;      /* Parameters\FwCtxSwitch: 0=off, 1=default (GEOM|FRAG|CDM + FAST), or custom mask */
extern ULONG g_SunxiGpuWaitBoost;        /* Parameters\WaitBoost: jobs the CPU waits for go before the process's other work (gpu_submit.cxx) */
extern ULONG g_SunxiGpuFwHcsDeadlineMs;/* Parameters\FwHcsDeadlineMs: Hard Context Switch deadline ms (0=off) */
extern ULONG g_SunxiGpuRuntimePm;        /* Parameters\GpuRuntimePm: 0=off, 1=PoFx F0/F1 + D3 power-gating (default 1) */
extern ULONG g_SunxiGpuIdleSuspendMs;    /* Parameters\GpuIdleSuspendMs: idle ms before dropping PoFx active (default 2000) */
extern ULONG g_SunxiGpuDvfsFloorKhz;     /* Parameters\GpuDvfsFloorKhz: governor floor while busy, 0 = none */
extern ULONG g_SunxiGpuKickWaitExecuted; /* Parameters\KickWaitExecuted: job kicks wait for the firmware (default 0) */
extern ULONG g_SunxiGpuScanoutTfbd;      /* Parameters\GpuScanoutTfbd: DE352 TFBD compressed scanout (default 1) */
extern ULONG g_SunxiGpuScanoutTfbdMaxWidth; /* Parameters\GpuScanoutTfbdMaxWidth: max width for TFBD (default 4096 via VI0) */
/*
 * Registry Parameters\GpuDebugEscapes, bits: 1 enables the DEBUG_STALL /
 * DEBUG_RECOVER escapes; 2 makes every contiguous BO come from the allocator
 * that moves pages (SunxiGpuMemDebugForceRuns), to test that path at will.
 */
extern ULONG g_SunxiGpuDebugEscapes;

VOID SunxiGpuBackendInit(SUNXI_GPU_BACKEND *gpu);

/*
 * Hard reset: halt the firmware, complete the jobs in flight as dropped,
 * rebuild every client firmware object in place and boot the firmware again.
 * PASSIVE_LEVEL; takes Submit.Lock, Submit.MmuFlushLock and SubmitLock.
 * Called by the watchdog thread.
 */
NTSTATUS SunxiGpuBackendRecover(SUNXI_GPU_BACKEND *gpu, const char *reason);

/*
 * Probe and map GPU MMIO only when SUNXI_GPU_FEAT_GPU_CORE is enabled in the
 * effective feature mask AND firmware supplies the GPU MMIO window (0x01800000).
 * Hardware register reads remain strictly blocked until a verified power lease
 * is active (fail-closed).
 */
NTSTATUS SunxiGpuBackendStart(
    SUNXI_GPU_BACKEND *gpu,
    SUNXI_GPU_ARCH arch,
    PCM_RESOURCE_LIST translated,
    ULONG effectiveFeatureMask);

/* Attach a verified power lease and safely probe live BVNC + initialize KCCB/FWCCB. */
NTSTATUS SunxiGpuBackendAttachPowerLease(
    SUNXI_GPU_BACKEND *gpu,
    const SUNXI_GPU_POWER_LEASE *lease);

VOID SunxiGpuBackendRevokePowerLease(SUNXI_GPU_BACKEND *gpu);
VOID SunxiGpuBackendStop(SUNXI_GPU_BACKEND *gpu);

/* ISR / DPC handlers (no-op returning FALSE when GPU_CORE is off or unpowered). */
BOOLEAN SunxiGpuBackendInterrupt(SUNXI_GPU_BACKEND *gpu);
VOID SunxiGpuBackendDpc(SUNXI_GPU_BACKEND *gpu);

/* WDDM DxgkDdiEscape dispatcher for sunxi_gpu_uapi.h requests. */
NTSTATUS SunxiGpuBackendEscape(
    SUNXI_GPU_BACKEND *gpu,
    ULONG effectiveFeatureMask,
    PVOID privateData,
    ULONG privateDataSize);

/* Hard-reset PowerVR silicon, reset FW objects, reload MIPS FW, and verify health ping. */
NTSTATUS SunxiGpuBackendRecover(SUNXI_GPU_BACKEND *gpu, const char *reason);
BOOLEAN SunxiGpuBackendHasHungWork(SUNXI_GPU_BACKEND *gpu);

/* WDDM Runtime Power Management (PoFx Component 0 + D3) hooks. */
VOID SunxiGpuPmBindAndStart(
    SUNXI_GPU_BACKEND *gpu,
    HANDLE dxgHandle,
    VOID (NTAPI *setActive)(HANDLE, ULONG),
    VOID (NTAPI *setIdle)(HANDLE, ULONG),
    VOID (NTAPI *completeFState)(HANDLE, ULONG),
    NTSTATUS (NTAPI *syncExec)(HANDLE, BOOLEAN (NTAPI *)(PVOID), PVOID, ULONG, PBOOLEAN));
VOID SunxiGpuPmStop(SUNXI_GPU_BACKEND *gpu);
VOID SunxiGpuPmSetPoFxRegistered(SUNXI_GPU_BACKEND *gpu, bool registered);
NTSTATUS SunxiGpuPmOnSetFState(SUNXI_GPU_BACKEND *gpu, ULONG fState);
NTSTATUS SunxiGpuPmGet(SUNXI_GPU_BACKEND *gpu);
VOID SunxiGpuPmPut(SUNXI_GPU_BACKEND *gpu);
VOID SunxiGpuPmNoteActivity(SUNXI_GPU_BACKEND *gpu);
VOID SunxiGpuPmSuspendForD3(SUNXI_GPU_BACKEND *gpu);
VOID SunxiGpuPmResumeFromD3(SUNXI_GPU_BACKEND *gpu);

struct SunxiGpuPmScope {
    SUNXI_GPU_BACKEND *Gpu;
    NTSTATUS Status;
    bool Held;
    explicit SunxiGpuPmScope(SUNXI_GPU_BACKEND *g) : Gpu(g), Status(STATUS_SUCCESS), Held(false) {
        if (Gpu) {
            Status = SunxiGpuPmGet(Gpu);
            Held = NT_SUCCESS(Status);
        }
    }
    ~SunxiGpuPmScope() {
        if (Held && Gpu) SunxiGpuPmPut(Gpu);
    }
};
