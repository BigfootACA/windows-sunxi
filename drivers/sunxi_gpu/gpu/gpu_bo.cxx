/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "gpu_bo_internal.hxx"

namespace sunxi_gpu_bo {

static bool IsPidDead(HANDLE pid)
{
    if (!pid) return false;
    PEPROCESS proc = nullptr;
    NTSTATUS s = PsLookupProcessByProcessId(pid, &proc);
    if (!NT_SUCCESS(s) || !proc) return true;
    const NTSTATUS exitSt = PsGetProcessExitStatus(proc);
    ObDereferenceObject(proc);
    return (exitSt != STATUS_PENDING);
}

SUNXI_GPU_BO *FindBoLocked(SUNXI_GPU_MEM_MGR *mgr, ULONG handle)
{
    SUNXI_GPU_BO *bo = &mgr->Bos[handle & (SUNXI_GPU_MAX_BOS - 1u)];
    return (handle && bo->InUse && bo->Handle == handle) ? bo : nullptr;
}

/* A zeroed entry with a new handle, or null when the table is full. */
SUNXI_GPU_BO *AllocBoEntryLocked(SUNXI_GPU_MEM_MGR *mgr)
{
    ULONG i = mgr->BoFree;
    while (i < SUNXI_GPU_MAX_BOS && mgr->Bos[i].InUse) ++i;
    mgr->BoFree = i;
    if (i == SUNXI_GPU_MAX_BOS) return nullptr;
    mgr->BoFree = i + 1u;
    if (mgr->BoEnd <= i) mgr->BoEnd = i + 1u;
    mgr->BoSerial = (mgr->BoSerial < SUNXI_GPU_BO_SERIAL_MAX) ? mgr->BoSerial + 1u : 1u;
    SUNXI_GPU_BO *bo = &mgr->Bos[i];
    RtlZeroMemory(bo, sizeof(*bo));
    bo->InUse = true;
    bo->Handle = (mgr->BoSerial << SUNXI_GPU_BO_INDEX_BITS) | i;
    return bo;
}

/* The entry only: what it stood for is gone already. */
VOID FreeBoEntryLocked(SUNXI_GPU_MEM_MGR *mgr, SUNXI_GPU_BO *bo)
{
    const ULONG i = static_cast<ULONG>(bo - mgr->Bos);
    RtlZeroMemory(bo, sizeof(*bo));
    if (i < mgr->BoFree) mgr->BoFree = i;
    while (mgr->BoEnd != 0u && !mgr->Bos[mgr->BoEnd - 1u].InUse) --mgr->BoEnd;
}

/*
 * Handles of BOs, address spaces and contexts are one space for all
 * processes, so an escape may only name what its own process made: without
 * this any process that guesses a number could map, free or redirect the
 * memory of another (1.0.0.165 and before). Everything that takes a handle
 * from user mode runs in the context of the calling process and asks here;
 * the kernel's own users (the watchdog, the reaping of dead processes,
 * unpinning) do not go through these functions.
 */
static volatile LONG g_LogForeignHandle = 0;

bool OwnedByCaller(HANDLE ownerPid, const char *what, ULONG handle)
{
    const HANDLE caller = PsGetCurrentProcessId();
    if (ownerPid == caller) return true;
    if (InterlockedIncrement(&g_LogForeignHandle) <= 16) {
        SunxiGpuLog("SUNXI_GPU: process %lu named %s %lu of process %lu: refused\n",
                    static_cast<ULONG>(reinterpret_cast<ULONG_PTR>(caller)), what, handle,
                    static_cast<ULONG>(reinterpret_cast<ULONG_PTR>(ownerPid)));
    }
    return false;
}

SUNXI_GPU_VM *FindVmLocked(SUNXI_GPU_MEM_MGR *mgr, ULONG handle)
{
    if (!handle) return nullptr;
    for (ULONG i = 0; i < SUNXI_GPU_MAX_VMS; ++i) {
        if (mgr->Vms[i].InUse && mgr->Vms[i].Handle == handle) return &mgr->Vms[i];
    }
    return nullptr;
}

/* Largest SUNXI_GPU_BO_FLAG_CONTIGUOUS BO: an 8-bit 4K NV12 frame is 12.4 MiB, a 4K BGRA8 one 33.2 MiB. */
static const SIZE_T kContiguousBoMaxBytes = 64u * 1024u * 1024u;

/* Caching attribute of every CPU mapping of a BO; all of them must agree. */
MEMORY_CACHING_TYPE BoCacheType(ULONG flags)
{
    if (flags & SUNXI_GPU_BO_FLAG_UNCACHED) return MmNonCached;
    if (flags & SUNXI_GPU_BO_FLAG_CPU_CACHED) return MmCached;
    return MmWriteCombined;
}

/*
 * Runs: contiguous BOs whose memory comes from
 * MmAllocateContiguousMemorySpecifyCache. MmAllocatePagesForMdlEx only finds
 * a run among pages that are free at that moment, and after half an hour of
 * use there is none of 8 MiB left below 4 GiB although a gigabyte is
 * available (1.0.0.165: the third primary of a DWM, a 1080p BGRA picture,
 * then 2 MiB for a bitstream). The contiguous allocator moves pages out of
 * the way instead, which can take long, so it is only asked after the other
 * one failed.
 *
 * Such memory has a kernel address and is described by an MDL built over
 * it, so user mappings and the page frame numbers work as for every other
 * BO. What differs is kept here, by MDL: how it is freed, and that the
 * kernel reaches it through its own address (such an MDL is not mapped a
 * second time).
 */
struct CONTIG_RUN {
    PMDL Mdl;                   /* nullptr = free slot */
    PVOID Va;
    SIZE_T Bytes;
    MEMORY_CACHING_TYPE Cache;
};
constexpr ULONG kContigRuns = 256u;
static CONTIG_RUN g_ContigRuns[kContigRuns] = {};
static KSPIN_LOCK g_ContigRunLock = 0;
static volatile LONG g_LogContigRun = 0;
static volatile LONG g_ContigForceRuns = 0;    /* testing: every contiguous BO is a run, see SunxiGpuMemDebugForceRuns */

/* The kernel address of the run behind mdl; nullptr: pages of MmAllocatePagesForMdlEx. */
PVOID ContigRunVa(PMDL mdl)
{
    PVOID va = nullptr;
    KIRQL irql;
    KeAcquireSpinLock(&g_ContigRunLock, &irql);
    for (ULONG i = 0u; i < kContigRuns; ++i) {
        if (g_ContigRuns[i].Mdl == mdl) {
            va = g_ContigRuns[i].Va;
            break;
        }
    }
    KeReleaseSpinLock(&g_ContigRunLock, irql);
    return va;
}

/* Zeroed, contiguous, below `high`; nullptr: the memory manager cannot make such a run either. */
static PMDL AllocContigRun(SIZE_T bytes, PHYSICAL_ADDRESS high, MEMORY_CACHING_TYPE cache)
{
    PHYSICAL_ADDRESS low = {}, boundary = {};
    const ULONGLONG t0 = KeQueryInterruptTime();
    PVOID va = MmAllocateContiguousMemorySpecifyCache(bytes, low, high, boundary, cache);
    const ULONGLONG us = (KeQueryInterruptTime() - t0) / 10ULL;
    if (!va) {
        SunxiGpuLog("SUNXI_GPU: contiguous BO of %llu bytes: the memory manager found no run in %llu us\n",
                    static_cast<ULONGLONG>(bytes), us);
        return nullptr;
    }
    PMDL mdl = IoAllocateMdl(va, static_cast<ULONG>(bytes), FALSE, FALSE, nullptr);
    if (!mdl) {
        MmFreeContiguousMemorySpecifyCache(va, bytes, cache);
        return nullptr;
    }
    MmBuildMdlForNonPagedPool(mdl);

    bool kept = false;
    KIRQL irql;
    KeAcquireSpinLock(&g_ContigRunLock, &irql);
    for (ULONG i = 0u; i < kContigRuns; ++i) {
        if (!g_ContigRuns[i].Mdl) {
            g_ContigRuns[i].Mdl = mdl;
            g_ContigRuns[i].Va = va;
            g_ContigRuns[i].Bytes = bytes;
            g_ContigRuns[i].Cache = cache;
            kept = true;
            break;
        }
    }
    KeReleaseSpinLock(&g_ContigRunLock, irql);
    if (!kept) {
        SunxiGpuLog("SUNXI_GPU: contiguous BO of %llu bytes: all %lu runs are in use\n",
                    static_cast<ULONGLONG>(bytes), kContigRuns);
        IoFreeMdl(mdl);
        MmFreeContiguousMemorySpecifyCache(va, bytes, cache);
        return nullptr;
    }

    /* Unlike the pages of MmAllocatePagesForMdlEx these still hold what was there. */
    RtlZeroMemory(va, bytes);
    KeMemoryBarrier();
    const LONG n = InterlockedIncrement(&g_LogContigRun);
    if (n <= 32 || (n & 255) == 0) {
        SunxiGpuLog("SUNXI_GPU: contiguous BO of %llu bytes: no run of free pages, the memory manager made "
                    "one in %llu us (#%ld)\n", static_cast<ULONGLONG>(bytes), us, n);
    }
    return mdl;
}

/* Frees the pages behind a BO's MDL and the MDL. No mapping of them may be left. */
VOID FreeBoPages(PMDL mdl)
{
    CONTIG_RUN run = {};
    KIRQL irql;
    KeAcquireSpinLock(&g_ContigRunLock, &irql);
    for (ULONG i = 0u; i < kContigRuns; ++i) {
        if (g_ContigRuns[i].Mdl == mdl) {
            run = g_ContigRuns[i];
            RtlZeroMemory(&g_ContigRuns[i], sizeof(g_ContigRuns[i]));
            break;
        }
    }
    KeReleaseSpinLock(&g_ContigRunLock, irql);
    if (run.Mdl) {
        IoFreeMdl(mdl);
        MmFreeContiguousMemorySpecifyCache(run.Va, run.Bytes, run.Cache);
        return;
    }
    MmFreePagesFromMdl(mdl);
    ExFreePool(mdl);
}

/*
 * Write back and drop every CPU cache line of the pages of mdl. The memory
 * manager zeroed them through a cached mapping: lines that are still dirty
 * would land on top of what the GPU writes later.
 */
static VOID FlushNewCachedPages(PMDL mdl, SIZE_T bytes)
{
    if (PVOID run = ContigRunVa(mdl)) {
        KeInvalidateRangeAllCaches(run, static_cast<ULONG>(bytes));
        return;
    }
    PVOID va = nullptr;
    __try {
        va = MmMapLockedPagesSpecifyCache(
            mdl, KernelMode, MmCached, nullptr, FALSE,
            NormalPagePriority | MdlMappingNoExecute);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        va = nullptr;
    }
    if (!va) {
        SunxiGpuLog("SUNXI_GPU: BoCreate: no kernel mapping to flush %llu cached bytes\n",
                    static_cast<ULONGLONG>(bytes));
        return;
    }
    KeInvalidateRangeAllCaches(va, static_cast<ULONG>(bytes));
    MmUnmapLockedPages(va, mdl);
}

VOID UnmapBoUserLocked(SUNXI_GPU_BO *bo)
{
    if (!bo || !bo->UserVa) return;
    if (bo->BackingMdl && bo->UserProcess == PsGetCurrentProcess()) {
        MmUnmapLockedPages(bo->UserVa, bo->BackingMdl);
    }
    bo->UserVa = nullptr;
    if (bo->UserProcess) {
        ObDereferenceObject(bo->UserProcess);
        bo->UserProcess = nullptr;
    }
}

/* Memory manager lock held. The BO's cache entry goes (its pages are no longer an engine's). */
static void EngIovaDropLocked(SUNXI_GPU_BO *bo)
{
    if (!bo || bo->EngIovaPages == 0u) return;
    if (g_Iommu.Unmap) g_Iommu.Unmap(g_Iommu.Header.Context, bo->EngIova, bo->EngIovaPages);
    g_EngIovaPages = g_EngIovaPages >= bo->EngIovaPages ? g_EngIovaPages - bo->EngIovaPages : 0u;
    bo->EngIova = 0u;
    bo->EngIovaPages = 0u;
    bo->EngIovaUse = 0ULL;
}

VOID EngIovaDrop(SUNXI_GPU_BO *bo)
{
    EngIovaDropLocked(bo);
}

static void IommuUnmapBo(SUNXI_GPU_BO *bo)
{
    if (bo && bo->IovaPages && g_Iommu.Unmap) g_Iommu.Unmap(g_Iommu.Header.Context, bo->Iova, bo->IovaPages);
    if (bo) {
        bo->Iova = 0u;
        bo->IovaPages = 0u;
    }
}

/*
 * Spares: contiguous BOs below 4 GiB that were freed a moment ago, kept for
 * the next request of the same size instead of going back to the memory
 * manager. One run of megabytes is easy to get right after boot and may not
 * be there later (1.0.0.162: a second DWM got two of its three 8 MiB
 * primaries and copied every third frame), so a primary that is given up by
 * one process (log-off, a DWM restart, a mode set and back) is handed to
 * the next. A spare nobody takes goes back after kContigSpareLife; the
 * oldest ones go when a new one does not fit.
 */
struct CONTIG_SPARE {
    PMDL Mdl;                   /* nullptr = free slot */
    SIZE_T Bytes;
    MEMORY_CACHING_TYPE Cache;
    ULONGLONG FreedAt;          /* KeQueryInterruptTime */
};
constexpr ULONG kContigSpares = 4u;
constexpr SIZE_T kContigSpareMinBytes = 1024u * 1024u;
constexpr ULONGLONG kContigSpareBudget = 112ULL * 1024ULL * 1024ULL;   /* three 4K BGRA8 primaries */
constexpr ULONGLONG kContigSpareLife = 120ULL * 10000000ULL;           /* 100 ns units */
static CONTIG_SPARE g_ContigSpares[kContigSpares] = {};
static KSPIN_LOCK g_ContigSpareLock = 0;       /* taken at PASSIVE_LEVEL only; never while pages are freed */
static volatile LONG g_LogContigSpare = 0;

/* Keeps the unmapped pages of a freed BO. false: not that kind of BO, the caller frees them. */
static bool StashContigSpare(PMDL mdl, SIZE_T bytes, ULONG flags)
{
    const ULONG kind = SUNXI_GPU_BO_FLAG_CONTIGUOUS | SUNXI_GPU_BO_FLAG_BELOW_4G;
    if (!mdl || (flags & kind) != kind || bytes < kContigSpareMinBytes || bytes > kContigSpareBudget) return false;

    PMDL evicted[kContigSpares] = {};
    ULONG numEvicted = 0u;
    KIRQL irql;
    KeAcquireSpinLock(&g_ContigSpareLock, &irql);
    for (;;) {
        ULONGLONG held = 0ULL;
        CONTIG_SPARE *slot = nullptr, *oldest = nullptr;
        for (ULONG i = 0u; i < kContigSpares; ++i) {
            CONTIG_SPARE *s = &g_ContigSpares[i];
            if (!s->Mdl) {
                if (!slot) slot = s;
                continue;
            }
            held += s->Bytes;
            if (!oldest || s->FreedAt < oldest->FreedAt) oldest = s;
        }
        if (slot && held + bytes <= kContigSpareBudget) {
            slot->Mdl = mdl;
            slot->Bytes = bytes;
            slot->Cache = BoCacheType(flags);
            slot->FreedAt = KeQueryInterruptTime();
            break;
        }
        /* Full, or over the budget: then at least one is held. */
        evicted[numEvicted++] = oldest->Mdl;
        RtlZeroMemory(oldest, sizeof(*oldest));
    }
    KeReleaseSpinLock(&g_ContigSpareLock, irql);
    for (ULONG i = 0u; i < numEvicted; ++i) FreeBoPages(evicted[i]);
    if (InterlockedIncrement(&g_LogContigSpare) <= 16) {
        SunxiGpuLog("SUNXI_GPU: contiguous BO of %llu bytes kept as a spare (%lu older ones freed for it)\n",
                    static_cast<ULONGLONG>(bytes), numEvicted);
    }
    return true;
}

/* A spare of exactly this size and caching, zeroed like new pages. nullptr: none. */
static PMDL TakeContigSpare(SIZE_T bytes, MEMORY_CACHING_TYPE cache)
{
    PMDL mdl = nullptr;
    KIRQL irql;
    KeAcquireSpinLock(&g_ContigSpareLock, &irql);
    for (ULONG i = 0u; i < kContigSpares; ++i) {
        CONTIG_SPARE *s = &g_ContigSpares[i];
        if (s->Mdl && s->Bytes == bytes && s->Cache == cache) {
            mdl = s->Mdl;
            RtlZeroMemory(s, sizeof(*s));
            break;
        }
    }
    KeReleaseSpinLock(&g_ContigSpareLock, irql);
    if (!mdl) return nullptr;

    /* It still holds what its last owner drew. */
    if (PVOID run = ContigRunVa(mdl)) {
        RtlZeroMemory(run, bytes);
        KeMemoryBarrier();
        if (InterlockedIncrement(&g_LogContigSpare) <= 16) {
            SunxiGpuLog("SUNXI_GPU: contiguous BO of %llu bytes comes from a spare\n", static_cast<ULONGLONG>(bytes));
        }
        return mdl;
    }
    PVOID va = nullptr;
    __try {
        va = MmMapLockedPagesSpecifyCache(
            mdl, KernelMode, cache, nullptr, FALSE,
            NormalPagePriority | MdlMappingNoExecute);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        va = nullptr;
    }
    if (!va) {
        SunxiGpuLog("SUNXI_GPU: spare of %llu bytes cannot be mapped to clear it; freed\n",
                    static_cast<ULONGLONG>(bytes));
        FreeBoPages(mdl);
        return nullptr;
    }
    RtlZeroMemory(va, bytes);
    KeMemoryBarrier();
    MmUnmapLockedPages(va, mdl);
    if (InterlockedIncrement(&g_LogContigSpare) <= 16) {
        SunxiGpuLog("SUNXI_GPU: contiguous BO of %llu bytes comes from a spare\n", static_cast<ULONGLONG>(bytes));
    }
    return mdl;
}

/* Release expired spares, or all idle runs on stop and allocation pressure. */
ULONGLONG TrimContigSpares(bool all)
{
    PMDL freed[kContigSpares] = {};
    ULONG n = 0u;
    ULONGLONG bytes = 0ULL;
    KIRQL irql;
    KeAcquireSpinLock(&g_ContigSpareLock, &irql);
    const ULONGLONG now = KeQueryInterruptTime();
    for (ULONG i = 0u; i < kContigSpares; ++i) {
        CONTIG_SPARE *s = &g_ContigSpares[i];
        if (s->Mdl && (all || now - s->FreedAt >= kContigSpareLife)) {
            freed[n++] = s->Mdl;
            bytes += s->Bytes;
            RtlZeroMemory(s, sizeof(*s));
        }
    }
    KeReleaseSpinLock(&g_ContigSpareLock, irql);
    for (ULONG i = 0u; i < n; ++i) FreeBoPages(freed[i]);
    return bytes;
}

static PMDL TryPhysicalRun(SIZE_T bytes, PHYSICAL_ADDRESS high, MEMORY_CACHING_TYPE cache, bool forceRun)
{
    if (!forceRun) {
        PHYSICAL_ADDRESS low = {}, skip = {};
        PMDL mdl = MmAllocatePagesForMdlEx(
            low, high, skip, bytes, cache,
            MM_ALLOCATE_FULLY_REQUIRED | MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS);
        if (mdl && MmGetMdlByteCount(mdl) >= bytes) return mdl;
        if (mdl) FreeBoPages(mdl);
    }
    return AllocContigRun(bytes, high, cache);
}

static PMDL AllocPhysicalRun(SIZE_T bytes, PHYSICAL_ADDRESS high, MEMORY_CACHING_TYPE cache)
{
    const bool force = InterlockedCompareExchange(&g_ContigForceRuns, 0, 0) != 0;
    PMDL mdl = TryPhysicalRun(bytes, high, cache, force);
    if (mdl) return mdl;

    /* A different size or cache type can strand a suitable physical run
     * in the spare list. Only retry when we actually returned pages. */
    const ULONGLONG trimmed = TrimContigSpares(true);
    if (!trimmed) return nullptr;
    mdl = TryPhysicalRun(bytes, high, cache, force);
    SunxiGpuLog("SUNXI_GPU: contiguous allocation retry after trimming %llu KiB: %llu bytes, %s\n",
                trimmed >> 10, static_cast<ULONGLONG>(bytes), mdl ? "success" : "failed");
    return mdl;
}

VOID FreeBoBackingLocked(SUNXI_GPU_BO *bo)
{
    if (!bo) return;
    /* Before the pages can become an orphan's or free: no engine may reach them any more. */
    EngIovaDropLocked(bo);
    if (bo->Foreign) {
        /* Only the page list is ours (SunxiGpuBoExportForeign). */
        if (bo->BackingMdl) ExFreePool(bo->BackingMdl);
        bo->BackingMdl = nullptr;
        return;
    }
    /* An orphan keeps the CPU mapping and MDL only. Drop the BO's IOVA
     * before handing them off: the caller clears the BO on return, and the
     * orphan has no device mapping to release. Aliases never own this IOVA. */
    const bool scattered = bo->IovaPages != 0u;
    IommuUnmapBo(bo);
    if (bo->BackingMdl && bo->UserVa && bo->UserProcess && bo->UserProcess != PsGetCurrentProcess() &&
        !IsProcessGone(bo->UserProcess) && OrphanBoLocked(bo)) {
        return;
    }
    UnmapBoUserLocked(bo);
    if (bo->BackingMdl) {
        /* Scattered pages are no contiguous spare. */
        if (scattered || !StashContigSpare(bo->BackingMdl, bo->SizeBytes, bo->Flags)) FreeBoPages(bo->BackingMdl);
        bo->BackingMdl = nullptr;
    }
}

/* The source's token offers end: nobody may import it any more. */
VOID DropExportsLocked(SUNXI_GPU_MEM_MGR *mgr, ULONG index)
{
    for (ULONG i = 0; i < SUNXI_GPU_MAX_EXPORTS; ++i) {
        if (mgr->Exports[i].BoIndex1 == index + 1u) RtlZeroMemory(&mgr->Exports[i], sizeof(mgr->Exports[i]));
    }
}

/*
 * Ends a BO entry (its owner destroyed it, or the owner is dead):
 *  - an alias leaves the source's pages alone and drops its reference; the
 *    last alias of a detached source frees the source;
 *  - a source with live aliases only detaches: its token is withdrawn, its
 *    CPU mapping goes, the pages stay for the aliases.
 */
VOID ReleaseBoLocked(SUNXI_GPU_MEM_MGR *mgr, SUNXI_GPU_BO *bo)
{
    if (bo->AliasOf) {
        SUNXI_GPU_BO *src = &mgr->Bos[bo->AliasOf - 1u];
        EngIovaDropLocked(bo);                  /* its own mapping of the source's pages */
        bo->BackingMdl = nullptr;               /* the source's */
        FreeBoEntryLocked(mgr, bo);
        if (src->InUse && src->ShareRefs != 0u && --src->ShareRefs == 0u && src->Detached) {
            FreeBoBackingLocked(src);
            FreeBoEntryLocked(mgr, src);
        }
        return;
    }
    DropExportsLocked(mgr, static_cast<ULONG>(bo - mgr->Bos));
    if (bo->ShareRefs != 0u) {
        EngIovaDropLocked(bo);                  /* nobody can pin it any more */
        UnmapBoUserLocked(bo);
        bo->Detached = true;
        bo->OwnerPid = nullptr;                 /* nobody can name it any more */
        return;
    }
    FreeBoBackingLocked(bo);
    FreeBoEntryLocked(mgr, bo);
}

/* A BoCreate that fails after its pages were had: the IOVA goes before the pages. */
static void FreeNewBo(PMDL mdl, ULONG iova, SIZE_T bytes)
{
    if (iova && g_Iommu.Unmap) g_Iommu.Unmap(g_Iommu.Header.Context, iova, static_cast<ULONG>(bytes / PAGE_SIZE));
    FreeBoPages(mdl);
}

} // namespace sunxi_gpu_bo

using namespace sunxi_gpu_bo;

VOID SunxiGpuMemInit(SUNXI_GPU_MEM_MGR *mgr)
{
    if (!mgr) return;
    OrphanGlobalsInit();
    (void)ReleaseOrphans(nullptr, 0, nullptr);
    RtlZeroMemory(mgr, sizeof(*mgr));
    KeInitializeMutex(&mgr->Lock, 0);
    mgr->NextHandle = 1u;
    mgr->Initialized = true;
    g_EngIovaPages = 0u;
    g_EngIovaMgr = mgr;
}

VOID SunxiGpuMemDestroy(SUNXI_GPU_MEM_MGR *mgr)
{
    if (!mgr || !mgr->Initialized) return;
    ULONG mappedBos = 0;
    ULONGLONG mappedPages = 0;
    {
        MemGuard guard(mgr);
        for (ULONG i = 0; i < SUNXI_GPU_MAX_CTXS; ++i) {
            mgr->Ctxs[i].InUse = false;
        }
        for (ULONG i = 0; i < SUNXI_GPU_MAX_VMS; ++i) {
            if (mgr->Vms[i].InUse) {
                VmMmuDestroyLocked(&mgr->Vms[i]);
                mgr->Vms[i].InUse = false;
            }
        }
        g_EngIovaMgr = nullptr;     /* no reclaim from outside any more */
        /* Aliases first: their pages are their sources' (GPU-only, never CPU-mapped). */
        for (ULONG i = 0; i < mgr->BoEnd; ++i) {
            if (mgr->Bos[i].InUse && mgr->Bos[i].AliasOf) {
                EngIovaDropLocked(&mgr->Bos[i]);
                mgr->Bos[i].BackingMdl = nullptr;
                RtlZeroMemory(&mgr->Bos[i], sizeof(mgr->Bos[i]));
            }
        }
        for (ULONG i = 0; i < mgr->BoEnd; ++i) {
            if (mgr->Bos[i].InUse) {
                if (mgr->Bos[i].IovaPages && !mgr->Bos[i].Foreign) {
                    ++mappedBos;
                    mappedPages += mgr->Bos[i].IovaPages;
                }
                FreeBoBackingLocked(&mgr->Bos[i]);
                RtlZeroMemory(&mgr->Bos[i], sizeof(mgr->Bos[i]));
            }
        }
        mgr->BoFree = 0u;
        mgr->BoEnd = 0u;
        RtlZeroMemory(mgr->Exports, sizeof(mgr->Exports));
    }
    mgr->Initialized = false;
    (void)TrimContigSpares(true);
    /* The BOs that were mapped in living processes are orphans of this generation now. */
    const LONG gen = OrphanAdvanceGeneration();
    if (mappedBos) {
        SunxiGpuLog("SUNXI_GPU: memory manager generation %ld stopped with %lu IOVA-backed BOs (%llu pages)\n",
                    gen, mappedBos, mappedPages);
    }
    const ULONGLONG held = SunxiGpuMemOrphanBytes();
    if (held != 0ULL) {
        SunxiGpuLog("SUNXI_GPU: memory manager generation %ld stopped; %llu KiB of mapped BOs wait for their processes\n",
                    gen, held / 1024ULL);
        SunxiGpuMemOrphanLog();
    }
}

NTSTATUS SunxiGpuBoCreate(
    SUNXI_GPU_MEM_MGR *mgr,
    SIZE_T sizeBytes,
    ULONG flags,
    ULONG *outHandle,
    ULONGLONG *outPhys)
{
    if (!mgr || !mgr->Initialized || !sizeBytes || !outHandle) return STATUS_INVALID_PARAMETER;
    const bool below2G = (flags & SUNXI_GPU_BO_FLAG_BELOW_2G) != 0;
    const ULONG physical = SUNXI_GPU_BO_FLAG_CONTIGUOUS | SUNXI_GPU_BO_FLAG_BELOW_4G;
    if (below2G && ((flags & physical) != physical ||
        (flags & (SUNXI_GPU_BO_FLAG_HIGH_OK | SUNXI_GPU_BO_FLAG_IOMMU_OK | SUNXI_GPU_BO_FLAG_VIDMM_TOKEN))))
        return STATUS_INVALID_PARAMETER;
    /*
     * 512 MiB a BO. Pages come one at a time, so this only bounds one request.
     * 256 MiB was too small for an HEVC Main 10 decoder MFT's P010 array:
     * 13 4K slices are one 3840x42120 R16 texture of 323 MB, and the MFT fell
     * back to software (2026-12-14, docs/dxva-d3d12-plan.md §22.3).
     */
    if (sizeBytes > (512ULL * 1024ULL * 1024ULL)) return STATUS_INSUFFICIENT_RESOURCES;

    const SIZE_T aligned = (sizeBytes + (PVR_MMU_PAGE_SIZE - 1u)) & ~static_cast<SIZE_T>(PVR_MMU_PAGE_SIZE - 1u);
    PHYSICAL_ADDRESS low = {}, high = {}, skip = {};
    high.QuadPart = (flags & SUNXI_GPU_BO_FLAG_BELOW_4G) ? 0xFFFFFFFFLL : 0xFFFFFFFFFLL;

    const MEMORY_CACHING_TYPE cache = BoCacheType(flags);

    /*
     * Allocate non-contiguous 4 KiB pages via MmAllocatePagesForMdlEx.
     * PowerVR has a full 3-level 4 KiB MMU, so BOs never need physically
     * contiguous RAM (which fails for 16+ MiB slabs on fragmented desktop RAM).
     * MmAllocatePagesForMdlEx zeroes all pages by default and applies `cache`.
     */
    const bool contiguous = (flags & SUNXI_GPU_BO_FLAG_CONTIGUOUS) != 0u;
    if (contiguous && aligned > kContiguousBoMaxBytes) return STATUS_INSUFFICIENT_RESOURCES;

    PMDL mdl = nullptr;
    ULONG iova = 0u;
    if (below2G) {
        /* The spare list only guarantees 32 bits. A display IOVA cannot
         * be used by a VE master operating in bypass mode either. */
        high.QuadPart = 0x7FFFFFFFLL;
        mdl = AllocPhysicalRun(aligned, high, cache);
    } else if (contiguous) {
        /*
         * One run of pages for the engines without an IOMMU (G2D, video
         * engine, DE352 planes). It stays an MDL of pages like every other
         * BO, so mapping and freeing are the same code; with a zero skip the
         * memory manager must return a single chunk, which the PFN walk
         * below checks instead of trusting. Scattered pages would be wrong,
         * not slow, so what comes after a failure is the allocator that
         * moves pages to make a run (see "Runs" above), not a looser MDL.
         */
        /* An IOMMU engine's BO (zero-copy surfaces): scattered pages first,
         * the physical runs are what the display engine's primaries need. */
        if (InterlockedCompareExchange(&g_ContigViaIommu, 0, 0) != 0 || (flags & SUNXI_GPU_BO_FLAG_IOMMU_OK))
            mdl = IommuScatteredBo(aligned, high, cache, &iova);
        if (!mdl && (flags & SUNXI_GPU_BO_FLAG_BELOW_4G)) mdl = TakeContigSpare(aligned, cache);
        if (!mdl) mdl = AllocPhysicalRun(aligned, high, cache);
        /* Memory too fragmented for one run below 4 GiB: prefer scattered pages
         * behind the IOMMU whenever available. Allocating a physical run above
         * 4 GiB first would prevent 32-bit identity mapping when DE0 later
         * switches to IOMMU translation (e.g. for 33 MiB 4K30 primaries). */
        if (!mdl) mdl = IommuScatteredBo(aligned, high, cache, &iova);
        /* Only fall back above 4 GiB when no IOMMU is available and DE0 is not translating. */
        if (!mdl && !SunxiGpuDisplayTranslating() &&
            (flags & SUNXI_GPU_BO_FLAG_HIGH_OK) && (flags & SUNXI_GPU_BO_FLAG_BELOW_4G)) {
            high.QuadPart = 0xFFFFFFFFFLL;
            mdl = TryPhysicalRun(aligned, high, cache, false);
            if (mdl) SunxiGpuLog("SUNXI_GPU: BoCreate contiguous: %llu bytes as a run above 4 GiB\n",
                                 static_cast<ULONGLONG>(aligned));
        }
    } else {
        /*
         * Any free pages: the GPU maps 4 KiB pages one by one, so a run gains
         * it nothing, and MM_ALLOCATE_PREFER_CONTIGUOUS makes the memory manager
         * move pages in use to form one (a third of the page-search samples of an Edge that
         * draws video frames with WebGL, 1.0.0.737).
         */
        mdl = MmAllocatePagesForMdlEx(
            low, high, skip, aligned, cache, MM_ALLOCATE_FULLY_REQUIRED);
        if (!mdl) {
            mdl = MmAllocatePagesForMdlEx(
                low, high, skip, aligned, cache,
                MM_ALLOCATE_FULLY_REQUIRED | MM_ALLOCATE_TRIM_IF_NECESSARY);
        }
        if (!mdl) {
            mdl = MmAllocatePagesForMdlEx(low, high, skip, aligned, cache, 0);
        }
    }
    if (!mdl || MmGetMdlByteCount(mdl) < aligned) {
        const ULONG gotBytes = mdl ? MmGetMdlByteCount(mdl) : 0u;
        SunxiGpuLog(
            "SUNXI_GPU: BoCreate mdl fail want=%llu got=%u cache=%d flags=0x%x\n",
            static_cast<ULONGLONG>(aligned), gotBytes, static_cast<int>(cache), flags);
        if (mdl) FreeNewBo(mdl, iova, aligned);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    const SIZE_T numPages = aligned / PVR_MMU_PAGE_SIZE;
    const PPFN_NUMBER pfns = MmGetMdlPfnArray(mdl);
    const ULONGLONG maxPhys = iova ? (kIommuPhysLimit - 1u) : static_cast<ULONGLONG>(high.QuadPart);
    for (SIZE_T p = 0; p < numPages; ++p) {
        const ULONGLONG pagePa = static_cast<ULONGLONG>(pfns[p]) << PAGE_SHIFT;
        if (pagePa == 0ULL || pagePa > maxPhys || pagePa >= PVR_MMU_VA_MAX) {
            SunxiGpuLog(
                "SUNXI_GPU: BoCreate pfn_range fail idx=%llu pa=0x%llx max=0x%llx\n",
                static_cast<ULONGLONG>(p), pagePa, maxPhys);
            FreeNewBo(mdl, iova, aligned);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (contiguous && iova == 0u && pfns[p] != pfns[0] + p) {
            SunxiGpuLog(
                "SUNXI_GPU: BoCreate contiguous: %llu bytes came in pieces (page %llu is 0x%llx, page 0 is 0x%llx)\n",
                static_cast<ULONGLONG>(aligned), static_cast<ULONGLONG>(p), pagePa,
                static_cast<ULONGLONG>(pfns[0]) << PAGE_SHIFT);
            FreeNewBo(mdl, iova, aligned);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    PHYSICAL_ADDRESS pa0 = {};
    pa0.QuadPart = static_cast<LONGLONG>(static_cast<ULONGLONG>(pfns[0]) << PAGE_SHIFT);
    if (iova != 0u) {
        pa0.QuadPart = iova;            /* what the engines are given (SunxiGpuBoPinContiguous) */
        SunxiGpuLog("SUNXI_GPU: BoCreate contiguous: %llu bytes as scattered pages at IOVA 0x%08lx\n",
                    static_cast<ULONGLONG>(aligned), iova);
    }
    if (cache == MmCached) {
        FlushNewCachedPages(mdl, aligned);
        static volatile LONG cachedBos = 0;
        const LONG n = InterlockedIncrement(&cachedBos);
        if (n <= 4 || (n & 1023) == 0) {
            SunxiGpuLog("SUNXI_GPU: BoCreate CPU-cached #%ld: %llu bytes\n", n, static_cast<ULONGLONG>(aligned));
        }
    }
    KeMemoryBarrier();

    MemGuard guard(mgr);
    SUNXI_GPU_BO *bo = AllocBoEntryLocked(mgr);
    if (!bo) {
        FreeNewBo(mdl, iova, aligned);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    bo->Flags = flags;
    bo->OwnerPid = PsGetCurrentProcessId();
    bo->SizeBytes = aligned;
    bo->BackingMdl = mdl;
    bo->PhysAddr = pa0;
    bo->Iova = iova;
    bo->IovaPages = iova ? static_cast<ULONG>(aligned / PAGE_SIZE) : 0u;
    *outHandle = bo->Handle;
    if (outPhys) *outPhys = static_cast<ULONGLONG>(pa0.QuadPart);
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuBoDestroy(SUNXI_GPU_MEM_MGR *mgr, ULONG handle)
{
    if (!mgr || !mgr->Initialized || !handle) return STATUS_INVALID_PARAMETER;
    MemGuard guard(mgr);
    SUNXI_GPU_BO *bo = FindBoLocked(mgr, handle);
    if (!bo) return STATUS_NOT_FOUND;
    if (!OwnedByCaller(bo->OwnerPid, "BO", handle)) return STATUS_ACCESS_DENIED;
    if (bo->AccelPins != 0u) {
        /* VidMm takes its pages back with the allocation: no engine may still hold them. */
        if (bo->Foreign) return STATUS_DEVICE_BUSY;
        /*
         * An engine works on its pages, or the display engine is bound to them
         * (ScanoutBindExported, until the allocation goes, which is after its
         * BO). User mode does not ask again: refusing would leak the pages.
         * The handle ends here, the pages with the last pin.
         */
        DropExportsLocked(mgr, static_cast<ULONG>(bo - mgr->Bos));
        UnmapBoUserLocked(bo);
        bo->OwnerPid = nullptr;                 /* nobody can name it any more */
        bo->DestroyPending = true;
        return STATUS_SUCCESS;
    }
    ReleaseBoLocked(mgr, bo);
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuBoExport(SUNXI_GPU_MEM_MGR *mgr, ULONG handle, ULONGLONG token)
{
    if (!mgr || !mgr->Initialized || !handle || !token) return STATUS_INVALID_PARAMETER;
    MemGuard guard(mgr);
    SUNXI_GPU_BO *bo = FindBoLocked(mgr, handle);
    if (!bo || !bo->BackingMdl) return STATUS_NOT_FOUND;
    if (!OwnedByCaller(bo->OwnerPid, "BO", handle)) return STATUS_ACCESS_DENIED;
    if (bo->AliasOf) return STATUS_NOT_SUPPORTED;      /* only the owner of the pages offers them */
    /* The caller must hold the surface it names. */
    if (!SunxiGpuWddmShareAllowed(token, PsGetCurrentProcessId())) return STATUS_ACCESS_DENIED;
    const ULONG index1 = static_cast<ULONG>(bo - mgr->Bos) + 1u;
    SUNXI_GPU_BO_EXPORT *slot = nullptr;
    for (ULONG i = 0; i < SUNXI_GPU_MAX_EXPORTS; ++i) {
        SUNXI_GPU_BO_EXPORT *e = &mgr->Exports[i];
        if (e->BoIndex1 && e->Token == token) {
            slot = e;                                   /* re-export: the surface got new pages */
            break;
        }
        if (!e->BoIndex1 && !slot) slot = e;
    }
    if (!slot) return STATUS_INSUFFICIENT_RESOURCES;
    slot->Token = token;
    slot->BoIndex1 = index1;
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuBoImport(SUNXI_GPU_MEM_MGR *mgr, ULONGLONG token,
                          ULONG *outHandle, ULONGLONG *outSize, ULONG *outFlags)
{
    if (!mgr || !mgr->Initialized || !token || !outHandle) return STATUS_INVALID_PARAMETER;
    if (!SunxiGpuWddmShareAllowed(token, PsGetCurrentProcessId())) return STATUS_ACCESS_DENIED;
    MemGuard guard(mgr);
    SUNXI_GPU_BO *src = nullptr;
    ULONG srcIndex = 0u;
    for (ULONG i = 0; i < SUNXI_GPU_MAX_EXPORTS; ++i) {
        const SUNXI_GPU_BO_EXPORT *e = &mgr->Exports[i];
        if (e->BoIndex1 && e->Token == token) {
            srcIndex = e->BoIndex1 - 1u;
            src = &mgr->Bos[srcIndex];
            break;
        }
    }
    if (!src || !src->InUse || src->Detached || !src->BackingMdl || src->AliasOf) return STATUS_NOT_FOUND;
    SUNXI_GPU_BO *a = AllocBoEntryLocked(mgr);
    if (!a) return STATUS_INSUFFICIENT_RESOURCES;
    a->Flags = src->Flags;
    a->OwnerPid = PsGetCurrentProcessId();
    a->SizeBytes = src->SizeBytes;
    a->BackingMdl = src->BackingMdl;
    a->PhysAddr = src->PhysAddr;
    a->Iova = src->Iova;
    a->IovaPages = src->IovaPages;
    a->AliasOf = srcIndex + 1u;
    src->ShareRefs++;
    *outHandle = a->Handle;
    if (outSize) *outSize = static_cast<ULONGLONG>(src->SizeBytes);
    if (outFlags) *outFlags = src->Flags;
    return STATUS_SUCCESS;
}

VOID SunxiGpuMemGetCounts(SUNXI_GPU_MEM_MGR *mgr, ULONG *outBos, ULONG *outVms, ULONG *outCtxs)
{
    ULONG bos = 0u, vms = 0u, ctxs = 0u;
    if (mgr && mgr->Initialized) {
        MemGuard guard(mgr);
        for (ULONG i = 0; i < mgr->BoEnd; ++i)  if (mgr->Bos[i].InUse)  ++bos;
        for (ULONG i = 0; i < SUNXI_GPU_MAX_VMS; ++i)  if (mgr->Vms[i].InUse)  ++vms;
        for (ULONG i = 0; i < SUNXI_GPU_MAX_CTXS; ++i) if (mgr->Ctxs[i].InUse) ++ctxs;
    }
    if (outBos)  *outBos  = bos;
    if (outVms)  *outVms  = vms;
    if (outCtxs) *outCtxs = ctxs;
}

/* PASSIVE_LEVEL, now and then: contiguous spares that nobody took go back. Returns the bytes freed. */
ULONGLONG SunxiGpuMemTrimSpares()
{
    return TrimContigSpares(false);
}

/*
 * Testing only: with `force`, every new contiguous BO comes from the
 * allocator that moves pages (see "Runs"), which otherwise is only asked
 * once the memory is fragmented.
 */
VOID SunxiGpuMemDebugForceRuns(bool force)
{
    InterlockedExchange(&g_ContigForceRuns, force ? 1 : 0);
}

VOID SunxiGpuMemDebugContigViaIommu(bool force)
{
    InterlockedExchange(&g_ContigViaIommu, force ? 1 : 0);
}

ULONG SunxiGpuMemReapDeadPids(SUNXI_GPU_MEM_MGR *mgr)
{
    if (!mgr || !mgr->Initialized) return 0u;
    ULONG reaped = 0u;
    MemGuard guard(mgr);

    for (ULONG i = 0; i < SUNXI_GPU_MAX_CTXS; ++i) {
        if (mgr->Ctxs[i].InUse && IsPidDead(mgr->Ctxs[i].OwnerPid)) {
            RtlZeroMemory(&mgr->Ctxs[i], sizeof(mgr->Ctxs[i]));
            ++reaped;
        }
    }
    for (ULONG i = 0; i < SUNXI_GPU_MAX_VMS; ++i) {
        if (mgr->Vms[i].InUse && IsPidDead(mgr->Vms[i].OwnerPid)) {
            VmMmuDestroyLocked(&mgr->Vms[i]);
            RtlZeroMemory(&mgr->Vms[i], sizeof(mgr->Vms[i]));
            ++reaped;
        }
    }
    for (ULONG i = 0; i < mgr->BoEnd; ++i) {
        /* A pinned BO waits: handles are not per process, another one may be running an engine on it. */
        if (mgr->Bos[i].InUse && mgr->Bos[i].AccelPins == 0u && IsPidDead(mgr->Bos[i].OwnerPid)) {
            ReleaseBoLocked(mgr, &mgr->Bos[i]);
            ++reaped;
        }
    }
    return reaped;
}

/* KD summary of live BOs per owning process (largest first, top 12). */
VOID SunxiGpuMemLogUsage(SUNXI_GPU_MEM_MGR *mgr, const char *why)
{
    if (!mgr || !mgr->Initialized) return;
    /* By size: up to 64 KiB, 1 MiB, 4 MiB, 16 MiB, and above; and the four largest BOs. */
    constexpr ULONG kClasses = 5u;
    static const SIZE_T classMax[kClasses - 1u] = { 64u << 10, 1u << 20, 4u << 20, 16u << 20 };
    struct PidUse {
        HANDLE Pid; ULONG Count; ULONGLONG Bytes;
        ULONG ClassCount[kClasses]; ULONGLONG ClassBytes[kClasses]; SIZE_T Largest[4];
    };
    /* From the pool, zeroed: 64 of these are too much for a kernel stack. */
    constexpr ULONG kMaxUse = 64u;
    auto *use = static_cast<PidUse *>(ExAllocatePool2(POOL_FLAG_NON_PAGED, kMaxUse * sizeof(PidUse), kGpuPoolTag));
    if (!use) return;
    ULONG nUse = 0u, total = 0u;
    ULONGLONG totalBytes = 0u;
    {
        MemGuard guard(mgr);
        for (ULONG i = 0; i < mgr->BoEnd; ++i) {
            const SUNXI_GPU_BO &bo = mgr->Bos[i];
            if (!bo.InUse) continue;
            ++total;
            totalBytes += bo.SizeBytes;
            ULONG k = 0u;
            while (k < nUse && use[k].Pid != bo.OwnerPid) ++k;
            if (k == nUse) {
                if (nUse == kMaxUse) continue;
                use[nUse++].Pid = bo.OwnerPid;
            }
            ++use[k].Count;
            use[k].Bytes += bo.SizeBytes;
            ULONG c = 0u;
            while (c < kClasses - 1u && bo.SizeBytes > classMax[c]) ++c;
            ++use[k].ClassCount[c];
            use[k].ClassBytes[c] += bo.SizeBytes;
            SIZE_T carry = bo.SizeBytes;
            for (ULONG l = 0u; l < ARRAYSIZE(use[k].Largest); ++l) {
                if (carry > use[k].Largest[l]) {
                    const SIZE_T t = use[k].Largest[l];
                    use[k].Largest[l] = carry;
                    carry = t;
                }
            }
        }
    }
    SunxiGpuLog(
        "SUNXI_GPU: BO usage (%s): %lu BOs %llu MiB in %lu processes\n",
        why ? why : "", total, totalBytes >> 20, nUse);
    for (ULONG n = 0; n < 12u && n < nUse; ++n) {
        ULONG best = n;
        for (ULONG k = n + 1u; k < nUse; ++k) if (use[k].Bytes > use[best].Bytes) best = k;
        const PidUse t = use[n]; use[n] = use[best]; use[best] = t;
        SunxiGpuLog(
            "SUNXI_GPU:   pid %lu: %lu BOs %llu MiB%s\n",
            static_cast<ULONG>(reinterpret_cast<ULONG_PTR>(use[n].Pid)), use[n].Count,
            use[n].Bytes >> 20, IsPidDead(use[n].Pid) ? " (dead)" : "");
        SunxiGpuLog(
            "SUNXI_GPU:     by size, BOs/KiB: <=64K %lu/%llu, <=1M %lu/%llu, <=4M %lu/%llu, <=16M %lu/%llu, "
            "larger %lu/%llu; largest KiB: %llu %llu %llu %llu\n",
            use[n].ClassCount[0], use[n].ClassBytes[0] >> 10, use[n].ClassCount[1], use[n].ClassBytes[1] >> 10,
            use[n].ClassCount[2], use[n].ClassBytes[2] >> 10, use[n].ClassCount[3], use[n].ClassBytes[3] >> 10,
            use[n].ClassCount[4], use[n].ClassBytes[4] >> 10,
            static_cast<ULONGLONG>(use[n].Largest[0]) >> 10, static_cast<ULONGLONG>(use[n].Largest[1]) >> 10,
            static_cast<ULONGLONG>(use[n].Largest[2]) >> 10, static_cast<ULONGLONG>(use[n].Largest[3]) >> 10);
    }
    ExFreePoolWithTag(use, kGpuPoolTag);
}
