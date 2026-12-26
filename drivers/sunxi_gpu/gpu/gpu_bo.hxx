#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
extern "C" {
#include "pvr_mmu.h"
}

/*
 * BOs of all processes together. The low bits of a BO handle are its place in
 * the table, so finding one takes no search; the rest is a serial number, so
 * a handle that was freed does not name the next BO in the same place.
 */
#define SUNXI_GPU_BO_INDEX_BITS 14u
#define SUNXI_GPU_MAX_BOS   (1u << SUNXI_GPU_BO_INDEX_BITS)
#define SUNXI_GPU_BO_SERIAL_MAX ((1u << (32u - SUNXI_GPU_BO_INDEX_BITS)) - 2u)
#define SUNXI_GPU_MAX_VMS   256u
#define SUNXI_GPU_VM_SPARE_PTS 32u /* table pages kept per address space: 64 MiB of mappings */
#define SUNXI_GPU_MAX_CTXS  256u

struct SUNXI_GPU_BO {
    bool InUse;
    ULONG Handle;
    ULONG Flags;
    HANDLE OwnerPid;
    SIZE_T SizeBytes;
    PMDL BackingMdl;           /* Scatter-gather physical pages from MmAllocatePagesForMdlEx */
    PHYSICAL_ADDRESS PhysAddr; /* Page 0 PA (diagnostic) */
    PVOID UserVa;
    PEPROCESS UserProcess;
    ULONG AccelPins;           /* G2D / video engine operations running on its pages (SunxiGpuBoPinContiguous) */
    bool DestroyPending;       /* destroyed by its owner while pinned: released by the last SunxiGpuBoUnpin */
    ULONG Iova;                /* a CONTIGUOUS BO made of scattered pages: its IOMMU address, PhysAddr = Iova */
    ULONG IovaPages;
    /*
     * Engine IOVA cache (SunxiGpuBoPinEngine): any other BO an engine was
     * given through the IOMMU, mapped whole at EngIova on first use and kept
     * until the BO's pages go or the window needs the room (least recently
     * used first, never while AccelPins != 0).
     */
    ULONG EngIova;
    ULONG EngIovaPages;
    ULONGLONG EngIovaUse;      /* g_EngIovaClock at the last pin */
    /*
     * Cross-process sharing (zero-copy surfaces, SunxiGpuBoExport/Import).
     * An imported BO is an alias: its own handle, owned by the importer, on
     * the pages of the exported BO (BackingMdl is the source's, not owned).
     * Aliases are GPU-only: they are mapped into the importer's GPU address
     * space, never into its CPU address space, so their pages never become
     * orphans of another process.
     */
    ULONG AliasOf;             /* 1 + index of the source BO in Bos[]; 0 = owns its pages */
    ULONG ShareRefs;           /* source: live aliases on its pages */
    bool Detached;             /* source: freed by its owner while aliases still use the pages */
    /*
     * Foreign pages (SunxiGpuBoExportForeign): a source that owns no pages,
     * only this driver's copy of their page list (BackingMdl, pool memory);
     * the pages are DXGKRNL's (the aperture pages of a staging surface the
     * GPU presents into). Owned by nobody (OwnerPid 0): its aliases, made by
     * the normal import, are what processes map. SunxiGpuBoRevokeForeign
     * points it, and every alias mapping, at a dummy page.
     */
    bool Foreign;
    ULONGLONG VidMmToken;      /* SUNXI_WDDM_ALLOC_MESA_BO token when backed by VidMm; 0 = normal/other */
    ULONG MapVm;               /* foreign BO or alias of foreign source: its GPU mapping, 0 = none */
    ULONGLONG MapVa;
    ULONGLONG MapBytes;
    ULONGLONG MapBoOffset;
    ULONG MapFlags;
};

/* A BO offered to other processes under a surface token (the WDDM share token). */
struct SUNXI_GPU_BO_EXPORT {
    ULONGLONG Token;
    ULONG BoIndex1;            /* 1 + index in Bos[]; 0 = free slot */
};
#define SUNXI_GPU_MAX_EXPORTS 1024u

struct SUNXI_GPU_VM {
    bool InUse;
    ULONG Handle;
    HANDLE OwnerPid;
    PVR_MMU_CONTEXT Mmu;
    /* Table pages this address space gave up, for its next mapping (gpu_bo_vm.cxx). */
    PVR_MMU_PAGE SparePt[SUNXI_GPU_VM_SPARE_PTS];
    ULONG NumSparePt;
};

struct SUNXI_GPU_CTX {
    bool InUse;
    ULONG Handle;
    HANDLE OwnerPid;
    ULONG VmHandle;
    ULONG CtxType;
    ULONG Priority;
    ULONG FwCtxAddr;
};

struct SUNXI_GPU_MEM_MGR {
    KMUTEX Lock;
    bool Initialized;
    ULONG NextHandle;          /* address spaces and contexts */
    ULONG BoSerial;            /* of the last BO made, 1..SUNXI_GPU_BO_SERIAL_MAX */
    ULONG BoFree;              /* no free entry of Bos[] is before this one */
    ULONG BoEnd;               /* 1 + index of the last entry in use */
    SUNXI_GPU_BO Bos[SUNXI_GPU_MAX_BOS];
    SUNXI_GPU_VM Vms[SUNXI_GPU_MAX_VMS];
    SUNXI_GPU_CTX Ctxs[SUNXI_GPU_MAX_CTXS];
    SUNXI_GPU_BO_EXPORT Exports[SUNXI_GPU_MAX_EXPORTS];
};

VOID SunxiGpuMemInit(SUNXI_GPU_MEM_MGR *mgr);
VOID SunxiGpuMemDestroy(SUNXI_GPU_MEM_MGR *mgr);
VOID SunxiGpuMemGetCounts(SUNXI_GPU_MEM_MGR *mgr, ULONG *outBos, ULONG *outVms, ULONG *outCtxs);
ULONG SunxiGpuMemReapDeadPids(SUNXI_GPU_MEM_MGR *mgr);
ULONGLONG SunxiGpuMemTrimSpares();
VOID SunxiGpuMemDebugForceRuns(bool force);
/* Testing (Parameters\ContigViaIommu): every CONTIGUOUS BO as scattered pages behind the IOMMU when there is one. */
VOID SunxiGpuMemDebugContigViaIommu(bool force);
VOID SunxiGpuMemLogUsage(SUNXI_GPU_MEM_MGR *mgr, const char *why);

NTSTATUS SunxiGpuBoCreate(
    SUNXI_GPU_MEM_MGR *mgr,
    SIZE_T sizeBytes,
    ULONG flags,
    ULONG *outHandle,
    ULONGLONG *outPhys);

NTSTATUS SunxiGpuBoDestroy(SUNXI_GPU_MEM_MGR *mgr, ULONG handle);

/*
 * Mesa VidMm-backed BO: wraps caller's resident VidMm allocation PFNs
 * in a foreign SUNXI_GPU_BO owned by the calling process (zero duplicate pages).
 * SunxiGpuBoRetargetVidMm updates or parks (pfns==nullptr -> dummy page) its
 * PowerVR MMU mapping if VidMm evicts/destroys the allocation.
 */
NTSTATUS SunxiGpuBoCreateFromVidMm(
    SUNXI_GPU_MEM_MGR *mgr,
    const PFN_NUMBER *pfns,
    ULONG pages,
    ULONG flags,
    ULONGLONG vidMmToken,
    ULONG *outHandle,
    ULONGLONG *outPhys);
ULONG SunxiGpuBoRetargetVidMm(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONG handle,
    const PFN_NUMBER *pfns,
    ULONG pages);
ULONGLONG SunxiGpuBoPeekVidMmToken(SUNXI_GPU_MEM_MGR *mgr, ULONG handle);

/*
 * Zero-copy surfaces across processes. Export: the caller's own BO is
 * offered under token (the surface's WDDM share token); exporting again
 * under a token moves it. Import: a new alias handle for the caller on the
 * exported BO's pages, only if the WDDM side says the caller may use that
 * surface (it created or opened the allocation, SunxiGpuWddmShareAllowed).
 * The pages live until the source and every alias are destroyed.
 */
NTSTATUS SunxiGpuBoExport(SUNXI_GPU_MEM_MGR *mgr, ULONG handle, ULONGLONG token);
NTSTATUS SunxiGpuBoImport(SUNXI_GPU_MEM_MGR *mgr, ULONGLONG token,
                          ULONG *outHandle, ULONGLONG *outSize, ULONG *outFlags);

/* wddm_render_ddi.cxx: TRUE when process pid created or opened the allocation of token. */
bool SunxiGpuWddmShareAllowed(ULONGLONG token, HANDLE pid);

NTSTATUS SunxiGpuBoCpuMap(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONG handle,
    ULONGLONG *outUserVa);

NTSTATUS SunxiGpuBoCpuUnmap(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONG handle);

/*
 * For the engines that take physical addresses (G2D, video engine): the
 * address and size of a SUNXI_GPU_BO_FLAG_CONTIGUOUS BO. The BO cannot be
 * freed until the matching SunxiGpuBoUnpin: BO_DESTROY ends the handle, the
 * pages go with the last pin, and the reaping of an exited owner waits.
 * STATUS_INVALID_DEVICE_REQUEST for a BO that is not contiguous,
 * STATUS_ACCESS_DENIED for one another process made: like every function
 * here that takes a handle from user mode, it is to be called in the
 * context of the process that names the handle.
 */
NTSTATUS SunxiGpuBoPinContiguous(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONG handle,
    ULONGLONG *outPhys,
    ULONGLONG *outBytes);

/*
 * Pin a caller-owned BO for DE352 display write-back / scanout.
 * When DE0 is translating through sunxi_iommu (SunxiGpuDisplayTranslating()),
 * accepts both contiguous and scattered BOs and guarantees an IOMMU IOVA
 * (reusing bo->Iova / bo->EngIova or creating a temporary IOVA returned in
 * *outTempIova / *outTempPages). Must be paired with SunxiGpuBoUnpinDisplay.
 */
NTSTATUS SunxiGpuBoPinDisplay(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONG handle,
    ULONGLONG *outAddr,
    ULONGLONG *outBytes,
    ULONG *outTempIova,
    ULONG *outTempPages);

VOID SunxiGpuBoUnpinDisplay(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONG handle,
    ULONG tempIova,
    ULONG tempPages);

VOID SunxiGpuBoUnpin(SUNXI_GPU_MEM_MGR *mgr, ULONG handle);

/*
 * For an engine that translates through the IOMMU (the video engine's IOVA
 * slices): pins any BO of the caller and returns an address the engine can
 * use for it with a 32-bit register, and the BO's size:
 *  - a CONTIGUOUS BO wholly below 4 GiB, or one already at an IOVA: its
 *    PhysAddr, as SunxiGpuBoPinContiguous (*outIova false for a physical
 *    run, true for an IOVA);
 *  - any other BO (scattered pages, or a run above 4 GiB): the BO mapped
 *    whole at an IOVA of the engine IOVA cache (*outIova true). The mapping
 *    is made at the first pin and kept, so the next slices cost nothing;
 *    it goes when the BO's pages go, or earlier when the IOVA window needs
 *    the room (least recently used first, pinned BOs never).
 * Refused: another process's BO (STATUS_ACCESS_DENIED); with
 * STATUS_INVALID_DEVICE_REQUEST, as SunxiGpuBoPinContiguous refuses a BO
 * that is not contiguous: an alias of foreign pages (DXGKRNL may retarget
 * them), pages the IOMMU cannot reach (above 34 bits), no IOMMU; no room in
 * the window (STATUS_INSUFFICIENT_RESOURCES).
 * SunxiGpuBoUnpin ends the pin. PASSIVE_LEVEL.
 */
NTSTATUS SunxiGpuBoPinEngine(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONG handle,
    ULONGLONG *outAddr,
    ULONGLONG *outBytes,
    bool *outIova,
    PVOID *outIommuContext = nullptr);

/* An IOMMU this driver can map pages with (looked up once). PASSIVE_LEVEL. */
bool SunxiGpuIommuAvailable();

/* Kernel-internal engine work on a zero-copy surface: pin the CONTIGUOUS BO offered under token
   (no caller check); SunxiGpuBoUnpin(*outHandle) ends it.
   SunxiGpuBoPinExport refuses TFBC_16X4 BOs (for linear-only G2D); SunxiGpuBoPinExportEx returns
   bo->Flags in *outFlags so TFBD-capable display scanout (DE352) can bind compressed surfaces. */
NTSTATUS SunxiGpuBoPinExport(SUNXI_GPU_MEM_MGR *mgr, ULONGLONG token, ULONGLONG *outPhys,
                             ULONGLONG *outBytes, ULONG *outHandle);
NTSTATUS SunxiGpuBoPinExportEx(SUNXI_GPU_MEM_MGR *mgr, ULONGLONG token, ULONGLONG *outPhys,
                               ULONGLONG *outBytes, ULONG *outHandle, ULONG *outFlags);
/* Pin any linear exported BO (including non-CONTIGUOUS scattered BOs, e.g. DXGI DDA targets)
   and return its BackingMdl so KMD G2D can map it into the engine IOMMU on demand. */
NTSTATUS SunxiGpuBoPinExportMdl(SUNXI_GPU_MEM_MGR *mgr, ULONGLONG token, PMDL *outMdl,
                                ULONGLONG *outBytes, ULONG *outHandle);

/*
 * Pages that are no BO (the aperture pages of a DXGKRNL surface), offered
 * under token for SunxiGpuBoImport: the GPU writes them. The import check is
 * SunxiGpuWddmShareAllowed as for any token. Exporting under a token that is
 * already offered replaces the offer (the old source is revoked first).
 * Revoke before the pages go (aperture unmap, allocation destroyed), once
 * the GPU is done with what was submitted: the source and every mapping of
 * its aliases then point at one dummy page, so a write submitted later lands
 * there; the token is withdrawn. Returns the number of GPU mappings changed
 * (the caller marks the MMU caches dirty when it is not 0). PASSIVE_LEVEL.
 */
NTSTATUS SunxiGpuBoExportForeign(SUNXI_GPU_MEM_MGR *mgr, const PFN_NUMBER *pfns, ULONG pages, ULONGLONG token);
ULONG SunxiGpuBoRevokeForeign(SUNXI_GPU_MEM_MGR *mgr, ULONGLONG token);
ULONG SunxiGpuBoRetargetForeign(SUNXI_GPU_MEM_MGR *mgr, ULONGLONG token, const PFN_NUMBER *pfns, ULONG pages);

/*
 * Display engine scan-out through the IOMMU (gpu_bo.cxx). DisplayTranslate maps
 * ranges[i] = {phys, bytes} at themselves (everything the engine may read by
 * physical address) and switches master DE0 to translation, once; MapIdentity
 * adds one more such range (below 4 GiB). PASSIVE_LEVEL.
 */
NTSTATUS SunxiGpuIommuDisplayTranslate(const ULONGLONG (*ranges)[2], ULONG count);
NTSTATUS SunxiGpuIommuMapIdentity(ULONGLONG phys, ULONGLONG bytes);
/* Back to bypass, at driver unload. */
VOID SunxiGpuIommuDisplayRelease();
bool SunxiGpuDisplayTranslating();

/* Pages that are no BO (an aperture allocation) at an IOVA for one engine job; see gpu_bo.cxx. */
NTSTATUS SunxiGpuIommuMapPages(const PFN_NUMBER *pfns, ULONG pages, ULONG *outIova);
VOID SunxiGpuIommuUnmapPages(ULONG iova, ULONG pages);

/*
 * Orphans: BO pages still mapped in a living process when their BO was freed
 * (device stop). See gpu_bo.cxx.
 */
ULONG SunxiGpuMemGeneration();                      /* of the current (or next) memory manager; never 0 */
ULONGLONG SunxiGpuMemOrphanBytes();                 /* held for all processes together */
ULONGLONG SunxiGpuMemOrphanSweep();                 /* frees those of processes that are gone; bytes freed */
/* Also unmaps and frees the caller's orphans of that generation or, with userVa, the one mapped there. */
ULONGLONG SunxiGpuMemOrphanRelease(ULONG generation, ULONGLONG userVa);
VOID SunxiGpuMemOrphanLog();
/* Driver unload: hands every orphan back to the memory manager, mapped or not. */
VOID SunxiGpuMemOrphanUnload();

/* CPU cache maintenance of [offset, offset + size) of a CPU_CACHED BO that the calling process has mapped. */
NTSTATUS SunxiGpuBoSync(SUNXI_GPU_MEM_MGR *mgr, ULONG handle, ULONGLONG offset, ULONGLONG size);

NTSTATUS SunxiGpuVmCreate(SUNXI_GPU_MEM_MGR *mgr, ULONG *outHandle, ULONGLONG *outPcPhys);
NTSTATUS SunxiGpuVmDestroy(SUNXI_GPU_MEM_MGR *mgr, ULONG handle);
NTSTATUS SunxiGpuVmMapBo(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONG vmHandle,
    ULONG boHandle,
    ULONGLONG gpuVa,
    ULONGLONG boOffset,
    ULONGLONG sizeBytes,
    ULONG mmuFlags);
NTSTATUS SunxiGpuVmUnmap(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONG vmHandle,
    ULONGLONG gpuVa,
    ULONGLONG sizeBytes);

NTSTATUS SunxiGpuVmWriteGuestData(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONG vmHandle,
    ULONGLONG gpuVa,
    const VOID *src,
    SIZE_T bytes);

NTSTATUS SunxiGpuCtxCreate(
    SUNXI_GPU_MEM_MGR *mgr,
    ULONG vmHandle,
    ULONG ctxType,
    ULONG priority,
    ULONG *outHandle);
NTSTATUS SunxiGpuCtxDestroy(SUNXI_GPU_MEM_MGR *mgr, ULONG handle);
