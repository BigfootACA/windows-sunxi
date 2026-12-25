/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "gpu_bo.hxx"
#include "sunxi_gpu_uapi.h"
#include "gpu_log.hxx"
#include <initguid.h>
#include "gpu_bo_internal.hxx"

namespace sunxi_gpu_bo {

/*
 * The IOMMU (sunxi_iommu), for SUNXI_GPU_BO_FLAG_CONTIGUOUS BOs that cannot
 * be had in one piece: their pages are then scattered and mapped at an
 * IOVA, which the video engine and G2D (both translating when the IOMMU is
 * up) take like a physical address. The display engine does not translate:
 * scan-out refuses such a BO and the frame is copied instead. Looked up
 * once, at the first failed contiguous allocation; the interface stays
 * referenced until the driver unloads.
 */
SUNXI_IOMMU_INTERFACE g_Iommu;
PFILE_OBJECT g_IommuFile;
volatile LONG g_IommuState;      /* 0 not looked up, 1 looking, 2 done */
volatile LONG g_ContigViaIommu;

/*
 * Engine IOVA cache (SunxiGpuBoPinEngine): BOs the video engine works on
 * through the IOMMU (D3D11 NV12 textures and the decoder's own buffers,
 * scattered pages), each mapped whole once and kept, so a stream's slices
 * cost no page-table writes after its first pictures.
 *
 * The IOVA window (SUNXI_IOMMU_IOVA_BASE .. LIMIT, 1023 MiB) is one for
 * every user: the G2D's per-allocation mappings (SunxiGpuIommuMapPages),
 * scattered CONTIGUOUS BOs (IommuScatteredBo) and the display engine's
 * primaries. The cache keeps itself under kEngIovaBudgetPages (a 4K stream:
 * an 18-slice NV12 texture array of 224 MiB, motion data and work memory
 * besides) by unmapping its least recently used entries before it maps
 * more, and gives up entries whenever a mapping (its own or another user's)
 * finds no room. An entry whose BO is pinned (AccelPins: a slice running on
 * it) is never taken. Entries go with their BO's pages in any case
 * (FreeBoBackingLocked, ReleaseBoLocked). All under the memory manager's lock.
 */
static const ULONG kEngIovaBudgetPages = (512u << 20) >> PAGE_SHIFT;
ULONG g_EngIovaPages;                           /* mapped by the cache now */
static ULONGLONG g_EngIovaClock;
SUNXI_GPU_MEM_MGR *volatile g_EngIovaMgr;       /* for the other users of the window (reclaim) */
static volatile LONG g_EngIovaLog;

/* The page revoked foreign mappings point at (one zeroed page, kept until unload). */
PMDL g_ForeignDummy;

/*
 * Finds the IOMMU driver once. At boot this driver may ask before the IOMMU
 * device has started: a miss is tried again, once a second at most, for the
 * first kIommuLookupTries misses, and only then taken as "none".
 */
static const LONG kIommuLookupTries = 120;

static void IommuLookup()
{
    static volatile LONG misses;
    static volatile LONG64 nextTry;
    if (InterlockedCompareExchange(&g_IommuState, 2, 2) == 2) return;
    if (static_cast<LONG64>(KeQueryInterruptTime()) < ReadAcquire64(&nextTry)) return;
    if (InterlockedCompareExchange(&g_IommuState, 1, 0) != 0) return;
    PWSTR list = nullptr;
    NTSTATUS st = IoGetDeviceInterfaces(&GUID_SUNXI_IOMMU_INTERFACE, nullptr, 0, &list);
    if (NT_SUCCESS(st) && list && list[0]) {
        UNICODE_STRING name;
        RtlInitUnicodeString(&name, list);
        PFILE_OBJECT file = nullptr;
        PDEVICE_OBJECT dev = nullptr;
        st = IoGetDeviceObjectPointer(&name, FILE_READ_DATA, &file, &dev);
        if (NT_SUCCESS(st)) {
            PDEVICE_OBJECT top = IoGetAttachedDeviceReference(dev);
            KEVENT done;
            IO_STATUS_BLOCK iosb = {};
            KeInitializeEvent(&done, NotificationEvent, FALSE);
            SUNXI_IOMMU_INTERFACE iface = {};
            PIRP irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, top, nullptr, 0, nullptr, &done, &iosb);
            st = STATUS_INSUFFICIENT_RESOURCES;
            if (irp) {
                irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
                PIO_STACK_LOCATION sl = IoGetNextIrpStackLocation(irp);
                sl->MinorFunction = IRP_MN_QUERY_INTERFACE;
                sl->Parameters.QueryInterface.InterfaceType = &GUID_SUNXI_IOMMU_INTERFACE;
                sl->Parameters.QueryInterface.Size = sizeof(iface);
                sl->Parameters.QueryInterface.Version = SUNXI_IOMMU_INTERFACE_VERSION;
                sl->Parameters.QueryInterface.Interface = reinterpret_cast<PINTERFACE>(&iface);
                st = IoCallDriver(top, irp);
                if (st == STATUS_PENDING) {
                    KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, nullptr);
                    st = iosb.Status;
                }
            }
            ObDereferenceObject(top);
            if (NT_SUCCESS(st) && iface.MapPages && iface.Unmap) {
                g_Iommu = iface;
                g_IommuFile = file;
                /*
                 * An earlier load of this driver may have left the display
                 * engine translating (up to 1.0.0.671 a device restart did):
                 * this image starts with physical scan-out addresses, which
                 * would then all fault. Start from bypass.
                 */
                if (iface.SetTranslation) {
                    const NTSTATUS bst = iface.SetTranslation(iface.Header.Context, SUNXI_IOMMU_MASTER_DE0, FALSE);
                    if (!NT_SUCCESS(bst)) {
                        SunxiGpuLog("SUNXI_GPU: display engine bypass at start refused (0x%08lx)\n",
                                    static_cast<ULONG>(bst));
                    }
                }
            } else {
                ObDereferenceObject(file);
            }
        }
    }
    if (list) ExFreePool(list);
    const bool found = g_Iommu.MapPages != nullptr;
    const LONG miss = found ? 0 : InterlockedIncrement(&misses);
    const bool done = found || miss >= kIommuLookupTries;
    if (done || miss == 1) {
        SunxiGpuLog("SUNXI_GPU: IOMMU lookup: %s (0x%08lx, %ld misses)\n",
                    found ? "found" : (done ? "none" : "not there yet"), static_cast<ULONG>(st),
                    found ? ReadAcquire(&misses) : miss);
    }
    if (!done) WriteRelease64(&nextTry, static_cast<LONG64>(KeQueryInterruptTime()) + 10000000LL);
    InterlockedExchange(&g_IommuState, done ? 2 : 0);
}

static bool IommuReaches(const PFN_NUMBER *pfns, ULONG pages)
{
    for (ULONG i = 0u; i < pages; ++i) {
        if ((static_cast<ULONGLONG>(pfns[i]) << PAGE_SHIFT) >= kIommuPhysLimit) return false;
    }
    return true;
}

/* Memory manager lock held. Unmaps the least recently used entry nobody pins; false if there is none. */
static bool EngIovaEvictOneLocked(SUNXI_GPU_MEM_MGR *mgr)
{
    SUNXI_GPU_BO *victim = nullptr;
    for (ULONG i = 0; i < SUNXI_GPU_MAX_BOS; ++i) {
        SUNXI_GPU_BO *bo = &mgr->Bos[i];
        if (!bo->InUse || bo->EngIovaPages == 0u || bo->AccelPins != 0u) continue;
        if (!victim || bo->EngIovaUse < victim->EngIovaUse) victim = bo;
    }
    if (!victim) return false;
    if (InterlockedIncrement(&g_EngIovaLog) <= 32) {
        SunxiGpuLog("SUNXI_GPU: engine IOVA cache: BO %lu (%lu KiB at 0x%08lx) unmapped for room, %lu KiB left mapped\n",
                    victim->Handle, victim->EngIovaPages * (PAGE_SIZE / 1024u), victim->EngIova,
                    (g_EngIovaPages - victim->EngIovaPages) * (PAGE_SIZE / 1024u));
    }
    EngIovaDrop(victim);
    return true;
}

/*
 * For the other users of the window, after a mapping found no room: one
 * entry of the cache less, if the memory manager's lock can be had at once
 * (they may hold locks of their own; waiting here could deadlock).
 */
static bool EngIovaReclaimOne()
{
    SUNXI_GPU_MEM_MGR *mgr = g_EngIovaMgr;
    if (!mgr) return false;
    LARGE_INTEGER now = {};
    if (KeWaitForSingleObject(&mgr->Lock, Executive, KernelMode, FALSE, &now) != STATUS_SUCCESS) return false;
    const bool freed = mgr->Initialized && EngIovaEvictOneLocked(mgr);
    KeReleaseMutex(&mgr->Lock, FALSE);
    return freed;
}

/* Scattered pages for a CONTIGUOUS BO, mapped at an IOVA; nullptr when there is no usable IOMMU. */
PMDL IommuScatteredBo(SIZE_T bytes, PHYSICAL_ADDRESS high, MEMORY_CACHING_TYPE cache, ULONG *iova)
{
    *iova = 0u;
    IommuLookup();
    if (InterlockedCompareExchange(&g_IommuState, 2, 2) != 2 || !g_Iommu.MapPages) return nullptr;
    PHYSICAL_ADDRESS low = {}, skip = {};
    /* The IOMMU translates any 34-bit physical page into a 32-bit IOVA (< 1 GiB),
     * so scattered pages need not be restricted to < 4 GiB even when BELOW_4G is set. */
    high.QuadPart = static_cast<LONGLONG>(kIommuPhysLimit - 1u);
    PMDL mdl = MmAllocatePagesForMdlEx(low, high, skip, bytes, cache, MM_ALLOCATE_FULLY_REQUIRED);
    if (!mdl) {
        mdl = MmAllocatePagesForMdlEx(low, high, skip, bytes, cache,
                                      MM_ALLOCATE_FULLY_REQUIRED | MM_ALLOCATE_TRIM_IF_NECESSARY);
    }
    if (!mdl) {
        SunxiGpuLog("SUNXI_GPU: IommuScatteredBo(%llu): MmAllocatePagesForMdlEx failed\n",
                    static_cast<ULONGLONG>(bytes));
        return nullptr;
    }
    NTSTATUS mst = STATUS_INSUFFICIENT_RESOURCES;
    if (MmGetMdlByteCount(mdl) >= bytes) {
        for (;;) {
            mst = g_Iommu.MapPages(g_Iommu.Header.Context, MmGetMdlPfnArray(mdl), static_cast<ULONG>(bytes / PAGE_SIZE),
                                   SUNXI_IOMMU_READ | SUNXI_IOMMU_WRITE, iova);
            if (mst != STATUS_INSUFFICIENT_RESOURCES || !EngIovaReclaimOne()) break;
        }
    }
    if (!NT_SUCCESS(mst)) {
        SunxiGpuLog("SUNXI_GPU: IommuScatteredBo(%llu): MapPages failed 0x%08lx (mdlBytes=%lu)\n",
                    static_cast<ULONGLONG>(bytes), static_cast<ULONG>(mst), MmGetMdlByteCount(mdl));
        MmFreePagesFromMdl(mdl);
        ExFreePool(mdl);
        *iova = 0u;
        return nullptr;
    }
    return mdl;
}

/*
 * Display engine scan-out through the IOMMU (1.0.0.216). A primary the
 * memory manager could only give as scattered pages (no 8 MiB run free) used
 * to be copied by the CPU at every flip (~55 ms at DIRQL for 1080p). With the
 * display engine's master (DE0) translating, the BO's IOVA is scanned out
 * as is. Physical addresses the engine still reads (carve-out, BOs in runs
 * below 4 GiB) are mapped at themselves first. PASSIVE_LEVEL.
 */
static volatile LONG g_DeTranslating;

static ULONGLONG ForeignDummyPhys()
{
    if (!g_ForeignDummy) {
        PHYSICAL_ADDRESS low = {}, high = {}, skip = {};
        high.QuadPart = -1LL;
        PMDL mdl = MmAllocatePagesForMdlEx(low, high, skip, PAGE_SIZE, MmCached, MM_ALLOCATE_FULLY_REQUIRED);
        if (!mdl) return 0u;
        if (MmGetMdlByteCount(mdl) < PAGE_SIZE) {
            MmFreePagesFromMdl(mdl);
            ExFreePool(mdl);
            return 0u;
        }
        PVOID va = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority | MdlMappingNoExecute);
        if (va) {
            RtlZeroMemory(va, PAGE_SIZE);
            KeInvalidateRangeAllCaches(va, PAGE_SIZE);
        }
        g_ForeignDummy = mdl;
    }
    return static_cast<ULONGLONG>(MmGetMdlPfnArray(g_ForeignDummy)[0]) << PAGE_SHIFT;
}

/* Mem lock held. The foreign source offered under token, or null. */
static SUNXI_GPU_BO *FindForeignLocked(SUNXI_GPU_MEM_MGR *mgr, ULONGLONG token, ULONG *outExport)
{
    for (ULONG i = 0; i < SUNXI_GPU_MAX_EXPORTS; ++i) {
        const SUNXI_GPU_BO_EXPORT *e = &mgr->Exports[i];
        if (!e->BoIndex1 || e->Token != token) continue;
        SUNXI_GPU_BO *src = &mgr->Bos[e->BoIndex1 - 1u];
        if (!src->InUse || !src->Foreign) return nullptr;
        if (outExport) *outExport = i;
        return src;
    }
    return nullptr;
}

/* Mem lock held: the source and every alias mapping onto the dummy page, the offer withdrawn. */
static ULONG RevokeForeignLocked(SUNXI_GPU_MEM_MGR *mgr, SUNXI_GPU_BO *src, ULONG exportIndex)
{
    const ULONGLONG dummy = ForeignDummyPhys();
    RtlZeroMemory(&mgr->Exports[exportIndex], sizeof(mgr->Exports[exportIndex]));
    const ULONG srcIndex1 = static_cast<ULONG>(src - mgr->Bos) + 1u;
    ULONG changed = 0u;
    if (src->BackingMdl && dummy) {
        const SIZE_T pages = src->SizeBytes >> PAGE_SHIFT;
        PPFN_NUMBER pfns = MmGetMdlPfnArray(src->BackingMdl);
        for (SIZE_T i = 0; i < pages; ++i) pfns[i] = static_cast<PFN_NUMBER>(dummy >> PAGE_SHIFT);
    }
    for (ULONG i = 0; i < SUNXI_GPU_MAX_BOS; ++i) {
        SUNXI_GPU_BO *b = &mgr->Bos[i];
        if (!b->InUse || b->AliasOf != srcIndex1 || !b->MapVm) continue;
        SUNXI_GPU_VM *vm = FindVmLocked(mgr, b->MapVm);
        if (vm) {
            const ULONGLONG pages = b->MapBytes / PVR_MMU_PAGE_SIZE;
            bool ok = dummy != 0u;
            for (ULONGLONG p = 0; ok && p < pages; ++p)
                ok = PvrMmuMapPage(&vm->Mmu, b->MapVa + p * PVR_MMU_PAGE_SIZE, dummy, b->MapFlags);
            /* No dummy page: no mapping at all (a fault rather than a write into freed pages). */
            if (!ok) PvrMmuUnmapRange(&vm->Mmu, b->MapVa, static_cast<uint32_t>(pages));
            ++changed;
        }
        b->MapVm = 0u;
    }
    if (src->ShareRefs == 0u) {
        FreeBoBackingLocked(src);
        RtlZeroMemory(src, sizeof(*src));
    } else {
        src->Detached = true;    /* the last alias frees it (ReleaseBoLocked) */
    }
    return changed;
}

} // namespace sunxi_gpu_bo

using namespace sunxi_gpu_bo;

NTSTATUS SunxiGpuIommuMapIdentity(ULONGLONG phys, ULONGLONG bytes)
{
    IommuLookup();
    if (InterlockedCompareExchange(&g_IommuState, 2, 2) != 2 || !g_Iommu.MapIdentity) return STATUS_NOT_SUPPORTED;
    return g_Iommu.MapIdentity(g_Iommu.Header.Context, phys, bytes);
}

NTSTATUS SunxiGpuIommuDisplayTranslate(const ULONGLONG (*ranges)[2], ULONG count)
{
    if (InterlockedCompareExchange(&g_DeTranslating, 0, 0)) return STATUS_SUCCESS;
    IommuLookup();
    if (InterlockedCompareExchange(&g_IommuState, 2, 2) != 2 || !g_Iommu.MapIdentity || !g_Iommu.SetTranslation)
        return STATUS_NOT_SUPPORTED;
    for (ULONG i = 0; i < count; ++i) {
        if (!ranges[i][1]) continue;
        const NTSTATUS st = g_Iommu.MapIdentity(g_Iommu.Header.Context, ranges[i][0], ranges[i][1]);
        if (!NT_SUCCESS(st)) {
            SunxiGpuLog("SUNXI_GPU: display translation: 0x%llx (+%llu) cannot be mapped at itself: 0x%08lx\n",
                        ranges[i][0], ranges[i][1], static_cast<ULONG>(st));
            return st;
        }
    }
    const NTSTATUS st = g_Iommu.SetTranslation(g_Iommu.Header.Context, SUNXI_IOMMU_MASTER_DE0, TRUE);
    if (NT_SUCCESS(st)) InterlockedExchange(&g_DeTranslating, 1);
    SunxiGpuLog("SUNXI_GPU: display engine scan-out through the IOMMU: %s (0x%08lx)\n",
                NT_SUCCESS(st) ? "on" : "refused", static_cast<ULONG>(st));
    return st;
}

/* Driver unload: the next image assumes bypass (g_DeTranslating starts at 0). */
VOID SunxiGpuIommuDisplayRelease()
{
    if (!InterlockedExchange(&g_DeTranslating, 0) || !g_Iommu.SetTranslation) return;
    const NTSTATUS st = g_Iommu.SetTranslation(g_Iommu.Header.Context, SUNXI_IOMMU_MASTER_DE0, FALSE);
    SunxiGpuLog("SUNXI_GPU: display engine scan-out through the IOMMU: off (0x%08lx)\n", static_cast<ULONG>(st));
}

bool SunxiGpuDisplayTranslating()
{
    return InterlockedCompareExchange(&g_DeTranslating, 0, 0) != 0;
}

/*
 * The foreign pages under token are now these (DXGKRNL mapped the allocation
 * at new pages): every alias's GPU mapping goes to them, so importers (DWM
 * sampling a GDI surface) keep seeing the surface. Same size only. Returns
 * the number of mappings changed, or MAXULONG when there is no such export
 * or the size differs (the caller revokes instead).
 */
ULONG SunxiGpuBoRetargetForeign(SUNXI_GPU_MEM_MGR *mgr, ULONGLONG token, const PFN_NUMBER *pfns, ULONG pages)
{
    /* pfns == nullptr: park every page on the dummy page (the allocation is unmapped
     * for now; a later retarget brings it back). */
    if (!mgr || !mgr->Initialized || !token) return MAXULONG;
    const ULONGLONG dummy = pfns ? 0u : ForeignDummyPhys();
    if (!pfns && !dummy) return MAXULONG;
    MemGuard guard(mgr);
    ULONG exportIndex = 0u;
    SUNXI_GPU_BO *src = FindForeignLocked(mgr, token, &exportIndex);
    if (!src || !src->BackingMdl) return MAXULONG;
    if (!pfns) pages = static_cast<ULONG>(src->SizeBytes >> PAGE_SHIFT);
    if (!pages || (static_cast<SIZE_T>(pages) << PAGE_SHIFT) != src->SizeBytes) return MAXULONG;
    PPFN_NUMBER own = MmGetMdlPfnArray(src->BackingMdl);
    for (ULONG i = 0; i < pages; ++i) own[i] = pfns ? pfns[i] : static_cast<PFN_NUMBER>(dummy >> PAGE_SHIFT);
    pfns = own;
    src->PhysAddr.QuadPart = static_cast<LONGLONG>(pfns[0]) << PAGE_SHIFT;
    const ULONG srcIndex1 = static_cast<ULONG>(src - mgr->Bos) + 1u;
    ULONG changed = 0u;
    for (ULONG i = 0; i < SUNXI_GPU_MAX_BOS; ++i) {
        SUNXI_GPU_BO *b = &mgr->Bos[i];
        if (!b->InUse || b->AliasOf != srcIndex1 || !b->MapVm) continue;
        SUNXI_GPU_VM *vm = FindVmLocked(mgr, b->MapVm);
        if (!vm) continue;
        const ULONGLONG mmuPages = min(b->MapBytes / PVR_MMU_PAGE_SIZE, static_cast<ULONGLONG>(pages));
        bool ok = true;
        for (ULONGLONG p = 0; ok && p < mmuPages; ++p)
            ok = PvrMmuMapPage(&vm->Mmu, b->MapVa + p * PVR_MMU_PAGE_SIZE,
                               static_cast<ULONGLONG>(pfns[p]) << PAGE_SHIFT, b->MapFlags);
        if (!ok) {
            PvrMmuUnmapRange(&vm->Mmu, b->MapVa, static_cast<uint32_t>(b->MapBytes / PVR_MMU_PAGE_SIZE));
            b->MapVm = 0u;
        }
        ++changed;
    }
    return changed;
}

NTSTATUS SunxiGpuBoExportForeign(SUNXI_GPU_MEM_MGR *mgr, const PFN_NUMBER *pfns, ULONG pages, ULONGLONG token)
{
    if (!mgr || !mgr->Initialized || !pfns || !pages || pages > 0x10000u || !token) return STATUS_INVALID_PARAMETER;
    const SIZE_T bytes = static_cast<SIZE_T>(pages) << PAGE_SHIFT;
    const SIZE_T mdlBytes = MmSizeOfMdl(nullptr, bytes);
    PMDL mdl = static_cast<PMDL>(ExAllocatePool2(POOL_FLAG_NON_PAGED, mdlBytes, 'fgxS'));
    if (!mdl) return STATUS_INSUFFICIENT_RESOURCES;
    MmInitializeMdl(mdl, nullptr, bytes);
    RtlCopyMemory(MmGetMdlPfnArray(mdl), pfns, static_cast<SIZE_T>(pages) * sizeof(PFN_NUMBER));
    MemGuard guard(mgr);
    ULONG exportIndex = 0u;
    if (SUNXI_GPU_BO *old = FindForeignLocked(mgr, token, &exportIndex)) (void)RevokeForeignLocked(mgr, old, exportIndex);
    SUNXI_GPU_BO *bo = nullptr;
    for (ULONG i = 0; i < SUNXI_GPU_MAX_BOS && !bo; ++i) {
        if (!mgr->Bos[i].InUse) bo = &mgr->Bos[i];
    }
    SUNXI_GPU_BO_EXPORT *slot = nullptr;
    for (ULONG i = 0; i < SUNXI_GPU_MAX_EXPORTS && !slot; ++i) {
        if (!mgr->Exports[i].BoIndex1) slot = &mgr->Exports[i];
    }
    if (!bo || !slot) {
        ExFreePool(mdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(bo, sizeof(*bo));
    bo->InUse = true;
    bo->Handle = mgr->NextHandle++;
    bo->Flags = SUNXI_GPU_BO_FLAG_UNCACHED;   /* another agent (the OS, with the CPU) reads it */
    bo->SizeBytes = bytes;
    bo->BackingMdl = mdl;
    bo->PhysAddr.QuadPart = static_cast<LONGLONG>(pfns[0]) << PAGE_SHIFT;
    bo->Foreign = true;
    slot->Token = token;
    slot->BoIndex1 = static_cast<ULONG>(bo - mgr->Bos) + 1u;
    return STATUS_SUCCESS;
}

ULONG SunxiGpuBoRevokeForeign(SUNXI_GPU_MEM_MGR *mgr, ULONGLONG token)
{
    if (!mgr || !mgr->Initialized || !token) return 0u;
    MemGuard guard(mgr);
    ULONG exportIndex = 0u;
    SUNXI_GPU_BO *src = FindForeignLocked(mgr, token, &exportIndex);
    return src ? RevokeForeignLocked(mgr, src, exportIndex) : 0u;
}

NTSTATUS SunxiGpuBoCreateFromVidMm(
    SUNXI_GPU_MEM_MGR *mgr,
    const PFN_NUMBER *pfns,
    ULONG pages,
    ULONG flags,
    ULONGLONG vidMmToken,
    ULONG *outHandle,
    ULONGLONG *outPhys)
{
    if (!mgr || !mgr->Initialized || !pfns || !pages || pages > 0x4000u || !vidMmToken || !outHandle) {
        return STATUS_INVALID_PARAMETER;
    }
    const SIZE_T bytes = static_cast<SIZE_T>(pages) << PAGE_SHIFT;
    const SIZE_T mdlBytes = MmSizeOfMdl(nullptr, bytes);
    PMDL mdl = static_cast<PMDL>(ExAllocatePool2(POOL_FLAG_NON_PAGED, mdlBytes, 'vmxS'));
    if (!mdl) return STATUS_INSUFFICIENT_RESOURCES;
    MmInitializeMdl(mdl, nullptr, bytes);
    RtlCopyMemory(MmGetMdlPfnArray(mdl), pfns, static_cast<SIZE_T>(pages) * sizeof(PFN_NUMBER));

    MemGuard guard(mgr);
    SUNXI_GPU_BO *bo = nullptr;
    for (ULONG i = 0; i < SUNXI_GPU_MAX_BOS && !bo; ++i) {
        if (!mgr->Bos[i].InUse) bo = &mgr->Bos[i];
    }
    if (!bo) {
        ExFreePool(mdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(bo, sizeof(*bo));
    bo->InUse = true;
    bo->Handle = mgr->NextHandle++;
    bo->Flags = flags & ~SUNXI_GPU_BO_FLAG_VIDMM_TOKEN;
    bo->OwnerPid = PsGetCurrentProcessId();
    bo->SizeBytes = bytes;
    bo->BackingMdl = mdl;
    bo->PhysAddr.QuadPart = static_cast<LONGLONG>(pfns[0]) << PAGE_SHIFT;
    bo->Foreign = true;
    bo->VidMmToken = vidMmToken;
    *outHandle = bo->Handle;
    if (outPhys) *outPhys = static_cast<ULONGLONG>(bo->PhysAddr.QuadPart);
    return STATUS_SUCCESS;
}

ULONG SunxiGpuBoRetargetVidMm(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONG handle,
    const PFN_NUMBER *pfns,
    ULONG pages)
{
    if (!mgr || !mgr->Initialized || !handle) return 0u;
    const ULONGLONG dummy = pfns ? 0u : ForeignDummyPhys();
    MemGuard guard(mgr);
    SUNXI_GPU_BO *src = FindBoLocked(mgr, handle);
    if (!src || !src->Foreign || !src->BackingMdl) return 0u;
    const ULONG totalPages = static_cast<ULONG>(src->SizeBytes >> PAGE_SHIFT);
    if (!pfns) pages = totalPages;
    if (!pages || pages != totalPages) return 0u;
    PPFN_NUMBER own = MmGetMdlPfnArray(src->BackingMdl);
    for (ULONG i = 0; i < pages; ++i) {
        own[i] = pfns ? pfns[i] : static_cast<PFN_NUMBER>(dummy >> PAGE_SHIFT);
    }
    src->PhysAddr.QuadPart = static_cast<LONGLONG>(own[0]) << PAGE_SHIFT;
    const ULONG srcIndex1 = static_cast<ULONG>(src - mgr->Bos) + 1u;
    ULONG changed = 0u;
    auto retargetOne = [&](SUNXI_GPU_BO *b) {
        if (!b->InUse || !b->MapVm) return;
        SUNXI_GPU_VM *vm = FindVmLocked(mgr, b->MapVm);
        if (!vm) { b->MapVm = 0u; return; }
        const ULONGLONG startPg = b->MapBoOffset / PVR_MMU_PAGE_SIZE;
        const ULONGLONG mmuPages = (startPg < pages)
            ? min(b->MapBytes / PVR_MMU_PAGE_SIZE, static_cast<ULONGLONG>(pages) - startPg)
            : 0ULL;
        bool ok = (pfns != nullptr || dummy != 0u);
        for (ULONGLONG p = 0; ok && p < mmuPages; ++p) {
            const ULONGLONG pa = pfns ? (static_cast<ULONGLONG>(own[startPg + p]) << PAGE_SHIFT) : dummy;
            ok = PvrMmuMapPage(&vm->Mmu, b->MapVa + p * PVR_MMU_PAGE_SIZE, pa, b->MapFlags);
        }
        if (!ok) {
            PvrMmuUnmapRange(&vm->Mmu, b->MapVa, static_cast<uint32_t>(b->MapBytes / PVR_MMU_PAGE_SIZE));
            b->MapVm = 0u;
        }
        ++changed;
    };
    retargetOne(src);
    for (ULONG i = 0; i < SUNXI_GPU_MAX_BOS; ++i) {
        SUNXI_GPU_BO *b = &mgr->Bos[i];
        if (b->InUse && b->AliasOf == srcIndex1) retargetOne(b);
    }
    return changed;
}

ULONGLONG SunxiGpuBoPeekVidMmToken(SUNXI_GPU_MEM_MGR *mgr, ULONG handle)
{
    if (!mgr || !mgr->Initialized || !handle) return 0ULL;
    MemGuard guard(mgr);
    SUNXI_GPU_BO *bo = FindBoLocked(mgr, handle);
    if (!bo || !bo->Foreign || !bo->VidMmToken) return 0ULL;
    if (bo->OwnerPid != PsGetCurrentProcessId()) return 0ULL;
    return bo->VidMmToken;
}

/*
 * Pages that are no BO (a DXGKRNL aperture allocation) at an IOVA, for one
 * engine job (the G2D translates; see sunxi_iommu_interface.h). STATUS_NOT_SUPPORTED
 * without a usable IOMMU. PASSIVE_LEVEL; SunxiGpuIommuUnmapPages undoes it.
 */
NTSTATUS SunxiGpuIommuMapPages(const PFN_NUMBER *pfns, ULONG pages, ULONG *outIova)
{
    if (!pfns || !pages || !outIova) return STATUS_INVALID_PARAMETER;
    *outIova = 0u;
    IommuLookup();
    if (InterlockedCompareExchange(&g_IommuState, 2, 2) != 2 || !g_Iommu.MapPages) return STATUS_NOT_SUPPORTED;
    if (!IommuReaches(pfns, pages)) return STATUS_NOT_SUPPORTED;
    for (;;) {
        /* No room: the engine IOVA cache gives up entries (when its lock is free at once). */
        const NTSTATUS st =
            g_Iommu.MapPages(g_Iommu.Header.Context, pfns, pages, SUNXI_IOMMU_READ | SUNXI_IOMMU_WRITE, outIova);
        if (st != STATUS_INSUFFICIENT_RESOURCES || !EngIovaReclaimOne()) return st;
    }
}

bool SunxiGpuIommuAvailable()
{
    IommuLookup();
    return InterlockedCompareExchange(&g_IommuState, 2, 2) == 2 && g_Iommu.MapPages && g_Iommu.Unmap;
}

NTSTATUS SunxiGpuBoPinEngine(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONG handle,
    ULONGLONG *outAddr,
    ULONGLONG *outBytes,
    bool *outIova,
    PVOID *outIommuContext)
{
    if (!mgr || !mgr->Initialized || !handle || !outAddr || !outBytes || !outIova) return STATUS_INVALID_PARAMETER;
    *outAddr = 0ULL;
    *outBytes = 0ULL;
    *outIova = false;
    if (outIommuContext) *outIommuContext = nullptr;
    const bool iommu = SunxiGpuIommuAvailable();    /* outside the lock: the first time a PnP request */
    MemGuard guard(mgr);
    SUNXI_GPU_BO *bo = FindBoLocked(mgr, handle);
    if (!bo || !bo->BackingMdl || bo->SizeBytes == 0u) return STATUS_NOT_FOUND;
    /* The engine reads and writes where user mode points it: only into its own BOs. */
    if (!OwnedByCaller(bo->OwnerPid, "BO", handle)) return STATUS_ACCESS_DENIED;
    if (bo->AccelPins == 0xFFFFFFFFu) return STATUS_DEVICE_BUSY;

    /* VE2 shares the provider's L1 only for pinned, linear, locally
     * backed textures. Do not export a mapping for retargetable pages. */
    if (outIommuContext && (bo->Foreign || bo->AliasOf ||
        (bo->Flags & SUNXI_GPU_BO_FLAG_TFBC_16X4) || MmGetMdlByteCount(bo->BackingMdl) < bo->SizeBytes))
        return STATUS_INVALID_DEVICE_REQUEST;

    /* A physical run the engine's 32-bit registers reach, or a BO that is at an IOVA already: as it is. */
    const ULONGLONG phys = static_cast<ULONGLONG>(bo->PhysAddr.QuadPart);
    if ((bo->Flags & SUNXI_GPU_BO_FLAG_CONTIGUOUS) != 0u &&
        (bo->IovaPages != 0u || phys + bo->SizeBytes <= 0x100000000ULL)) {
        ++bo->AccelPins;
        *outAddr = phys;
        *outBytes = static_cast<ULONGLONG>(bo->SizeBytes);
        *outIova = bo->IovaPages != 0u;
        if (outIommuContext && *outIova && iommu) *outIommuContext = g_Iommu.Header.Context;
        return STATUS_SUCCESS;
    }

    /*
     * Foreign pages (DXGKRNL's) can be retargeted under a mapping: never handed to an engine.
     * Without the IOMMU: what SunxiGpuBoPinContiguous answers for a BO that is not contiguous.
     */
    const bool foreign = bo->Foreign || (bo->AliasOf && mgr->Bos[bo->AliasOf - 1u].Foreign);
    if (foreign || !iommu) {
        static volatile LONG refused;
        if (InterlockedIncrement(&refused) <= 16)
            SunxiGpuLog("SUNXI_GPU: BO %lu (%lu KiB, flags 0x%lx) not reachable by an engine: %s\n", handle,
                        static_cast<ULONG>(bo->SizeBytes / 1024u), static_cast<ULONG>(bo->Flags),
                        foreign ? "DXGKRNL's pages" : "scattered, no IOMMU");
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    if (bo->EngIovaPages == 0u) {
        const ULONG pages = static_cast<ULONG>(bo->SizeBytes >> PAGE_SHIFT);
        const PPFN_NUMBER pfns = MmGetMdlPfnArray(bo->BackingMdl);
        if (MmGetMdlByteCount(bo->BackingMdl) < bo->SizeBytes) return STATUS_INVALID_DEVICE_REQUEST;
        if (!IommuReaches(pfns, pages)) {
            if (InterlockedIncrement(&g_EngIovaLog) <= 32)
                SunxiGpuLog("SUNXI_GPU: engine IOVA cache: BO %lu has pages above 16 GiB, out of the IOMMU's reach\n",
                            handle);
            return STATUS_INVALID_DEVICE_REQUEST;
        }
        /* Within the budget first, then whatever room the window has (other users come and go). */
        while (g_EngIovaPages + pages > kEngIovaBudgetPages && EngIovaEvictOneLocked(mgr)) {
        }
        ULONG iova = 0u;
        NTSTATUS st;
        for (;;) {
            st = g_Iommu.MapPages(g_Iommu.Header.Context, pfns, pages, SUNXI_IOMMU_READ | SUNXI_IOMMU_WRITE, &iova);
            if (st != STATUS_INSUFFICIENT_RESOURCES || !EngIovaEvictOneLocked(mgr)) break;
        }
        if (!NT_SUCCESS(st) || iova == 0u) {
            if (InterlockedIncrement(&g_EngIovaLog) <= 32)
                SunxiGpuLog("SUNXI_GPU: engine IOVA cache: BO %lu (%lu KiB) not mapped: 0x%08lx, %lu KiB mapped by the cache\n",
                            handle, pages * (PAGE_SIZE / 1024u), static_cast<ULONG>(st),
                            g_EngIovaPages * (PAGE_SIZE / 1024u));
            return NT_SUCCESS(st) ? STATUS_INSUFFICIENT_RESOURCES : st;
        }
        bo->EngIova = iova;
        bo->EngIovaPages = pages;
        g_EngIovaPages += pages;
        static volatile LONG mapped = 0;
        const LONG n = InterlockedIncrement(&mapped);
        if (n <= 8 || (n & 255) == 0)
            SunxiGpuLog("SUNXI_GPU: engine IOVA cache #%ld: BO %lu (%lu KiB) at 0x%08lx, %lu KiB mapped by the cache\n",
                        n, handle, pages * (PAGE_SIZE / 1024u), iova, g_EngIovaPages * (PAGE_SIZE / 1024u));
    }
    bo->EngIovaUse = ++g_EngIovaClock;
    ++bo->AccelPins;
    *outAddr = bo->EngIova;
    *outBytes = static_cast<ULONGLONG>(bo->SizeBytes);
    *outIova = true;
    if (outIommuContext) *outIommuContext = g_Iommu.Header.Context;
    return STATUS_SUCCESS;
}

VOID SunxiGpuIommuUnmapPages(ULONG iova, ULONG pages)
{
    if (iova && pages && g_Iommu.Unmap) g_Iommu.Unmap(g_Iommu.Header.Context, iova, pages);
}

NTSTATUS SunxiGpuBoPinContiguous(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONG handle,
    ULONGLONG *outPhys,
    ULONGLONG *outBytes)
{
    if (!mgr || !mgr->Initialized || !handle || !outPhys || !outBytes) return STATUS_INVALID_PARAMETER;
    *outPhys = 0ULL;
    *outBytes = 0ULL;
    MemGuard guard(mgr);
    SUNXI_GPU_BO *bo = FindBoLocked(mgr, handle);
    if (!bo || !bo->BackingMdl || bo->SizeBytes == 0u) return STATUS_NOT_FOUND;
    /* The engines read and write where user mode points them: only into its own BOs. */
    if (!OwnedByCaller(bo->OwnerPid, "BO", handle)) return STATUS_ACCESS_DENIED;
    if ((bo->Flags & SUNXI_GPU_BO_FLAG_CONTIGUOUS) == 0u) return STATUS_INVALID_DEVICE_REQUEST;
    if (bo->AccelPins == 0xFFFFFFFFu) return STATUS_DEVICE_BUSY;
    ++bo->AccelPins;
    *outPhys = static_cast<ULONGLONG>(bo->PhysAddr.QuadPart);
    *outBytes = static_cast<ULONGLONG>(bo->SizeBytes);
    return STATUS_SUCCESS;
}

NTSTATUS SunxiGpuBoPinDisplay(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONG handle,
    ULONGLONG *outAddr,
    ULONGLONG *outBytes,
    ULONG *outTempIova,
    ULONG *outTempPages)
{
    if (!mgr || !mgr->Initialized || !handle || !outAddr || !outBytes || !outTempIova || !outTempPages) {
        return STATUS_INVALID_PARAMETER;
    }
    *outAddr = 0ULL;
    *outBytes = 0ULL;
    *outTempIova = 0u;
    *outTempPages = 0u;

    const bool translating = SunxiGpuDisplayTranslating();
    if (!translating) {
        return SunxiGpuBoPinContiguous(mgr, handle, outAddr, outBytes);
    }

    const bool iommu = SunxiGpuIommuAvailable();
    MemGuard guard(mgr);
    SUNXI_GPU_BO *bo = FindBoLocked(mgr, handle);
    if (!bo || !bo->BackingMdl || bo->SizeBytes == 0u) return STATUS_NOT_FOUND;
    if (!OwnedByCaller(bo->OwnerPid, "BO", handle)) return STATUS_ACCESS_DENIED;
    if (bo->Foreign) return STATUS_INVALID_DEVICE_REQUEST;
    if (bo->AccelPins == 0xFFFFFFFFu) return STATUS_DEVICE_BUSY;

    if (bo->Iova != 0u) {
        ++bo->AccelPins;
        *outAddr = bo->Iova;
        *outBytes = static_cast<ULONGLONG>(bo->SizeBytes);
        return STATUS_SUCCESS;
    }
    if (bo->EngIova != 0u) {
        ++bo->AccelPins;
        *outAddr = bo->EngIova;
        *outBytes = static_cast<ULONGLONG>(bo->SizeBytes);
        return STATUS_SUCCESS;
    }
    if (!iommu) return STATUS_NOT_SUPPORTED;

    const ULONG pages = static_cast<ULONG>(bo->SizeBytes / PAGE_SIZE);
    const PFN_NUMBER *pfns = MmGetMdlPfnArray(bo->BackingMdl);
    if (pages == 0u || !IommuReaches(pfns, pages)) return STATUS_INVALID_DEVICE_REQUEST;

    ULONG iova = 0u;
    NTSTATUS st = g_Iommu.MapPages(g_Iommu.Header.Context, pfns, pages, SUNXI_IOMMU_READ | SUNXI_IOMMU_WRITE, &iova);
    if (!NT_SUCCESS(st) || iova == 0u) {
        return NT_SUCCESS(st) ? STATUS_INSUFFICIENT_RESOURCES : st;
    }
    ++bo->AccelPins;
    *outAddr = iova;
    *outBytes = static_cast<ULONGLONG>(bo->SizeBytes);
    *outTempIova = iova;
    *outTempPages = pages;
    return STATUS_SUCCESS;
}

VOID SunxiGpuBoUnpinDisplay(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONG handle,
    ULONG tempIova,
    ULONG tempPages)
{
    if (tempIova && tempPages) {
        SunxiGpuIommuUnmapPages(tempIova, tempPages);
    }
    if (mgr && handle) {
        SunxiGpuBoUnpin(mgr, handle);
    }
}

/*
 * The kernel driver's own engine work on a zero-copy surface (the present
 * blt, wddm_render_ddi.cxx): pin the BO offered under token, as
 * SunxiGpuBoPinContiguous does, but without the caller check (no user mode
 * names it). SunxiGpuBoUnpin(*outHandle) ends the pin.
 */
NTSTATUS SunxiGpuBoPinExportEx(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONGLONG token,
    ULONGLONG *outPhys,
    ULONGLONG *outBytes,
    ULONG *outHandle,
    ULONG *outFlags)
{
    if (!mgr || !mgr->Initialized || !token || !outPhys || !outBytes || !outHandle) return STATUS_INVALID_PARAMETER;
    *outPhys = 0ULL;
    *outBytes = 0ULL;
    *outHandle = 0u;
    if (outFlags) *outFlags = 0u;
    MemGuard guard(mgr);
    for (ULONG i = 0; i < SUNXI_GPU_MAX_EXPORTS; ++i) {
        const SUNXI_GPU_BO_EXPORT *e = &mgr->Exports[i];
        if (!e->BoIndex1 || e->Token != token) continue;
        SUNXI_GPU_BO *bo = &mgr->Bos[e->BoIndex1 - 1u];
        if (!bo->InUse || bo->Detached || !bo->BackingMdl || !bo->SizeBytes) return STATUS_NOT_FOUND;
        if ((bo->Flags & SUNXI_GPU_BO_FLAG_CONTIGUOUS) == 0u) return STATUS_INVALID_DEVICE_REQUEST;
        if (!outFlags && (bo->Flags & SUNXI_GPU_BO_FLAG_TFBC_16X4) != 0u) return STATUS_INVALID_DEVICE_REQUEST;
        if (bo->AccelPins == 0xFFFFFFFFu) return STATUS_DEVICE_BUSY;
        ++bo->AccelPins;
        *outPhys = static_cast<ULONGLONG>(bo->PhysAddr.QuadPart);
        *outBytes = static_cast<ULONGLONG>(bo->SizeBytes);
        *outHandle = bo->Handle;
        if (outFlags) *outFlags = bo->Flags;
        return STATUS_SUCCESS;
    }
    return STATUS_NOT_FOUND;
}

NTSTATUS SunxiGpuBoPinExport(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONGLONG token,
    ULONGLONG *outPhys,
    ULONGLONG *outBytes,
    ULONG *outHandle)
{
    return SunxiGpuBoPinExportEx(mgr, token, outPhys, outBytes, outHandle, nullptr);
}

NTSTATUS SunxiGpuBoPinExportMdl(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONGLONG token,
    PMDL *outMdl,
    ULONGLONG *outBytes,
    ULONG *outHandle)
{
    if (!mgr || !mgr->Initialized || !token || !outMdl || !outBytes || !outHandle) return STATUS_INVALID_PARAMETER;
    *outMdl = nullptr;
    *outBytes = 0ULL;
    *outHandle = 0u;
    MemGuard guard(mgr);
    for (ULONG i = 0; i < SUNXI_GPU_MAX_EXPORTS; ++i) {
        const SUNXI_GPU_BO_EXPORT *e = &mgr->Exports[i];
        if (!e->BoIndex1 || e->Token != token) continue;
        SUNXI_GPU_BO *bo = &mgr->Bos[e->BoIndex1 - 1u];
        if (!bo->InUse || bo->Detached || !bo->BackingMdl || !bo->SizeBytes) return STATUS_NOT_FOUND;
        if ((bo->Flags & SUNXI_GPU_BO_FLAG_TFBC_16X4) != 0u) return STATUS_INVALID_DEVICE_REQUEST;
        if (bo->AccelPins == 0xFFFFFFFFu) return STATUS_DEVICE_BUSY;
        ++bo->AccelPins;
        *outMdl = bo->BackingMdl;
        *outBytes = static_cast<ULONGLONG>(bo->SizeBytes);
        *outHandle = bo->Handle;
        return STATUS_SUCCESS;
    }
    return STATUS_NOT_FOUND;
}

VOID SunxiGpuBoUnpin(SUNXI_GPU_MEM_MGR *mgr, ULONG handle)
{
    if (!mgr || !mgr->Initialized || !handle) return;
    MemGuard guard(mgr);
    SUNXI_GPU_BO *bo = FindBoLocked(mgr, handle);
    if (!bo || bo->AccelPins == 0u || --bo->AccelPins != 0u || !bo->DestroyPending) return;
    bo->DestroyPending = false;
    ReleaseBoLocked(mgr, bo);
}
