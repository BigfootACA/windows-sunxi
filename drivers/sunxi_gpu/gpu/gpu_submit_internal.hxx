#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <TraceLoggingProvider.h>
#include "gpu_submit.hxx"
#include "gpu_backend.hxx"
extern "C" {
#include "../../../lib/sunxi_common/sunxi_log.h"
#include "gpu_log.hxx"
NTKERNELAPI NTSTATUS NTAPI PsLookupProcessByProcessId(HANDLE ProcessId, PEPROCESS *Process);
NTKERNELAPI NTSTATUS NTAPI PsGetProcessExitStatus(PEPROCESS Process);
}

namespace sunxi_gpu_submit {

constexpr ULONG kKccbWaitTimeoutMs    = 1000u;
/* A submit without room waits this long for the GPU or the watchdog (default stall 3 s + reset). */
constexpr ULONGLONG kSubmitBusyWaitMs = 8000ull;
constexpr ULONG kCleanupMaxRetries    = 60u; /* 20 x 5 ms, then 40 x 125 ms (see SendCleanupCmd) */

/* Statistics index of each firmware object kind (SUNXI_GPU_ESC_STATS). */
constexpr ULONG kStatVm = 0u, kStatFl = 1u, kStatHwrt = 2u, kStatCtx = 3u;

inline bool IsFwReady(const SUNXI_GPU_BACKEND *gpu)
{
    return gpu && gpu->Mapped && gpu->PowerLeaseHeld && gpu->FwBooted && gpu->FwRt.Booted &&
           (InterlockedCompareExchange(const_cast<volatile LONG *>(&gpu->PowerClient.Revoked), 0, 0) == 0);
}

/* True when FW heap/page-table DRAM is live (either running or cleanly runtime-suspended). */
inline bool IsFwMemReady(const SUNXI_GPU_BACKEND *gpu)
{
    if (!gpu || !gpu->Mapped || !gpu->FwRt.PageTable.Cpu) return false;
    if (InterlockedCompareExchange(const_cast<volatile LONG *>(&gpu->PowerClient.Revoked), 0, 0) != 0) return false;
    return (gpu->PowerLeaseHeld && gpu->FwBooted && gpu->FwRt.Booted) ||
           (InterlockedCompareExchange(const_cast<volatile LONG *>(&gpu->PmHwOff), 0, 0) != 0);
}

inline VOID DelayMsShort(ULONG ms)
{
    LARGE_INTEGER interval;
    interval.QuadPart = -10000LL * static_cast<LONGLONG>(ms);
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

inline volatile ULONG *FenceSlotPtr(const SUNXI_GPU_SUBMIT_MGR *m, ULONG slot)
{
    return reinterpret_cast<volatile ULONG *>(m->FencePage.Cpu) + (kSunxiGpuFenceSlotBase + slot);
}

/* The firmware checkpoint and the cached generation live in different
 * mappings. Publish the generation only after ACTIVE is globally visible.
 * DPC and query readers do not take the submission mutex. */
inline void FenceSlotBarrier()
{
#if defined(_M_ARM64)
    __dmb(_ARM64_BARRIER_SY);
#else
    KeMemoryBarrier();
#endif
}

inline ULONGLONG FenceGeneration(const SUNXI_GPU_SUBMIT_MGR *m, ULONG slot)
{
    return static_cast<ULONGLONG>(ReadAcquire64(
        reinterpret_cast<volatile const LONG64 *>(&m->FenceSlotSeq[slot])));
}

inline void PublishFenceSlot(SUNXI_GPU_SUBMIT_MGR *m, ULONG slot, ULONGLONG seq)
{
    FenceSlotBarrier();
    InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(&m->FenceSlotSeq[slot]),
                          static_cast<LONG64>(seq));
}

inline ULONG FenceSlotFwAddr(const SUNXI_GPU_SUBMIT_MGR *m, ULONG slot)
{
    return m->FencePage.FwAddr + (kSunxiGpuFenceSlotBase + slot) * sizeof(ULONG);
}

inline volatile ULONG *GfSlotPtr(const SUNXI_GPU_SUBMIT_MGR *m, ULONG gfSlot)
{
    return reinterpret_cast<volatile ULONG *>(m->FencePage.Cpu) + (kSunxiGpuGfSlotBase + gfSlot);
}

inline ULONG GfSlotFwAddr(const SUNXI_GPU_SUBMIT_MGR *m, ULONG gfSlot)
{
    return m->FencePage.FwAddr + (kSunxiGpuGfSlotBase + gfSlot) * sizeof(ULONG);
}

/* Defined in gpu_submit.cxx */
ULONGLONG AdvanceCompletedFence(SUNXI_GPU_BACKEND *gpu);

/* Defined in gpu_submit_objects.cxx */
ULONG CountInUse(const SUNXI_GPU_SUBMIT_MGR *m, ULONG kind);
SUNXI_GPU_FW_VM_OBJ *FindVm(SUNXI_GPU_SUBMIT_MGR *m, ULONG vmHandle);
SUNXI_GPU_FW_FL_OBJ *FindFl(SUNXI_GPU_SUBMIT_MGR *m, ULONG flHandle);
SUNXI_GPU_FW_HWRT_OBJ *FindHwrt(SUNXI_GPU_SUBMIT_MGR *m, ULONG hwrtHandle);
SUNXI_GPU_FW_CTX_OBJ *FindCtx(SUNXI_GPU_SUBMIT_MGR *m, ULONG ctxHandle);
bool OwnedByCaller(HANDLE ownerPid, const char *what, ULONG handle, HANDLE callerPid = nullptr);
VOID InitHwrtFwObjs(SUNXI_GPU_FW_HWRT_OBJ *slot, ULONG localFlFwAddr, ULONG globalFlFwAddr);
VOID InitCtxFwObjs(SUNXI_GPU_FW_CTX_OBJ *slot, ULONG memCtxFwAddr);
VOID RewindQueue(SUNXI_GPU_FW_QUEUE *q);

} // namespace sunxi_gpu_submit
