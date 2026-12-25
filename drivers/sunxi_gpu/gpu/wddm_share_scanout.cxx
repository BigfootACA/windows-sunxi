/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "wddm_render_internal.hxx"

namespace sunxi_wddm {

/* Bytes per pixel of a GDI surface format (D3DKMDT_GDISURFACEDATA: 32-bit colour or A8). */
ULONG GdiBytesPerPixel(D3DDDIFORMAT f)
{
    return (f == D3DDDIFMT_A8 || f == D3DDDIFMT_L8 || f == D3DDDIFMT_P8) ? 1u : 4u;
}

/* GDI surfaces by their kernel token, for SUNXI_WDDM_SHARE_ESC_GDIPAGES (DWM opens
 * a redirection surface by its private data, which carries the token). */
struct GdiSurfaceEntry {
    UINT64 Token;
    WddmAllocation *Alloc;
};
constexpr ULONG kGdiSurfaces = 4096u;
GdiSurfaceEntry g_GdiSurfaces[kGdiSurfaces];
KSPIN_LOCK g_GdiSurfaceLock;   /* zero = released */
volatile LONG g_GdiSurfaceFull;

VOID GdiSurfaceAdd(WddmAllocation *alloc)
{
    if (!alloc || !alloc->ShareToken) return;
    KIRQL irql;
    KeAcquireSpinLock(&g_GdiSurfaceLock, &irql);
    ULONG i = 0;
    while (i < kGdiSurfaces && g_GdiSurfaces[i].Token) ++i;
    if (i < kGdiSurfaces) g_GdiSurfaces[i] = {alloc->ShareToken, alloc};
    KeReleaseSpinLock(&g_GdiSurfaceLock, irql);
    if (i == kGdiSurfaces) InterlockedIncrement(&g_GdiSurfaceFull);
}

VOID GdiSurfaceRemove(WddmAllocation *alloc)
{
    KIRQL irql;
    KeAcquireSpinLock(&g_GdiSurfaceLock, &irql);
    for (ULONG i = 0; i < kGdiSurfaces; ++i) {
        if (g_GdiSurfaces[i].Alloc == alloc) g_GdiSurfaces[i] = {};
    }
    KeReleaseSpinLock(&g_GdiSurfaceLock, irql);
}

WddmAllocation *GdiSurfaceFind(UINT64 token)
{
    WddmAllocation *hit = nullptr;
    if (!token) return nullptr;
    KIRQL irql;
    KeAcquireSpinLock(&g_GdiSurfaceLock, &irql);
    for (ULONG i = 0; i < kGdiSurfaces && !hit; ++i) {
        if (g_GdiSurfaces[i].Token == token) hit = g_GdiSurfaces[i].Alloc;
    }
    KeReleaseSpinLock(&g_GdiSurfaceLock, irql);
    return hit;
}

/* Mesa VidMm-backed BO registry (SUNXI_WDDM_ALLOC_MESA_BO), protected by g_ShareLock. */
struct MesaVidMmEntry {
    UINT64 Token;
    WddmAllocation *Alloc;
};
constexpr ULONG kMesaVidMmEntries = 4096u;
MesaVidMmEntry g_MesaVidMm[kMesaVidMmEntries];

VOID MesaVidMmAddLocked(UINT64 token, WddmAllocation *alloc)
{
    if (!token || !alloc) return;
    const ULONG mask = kMesaVidMmEntries - 1u;
    ULONG idx = static_cast<ULONG>((token ^ (token >> 16)) & mask);
    for (ULONG i = 0u; i < kMesaVidMmEntries; ++i) {
        auto &e = g_MesaVidMm[(idx + i) & mask];
        if (!e.Alloc || e.Token == token) {
            e.Token = token;
            e.Alloc = alloc;
            return;
        }
    }
}

VOID MesaVidMmRemoveLocked(WddmAllocation *alloc)
{
    if (!alloc) return;
    const UINT64 tok = alloc->ShareToken;
    const ULONG mask = kMesaVidMmEntries - 1u;
    if (tok) {
        ULONG idx = static_cast<ULONG>((tok ^ (tok >> 16)) & mask);
        for (ULONG i = 0u; i < kMesaVidMmEntries; ++i) {
            auto &e = g_MesaVidMm[(idx + i) & mask];
            if (e.Alloc == alloc) {
                e.Token = 0u;
                e.Alloc = nullptr;
                return;
            }
        }
    }
    for (ULONG i = 0u; i < kMesaVidMmEntries; ++i) {
        if (g_MesaVidMm[i].Alloc == alloc) {
            g_MesaVidMm[i].Token = 0u;
            g_MesaVidMm[i].Alloc = nullptr;
            return;
        }
    }
}

WddmAllocation *MesaVidMmFindLocked(UINT64 token)
{
    if (!token) return nullptr;
    const ULONG mask = kMesaVidMmEntries - 1u;
    ULONG idx = static_cast<ULONG>((token ^ (token >> 16)) & mask);
    for (ULONG i = 0u; i < kMesaVidMmEntries; ++i) {
        const auto &e = g_MesaVidMm[(idx + i) & mask];
        if (e.Alloc && e.Token == token) return e.Alloc;
    }
    return nullptr;
}

/*
 * Who may use the BO behind a shared surface (gpu_bo.cxx export / import):
 * the processes that created or opened its allocation. CreateAllocation and
 * OpenAllocation run in the context of that process, so its id is recorded
 * there; DestroyAllocation (after the last close) drops the entry. A token
 * names a surface in every process, so without this any process could map
 * another's surface by guessing (pid << 32 | seq).
 */
struct ShareAcl {
    UINT64 Token;
    HANDLE Pids[16];
    ULONG Count;
};
constexpr ULONG kShareAcls = 512u;
ShareAcl g_ShareAcl[kShareAcls];
KSPIN_LOCK g_ShareAclLock;      /* zero = released */

VOID ShareAclAdd(UINT64 token, HANDLE pid)
{
    if (!token || !pid) return;
    KIRQL irql;
    KeAcquireSpinLock(&g_ShareAclLock, &irql);
    ShareAcl *hit = nullptr, *free = nullptr;
    for (ULONG i = 0; i < kShareAcls && !hit; ++i) {
        if (g_ShareAcl[i].Token == token) hit = &g_ShareAcl[i];
        else if (!g_ShareAcl[i].Token && !free) free = &g_ShareAcl[i];
    }
    if (!hit && free) {
        hit = free;
        hit->Token = token;
        hit->Count = 0u;
    } else if (!hit) {
        static volatile LONG s_aclFull = 0;
        if (InterlockedIncrement(&s_aclFull) <= 8) {
            SunxiGpuLog("SUNXI_KMD: ShareAcl full (%lu slots), dropping token 0x%llx pid %lu\n",
                        kShareAcls, token, HandleToULong(pid));
        }
    }
    if (hit) {
        ULONG j = 0;
        for (; j < hit->Count && hit->Pids[j] != pid; ++j)
            ;
        if (j == hit->Count) {
            /* Full: the last opener's place goes to the newest (the creator stays first). */
            if (hit->Count < ARRAYSIZE(hit->Pids)) hit->Pids[hit->Count++] = pid;
            else hit->Pids[ARRAYSIZE(hit->Pids) - 1u] = pid;
        }
    }
    KeReleaseSpinLock(&g_ShareAclLock, irql);
}

VOID ShareAclRemove(UINT64 token)
{
    if (!token) return;
    KIRQL irql;
    KeAcquireSpinLock(&g_ShareAclLock, &irql);
    for (ULONG i = 0; i < kShareAcls; ++i) {
        if (g_ShareAcl[i].Token == token) RtlZeroMemory(&g_ShareAcl[i], sizeof(g_ShareAcl[i]));
    }
    KeReleaseSpinLock(&g_ShareAclLock, irql);
}

bool ShareAclAllowed(ULONGLONG token, HANDLE pid)
{
    if (!token || !pid) return false;
    bool ok = false;
    KIRQL irql;
    KeAcquireSpinLock(&g_ShareAclLock, &irql);
    for (ULONG i = 0; i < kShareAcls && !ok; ++i) {
        if (g_ShareAcl[i].Token != token) continue;
        for (ULONG j = 0; j < g_ShareAcl[i].Count && !ok; ++j) ok = g_ShareAcl[i].Pids[j] == pid;
    }
    KeReleaseSpinLock(&g_ShareAclLock, irql);
    return ok;
}

/*
 * Share store (see sunxi_wddm_alloc_priv.h). A process that opened another
 * process's shared allocation cannot pfnLockCb it, so the writer of a shared
 * surface also publishes its rows here through an escape, and readers pull
 * them back by share token. Entries live until the allocation carrying the
 * token is destroyed, or the adapter stops.
 */
constexpr ULONG kShareTag = 'hSxS';
constexpr SIZE_T kShareMaxBytes = 384u * 1024u * 1024u;
constexpr ULONGLONG kShareDeadOwnerGrace = 30000000ULL; /* 3 s after last ShareRead */
LIST_ENTRY g_ShareList;
FAST_MUTEX g_ShareLock;
SIZE_T g_ShareBytes = 0;
volatile LONG g_LogShareDbg = 0;
bool g_ShareInit = false;

bool ShareOwnerProcessDead(PEPROCESS proc)
{
    if (!proc) return false;
    if (PsGetProcessExitStatus(proc) == STATUS_PENDING) return false;
    LARGE_INTEGER now = {};
    return KeWaitForSingleObject(proc, Executive, KernelMode, FALSE, &now) == STATUS_SUCCESS;
}

/* Caller holds g_ShareLock (APC_LEVEL). Reclaims stale SxSh entries whose owning process has exited. */
void ShareSweepDeadOwnersLocked()
{
    if (IsListEmpty(&g_ShareList)) return;
    const ULONGLONG now = KeQueryInterruptTime();
    for (LIST_ENTRY *le = g_ShareList.Flink; le != &g_ShareList;) {
        auto *e = CONTAINING_RECORD(le, ShareEntry, Link);
        le = le->Flink;
        if (!e->OwnerProc) continue;
        if (e->LastRead != 0ULL && now >= e->LastRead && (now - e->LastRead) < kShareDeadOwnerGrace) continue;
        if (ShareOwnerProcessDead(e->OwnerProc)) {
            RemoveEntryList(&e->Link);
            g_ShareBytes -= e->Bytes;
            ObDereferenceObject(e->OwnerProc);
            if (e->Pixels) ExFreePoolWithTag(e->Pixels, kShareTag);
            ExFreePoolWithTag(e, kShareTag);
        }
    }
}

void ShareStoreInit()
{
    InitializeListHead(&g_ShareList);
    ExInitializeFastMutex(&g_ShareLock);
    g_ShareBytes = 0;
    g_ShareInit = true;
}

/* Caller holds g_ShareLock. */
ShareEntry *ShareFindLocked(UINT64 token)
{
    for (LIST_ENTRY *le = g_ShareList.Flink; le != &g_ShareList; le = le->Flink) {
        auto *e = CONTAINING_RECORD(le, ShareEntry, Link);
        if (e->Token == token) return e;
    }
    return nullptr;
}

/* Caller holds g_ShareLock. */
void ShareFreeLocked(ShareEntry *e)
{
    RemoveEntryList(&e->Link);
    g_ShareBytes -= e->Bytes;
    if (e->OwnerProc) ObDereferenceObject(e->OwnerProc);
    if (e->Pixels) ExFreePoolWithTag(e->Pixels, kShareTag);
    ExFreePoolWithTag(e, kShareTag);
}

void ShareRemove(UINT64 token)
{
    if (!token || !g_ShareInit) return;
    ExAcquireFastMutex(&g_ShareLock);
    if (ShareEntry *e = ShareFindLocked(token)) ShareFreeLocked(e);
    ExReleaseFastMutex(&g_ShareLock);
}

void ShareRemoveAll()
{
    if (!g_ShareInit) return;
    ExAcquireFastMutex(&g_ShareLock);
    while (!IsListEmpty(&g_ShareList)) {
        ShareFreeLocked(CONTAINING_RECORD(g_ShareList.Flink, ShareEntry, Link));
    }
    ExReleaseFastMutex(&g_ShareLock);
}

/* Runs in the context of the calling process (DxgkDdiEscape), IRQL PASSIVE. */
NTSTATUS ShareWrite(SUNXI_WDDM_SHARE_ESC *esc)
{
    const SIZE_T bytes = static_cast<SIZE_T>(esc->row_bytes) * esc->height;
    const SIZE_T span = static_cast<SIZE_T>(esc->pitch) * (esc->height - 1u) + esc->row_bytes;
    const auto *src = reinterpret_cast<const UCHAR *>(static_cast<ULONG_PTR>(esc->user_ptr));

    ExAcquireFastMutex(&g_ShareLock);
    ShareSweepDeadOwnersLocked();
    ShareEntry *e = ShareFindLocked(esc->share_token);
    if (e && e->Bytes != bytes) {
        ShareFreeLocked(e);
        e = nullptr;
    }
    if (!e) {
        if (g_ShareBytes + bytes > kShareMaxBytes) {
            ExReleaseFastMutex(&g_ShareLock);
            return STATUS_QUOTA_EXCEEDED;
        }
        e = static_cast<ShareEntry *>(ExAllocatePool2(POOL_FLAG_PAGED, sizeof(ShareEntry), kShareTag));
        UCHAR *px = static_cast<UCHAR *>(ExAllocatePool2(POOL_FLAG_PAGED, bytes, kShareTag));
        if (!e || !px) {
            if (e) ExFreePoolWithTag(e, kShareTag);
            if (px) ExFreePoolWithTag(px, kShareTag);
            ExReleaseFastMutex(&g_ShareLock);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        e->Token = esc->share_token;
        e->RowBytes = esc->row_bytes;
        e->Height = esc->height;
        e->Generation = 0u;
        e->Bytes = bytes;
        e->Pixels = px;
        e->OwnerProc = PsGetCurrentProcess();
        ObReferenceObject(e->OwnerProc);
        e->LastRead = 0ULL;
        InsertTailList(&g_ShareList, &e->Link);
        g_ShareBytes += bytes;
    } else if (e->OwnerProc != PsGetCurrentProcess()) {
        if (e->OwnerProc) ObDereferenceObject(e->OwnerProc);
        e->OwnerProc = PsGetCurrentProcess();
        ObReferenceObject(e->OwnerProc);
    }

    NTSTATUS status = STATUS_SUCCESS;
    __try {
        ProbeForRead(const_cast<UCHAR *>(src), span, 1);
        for (ULONG y = 0; y < esc->height; ++y) {
            RtlCopyMemory(e->Pixels + static_cast<SIZE_T>(y) * e->RowBytes,
                          src + static_cast<SIZE_T>(y) * esc->pitch, e->RowBytes);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        status = GetExceptionCode();
    }
    if (NT_SUCCESS(status)) {
        e->Generation = (e->Generation + 1u) ? (e->Generation + 1u) : 1u;
        e->AllocNewer = false;
        esc->generation = e->Generation;
    } else if (e->Generation == 0u) {
        ShareFreeLocked(e);
        esc->generation = 0u;
    } else {
        esc->generation = e->Generation;
    }
    ExReleaseFastMutex(&g_ShareLock);
    return status;
}

NTSTATUS ShareRead(SUNXI_WDDM_SHARE_ESC *esc)
{
    auto *dst = reinterpret_cast<UCHAR *>(static_cast<ULONG_PTR>(esc->user_ptr));
    NTSTATUS status = STATUS_SUCCESS;

    ExAcquireFastMutex(&g_ShareLock);
    ShareEntry *e = ShareFindLocked(esc->share_token);
    if (e) e->LastRead = KeQueryInterruptTime();
    esc->generation = (e && e->Generation) ? e->Generation : 0u;
    /* A peek counts too: this process depends on the store for the token. */
    ShareNoteStoreReadLocked(esc->share_token);
    if (e && e->Generation && dst) {
        const ULONG rows = min(esc->height, e->Height);
        const ULONG rowBytes = min(esc->row_bytes, e->RowBytes);
        const SIZE_T span = static_cast<SIZE_T>(esc->pitch) * (rows - 1u) + rowBytes;
        __try {
            ProbeForWrite(dst, span, 1);
            for (ULONG y = 0; y < rows; ++y) {
                RtlCopyMemory(dst + static_cast<SIZE_T>(y) * esc->pitch,
                              e->Pixels + static_cast<SIZE_T>(y) * e->RowBytes, rowBytes);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            status = GetExceptionCode();
        }
    }
    ExReleaseFastMutex(&g_ShareLock);
    return status;
}

/*
 * Zero-copy feedback per token, kept apart from the store entries (an
 * exported surface may never have been published): did the last present blt
 * from it go BO to BO (SUNXI_WDDM_SHARE_REPLY_ZC_BLT), and when did someone
 * last read it from the store (SUNXI_WDDM_SHARE_REPLY_STORE_READERS). A full
 * table recycles the slot touched longest ago. Under g_ShareLock.
 */
struct ZcState {
    UINT64 Token;
    bool ZcBlt;
    ULONGLONG StoreReadTime;   /* KeQueryInterruptTime, 0 = never */
    ULONGLONG Touched;
    ULONGLONG Created;         /* first query or blt of the token */
    ULONGLONG BltTime;         /* last present blt from it, 0 = never */
    ULONG Presents;            /* flip-model producer queries (pitch 3) without a blt before them */
    bool GdiOpen;              /* a GDI device opened it (ShareNoteGdiOpen) */
};
constexpr ULONG kZcStates = 256u;
constexpr ULONG kFlipPresents = 2u;
constexpr ULONGLONG kStoreReaderWindow = 10000000ull;   /* 1 s in 100 ns */
ZcState g_ZcState[kZcStates];

ZcState *ZcStateLocked(UINT64 token, bool create)
{
    ZcState *oldest = &g_ZcState[0];
    for (ULONG i = 0; i < kZcStates; ++i) {
        if (g_ZcState[i].Token == token) {
            g_ZcState[i].Touched = KeQueryInterruptTime();
            return &g_ZcState[i];
        }
        if (g_ZcState[i].Touched < oldest->Touched) oldest = &g_ZcState[i];
    }
    if (!create) return nullptr;
    RtlZeroMemory(oldest, sizeof(*oldest));
    oldest->Token = token;
    oldest->Touched = KeQueryInterruptTime();
    oldest->Created = oldest->Touched;
    return oldest;
}

VOID ShareSetZcBlt(UINT64 token, bool ok)
{
    if (!token || !g_ShareInit) return;
    ExAcquireFastMutex(&g_ShareLock);
    if (ZcState *z = ZcStateLocked(token, true)) {
        z->ZcBlt = ok;
        z->BltTime = KeQueryInterruptTime();
        z->Presents = 0u;
    }
    ExReleaseFastMutex(&g_ShareLock);
}

/* Caller holds g_ShareLock. */
VOID ShareNoteStoreReadLocked(UINT64 token)
{
    if (ZcState *z = ZcStateLocked(token, true)) z->StoreReadTime = KeQueryInterruptTime();
}

/* SUNXI_WDDM_SHARE_REPLY_GDI_OPEN from now on. */
VOID ShareNoteGdiOpen(UINT64 token)
{
    if (!token || !g_ShareInit) return;
    ExAcquireFastMutex(&g_ShareLock);
    if (ZcState *z = ZcStateLocked(token, true)) z->GdiOpen = true;
    ExReleaseFastMutex(&g_ShareLock);
}

/* The SUNXI_WDDM_SHARE_REPLY_ZC_BLT / _STORE_READERS bits for token. */
sunxi_u32_t ShareZcReply(UINT64 token, bool present)
{
    if (!token || !g_ShareInit) return 0u;
    sunxi_u32_t bits = 0u;
    ExAcquireFastMutex(&g_ShareLock);
    if (ZcState *z = ZcStateLocked(token, true)) {
        const ULONGLONG now = KeQueryInterruptTime();
        if (z->ZcBlt) bits |= SUNXI_WDDM_SHARE_REPLY_ZC_BLT;
        if (z->GdiOpen) bits |= SUNXI_WDDM_SHARE_REPLY_GDI_OPEN;
        if (z->StoreReadTime && now - z->StoreReadTime < kStoreReaderWindow)
            bits |= SUNXI_WDDM_SHARE_REPLY_STORE_READERS;
        if (present && z->Presents < kFlipPresents) ++z->Presents;
        /* Known for a second and no present blt read it in the last one: its
         * presents are flips that DWM composes from the imported BO. Or it was
         * presented a few times and never read by one: a present blt runs inside
         * the present, so it would have been seen by the next (a video swap
         * chain published each frame of its first second, 8 MiB each). */
        if ((!z->BltTime && z->Presents >= kFlipPresents) ||
            (now - z->Created >= kStoreReaderWindow && (!z->BltTime || now - z->BltTime >= kStoreReaderWindow)))
            bits |= SUNXI_WDDM_SHARE_REPLY_NO_BLT;
    }
    ExReleaseFastMutex(&g_ShareLock);
    return bits;
}

bool IsRgbaOrder(D3DDDIFORMAT f)
{
    return f == D3DDDIFMT_A8B8G8R8 || f == D3DDDIFMT_X8B8G8R8;
}

WddmAllocation *AsValidWddmAlloc(void *ptr)
{
    const ULONG_PTR v = reinterpret_cast<ULONG_PTR>(ptr);
    if (v < 0xFFFF800000000000ULL || (v & 0x7ULL) != 0ULL) return nullptr;
    auto *alloc = static_cast<WddmAllocation *>(ptr);
    return (alloc->Magic == kWddmAllocMagic) ? alloc : nullptr;
}

/*
 * Physical start of an aperture-segment allocation if its first `bytes` are
 * physically contiguous (the DE scans out one linear buffer, no IOMMU), else
 * false. Used when no local-VRAM segment exists and DXGKRNL places the
 * primary in the aperture: the segment offset is not a bus address.
 */
bool ApertureScanoutPhys(const WddmAllocation *alloc, SIZE_T bytes, ULONGLONG *outPhys)
{
    if (!alloc || !alloc->ApertureMdl || bytes == 0u || !outPhys) return false;
    PMDL mdl = alloc->ApertureMdl;
    if (MmGetMdlByteOffset(mdl) != 0u) return false;
    const SIZE_T totalPages = ADDRESS_AND_SIZE_TO_SPAN_PAGES(MmGetMdlVirtualAddress(mdl), MmGetMdlByteCount(mdl));
    const SIZE_T first = alloc->ApertureMdlOffsetBytes >> PAGE_SHIFT;
    const SIZE_T pages = (bytes + PAGE_SIZE - 1u) >> PAGE_SHIFT;
    if (first + pages > totalPages) return false;
    const PPFN_NUMBER pfn = MmGetMdlPfnArray(mdl);
    for (SIZE_T i = 1u; i < pages; ++i) {
        if (pfn[first + i] != pfn[first] + i) return false;
    }
    *outPhys = static_cast<ULONGLONG>(pfn[first]) << PAGE_SHIFT;
    return true;
}

UCHAR *ResolveVramPtr(const Adapter *a, ULONGLONG segAddr, SIZE_T needBytes)
{
    if (!a || !a->VramVa || a->VramBytes == 0u || needBytes == 0u) return nullptr;
    const ULONGLONG base = static_cast<ULONGLONG>(a->VramPhys.QuadPart);
    ULONGLONG off = segAddr;
    if (segAddr >= base && segAddr < base + a->VramBytes) {
        off = segAddr - base;
    }
    if (off > a->VramBytes || needBytes > a->VramBytes - off) return nullptr;
    return static_cast<UCHAR *>(a->VramVa) + off;
}

UCHAR *ResolveAllocPtr(
    const Adapter *a,
    const WddmAllocation *alloc,
    ULONG segId,
    ULONGLONG physAddr,
    SIZE_T *outBytes)
{
    if (outBytes) *outBytes = 0u;
    if (!a) return nullptr;
    const SIZE_T sz = (alloc && alloc->SizeBytes) ? alloc->SizeBytes : 4096u;
    if (segId == kWddmLocalVramSegId && HasLocalVramSegment(a)) {
        UCHAR *p = ResolveVramPtr(a, physAddr, sz);
        if (p && outBytes) *outBytes = sz;
        return p;
    }
    if (alloc && alloc->ApertureMdl) {
        PVOID va = MmGetSystemAddressForMdlSafe(alloc->ApertureMdl, NormalPagePriority);
        if (va) {
            const SIZE_T mdlLen = MmGetMdlByteCount(alloc->ApertureMdl);
            if (alloc->ApertureMdlOffsetBytes < mdlLen) {
                const SIZE_T avail = mdlLen - alloc->ApertureMdlOffsetBytes;
                if (outBytes) *outBytes = (sz < avail) ? sz : avail;
                return static_cast<UCHAR *>(va) + alloc->ApertureMdlOffsetBytes;
            }
        }
    }
    if (alloc && alloc->PteVa && alloc->PteMdl) {
        const SIZE_T mdlLen = MmGetMdlByteCount(alloc->PteMdl);
        if (outBytes) *outBytes = (sz < mdlLen) ? sz : mdlLen;
        return static_cast<UCHAR *>(alloc->PteVa);
    }
    return nullptr;
}

} // namespace sunxi_wddm
