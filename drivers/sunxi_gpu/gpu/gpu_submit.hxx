#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include "gpu_fw_boot.hxx"
extern "C" {
#include "pvr_fwif_submit.h"
#include "sunxi_gpu_uapi.h"
}

struct SUNXI_GPU_BACKEND;

constexpr ULONG kSunxiGpuMaxFwVms       = 128u;
/*
 * Free lists and HWRT data sets, for all processes together. An idle desktop
 * with 18 D3D devices already holds about 100 of each (every device keeps the
 * render states of its recent target sizes); 256 ran out when many targets of
 * new sizes were rendered at once (RDP reconnect at another resolution), and
 * the create escape failed. The firmware heap is the next limit: one page per
 * free list and three per HWRT data set, out of about 3000 free pages.
 */
constexpr ULONG kSunxiGpuMaxFreeLists   = 768u;
constexpr ULONG kSunxiGpuMaxHwrts       = 768u;
constexpr ULONG kSunxiGpuMaxFwCtxs      = 256u;
constexpr ULONG kSunxiGpuMaxFlSlabs     = 64u;
constexpr ULONG kSunxiGpuCccbBytes      = 16u * 1024u; /* 16 KiB power-of-two client CCB */
constexpr ULONG kSunxiGpuFenceSlotBase  = 16u;         /* DWORDs 16..527 in 4 KiB FencePage */
constexpr ULONG kSunxiGpuFenceSlotCount = 512u;        /* Power-of-two per-job one-shot UFO slots */
constexpr ULONG kSunxiGpuGfSlotBase     = 528u;        /* DWORDs 528..1023 in 4 KiB FencePage */
constexpr ULONG kSunxiGpuGfSlotCount    = 496u;        /* Per-combined-job GEOM->FRAG UFO slots */

/*
 * A context that was in flight in this many hard resets, each within
 * kSunxiGpuCtxHitWindow100ns of the previous one, is refused further work.
 */
constexpr ULONG kSunxiGpuCtxMaxResetHits = 3u;
constexpr ULONGLONG kSunxiGpuCtxHitWindow100ns = 30ull * 1000ull * 10000ull; /* 30 s */

struct SUNXI_GPU_FW_VM_OBJ {
    bool InUse;
    ULONG VmHandle;
    HANDLE OwnerPid;
    ULONGLONG PcPhysAddr;    /* kept to rebuild MemCtx after a firmware reset */
    SUNXI_GPU_FW_MEM MemCtx; /* PVR_FWIF_FWMEMCONTEXT */
};

struct SUNXI_GPU_FW_FL_SLAB {
    UCHAR *Cpu;
    PHYSICAL_ADDRESS Phys;
    ULONG NumPages;
};

struct SUNXI_GPU_FW_FL_OBJ {
    bool InUse;
    ULONG Handle;
    ULONG VmHandle;
    HANDLE OwnerPid;
    SUNXI_GPU_FW_MEM FreeList; /* PVR_FWIF_FREELIST */
    ULONG SlabCount;
    SUNXI_GPU_FW_FL_SLAB Slabs[kSunxiGpuMaxFlSlabs];
    /* Creation parameters, kept to rebuild the list after a firmware reset. */
    ULONGLONG BaseDevAddr;
    ULONG InitPages;
    ULONG MaxPages;
    ULONG GrowPages;
    ULONG CurPages;             /* pages in the list now: InitPages + what FREELIST_GROW added */
    bool PinnedAtReset;         /* scratch, hard reset only: a kept HWRT holds pages of it */
};

struct SUNXI_GPU_FW_HWRT_OBJ {
    bool InUse;
    ULONG Handle;
    ULONG VmHandle;
    HANDLE OwnerPid;
    ULONG LocalFlHandle;
    ULONG GlobalFlHandle;
    /*
     * One firmware heap allocation for the three objects below, which are
     * views into it. Separate allocations cost three pages of the 16 MiB
     * firmware heap per HWRT data set, and that heap ran out before the
     * table did.
     */
    SUNXI_GPU_FW_MEM Block;
    SUNXI_GPU_FW_MEM Common;    /* PVR_FWIF_HWRTDATA_COMMON (view into Block) */
    SUNXI_GPU_FW_MEM Data[2];   /* Double-buffered PVR_FWIF_HWRTDATA (views into Block) */
    SUNXI_GPU_ESC_HWRT_CREATE Req; /* creation parameters, kept to rebuild after a firmware reset */
    bool InFlightAtReset;       /* scratch, hard reset only: a dropped job was using it */
    /*
     * Fence of the last render job that used each of the two HWRT data. The
     * next render into the same one must not start its geometry before that
     * job's fragment phase is done (see SunxiGpuSubmitJob).
     */
    ULONGLONG LastJobFence[2];
};

struct SUNXI_GPU_FW_QUEUE {
    bool Active;
    ULONG Dm;
    ULONG CtxOffset;            /* Offset inside CtxObj (0 for GEOM/CDM/TDM, 152 for FRAG) */
    SUNXI_GPU_FW_MEM CccbCtrl;  /* PVR_FWIF_CCCB_CTL */
    SUNXI_GPU_FW_MEM CccbRing;  /* 16 KiB CCCB buffer */
    SUNXI_GPU_FW_MEM CtxState;  /* Suspend state buffer */
    PVR_CCCB_WRITER Writer;
    ULONG Prio;                 /* the priority the firmware has, or will have after the queued commands */
};

struct SUNXI_GPU_FW_CTX_OBJ {
    bool InUse;
    ULONG CtxHandle;
    ULONG VmHandle;
    HANDLE OwnerPid;
    ULONG CtxType;              /* 1=Render(GEOM+FRAG), 2=Compute(CDM), 3=Transfer(TDM), 4=TransferFrag */
    ULONG Priority;
    ULONGLONG CallstackAddr;    /* Render VDM callstack GPU VA (preserved across hard reset) */
    ULONG StaticStateBytes;     /* 0, sizeof(PVR_FWIF_GEOM_REGS_CSWITCH), or sizeof(PVR_FWIF_CDM_REGS_CSWITCH) */
    UCHAR StaticState[sizeof(PVR_FWIF_GEOM_REGS_CSWITCH)];
    SUNXI_GPU_FW_MEM CtxObj;    /* PVR_FWIF_FW{RENDER,COMPUTE,TDM}CONTEXT */
    SUNXI_GPU_FW_QUEUE Primary; /* GEOM (Render) / CDM (Compute) / TDM (Transfer) */
    SUNXI_GPU_FW_QUEUE Secondary;/* FRAG (Render only) */
    /* Hard reset bookkeeping (see SunxiGpuSubmitResetFwObjects). */
    ULONG ResetHits;            /* hard resets in quick succession with a job of this context in flight */
    ULONG LastHitReset;         /* SUNXI_GPU_SUBMIT_MGR::ResetGen of the last such reset */
    ULONGLONG LastHitTime;      /* KeQueryInterruptTime() of the last such reset */
    bool Faulty;                /* banned: every further submit fails (the process sees DEVICE_LOST) */
    /* Wait boost (g_SunxiGpuWaitBoost, WaitBoostPriority). */
    ULONGLONG LastFence;        /* its newest job */
    bool LastBehind;            /* unrelated jobs of the process were in flight when that was submitted */
    ULONG BoostHits;            /* times in a row the CPU was held up by such a job */
    ULONGLONG BoostTime;        /* KeQueryInterruptTime() of the last one */
};

struct SUNXI_GPU_SUBMIT_MGR {
    bool Initialized;
    KMUTEX Lock;
    KMUTEX MmuFlushLock;        /* expej serialize-mmu-flush.patch */
    volatile LONG PendingMmuFlushFlags;
    volatile LONG MmuFlushInFlight;
    ULONG NextFreeListHandle;
    ULONG NextHwrtHandle;
    ULONG NextJobRef;
    ULONG GeomToFragSeq;
    ULONG StatRtDataWaits;      /* render jobs held back for the previous one on the same HWRT data */
    /* Submit path timing (QPC ticks, summed; FW_TRACE escape, issue 12). */
    volatile LONG64 StatSubN, StatSubBytes;
    volatile LONG64 StatSubFlushQpc, StatSubLockQpc, StatSubBuildQpc, StatSubKickQpc, StatSubTotalQpc;

    /* Shared 4 KiB uncached UFO page in FW heap (per-job one-shot sync checkpoints) */
    SUNXI_GPU_FW_MEM FencePage;
    /* Read-only userspace-mapped fence progress page (non-paged locked section view) */
    HANDLE UserFenceSection;
    PVOID UserFenceSectionObj;
    PVOID UserFenceSysVa;
    PMDL UserFenceMdl;
    SUNXI_GPU_USER_FENCE_PAGE *UserFencePage;
    ULONGLONG FenceSlotSeq[kSunxiGpuFenceSlotCount];
    ULONG FenceSlotCtx[kSunxiGpuFenceSlotCount]; /* ctx handle that owns the job of each slot */
    ULONG FenceSlotHwrt[kSunxiGpuFenceSlotCount]; /* HWRT handle the job of each slot renders with (0 = none) */
    /* GPU share per process (ETW "GPU share" every 2 s): when each job was submitted
     * and by whom; on completion the time since max(submit, previous completion)
     * is charged to that process. */
    LONGLONG FenceSlotSubmitAt[kSunxiGpuFenceSlotCount];   /* KeQueryPerformanceCounter ticks */
    HANDLE FenceSlotPid[kSunxiGpuFenceSlotCount];
    volatile LONG64 FenceSlotWaited[kSunxiGpuFenceSlotCount];   /* the job of the slot that last held up a CPU thread */
    KSPIN_LOCK ShareLock;
    LONGLONG ShareLastDone, ShareWindowStart;
    struct { HANDLE Pid; ULONG Jobs; LONGLONG Busy; } Share[8];
    UCHAR FenceSlotDm[kSunxiGpuFenceSlotCount];   /* SUNXI_GPU_DM_TYPE of each job (geom = a combined render) */
    ULONG ShareByDm[6];
    LONGLONG ShareBusyByDm[6];
    volatile LONG PingSeq;

    /*
     * Hard reset generation. Bumped under Lock before the firmware is
     * restarted; a submit that built its client CCB commands under an older
     * generation must not kick them (the CCBs were rewound).
     */
    volatile LONG ResetGen;

    /*
     * Threads sleeping in the FENCE_WAIT escape, each with its own event
     * (SunxiGpuSubmitWaitFence). A spin lock, because the DPC walks the list.
     */
    KSPIN_LOCK FenceWaitLock;
    LIST_ENTRY FenceWaiters;
    volatile LONG FenceWaitMissed; /* waits that timed out on a fence that had completed */
    ULONG DroppedJobs;          /* jobs in flight at hard resets, completed as dropped */
    ULONG FaultyCtxs;           /* contexts banned so far */

    /* Statistics per object kind (index as in SUNXI_GPU_ESC_STATS). */
    ULONG StatPeak[SUNXI_GPU_STATS_KINDS];
    ULONG StatTableFull[SUNXI_GPU_STATS_KINDS];
    ULONG StatAllocFailed[SUNXI_GPU_STATS_KINDS];
    /* Cumulative context-switch stores harvested from destroyed contexts. */
    ULONG RetiredGeomStores;
    ULONG RetiredFragStores;
    ULONG RetiredCdmStores;

    SUNXI_GPU_FW_VM_OBJ   Vms[kSunxiGpuMaxFwVms];
    SUNXI_GPU_FW_FL_OBJ   FreeLists[kSunxiGpuMaxFreeLists];
    SUNXI_GPU_FW_HWRT_OBJ Hwrts[kSunxiGpuMaxHwrts];
    SUNXI_GPU_FW_CTX_OBJ  Ctxs[kSunxiGpuMaxFwCtxs];
};

VOID SunxiGpuSubmitInit(SUNXI_GPU_SUBMIT_MGR *mgr);
NTSTATUS SunxiGpuSubmitAttachFw(SUNXI_GPU_BACKEND *gpu);
VOID SunxiGpuSubmitDetachFw(SUNXI_GPU_BACKEND *gpu);

/* Record MMU cache invalidation flags and flush serially via KCCB_CMD_MMUCACHE. */
VOID SunxiGpuSubmitMarkMmuDirty(SUNXI_GPU_BACKEND *gpu, ULONG cacheFlags);
NTSTATUS SunxiGpuSubmitFlushMmu(SUNXI_GPU_BACKEND *gpu, bool wait = true);

/* FW-backed VM / FreeList / HWRT / Context management */
NTSTATUS SunxiGpuSubmitRegisterVm(SUNXI_GPU_BACKEND *gpu, ULONG vmHandle, ULONGLONG pcPhysAddr);
NTSTATUS SunxiGpuSubmitUnregisterVm(SUNXI_GPU_BACKEND *gpu, ULONG vmHandle);

NTSTATUS SunxiGpuSubmitCreateFreeList(
    SUNXI_GPU_BACKEND *gpu,
    const SUNXI_GPU_ESC_FREELIST_CREATE *req,
    ULONG *outHandle);
NTSTATUS SunxiGpuSubmitDestroyFreeList(SUNXI_GPU_BACKEND *gpu, ULONG flHandle);
/* Answer a firmware FREELISTS_RECONSTRUCTION request (after a context reset). PASSIVE_LEVEL. */
NTSTATUS SunxiGpuSubmitReconstructFreeLists(SUNXI_GPU_BACKEND *gpu, const ULONG *ids, ULONG count);
NTSTATUS SunxiGpuSubmitGrowFreeList(SUNXI_GPU_BACKEND *gpu, ULONG freelistId);
ULONG SunxiGpuSubmitScrubErroredSyncs(SUNXI_GPU_BACKEND *gpu);
ULONG SunxiGpuSubmitPeekFence(SUNXI_GPU_BACKEND *gpu, ULONGLONG fenceSeq);

/*
 * Hard reset, client side. The caller holds Submit.Lock, Submit.MmuFlushLock
 * and SubmitLock, and the firmware is halted (SunxiGpuFwHalt). Every job in
 * flight is completed as dropped (its checkpoints become SIGNALED). Memory
 * contexts and contexts (with their client CCBs) are put back into their
 * creation state at the same firmware address, so that the processes that
 * own them keep working after the firmware is booted again.
 *
 * HWRT data and free lists are rebuilt too, except where a render target
 * that no dropped job was using holds finished geometry whose fragment pass
 * has not been kicked yet (zink ends a batch in the middle of a frame; the
 * fragment job can follow seconds later). That state lives entirely in the
 * shared structures and in the parameter buffer pages, so it is kept, with
 * the free lists it took its pages from: rebuilding it made the late
 * fragment job render an empty frame (Explorer's taskbar lost its icons
 * after a hard reset, 1.0.0.108).
 *
 * Contexts that were in flight in kSunxiGpuCtxMaxResetHits resets in a row
 * are marked Faulty. Returns the number of dropped jobs.
 */
ULONG SunxiGpuSubmitResetFwObjects(SUNXI_GPU_BACKEND *gpu);
/*
 * Watchdog test hook (DEBUG_STALL escape): take a fence and mark its
 * checkpoint ACTIVE without giving the firmware anything to run, so it never
 * completes by itself, exactly like the job of a hung GPU.
 */
NTSTATUS SunxiGpuSubmitDebugStall(SUNXI_GPU_BACKEND *gpu, ULONGLONG *outFence);
/* Log the contexts with jobs in flight and their client CCB offsets (hang diagnosis). */
VOID SunxiGpuSubmitDumpInFlight(SUNXI_GPU_BACKEND *gpu, const char *reason);

NTSTATUS SunxiGpuSubmitCreateHwrt(
    SUNXI_GPU_BACKEND *gpu,
    const SUNXI_GPU_ESC_HWRT_CREATE *req,
    ULONG *outHandle);
NTSTATUS SunxiGpuSubmitDestroyHwrt(SUNXI_GPU_BACKEND *gpu, ULONG hwrtHandle);

NTSTATUS SunxiGpuSubmitRegisterCtx(
    SUNXI_GPU_BACKEND *gpu,
    ULONG ctxHandle,
    ULONG vmHandle,
    ULONG ctxType,
    ULONG priority,
    ULONGLONG callstackAddr = 0ULL,
    const VOID *staticState = nullptr,
    ULONG staticStateBytes = 0u);
NTSTATUS SunxiGpuSubmitUnregisterCtx(SUNXI_GPU_BACKEND *gpu, ULONG ctxHandle);
VOID SunxiGpuSubmitGetCtxSwitchStats(
    SUNXI_GPU_BACKEND *gpu,
    ULONG *outGeomStores,
    ULONG *outFragStores,
    ULONG *outCdmStores,
    ULONG *outHighPrioCtxs);

/* Submit DM command payload (or combined GEOM+FRAG) into CCCB + KCCB KICK. */
NTSTATUS SunxiGpuSubmitJobForPid(
    SUNXI_GPU_BACKEND *gpu,
    HANDLE callerPid,               /* nullptr => PsGetCurrentProcessId() */
    const SUNXI_GPU_ESC_SUBMIT *req,
    const uint64_t *extraWaits,     /* SUNXI_GPU_SUBMIT_FLAG_WAIT_LIST, besides req->wait_fence */
    ULONG extraWaitCount,
    const UCHAR *cmdPayload,
    ULONG cmdBytes,
    const UCHAR *fragPayload,
    ULONG fragBytes,
    ULONGLONG *outSignalFence);

NTSTATUS SunxiGpuSubmitJob(
    SUNXI_GPU_BACKEND *gpu,
    const SUNXI_GPU_ESC_SUBMIT *req,
    const uint64_t *extraWaits,     /* SUNXI_GPU_SUBMIT_FLAG_WAIT_LIST, besides req->wait_fence */
    ULONG extraWaitCount,
    const UCHAR *cmdPayload,
    ULONG cmdBytes,
    const UCHAR *fragPayload,
    ULONG fragBytes,
    ULONGLONG *outSignalFence);

/* Read live GPU-written timeline fence progress from FW FencePage. */
ULONGLONG SunxiGpuSubmitPollFence(SUNXI_GPU_BACKEND *gpu);
VOID SunxiGpuSubmitQueryFence(
    SUNXI_GPU_BACKEND *gpu,
    ULONGLONG fenceSeq,
    ULONGLONG *outCompleted,
    BOOLEAN *outSignaled);
/*
 * FENCE_WAIT escape: SunxiGpuSubmitQueryFence that first sleeps until the
 * fence completes, a hard reset starts or timeoutMs (at most
 * SUNXI_GPU_FENCE_WAIT_MAX_MS) passes. PASSIVE_LEVEL, no locks held.
 */
VOID SunxiGpuSubmitWaitFence(
    SUNXI_GPU_BACKEND *gpu,
    ULONGLONG fenceSeq,
    ULONG timeoutMs,
    ULONGLONG *outCompleted,
    BOOLEAN *outSignaled);
/*
 * Wake the FENCE_WAIT sleepers whose fence completed, or all of them (a hard
 * reset is starting: they must leave the escape). IRQL <= DISPATCH_LEVEL.
 */
VOID SunxiGpuSubmitWakeFenceWaiters(SUNXI_GPU_BACKEND *gpu, bool all);
NTSTATUS SunxiGpuSubmitMapUserFencePage(SUNXI_GPU_BACKEND *gpu, ULONGLONG *outUserVa, ULONG *outBytes);
VOID SunxiGpuSubmitFreeUserFencePage(SUNXI_GPU_SUBMIT_MGR *mgr);
VOID SunxiGpuSubmitDumpDiag(SUNXI_GPU_BACKEND *gpu, const char *reason);

/*
 * For the escapes that destroy an object, before they do: STATUS_ACCESS_DENIED
 * if the object exists and another process made it (handles are one space
 * for all processes), STATUS_SUCCESS otherwise, also when there is no such
 * object. In the context of the process that names the handle. Creating an
 * HWRT and submitting a job ask for themselves.
 */
enum : ULONG {
    SunxiGpuSubmitObjVm = 0u,
    SunxiGpuSubmitObjFreeList = 1u,
    SunxiGpuSubmitObjHwrt = 2u,
    SunxiGpuSubmitObjCtx = 3u,
};
NTSTATUS SunxiGpuSubmitCheckOwner(SUNXI_GPU_BACKEND *gpu, ULONG kind, ULONG handle);

ULONG SunxiGpuSubmitReapDeadPids(SUNXI_GPU_BACKEND *gpu);
VOID SunxiGpuSubmitGetCounts(SUNXI_GPU_BACKEND *gpu, ULONG *outVms, ULONG *outCtxs, ULONG *outFls);
/* Fills the firmware object part of the statistics (everything but bos / mem_vms / mem_ctxs). */
VOID SunxiGpuSubmitGetStats(SUNXI_GPU_BACKEND *gpu, SUNXI_GPU_ESC_STATS *out);
