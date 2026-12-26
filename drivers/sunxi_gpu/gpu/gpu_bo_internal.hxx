#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "gpu_bo.hxx"
#include "sunxi_gpu_uapi.h"
#include "gpu_log.hxx"
#include "../../sunxi_iommu/sunxi_iommu_interface.h"

extern "C" {
NTKERNELAPI NTSTATUS NTAPI PsLookupProcessByProcessId(HANDLE ProcessId, PEPROCESS *Process);
NTKERNELAPI NTSTATUS NTAPI PsGetProcessExitStatus(PEPROCESS Process);
}

namespace sunxi_gpu_bo {

constexpr ULONG kGpuPoolTag = 'uGxS';

/* The IOMMU's page table entries hold 34-bit page addresses (sunxi_iommu MakePte keeps bits 33:12). */
constexpr ULONGLONG kIommuPhysLimit = 1ull << 34;

struct MemGuard {
    KMUTEX *lock;
    explicit MemGuard(SUNXI_GPU_MEM_MGR *m) : lock(&m->Lock) {
        KeWaitForSingleObject(lock, Executive, KernelMode, FALSE, nullptr);
    }
    ~MemGuard() { KeReleaseMutex(lock, FALSE); }
};

/* Defined in gpu_bo_iommu.cxx */
extern SUNXI_IOMMU_INTERFACE g_Iommu;
extern PFILE_OBJECT g_IommuFile;
extern volatile LONG g_IommuState;      /* 0 not looked up, 1 looking, 2 done */
extern volatile LONG g_ContigViaIommu;
extern ULONG g_EngIovaPages;            /* mapped by the cache now */
extern SUNXI_GPU_MEM_MGR *volatile g_EngIovaMgr; /* for the other users of the window (reclaim) */
extern PMDL g_ForeignDummy;

PMDL IommuScatteredBo(SIZE_T bytes, PHYSICAL_ADDRESS high, MEMORY_CACHING_TYPE cache, ULONG *iova);

/* Defined in gpu_bo.cxx */
SUNXI_GPU_BO *FindBoLocked(SUNXI_GPU_MEM_MGR *mgr, ULONG handle);
SUNXI_GPU_BO *AllocBoEntryLocked(SUNXI_GPU_MEM_MGR *mgr);
VOID FreeBoEntryLocked(SUNXI_GPU_MEM_MGR *mgr, SUNXI_GPU_BO *bo);
bool OwnedByCaller(HANDLE ownerPid, const char *what, ULONG handle);
SUNXI_GPU_VM *FindVmLocked(SUNXI_GPU_MEM_MGR *mgr, ULONG handle);
MEMORY_CACHING_TYPE BoCacheType(ULONG flags);
PVOID ContigRunVa(PMDL mdl);
VOID FreeBoPages(PMDL mdl);
VOID UnmapBoUserLocked(SUNXI_GPU_BO *bo);
VOID EngIovaDrop(SUNXI_GPU_BO *bo);
VOID FreeBoBackingLocked(SUNXI_GPU_BO *bo);
VOID DropExportsLocked(SUNXI_GPU_MEM_MGR *mgr, ULONG index);
VOID ReleaseBoLocked(SUNXI_GPU_MEM_MGR *mgr, SUNXI_GPU_BO *bo);

/* Defined in gpu_bo_vm.cxx */
VOID OrphanGlobalsInit();
bool IsProcessGone(PEPROCESS process);
bool OrphanBoLocked(SUNXI_GPU_BO *bo);
ULONGLONG ReleaseOrphans(PEPROCESS current, LONG generation, PVOID userVa);
LONG OrphanAdvanceGeneration();
VOID VmMmuDestroyLocked(SUNXI_GPU_VM *vm);

} // namespace sunxi_gpu_bo
