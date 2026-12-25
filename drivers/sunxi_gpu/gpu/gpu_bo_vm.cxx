/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "gpu_bo_internal.hxx"

namespace sunxi_gpu_bo {

/*
 * Table pages. The contiguous allocator walks physical memory for every
 * call, even for one page, and a process that maps a new surface per frame
 * needs several table pages per frame (WebGL drawing video frames in Edge:
 * a quarter of the page-search samples in the kernel, 1.0.0.737). So an address
 * space keeps the pages it gives up for its own next mapping. They never go
 * to another address space: a translation the GPU still has cached can then
 * only lead to memory of the same process. Memory manager lock held.
 */
static bool KernelAllocMmuPage(void *ctx, PVR_MMU_PAGE *outPage)
{
    if (!outPage) return false;
    auto *vm = static_cast<SUNXI_GPU_VM *>(ctx);
    if (vm->NumSparePt != 0u) {
        *outPage = vm->SparePt[--vm->NumSparePt];
        return true;                            /* pvr_mmu.c clears it */
    }
    PHYSICAL_ADDRESS low = {}, high = {}, boundary = {};
    high.QuadPart = 0xFFFFFFFFFLL; /* 36-bit physical bus limit (A733 36.56.104.183) */
    PVOID mem = MmAllocateContiguousMemorySpecifyCache(
        PVR_MMU_PAGE_SIZE, low, high, boundary, MmNonCached);
    if (!mem) return false;
    PHYSICAL_ADDRESS pa = MmGetPhysicalAddress(mem);
    if (pa.QuadPart <= 0 || (pa.QuadPart & 0xFFFLL) != 0LL ||
        static_cast<ULONGLONG>(pa.QuadPart) >= PVR_MMU_VA_MAX) {
        MmFreeContiguousMemory(mem);
        return false;
    }
    RtlZeroMemory(mem, PVR_MMU_PAGE_SIZE);
    KeMemoryBarrier();
    outPage->cpu_ptr = mem;
    outPage->phys_addr = static_cast<uint64_t>(pa.QuadPart);
    return true;
}

static void KernelFreeMmuPage(void *ctx, const PVR_MMU_PAGE *page)
{
    if (!page || !page->cpu_ptr) return;
    auto *vm = static_cast<SUNXI_GPU_VM *>(ctx);
    if (vm->NumSparePt < SUNXI_GPU_VM_SPARE_PTS) {
        vm->SparePt[vm->NumSparePt++] = *page;
        return;
    }
    MmFreeContiguousMemory(page->cpu_ptr);
}

/* Ends the address space's tables, the spare pages included. */
VOID VmMmuDestroyLocked(SUNXI_GPU_VM *vm)
{
    PvrMmuDestroy(&vm->Mmu);
    while (vm->NumSparePt != 0u) MmFreeContiguousMemory(vm->SparePt[--vm->NumSparePt].cpu_ptr);
}

static void KernelFlushMmuPage(void *, const PVR_MMU_PAGE *)
{
    KeMemoryBarrier();
}

static void *KernelAllocMeta(void *, size_t bytes)
{
    return ExAllocatePool2(POOL_FLAG_NON_PAGED, bytes, kGpuPoolTag);
}

static void KernelFreeMeta(void *, void *ptr)
{
    if (ptr) ExFreePoolWithTag(ptr, kGpuPoolTag);
}

static PVR_MMU_ALLOCATOR MakeKernelMmuAllocator(SUNXI_GPU_VM *vm)
{
    PVR_MMU_ALLOCATOR a = {};
    a.alloc_page = KernelAllocMmuPage;
    a.free_page = KernelFreeMmuPage;
    a.flush_page = KernelFlushMmuPage;
    a.alloc_meta = KernelAllocMeta;
    a.free_meta = KernelFreeMeta;
    a.ctx = vm;
    return a;
}

/*
 * Orphans: BO pages that are still mapped in another, living process when
 * the BO is freed. That is every CPU-mapped BO at a device stop (driver
 * update, restart, removal), which runs on a PnP thread. A mapping can only
 * be removed in the context of its process, and the process may still be
 * writing through it (it has not noticed the removal yet), so the pages stay
 * until the process
 *  - releases them itself, from its own context, once nothing of it uses the
 *    old device any more (SunxiGpuEscOrphanRelease), or
 *  - exits.
 * Before 1.0.0.143 the pages were handed to MmFreePagesFromMdl while mapped.
 * They stayed pinned until the process exited all the same (210 MB per
 * device restart on a desktop), with no way to get them back earlier.
 *
 * The list is global to the driver: it has to outlive the memory manager of
 * the device instance that created the BOs.
 */
struct ORPHAN_BO {
    LIST_ENTRY Link;
    PMDL Mdl;
    PVOID UserVa;
    PEPROCESS Process;      /* referenced */
    SIZE_T Bytes;
    LONG Generation;        /* g_MemGeneration of the manager that owned it */
};

/*
 * Persistent cross-reload orphan vault:
 * When the last display device is removed (every pnputil /restart-device or
 * driver upgrade), Windows unloads sunxi_gpu.sys before loading the new image.
 * Keeping the orphan table inside a permanent kernel-only section (empty DACL)
 * lets the new driver instance inherit live orphan records and generation
 * counter, so long-lived desktop processes (dwm/explorer/pvr_dead_maps_flush)
 * can unmap and free their old-generation BOs instead of leaking until reboot.
 */
constexpr ULONG kOrphanVaultMagic   = 0x53584F56u; /* 'SXOV' */
constexpr ULONG kOrphanVaultVersion = 1u;
constexpr ULONG kOrphanVaultSlots   = 4096u;
constexpr SIZE_T kOrphanVaultBytes  = 256u * 1024u;

struct ORPHAN_SLOT {
    ULONG InUse;
    ULONG Reserved;
    PMDL Mdl;
    PVOID UserVa;
    PEPROCESS Process;      /* referenced */
    SIZE_T Bytes;
    LONG Generation;
    LONG Pad;
};

struct ORPHAN_VAULT {
    ULONG Magic;
    ULONG Version;
    volatile LONG Generation;
    volatile LONG64 OrphanBytes;
    ULONG MaxSlots;
    ULONG Reserved;
    ORPHAN_SLOT Slots[kOrphanVaultSlots];
};

static_assert(sizeof(ORPHAN_VAULT) <= kOrphanVaultBytes, "ORPHAN_VAULT exceeds 256 KiB");

static LIST_ENTRY g_Orphans;
static FAST_MUTEX g_OrphanLock;
static volatile LONG g_OrphanInit = 0;
static volatile LONG g_MemGeneration = 1;  /* mirrored from vault when active */
static volatile LONG64 g_OrphanBytes = 0;  /* mirrored from vault when active */
static PVOID g_OrphanVaultSec = nullptr;
static ORPHAN_VAULT *g_OrphanVault = nullptr;

static VOID OrphanVaultAttach()
{
    if (g_OrphanVault) return;
    UNICODE_STRING secName;
    RtlInitUnicodeString(&secName, L"\\SunxiGpuOrphanVaultV1");
    OBJECT_ATTRIBUTES oaOpen;
    InitializeObjectAttributes(&oaOpen, &secName, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, nullptr, nullptr);

    HANDLE hSec = nullptr;
    NTSTATUS st = ZwOpenSection(&hSec, SECTION_MAP_READ | SECTION_MAP_WRITE, &oaOpen);
    bool created = false;
    if (!NT_SUCCESS(st)) {
        /* Empty DACL denies all user-mode opens; OBJ_KERNEL_HANDLE allows kernel access. */
        alignas(8) UCHAR sdBuf[64] = {};
        ACL emptyAcl = {};
        emptyAcl.AclRevision = ACL_REVISION;
        emptyAcl.AclSize = sizeof(ACL);
        emptyAcl.AceCount = 0;
        PSECURITY_DESCRIPTOR pSd = nullptr;
        if (NT_SUCCESS(RtlCreateSecurityDescriptor(sdBuf, SECURITY_DESCRIPTOR_REVISION)) &&
            NT_SUCCESS(RtlSetDaclSecurityDescriptor(sdBuf, TRUE, &emptyAcl, FALSE))) {
            pSd = sdBuf;
        }
        OBJECT_ATTRIBUTES oaCreate;
        InitializeObjectAttributes(
            &oaCreate, &secName,
            OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE | OBJ_PERMANENT,
            nullptr, pSd);
        LARGE_INTEGER maxSize = {};
        maxSize.QuadPart = static_cast<LONGLONG>(kOrphanVaultBytes);
        st = ZwCreateSection(&hSec, SECTION_MAP_READ | SECTION_MAP_WRITE, &oaCreate,
                             &maxSize, PAGE_READWRITE, SEC_COMMIT, nullptr);
        if (NT_SUCCESS(st)) created = true;
    }
    if (!NT_SUCCESS(st) || !hSec) {
        SunxiGpuLog("SUNXI_GPU: orphan vault section open/create failed 0x%08lx (falling back to image-local)\n",
                    static_cast<ULONG>(st));
        return;
    }

    PVOID secObj = nullptr;
    st = ObReferenceObjectByHandle(hSec, SECTION_MAP_READ | SECTION_MAP_WRITE, nullptr, KernelMode, &secObj, nullptr);
    ZwClose(hSec);
    if (!NT_SUCCESS(st) || !secObj) {
        SunxiGpuLog("SUNXI_GPU: orphan vault ObReferenceObjectByHandle failed 0x%08lx\n", static_cast<ULONG>(st));
        return;
    }

    PVOID view = nullptr;
    SIZE_T viewSize = kOrphanVaultBytes;
    st = MmMapViewInSystemSpace(secObj, &view, &viewSize);
    if (!NT_SUCCESS(st) || !view || viewSize < sizeof(ORPHAN_VAULT)) {
        if (view) MmUnmapViewInSystemSpace(view);
        ObDereferenceObject(secObj);
        SunxiGpuLog("SUNXI_GPU: orphan vault MmMapViewInSystemSpace failed 0x%08lx\n", static_cast<ULONG>(st));
        return;
    }

    auto *v = static_cast<ORPHAN_VAULT *>(view);
    if (created || v->Magic != kOrphanVaultMagic || v->Version != kOrphanVaultVersion ||
        v->MaxSlots != kOrphanVaultSlots) {
        RtlZeroMemory(v, sizeof(*v));
        v->Magic = kOrphanVaultMagic;
        v->Version = kOrphanVaultVersion;
        v->Generation = 1;
        v->OrphanBytes = 0;
        v->MaxSlots = kOrphanVaultSlots;
    }
    g_OrphanVaultSec = secObj;
    g_OrphanVault = v;
    InterlockedExchange(&g_MemGeneration, v->Generation > 0 ? v->Generation : 1);
    InterlockedExchange64(&g_OrphanBytes, v->OrphanBytes >= 0 ? v->OrphanBytes : 0);
    SunxiGpuLog("SUNXI_GPU: orphan vault %s (gen=%ld, carried=%llu KiB)\n",
                created ? "created" : "reattached",
                static_cast<LONG>(InterlockedCompareExchange(&g_MemGeneration, 0, 0)),
                static_cast<ULONGLONG>(InterlockedCompareExchange64(&g_OrphanBytes, 0, 0)) / 1024ULL);
}

VOID OrphanGlobalsInit()
{
    if (InterlockedCompareExchange(&g_OrphanInit, 1, 0) == 0) {
        InitializeListHead(&g_Orphans);
        ExInitializeFastMutex(&g_OrphanLock);
        OrphanVaultAttach();
    }
}

/* The process has exited and its address space, with every mapping in it, is gone. */
bool IsProcessGone(PEPROCESS process)
{
    if (PsGetProcessExitStatus(process) == STATUS_PENDING) return false;
    LARGE_INTEGER now = {};
    return KeWaitForSingleObject(process, Executive, KernelMode, FALSE, &now) == STATUS_SUCCESS;
}

/* Takes the backing and the mapping of bo over. False: the caller frees them as before. */
bool OrphanBoLocked(SUNXI_GPU_BO *bo)
{
    if (InterlockedCompareExchange(&g_OrphanInit, 0, 0) == 0) return false;
    const LONG gen = InterlockedCompareExchange(&g_MemGeneration, 0, 0);

    if (g_OrphanVault) {
        ExAcquireFastMutex(&g_OrphanLock);
        ORPHAN_SLOT *slot = nullptr;
        for (ULONG i = 0u; i < g_OrphanVault->MaxSlots; ++i) {
            if (!g_OrphanVault->Slots[i].InUse) {
                slot = &g_OrphanVault->Slots[i];
                break;
            }
        }
        if (slot) {
            slot->InUse = 1u;
            slot->Reserved = 0u;
            slot->Mdl = bo->BackingMdl;
            slot->UserVa = bo->UserVa;
            slot->Process = bo->UserProcess;
            slot->Bytes = bo->SizeBytes;
            slot->Generation = gen;
            bo->BackingMdl = nullptr;
            bo->UserVa = nullptr;
            bo->UserProcess = nullptr;
            g_OrphanVault->OrphanBytes += static_cast<LONG64>(slot->Bytes);
            InterlockedExchange64(&g_OrphanBytes, g_OrphanVault->OrphanBytes);
            ExReleaseFastMutex(&g_OrphanLock);
            return true;
        }
        ExReleaseFastMutex(&g_OrphanLock);
        /* Vault full: fall through to image-local list */
    }

    auto *o = static_cast<ORPHAN_BO *>(ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(ORPHAN_BO), kGpuPoolTag));
    if (!o) return false;
    o->Mdl = bo->BackingMdl;
    o->UserVa = bo->UserVa;
    o->Process = bo->UserProcess;
    o->Bytes = bo->SizeBytes;
    o->Generation = gen;
    bo->BackingMdl = nullptr;
    bo->UserVa = nullptr;
    bo->UserProcess = nullptr;
    ExAcquireFastMutex(&g_OrphanLock);
    InsertTailList(&g_Orphans, &o->Link);
    ExReleaseFastMutex(&g_OrphanLock);
    InterlockedAdd64(&g_OrphanBytes, static_cast<LONG64>(o->Bytes));
    return true;
}

/*
 * Frees the orphans of processes that are gone and, with `current`, those of
 * the calling process that belong to `generation` or, with `userVa`, the one
 * mapped at that address: these are unmapped first.
 * Returns the bytes freed. Called without any lock.
 */
ULONGLONG ReleaseOrphans(PEPROCESS current, LONG generation, PVOID userVa)
{
    if (InterlockedCompareExchange(&g_OrphanInit, 0, 0) == 0) return 0ULL;
    LIST_ENTRY take;
    InitializeListHead(&take);
    ExAcquireFastMutex(&g_OrphanLock);
    if (g_OrphanVault) {
        for (ULONG i = 0u; i < g_OrphanVault->MaxSlots; ++i) {
            ORPHAN_SLOT &s = g_OrphanVault->Slots[i];
            if (!s.InUse) continue;
            const bool mine = current && s.Process == current &&
                              (userVa ? s.UserVa == userVa : s.Generation == generation);
            if (mine || IsProcessGone(s.Process)) {
                auto *o = static_cast<ORPHAN_BO *>(ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(ORPHAN_BO), kGpuPoolTag));
                if (!o) break;
                o->Mdl = s.Mdl;
                o->UserVa = s.UserVa;
                o->Process = s.Process;
                o->Bytes = s.Bytes;
                o->Generation = s.Generation;
                RtlZeroMemory(&s, sizeof(s));
                g_OrphanVault->OrphanBytes -= static_cast<LONG64>(o->Bytes);
                if (g_OrphanVault->OrphanBytes < 0) g_OrphanVault->OrphanBytes = 0;
                InsertTailList(&take, &o->Link);
            }
        }
    }
    for (LIST_ENTRY *e = g_Orphans.Flink; e != &g_Orphans;) {
        auto *o = CONTAINING_RECORD(e, ORPHAN_BO, Link);
        e = e->Flink;
        const bool mine = current && o->Process == current &&
                          (userVa ? o->UserVa == userVa : o->Generation == generation);
        if (mine || IsProcessGone(o->Process)) {
            RemoveEntryList(&o->Link);
            InsertTailList(&take, &o->Link);
        }
    }
    LONG64 remaining = g_OrphanVault ? g_OrphanVault->OrphanBytes : 0;
    for (LIST_ENTRY *e = g_Orphans.Flink; e != &g_Orphans; e = e->Flink) {
        remaining += static_cast<LONG64>(CONTAINING_RECORD(e, ORPHAN_BO, Link)->Bytes);
    }
    InterlockedExchange64(&g_OrphanBytes, remaining);
    ExReleaseFastMutex(&g_OrphanLock);

    ULONGLONG bytes = 0ULL;
    while (!IsListEmpty(&take)) {
        auto *o = CONTAINING_RECORD(RemoveHeadList(&take), ORPHAN_BO, Link);
        if (current && o->Process == current) {
            __try {
                MmUnmapLockedPages(o->UserVa, o->Mdl);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                SunxiGpuLog("SUNXI_GPU: orphan unmap of %llu bytes raised 0x%08lx\n",
                            static_cast<ULONGLONG>(o->Bytes), static_cast<ULONG>(GetExceptionCode()));
            }
        }
        FreeBoPages(o->Mdl);
        ObDereferenceObject(o->Process);
        bytes += o->Bytes;
        ExFreePoolWithTag(o, kGpuPoolTag);
    }
    return bytes;
}

LONG OrphanAdvanceGeneration()
{
    const LONG nextGen = InterlockedIncrement(&g_MemGeneration);
    if (g_OrphanVault) {
        ExAcquireFastMutex(&g_OrphanLock);
        g_OrphanVault->Generation = nextGen;
        ExReleaseFastMutex(&g_OrphanLock);
    }
    return nextGen - 1;
}

} // namespace sunxi_gpu_bo

using namespace sunxi_gpu_bo;

ULONG SunxiGpuMemGeneration()
{
    return static_cast<ULONG>(InterlockedCompareExchange(&g_MemGeneration, 0, 0));
}

ULONGLONG SunxiGpuMemOrphanBytes()
{
    return static_cast<ULONGLONG>(InterlockedCompareExchange64(&g_OrphanBytes, 0, 0));
}

ULONGLONG SunxiGpuMemOrphanSweep()
{
    return ReleaseOrphans(nullptr, 0, nullptr);
}

ULONGLONG SunxiGpuMemOrphanRelease(ULONG generation, ULONGLONG userVa)
{
    /* The current generation has no orphans; 0 and no address only ask (and sweep). */
    const bool mine = generation != 0u || userVa != 0ULL;
    return ReleaseOrphans(mine ? PsGetCurrentProcess() : nullptr, static_cast<LONG>(generation),
                          reinterpret_cast<PVOID>(static_cast<ULONG_PTR>(userVa)));
}

/*
 * Driver unload. The list is in this image's data, and the image goes away
 * when the last device is removed, which is every device restart and driver
 * update: an entry left behind could never be released again, and its pages
 * would stay allocated until the next boot (1.0.0.143 to 1.0.0.145 did that:
 * about 1.2 GB per device restart of a desktop session).
 *
 * So give the pages back to the memory manager now, still mapped, as the
 * driver did before it had the list: the process keeps a working mapping,
 * and the pages are free once it exits. Until the list is kept somewhere
 * that outlives the image, SunxiGpuEscOrphanRelease therefore finds nothing
 * after a device restart; it only matters while the image stays loaded.
 */
VOID SunxiGpuMemOrphanUnload()
{
    /* Every BO is gone by now, and with it every IOVA (unmapped at destroy). */
    if (g_ForeignDummy) {
        MmFreePagesFromMdl(g_ForeignDummy);
        ExFreePool(g_ForeignDummy);
        g_ForeignDummy = nullptr;
    }
    if (g_IommuFile) {
        SunxiGpuIommuDisplayRelease();
        ObDereferenceObject(g_IommuFile);
        g_IommuFile = nullptr;
        RtlZeroMemory(&g_Iommu, sizeof(g_Iommu));
        InterlockedExchange(&g_IommuState, 0);
    }
    if (InterlockedCompareExchange(&g_OrphanInit, 0, 0) == 0) return;
    (void)ReleaseOrphans(nullptr, 0, nullptr);
    LIST_ENTRY take;
    InitializeListHead(&take);
    ULONG vaultCount = 0u;
    ULONGLONG vaultBytes = 0ULL;
    ExAcquireFastMutex(&g_OrphanLock);
    while (!IsListEmpty(&g_Orphans)) InsertTailList(&take, RemoveHeadList(&g_Orphans));
    if (g_OrphanVault) {
        g_OrphanVault->Generation = InterlockedCompareExchange(&g_MemGeneration, 0, 0);
        for (ULONG i = 0u; i < g_OrphanVault->MaxSlots; ++i) {
            if (g_OrphanVault->Slots[i].InUse) {
                ++vaultCount;
                vaultBytes += g_OrphanVault->Slots[i].Bytes;
            }
        }
        g_OrphanVault->OrphanBytes = static_cast<LONG64>(vaultBytes);
    }
    ExReleaseFastMutex(&g_OrphanLock);
    ULONGLONG bytes = 0ULL;
    ULONG count = 0u;
    while (!IsListEmpty(&take)) {
        auto *o = CONTAINING_RECORD(RemoveHeadList(&take), ORPHAN_BO, Link);
        FreeBoPages(o->Mdl);
        ObDereferenceObject(o->Process);
        bytes += o->Bytes;
        ++count;
        ExFreePoolWithTag(o, kGpuPoolTag);
    }
    if (g_OrphanVault) {
        MmUnmapViewInSystemSpace(g_OrphanVault);
        g_OrphanVault = nullptr;
    }
    if (g_OrphanVaultSec) {
        ObDereferenceObject(g_OrphanVaultSec);
        g_OrphanVaultSec = nullptr;
    }
    InterlockedExchange64(&g_OrphanBytes, 0);
    if (vaultCount != 0u) {
        SunxiGpuLog("SUNXI_GPU: unload: %lu live orphan BOs (%llu KiB) preserved in persistent vault for next reload\n",
                    vaultCount, vaultBytes / 1024ULL);
    }
    if (count != 0u) {
        SunxiGpuLog("SUNXI_GPU: unload: %lu overflow BOs (%llu KiB) stay mapped in their processes until those exit\n",
                    count, bytes / 1024ULL);
    }
}

/* One line with what the largest holders of orphans keep (after a device stop). */
VOID SunxiGpuMemOrphanLog()
{
    if (InterlockedCompareExchange(&g_OrphanInit, 0, 0) == 0) return;
    struct { PEPROCESS Process; ULONGLONG Bytes; ULONG Count; } use[12] = {};
    ULONG nUse = 0u, others = 0u;
    ExAcquireFastMutex(&g_OrphanLock);
    if (g_OrphanVault) {
        for (ULONG i = 0u; i < g_OrphanVault->MaxSlots; ++i) {
            const ORPHAN_SLOT &s = g_OrphanVault->Slots[i];
            if (!s.InUse) continue;
            ULONG k = 0u;
            while (k < nUse && use[k].Process != s.Process) ++k;
            if (k == nUse) {
                if (nUse == ARRAYSIZE(use)) { ++others; continue; }
                use[nUse++].Process = s.Process;
            }
            use[k].Bytes += s.Bytes;
            use[k].Count += 1u;
        }
    }
    for (LIST_ENTRY *e = g_Orphans.Flink; e != &g_Orphans; e = e->Flink) {
        auto *o = CONTAINING_RECORD(e, ORPHAN_BO, Link);
        ULONG k = 0u;
        while (k < nUse && use[k].Process != o->Process) ++k;
        if (k == nUse) {
            if (nUse == ARRAYSIZE(use)) { ++others; continue; }
            use[nUse++].Process = o->Process;
        }
        use[k].Bytes += o->Bytes;
        use[k].Count += 1u;
    }
    /* The process objects are referenced by their orphans: read the ids under the lock. */
    HANDLE pids[ARRAYSIZE(use)] = {};
    for (ULONG k = 0u; k < nUse; ++k) pids[k] = PsGetProcessId(use[k].Process);
    ExReleaseFastMutex(&g_OrphanLock);
    for (ULONG k = 0u; k < nUse; ++k) {
        SunxiGpuLog("SUNXI_GPU: orphans of pid %lu: %lu mapped BOs, %llu KiB\n",
                    static_cast<ULONG>(reinterpret_cast<ULONG_PTR>(pids[k])), use[k].Count, use[k].Bytes / 1024ULL);
    }
    if (others != 0u) SunxiGpuLog("SUNXI_GPU: orphans: %lu more BOs of other processes\n", others);
}

NTSTATUS SunxiGpuBoCpuMap(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONG handle,
    ULONGLONG *outUserVa)
{
    if (!mgr || !mgr->Initialized || !handle || !outUserVa) return STATUS_INVALID_PARAMETER;
    *outUserVa = 0ULL;

    MemGuard guard(mgr);
    SUNXI_GPU_BO *bo = FindBoLocked(mgr, handle);
    if (!bo || !bo->BackingMdl || bo->SizeBytes == 0u || bo->SizeBytes > 0xFFFFFFFFULL) {
        return STATUS_NOT_FOUND;
    }
    if (!OwnedByCaller(bo->OwnerPid, "BO", handle)) return STATUS_ACCESS_DENIED;
    /* Imported surfaces are GPU-only (see SUNXI_GPU_BO::AliasOf). */
    if (bo->AliasOf) return STATUS_NOT_SUPPORTED;

    PEPROCESS curProc = PsGetCurrentProcess();
    if (bo->UserVa) {
        if (bo->UserProcess == curProc) {
            *outUserVa = reinterpret_cast<ULONGLONG>(bo->UserVa);
            return STATUS_SUCCESS;
        }
        return STATUS_SHARING_VIOLATION;
    }

    const MEMORY_CACHING_TYPE cache = BoCacheType(bo->Flags);
    PVOID userVa = nullptr;
    NTSTATUS status = STATUS_SUCCESS;
    __try {
        userVa = MmMapLockedPagesSpecifyCache(
            bo->BackingMdl, UserMode, cache, nullptr, FALSE,
            NormalPagePriority | MdlMappingNoExecute);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        status = GetExceptionCode();
        userVa = nullptr;
    }

    if (!NT_SUCCESS(status) || !userVa) {
        SunxiGpuLog(
            "SUNXI_GPU: BoCpuMap map fail bo=%u size=%llu cache=%d status=0x%08x\n",
            handle, static_cast<ULONGLONG>(bo->SizeBytes), static_cast<int>(cache),
            static_cast<ULONG>(status));
        return NT_SUCCESS(status) ? STATUS_INSUFFICIENT_RESOURCES : status;
    }

    ObReferenceObject(curProc);
    bo->UserVa = userVa;
    bo->UserProcess = curProc;
    *outUserVa = reinterpret_cast<ULONGLONG>(userVa);
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuBoCpuUnmap(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONG handle)
{
    if (!mgr || !mgr->Initialized || !handle) return STATUS_INVALID_PARAMETER;
    MemGuard guard(mgr);
    SUNXI_GPU_BO *bo = FindBoLocked(mgr, handle);
    if (!bo) return STATUS_NOT_FOUND;
    if (!OwnedByCaller(bo->OwnerPid, "BO", handle)) return STATUS_ACCESS_DENIED;
    UnmapBoUserLocked(bo);
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuBoSync(SUNXI_GPU_MEM_MGR *mgr, ULONG handle, ULONGLONG offset, ULONGLONG size)
{
    if (!mgr || !mgr->Initialized || !handle) return STATUS_INVALID_PARAMETER;
    MemGuard guard(mgr);
    SUNXI_GPU_BO *bo = FindBoLocked(mgr, handle);
    if (!bo || !bo->BackingMdl) return STATUS_NOT_FOUND;
    if (!OwnedByCaller(bo->OwnerPid, "BO", handle)) return STATUS_ACCESS_DENIED;
    /* Write-combined and uncached mappings keep nothing in the CPU caches. */
    if (BoCacheType(bo->Flags) != MmCached) return STATUS_SUCCESS;
    if (!bo->UserVa || bo->UserProcess != PsGetCurrentProcess()) return STATUS_INVALID_DEVICE_STATE;
    if (offset >= bo->SizeBytes) return STATUS_INVALID_PARAMETER;
    if (size == 0ULL || size > bo->SizeBytes - offset) size = bo->SizeBytes - offset;

    /*
     * Clean and invalidate, on every processor: dirty lines reach the memory
     * before the GPU looks at it, and lines read before the GPU wrote are
     * dropped. The pages are locked (they come from an MDL), the mapping is
     * this process's and cannot go away while the manager lock is held.
     */
    NTSTATUS status = STATUS_SUCCESS;
    __try {
        KeInvalidateRangeAllCaches(static_cast<UCHAR *>(bo->UserVa) + offset, static_cast<ULONG>(size));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        status = GetExceptionCode();
    }
    return status;
}

NTSTATUS SunxiGpuVmCreate(SUNXI_GPU_MEM_MGR *mgr, ULONG *outHandle, ULONGLONG *outPcPhys)
{
    if (!mgr || !mgr->Initialized || !outHandle) return STATUS_INVALID_PARAMETER;
    MemGuard guard(mgr);
    for (ULONG i = 0; i < SUNXI_GPU_MAX_VMS; ++i) {
        if (!mgr->Vms[i].InUse) {
            PVR_MMU_ALLOCATOR alloc = MakeKernelMmuAllocator(&mgr->Vms[i]);
            if (!PvrMmuInit(&mgr->Vms[i].Mmu, &alloc)) return STATUS_INSUFFICIENT_RESOURCES;
            mgr->Vms[i].InUse = true;
            mgr->Vms[i].Handle = mgr->NextHandle++;
            mgr->Vms[i].OwnerPid = PsGetCurrentProcessId();
            *outHandle = mgr->Vms[i].Handle;
            if (outPcPhys) *outPcPhys = PvrMmuPcPhysAddr(&mgr->Vms[i].Mmu);
            return STATUS_SUCCESS;
        }
    }
    return STATUS_INSUFFICIENT_RESOURCES;
}

NTSTATUS SunxiGpuVmDestroy(SUNXI_GPU_MEM_MGR *mgr, ULONG handle)
{
    if (!mgr || !mgr->Initialized || !handle) return STATUS_INVALID_PARAMETER;
    MemGuard guard(mgr);
    SUNXI_GPU_VM *vm = FindVmLocked(mgr, handle);
    if (!vm) return STATUS_NOT_FOUND;
    if (!OwnedByCaller(vm->OwnerPid, "address space", handle)) return STATUS_ACCESS_DENIED;
    VmMmuDestroyLocked(vm);
    vm->InUse = false;
    vm->Handle = 0u;
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuVmMapBo(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONG vmHandle,
    ULONG boHandle,
    ULONGLONG gpuVa,
    ULONGLONG boOffset,
    ULONGLONG sizeBytes,
    ULONG mmuFlags)
{
    if (!mgr || !mgr->Initialized || !sizeBytes ||
        (gpuVa & 0xFFFULL) || (boOffset & 0xFFFULL) || (sizeBytes & 0xFFFULL) ||
        gpuVa >= PVR_MMU_VA_MAX || sizeBytes > PVR_MMU_VA_MAX - gpuVa) {
        return STATUS_INVALID_PARAMETER;
    }
    MemGuard guard(mgr);
    SUNXI_GPU_VM *vm = FindVmLocked(mgr, vmHandle);
    SUNXI_GPU_BO *bo = FindBoLocked(mgr, boHandle);
    if (!vm || !bo) return STATUS_NOT_FOUND;
    if (!OwnedByCaller(vm->OwnerPid, "address space", vmHandle) || !OwnedByCaller(bo->OwnerPid, "BO", boHandle)) {
        return STATUS_ACCESS_DENIED;
    }
    if (boOffset >= bo->SizeBytes || sizeBytes > bo->SizeBytes - boOffset) {
        return STATUS_INVALID_PARAMETER;
    }

    const ULONGLONG pages = sizeBytes / PVR_MMU_PAGE_SIZE;
    if (pages > MAXULONG || !bo->BackingMdl || MmGetMdlByteCount(bo->BackingMdl) < bo->SizeBytes) {
        return STATUS_INVALID_PARAMETER;
    }
    const PPFN_NUMBER pfns = MmGetMdlPfnArray(bo->BackingMdl);
    const SIZE_T startPage = static_cast<SIZE_T>(boOffset / PVR_MMU_PAGE_SIZE);
    for (ULONGLONG i = 0; i < pages; ++i) {
        const ULONGLONG pagePhys =
            static_cast<ULONGLONG>(pfns[startPage + static_cast<SIZE_T>(i)]) << PAGE_SHIFT;
        if (!PvrMmuMapPage(&vm->Mmu,
                           gpuVa + i * PVR_MMU_PAGE_SIZE,
                           pagePhys,
                           mmuFlags)) {
            PvrMmuUnmapRange(&vm->Mmu, gpuVa, static_cast<uint32_t>(i));
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    /* Foreign BO or alias of foreign pages: remembered so revocation points it at the dummy page. */
    if (bo->Foreign || (bo->AliasOf && mgr->Bos[bo->AliasOf - 1u].Foreign)) {
        bo->MapVm = vmHandle;
        bo->MapVa = gpuVa;
        bo->MapBytes = sizeBytes;
        bo->MapBoOffset = boOffset;
        bo->MapFlags = mmuFlags;
    }
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuVmUnmap(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONG vmHandle,
    ULONGLONG gpuVa,
    ULONGLONG sizeBytes)
{
    if (!mgr || !mgr->Initialized || !sizeBytes || (gpuVa & 0xFFFULL) || (sizeBytes & 0xFFFULL) ||
        gpuVa >= PVR_MMU_VA_MAX || sizeBytes > PVR_MMU_VA_MAX - gpuVa) {
        return STATUS_INVALID_PARAMETER;
    }
    const ULONGLONG pages = sizeBytes / PVR_MMU_PAGE_SIZE;
    if (pages > MAXULONG) return STATUS_INVALID_PARAMETER;

    MemGuard guard(mgr);
    SUNXI_GPU_VM *vm = FindVmLocked(mgr, vmHandle);
    if (!vm) return STATUS_NOT_FOUND;
    if (!OwnedByCaller(vm->OwnerPid, "address space", vmHandle)) return STATUS_ACCESS_DENIED;
    PvrMmuUnmapRange(&vm->Mmu, gpuVa, static_cast<uint32_t>(pages));
    for (ULONG i = 0; i < SUNXI_GPU_MAX_BOS; ++i) {
        SUNXI_GPU_BO *b = &mgr->Bos[i];
        if (b->InUse && b->MapVm == vmHandle && b->MapVa >= gpuVa && b->MapVa < gpuVa + sizeBytes) b->MapVm = 0u;
    }
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuVmWriteGuestData(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONG vmHandle,
    ULONGLONG gpuVa,
    const VOID *src,
    SIZE_T bytes)
{
    if (!mgr || !mgr->Initialized || !vmHandle || !src || bytes == 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    if (gpuVa >= PVR_MMU_VA_MAX || bytes > PVR_MMU_VA_MAX - gpuVa) {
        return STATUS_INVALID_PARAMETER;
    }

    MemGuard guard(mgr);
    SUNXI_GPU_VM *vm = FindVmLocked(mgr, vmHandle);
    if (!vm) return STATUS_NOT_FOUND;

    const UCHAR *inPtr = static_cast<const UCHAR *>(src);
    SIZE_T remaining = bytes;
    ULONGLONG curVa = gpuVa;

    while (remaining > 0u) {
        const SIZE_T pageOff = static_cast<SIZE_T>(curVa & (PVR_MMU_PAGE_SIZE - 1u));
        const SIZE_T chunk = (remaining < (PVR_MMU_PAGE_SIZE - pageOff))
                                 ? remaining
                                 : (PVR_MMU_PAGE_SIZE - pageOff);

        uint64_t pa = 0ULL;
        if (!PvrMmuLookup(&vm->Mmu, curVa, &pa, nullptr)) {
            return STATUS_NOT_FOUND;
        }

        const PFN_NUMBER targetPfn = static_cast<PFN_NUMBER>(pa >> PAGE_SHIFT);
        SUNXI_GPU_BO *owner = nullptr;
        SIZE_T ownerPageIdx = 0u;
        for (ULONG i = 0; i < SUNXI_GPU_MAX_BOS && !owner; ++i) {
            auto &b = mgr->Bos[i];
            if (!b.InUse || !b.BackingMdl) continue;
            const SIZE_T nPages = b.SizeBytes / PVR_MMU_PAGE_SIZE;
            const PPFN_NUMBER pfns = MmGetMdlPfnArray(b.BackingMdl);
            for (SIZE_T p = 0; p < nPages; ++p) {
                if (pfns[p] == targetPfn) {
                    owner = &b;
                    ownerPageIdx = p;
                    break;
                }
            }
        }
        if (!owner) {
            return STATUS_NOT_FOUND;
        }

        if (PVOID run = ContigRunVa(owner->BackingMdl)) {
            /* A run has its kernel address; its MDL is not mapped a second time. */
            RtlCopyMemory(static_cast<UCHAR *>(run) + ownerPageIdx * PVR_MMU_PAGE_SIZE + pageOff, inPtr, chunk);
            KeMemoryBarrier();
            inPtr += chunk;
            curVa += chunk;
            remaining -= chunk;
            continue;
        }
        UCHAR *srcVa = static_cast<UCHAR *>(MmGetMdlVirtualAddress(owner->BackingMdl)) +
                       ownerPageIdx * PVR_MMU_PAGE_SIZE;
        PMDL pageMdl = IoAllocateMdl(srcVa, PVR_MMU_PAGE_SIZE, FALSE, FALSE, nullptr);
        if (!pageMdl) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        IoBuildPartialMdl(owner->BackingMdl, pageMdl, srcVa, PVR_MMU_PAGE_SIZE);
        const MEMORY_CACHING_TYPE cache = BoCacheType(owner->Flags);
        PVOID mapped = MmMapLockedPagesSpecifyCache(
            pageMdl, KernelMode, cache, nullptr, FALSE,
            NormalPagePriority | MdlMappingNoExecute);
        if (!mapped) {
            IoFreeMdl(pageMdl);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlCopyMemory(static_cast<UCHAR *>(mapped) + pageOff, inPtr, chunk);
        KeMemoryBarrier();
        MmUnmapLockedPages(mapped, pageMdl);
        IoFreeMdl(pageMdl);
        inPtr += chunk;
        curVa += chunk;
        remaining -= chunk;
    }

    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuCtxCreate(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONG vmHandle,
    ULONG ctxType,
    ULONG priority,
    ULONG *outHandle)
{
    if (!mgr || !mgr->Initialized || !outHandle || ctxType < 1u || ctxType > 4u) {
        return STATUS_INVALID_PARAMETER;
    }
    MemGuard guard(mgr);
    const SUNXI_GPU_VM *vm = FindVmLocked(mgr, vmHandle);
    if (!vm) return STATUS_NOT_FOUND;
    if (!OwnedByCaller(vm->OwnerPid, "address space", vmHandle)) return STATUS_ACCESS_DENIED;
    for (ULONG i = 0; i < SUNXI_GPU_MAX_CTXS; ++i) {
        if (!mgr->Ctxs[i].InUse) {
            mgr->Ctxs[i].InUse = true;
            mgr->Ctxs[i].Handle = mgr->NextHandle++;
            mgr->Ctxs[i].OwnerPid = PsGetCurrentProcessId();
            mgr->Ctxs[i].VmHandle = vmHandle;
            mgr->Ctxs[i].CtxType = ctxType;
            mgr->Ctxs[i].Priority = priority;
            mgr->Ctxs[i].FwCtxAddr = 0u;
            *outHandle = mgr->Ctxs[i].Handle;
            return STATUS_SUCCESS;
        }
    }
    return STATUS_INSUFFICIENT_RESOURCES;
}

NTSTATUS SunxiGpuCtxDestroy(SUNXI_GPU_MEM_MGR *mgr, ULONG handle)
{
    if (!mgr || !mgr->Initialized || !handle) return STATUS_INVALID_PARAMETER;
    MemGuard guard(mgr);
    for (ULONG i = 0; i < SUNXI_GPU_MAX_CTXS; ++i) {
        if (mgr->Ctxs[i].InUse && mgr->Ctxs[i].Handle == handle) {
            if (!OwnedByCaller(mgr->Ctxs[i].OwnerPid, "context", handle)) return STATUS_ACCESS_DENIED;
            RtlZeroMemory(&mgr->Ctxs[i], sizeof(mgr->Ctxs[i]));
            return STATUS_SUCCESS;
        }
    }
    return STATUS_NOT_FOUND;
}
