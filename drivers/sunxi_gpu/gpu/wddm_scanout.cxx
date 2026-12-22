/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "wddm_render_internal.hxx"

namespace sunxi_wddm {

/*
 * Direct scan-out (sunxi_gpu_uapi.h): primaries the user-mode driver renders
 * into a contiguous BO. A flip of such a primary points the display engine
 * at the BO instead of copying the frame into the carve-out.
 *
 * Written at PASSIVE_LEVEL under g_ScanoutLock (escape, DestroyAllocation,
 * the GPU watchdog, StopAdapter); read by SetVidPnSourceAddress at any IRQL
 * without a lock, through the sequence count: odd while a writer is inside,
 * and a reader that saw it move takes the copy path for that one flip.
 *
 * A binding holds one pin on its BO (SunxiGpuBoPinContiguous). When it is
 * taken away while the display engine still shows the BO, the pin moves to
 * g_ScanoutRetiring and is dropped once a flip moved the screen elsewhere:
 * the pages on screen are never freed or reused.
 */
struct ScanoutBinding {
    UINT64 Key;        /* 0 = free */
    ULONGLONG Phys;
    ULONG Bo;
    ULONG Width;
    ULONG Height;
    ULONG Pitch;
    ULONG Flags;       /* SUNXI_GPU_SCANOUT_FLAG_* */
    ULONG HeaderBytes; /* >0 when SUNXI_GPU_SCANOUT_FLAG_TFBC_16X4 */
    HANDLE OwnerPid;   /* owning process for user-initiated unbind authorization */
    volatile ULONGLONG LastFlip100ns; /* stamped only when actually flipped onto DE352 */
};
struct ScanoutRetiring {
    UINT64 Key;        /* of the binding it was, for the on_screen answer */
    ULONGLONG Phys;    /* 0 = free */
    ULONG Bo;
};
constexpr ULONG kScanoutBindings = 64u;     /* DWM primaries + MPO overlay swapchain buffers */
constexpr ULONG kScanoutRetiring = 32u;
ScanoutBinding g_Scanout[kScanoutBindings] = {};
ScanoutRetiring g_ScanoutRetiring[kScanoutRetiring] = {};
volatile LONG g_ScanoutSeq = 0;
volatile LONG g_ScanoutReaders = 0;     /* flips between looking a binding up and publishing ActivePhys */
KSPIN_LOCK g_ScanoutSpin = 0;           /* writers; taken at PASSIVE_LEVEL only */
Adapter *volatile g_ScanoutAdapter = nullptr; /* for the GPU watchdog's sweep; set while the adapter runs */
volatile LONG g_StatFlipDirect = 0;     /* flips that scanned a bound BO out, since the last "console frames" line */
volatile LONG g_StatFlipDirectTfbd = 0; /* subset of direct flips decoded by DE352 hardware TFBD (16x4) */
volatile LONG g_LogScanout = 0;
volatile LONG g_LogScanoutRefused = 0;

bool ScanoutOnScreen(const Adapter *a, ULONGLONG phys)
{
    if (!a || !phys) return false;
    for (ULONG i = 0u; i < DOD_MAX_SOURCES; ++i) {
        if (a->Sources[i].ActivePhys == phys) return true;
        const ULONG n = a->Sources[i].OverlayCount;
        for (ULONG k = 0u; k < n && k < DE352_MAX_PLANES_PER_DISP; ++k) {
            if (a->Sources[i].Overlays[k].enabled && a->Sources[i].Overlays[k].phys_addr[0] == phys) {
                return true;
            }
        }
    }
    return false;
}

/*
 * Any IRQL (SetVidPnSourceAddress). The caller holds g_ScanoutReaders up
 * while it looks up and until it stored the address in ActivePhys.
 */
bool ScanoutIsActiveMpo(UINT64 key)
{
    if (!key) return false;
    const ULONGLONG now = KeQueryInterruptTime();
    bool active = false;
    KIRQL irql;
    KeAcquireSpinLock(&g_ScanoutSpin, &irql);
    for (ULONG i = 0u; i < kScanoutBindings; ++i) {
        if (g_Scanout[i].Key == key) {
            const ULONGLONG t = g_Scanout[i].LastFlip100ns;
            if (t != 0ULL && now >= t && (now - t) < 2500000ULL) {
                active = true;
            }
            break;
        }
    }
    KeReleaseSpinLock(&g_ScanoutSpin, irql);
    return active;
}

bool ScanoutLookup(UINT64 key, ULONG width, ULONG height, ULONG pitch, ULONGLONG *outPhys, ULONG *outFlags, bool markFlip)
{
    if (!key) return false;
    const LONG seq = InterlockedCompareExchange(&g_ScanoutSeq, 0, 0);
    if (seq & 1) return false;
    ULONGLONG phys = 0ULL;
    ULONG flags = 0u;
    for (ULONG i = 0u; i < kScanoutBindings; ++i) {
        volatile ScanoutBinding *b = &g_Scanout[i];
        if (b->Key == key) {
            if (b->Width == width && b->Height == height && b->Pitch == pitch) {
                phys = b->Phys;
                flags = b->Flags;
                if (markFlip) b->LastFlip100ns = KeQueryInterruptTime();
            }
            break;
        }
    }
    KeMemoryBarrier();
    if (InterlockedCompareExchange(&g_ScanoutSeq, 0, 0) != seq || !phys) return false;
    *outPhys = phys;
    if (outFlags) *outFlags = flags;
    return true;
}

/*
 * g_ScanoutSpin held. Takes the binding out of the table; returns the BO to
 * unpin once the lock is released, or 0 if its pin moved to the retiring
 * list because the display engine still shows the pages.
 */
ULONG ScanoutDetachLocked(const Adapter *a, ScanoutBinding *slot)
{
    if (!slot->Key) return 0u;
    const ScanoutBinding old = *slot;
    InterlockedIncrement(&g_ScanoutSeq);
    RtlZeroMemory(slot, sizeof(*slot));
    InterlockedIncrement(&g_ScanoutSeq);
    /* A flip that found the binding just before stores ActivePhys within a few instructions. */
    while (InterlockedCompareExchange(&g_ScanoutReaders, 0, 0) != 0) YieldProcessor();
    if (!ScanoutOnScreen(a, old.Phys)) return old.Bo;
    for (ULONG i = 0u; i < kScanoutRetiring; ++i) {
        if (!g_ScanoutRetiring[i].Phys) {
            g_ScanoutRetiring[i].Key = old.Key;
            g_ScanoutRetiring[i].Bo = old.Bo;
            g_ScanoutRetiring[i].Phys = old.Phys;
            return 0u;
        }
    }
    /* No room: the pin stays for good, which keeps the pages on screen valid (8 MiB lost). */
    SunxiGpuLog("SUNXI_KMD: scan-out: retiring list full, BO %lu stays pinned\n", old.Bo);
    return 0u;
}

/* PASSIVE_LEVEL. Drops the pins of retired BOs the screen has left. */
VOID ScanoutSweep(Adapter *a)
{
    if (!a) return;
    ULONG unpin[kScanoutRetiring] = {};
    ULONG n = 0u;
    KIRQL irql;
    KeAcquireSpinLock(&g_ScanoutSpin, &irql);
    for (ULONG i = 0u; i < kScanoutRetiring; ++i) {
        if (g_ScanoutRetiring[i].Phys && !ScanoutOnScreen(a, g_ScanoutRetiring[i].Phys)) {
            unpin[n++] = g_ScanoutRetiring[i].Bo;
            RtlZeroMemory(&g_ScanoutRetiring[i], sizeof(g_ScanoutRetiring[i]));
        }
    }
    KeReleaseSpinLock(&g_ScanoutSpin, irql);
    for (ULONG i = 0u; i < n; ++i) SunxiGpuBoUnpin(&a->Gpu.Mem, unpin[i]);
}

/* PASSIVE_LEVEL. True while pages that were bound to key are still shown (and kept). */
bool ScanoutUnbind(Adapter *a, UINT64 key, HANDLE requiredPid)
{
    if (!a || !key) return false;
    ScanoutSweep(a);
    ULONG unpin = 0u;
    bool shown = false;
    KIRQL irql;
    KeAcquireSpinLock(&g_ScanoutSpin, &irql);
    for (ULONG i = 0u; i < kScanoutBindings; ++i) {
        if (g_Scanout[i].Key == key) {
            if (requiredPid != nullptr && g_Scanout[i].OwnerPid != nullptr && g_Scanout[i].OwnerPid != requiredPid) {
                break;
            }
            unpin = ScanoutDetachLocked(a, &g_Scanout[i]);
            break;
        }
    }
    for (ULONG i = 0u; i < kScanoutRetiring; ++i) {
        if (g_ScanoutRetiring[i].Phys && g_ScanoutRetiring[i].Key == key) shown = true;
    }
    KeReleaseSpinLock(&g_ScanoutSpin, irql);
    if (unpin) SunxiGpuBoUnpin(&a->Gpu.Mem, unpin);
    return shown;
}

/*
 * PASSIVE_LEVEL. Switches the display engine to scan out through the IOMMU
 * (Parameters\ScanoutIommu, default 1), once: first every address it may be
 * reading now is mapped at itself (the carve-out, the firmware framebuffer,
 * what each source shows, every bound BO). Not while a source shows memory
 * above 4 GiB (no identity mapping there): tried again at the next bind.
 */
bool ScanoutEnableTranslation(Adapter *a)
{
    if (SunxiGpuDisplayTranslating()) return true;
    if (!g_SunxiScanoutIommu || !a) return false;
    ULONGLONG ranges[2 + 2 * DOD_MAX_SOURCES + kScanoutBindings][2] = {};
    ULONG n = 0u;
    ranges[n][0] = static_cast<ULONGLONG>(a->VramPhys.QuadPart);
    ranges[n++][1] = a->VramBytes;
    ranges[n][0] = a->Firmware.Base;
    ranges[n++][1] = a->Firmware.Bytes;
    for (ULONG i = 0u; i < DOD_MAX_SOURCES; ++i) {
        if (a->Sources[i].Cursor.Allocated && a->Sources[i].Cursor.Phys.QuadPart > 0 &&
            static_cast<ULONGLONG>(a->Sources[i].Cursor.Phys.QuadPart) + a->Sources[i].Cursor.Bytes <= 0x100000000ULL) {
            ranges[n][0] = static_cast<ULONGLONG>(a->Sources[i].Cursor.Phys.QuadPart);
            ranges[n++][1] = a->Sources[i].Cursor.Bytes;
        }
        const ULONGLONG p = a->Sources[i].ActivePhys;
        const ULONG hdr = a->Sources[i].ActiveTfbc16x4
            ? De352Tfbc16x4HeaderBytes(a->Sources[i].Layout.width, a->Sources[i].Layout.height)
            : 0u;
        const ULONGLONG b = static_cast<ULONGLONG>(a->Sources[i].Layout.pitch) * a->Sources[i].Layout.height + hdr;
        if (!p || !b || p < 0x40000000ULL) continue;
        if (p + b > 0x100000000ULL) {
            SunxiGpuLog("SUNXI_KMD: ScanoutEnableTranslation refused: src %lu ActivePhys 0x%llx (+0x%llx) > 4 GiB\n",
                        i, p, b);
            return false;
        }
        ranges[n][0] = p;
        ranges[n++][1] = b;
    }
    KIRQL irql;
    KeAcquireSpinLock(&g_ScanoutSpin, &irql);
    for (ULONG i = 0u; i < kScanoutBindings; ++i) {
        if (!g_Scanout[i].Key || !g_Scanout[i].Phys || g_Scanout[i].Phys < 0x40000000ULL) continue;
        const ULONGLONG b = static_cast<ULONGLONG>(g_Scanout[i].Pitch) * g_Scanout[i].Height + g_Scanout[i].HeaderBytes;
        if (g_Scanout[i].Phys + b > 0x100000000ULL) {
            const ULONGLONG badP = g_Scanout[i].Phys;
            KeReleaseSpinLock(&g_ScanoutSpin, irql);
            SunxiGpuLog("SUNXI_KMD: ScanoutEnableTranslation refused: bound slot %lu Phys 0x%llx (+0x%llx) > 4 GiB\n",
                        i, badP, b);
            return false;
        }
        ranges[n][0] = g_Scanout[i].Phys;
        ranges[n++][1] = b;
    }
    KeReleaseSpinLock(&g_ScanoutSpin, irql);
    return NT_SUCCESS(SunxiGpuIommuDisplayTranslate(ranges, n));
}

/* PASSIVE_LEVEL, in the context of the calling process (DxgkDdiEscape). */
NTSTATUS ScanoutBind(Adapter *a, const SUNXI_GPU_ESC_SCANOUT_BIND *r)
{
    if (r->width == 0u || r->height == 0u || r->width > 8192u || r->height > 8192u ||
        r->pitch < r->width * 4u || r->pitch > 65536u || (r->pitch & 3u) != 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    constexpr ULONG kKnownFlags = SUNXI_GPU_SCANOUT_FLAG_TFBC_16X4 | SUNXI_GPU_SCANOUT_FLAG_RGBA;
    if ((r->flags & ~kKnownFlags) != 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    const bool tfbc = (r->flags & SUNXI_GPU_SCANOUT_FLAG_TFBC_16X4) != 0u;
    if (tfbc) {
        if (g_SunxiGpuScanoutTfbd == 0u) return STATUS_NOT_SUPPORTED;
        /* DE352 Mode 1 UCH0/1 RGB line buffer is 2560 px; VI0 supports up to 4096 px. */
        if (r->width > g_SunxiGpuScanoutTfbdMaxWidth) return STATUS_NOT_SUPPORTED;
        if ((r->width & 15u) != 0u || (r->height & 3u) != 0u || r->pitch != r->width * 4u) {
            return STATUS_INVALID_PARAMETER;
        }
    }
    const ULONG headerBytes = tfbc ? De352Tfbc16x4HeaderBytes(r->width, r->height) : 0u;
    ScanoutSweep(a);

    /* Every present of a bound primary comes here: nothing to do then. */
    bool same = false;
    KIRQL irql;
    KeAcquireSpinLock(&g_ScanoutSpin, &irql);
    for (ULONG i = 0u; i < kScanoutBindings; ++i) {
        if (g_Scanout[i].Key == r->key) {
            same = g_Scanout[i].Bo == r->bo_handle && g_Scanout[i].Width == r->width &&
                   g_Scanout[i].Height == r->height && g_Scanout[i].Pitch == r->pitch &&
                   g_Scanout[i].Flags == r->flags;
            break;
        }
    }
    KeReleaseSpinLock(&g_ScanoutSpin, irql);
    if (same) return STATUS_SUCCESS;

    ULONGLONG phys = 0ULL, size = 0ULL;
    NTSTATUS st = SunxiGpuBoPinContiguous(&a->Gpu.Mem, r->bo_handle, &phys, &size);
    if (!NT_SUCCESS(st)) {
        if (InterlockedIncrement(&g_LogScanoutRefused) <= 8) {
            SunxiGpuLog("SUNXI_KMD: scan-out: primary key 0x%llx: BO %lu cannot be pinned (0x%08lx); it is copied\n",
                        r->key, r->bo_handle, static_cast<ULONG>(st));
        }
        return st;
    }
    if (static_cast<ULONGLONG>(r->pitch) * r->height + headerBytes > size || phys == 0ULL) {
        SunxiGpuBoUnpin(&a->Gpu.Mem, r->bo_handle);
        return STATUS_INVALID_PARAMETER;
    }
    /*
     * Below DRAM: an IOVA (a CONTIGUOUS BO the memory manager could only
     * give as scattered pages behind the IOMMU). Scanned out as is when the
     * display engine translates (1.0.0.216); otherwise it reads physical
     * addresses, and the BO is copied like any BO that is not pinned.
     * A physical run the engine reads through the IOMMU must be mapped at
     * itself (below 4 GiB), else it is copied too.
     */
    const bool translating = phys < 0x40000000ULL ? ScanoutEnableTranslation(a) : SunxiGpuDisplayTranslating();
    bool reachable = phys >= 0x40000000ULL;
    if (translating) {
        reachable = phys < 0x40000000ULL ||
                    (phys + size <= 0x100000000ULL && NT_SUCCESS(SunxiGpuIommuMapIdentity(phys, size)));
    }
    if (!reachable) {
        SunxiGpuBoUnpin(&a->Gpu.Mem, r->bo_handle);
        if (InterlockedIncrement(&g_LogScanoutRefused) <= 8) {
            SunxiGpuLog("SUNXI_KMD: scan-out: primary key 0x%llx: BO %lu at 0x%llx is out of the display engine's reach; it is copied\n",
                        r->key, r->bo_handle, phys);
        }
        return STATUS_NOT_SUPPORTED;
    }

    ULONG unpinOld = 0u;
    KeAcquireSpinLock(&g_ScanoutSpin, &irql);
    ScanoutBinding *slot = nullptr;
    for (ULONG i = 0u; i < kScanoutBindings; ++i) {
        if (g_Scanout[i].Key == r->key) { slot = &g_Scanout[i]; break; }
    }
    if (slot) {
        unpinOld = ScanoutDetachLocked(a, slot);   /* another BO or another layout */
    } else {
        for (ULONG i = 0u; i < kScanoutBindings; ++i) {
            if (!g_Scanout[i].Key) { slot = &g_Scanout[i]; break; }
        }
    }
    if (slot) {
        InterlockedIncrement(&g_ScanoutSeq);
        slot->Phys = phys;
        slot->Bo = r->bo_handle;
        slot->Width = r->width;
        slot->Height = r->height;
        slot->Pitch = r->pitch;
        slot->Flags = r->flags;
        slot->HeaderBytes = headerBytes;
        slot->OwnerPid = PsGetCurrentProcessId();
        slot->LastFlip100ns = 0ULL;
        slot->Key = r->key;
        InterlockedIncrement(&g_ScanoutSeq);
    } else {
        st = STATUS_INSUFFICIENT_RESOURCES;
    }
    KeReleaseSpinLock(&g_ScanoutSpin, irql);
    if (unpinOld) SunxiGpuBoUnpin(&a->Gpu.Mem, unpinOld);
    if (!NT_SUCCESS(st)) {
        SunxiGpuBoUnpin(&a->Gpu.Mem, r->bo_handle);
        if (InterlockedIncrement(&g_LogScanoutRefused) <= 8) {
            SunxiGpuLog("SUNXI_KMD: scan-out: primary key 0x%llx: all %lu bindings are in use; it is copied\n",
                        r->key, kScanoutBindings);
        }
        return st;
    }
    if (InterlockedIncrement(&g_LogScanout) <= 16) {
        SunxiGpuLog(
            "SUNXI_KMD: scan-out: primary key 0x%llx is BO %lu at 0x%llx, %lux%lu pitch %lu %s(hdr %lu, pid %lu)\n",
            r->key, r->bo_handle, phys, r->width, r->height, r->pitch,
            tfbc ? "TFBC16x4 " : "linear ", headerBytes,
            static_cast<ULONG>(reinterpret_cast<ULONG_PTR>(PsGetCurrentProcessId())));
    }
    return STATUS_SUCCESS;
}

/* PASSIVE_LEVEL: bind an exported shared GPU BO (alloc->ShareToken) into g_Scanout for zero-copy MPO. */
bool ScanoutBindExported(Adapter *a, const WddmAllocation *alloc)
{
    if (!a || !alloc || !alloc->ShareToken || alloc->Width == 0u || alloc->Height == 0u || alloc->Pitch == 0u) {
        return false;
    }
    const UINT64 key = alloc->ShareToken;
    ULONGLONG existingPhys = 0ULL;
    if (ScanoutLookup(key, alloc->Width, alloc->Height, alloc->Pitch, &existingPhys)) {
        return true;
    }
    ULONGLONG phys = 0ULL, size = 0ULL;
    ULONG boHandle = 0u, boFlags = 0u;
    if (!NT_SUCCESS(SunxiGpuBoPinExportEx(&a->Gpu.Mem, key, &phys, &size, &boHandle, &boFlags))) {
        return false;
    }
    ULONG scanFlags = 0u;
    ULONG hdrBytes = 0u;
    if ((boFlags & SUNXI_GPU_BO_FLAG_TFBC_16X4) != 0u) {
        const ULONG maxTfbdW = g_SunxiGpuScanoutTfbdMaxWidth;
        if (!g_SunxiGpuScanoutTfbd || alloc->Format == kFmtNv12 || alloc->Width > maxTfbdW ||
            (alloc->Width & 15u) != 0u || (alloc->Height & 3u) != 0u) {
            SunxiGpuBoUnpin(&a->Gpu.Mem, boHandle);
            return false;
        }
        hdrBytes = De352Tfbc16x4HeaderBytes(alloc->Width, alloc->Height);
        scanFlags = SUNXI_GPU_SCANOUT_FLAG_TFBC_16X4 |
                    (IsRgbaOrder(alloc->Format) ? SUNXI_GPU_SCANOUT_FLAG_RGBA : 0u);
    }
    const ULONGLONG needBytes = static_cast<ULONGLONG>(hdrBytes) + static_cast<ULONGLONG>(WddmAllocTotalBytes(alloc));
    if (needBytes > size || phys == 0ULL) {
        SunxiGpuBoUnpin(&a->Gpu.Mem, boHandle);
        return false;
    }
    const bool translating = phys < 0x40000000ULL ? ScanoutEnableTranslation(a) : SunxiGpuDisplayTranslating();
    bool reachable = phys >= 0x40000000ULL;
    if (translating) {
        reachable = phys < 0x40000000ULL ||
                    (phys + size <= 0x100000000ULL && NT_SUCCESS(SunxiGpuIommuMapIdentity(phys, size)));
    }
    if (!reachable) {
        SunxiGpuBoUnpin(&a->Gpu.Mem, boHandle);
        return false;
    }
    ULONG unpinOld = 0u;
    bool ok = false;
    KIRQL irql;
    KeAcquireSpinLock(&g_ScanoutSpin, &irql);
    ScanoutBinding *slot = nullptr;
    for (ULONG i = 0u; i < kScanoutBindings; ++i) {
        if (g_Scanout[i].Key == key) { slot = &g_Scanout[i]; break; }
    }
    if (slot) {
        unpinOld = ScanoutDetachLocked(a, slot);
    } else {
        for (ULONG i = 0u; i < kScanoutBindings; ++i) {
            if (!g_Scanout[i].Key) { slot = &g_Scanout[i]; break; }
        }
    }
    if (slot) {
        InterlockedIncrement(&g_ScanoutSeq);
        slot->Phys = phys;
        slot->Bo = boHandle;
        slot->Width = alloc->Width;
        slot->Height = alloc->Height;
        slot->Pitch = alloc->Pitch;
        slot->Flags = scanFlags;
        slot->HeaderBytes = hdrBytes;
        slot->LastFlip100ns = 0ULL;
        slot->Key = key;
        InterlockedIncrement(&g_ScanoutSeq);
        ok = true;
    }
    KeReleaseSpinLock(&g_ScanoutSpin, irql);
    if (unpinOld) SunxiGpuBoUnpin(&a->Gpu.Mem, unpinOld);
    if (!ok) SunxiGpuBoUnpin(&a->Gpu.Mem, boHandle);
    return ok;
}

/* PASSIVE_LEVEL, the adapter stops: nothing is shown from a BO any more. */
VOID ScanoutDropAll(Adapter *a)
{
    ULONG unpin[kScanoutBindings + kScanoutRetiring] = {};
    ULONG n = 0u;
    KIRQL irql;
    KeAcquireSpinLock(&g_ScanoutSpin, &irql);
    InterlockedIncrement(&g_ScanoutSeq);
    for (ULONG i = 0u; i < kScanoutBindings; ++i) {
        if (g_Scanout[i].Key) unpin[n++] = g_Scanout[i].Bo;
    }
    RtlZeroMemory(g_Scanout, sizeof(g_Scanout));
    InterlockedIncrement(&g_ScanoutSeq);
    for (ULONG i = 0u; i < kScanoutRetiring; ++i) {
        if (g_ScanoutRetiring[i].Phys) unpin[n++] = g_ScanoutRetiring[i].Bo;
    }
    RtlZeroMemory(g_ScanoutRetiring, sizeof(g_ScanoutRetiring));
    KeReleaseSpinLock(&g_ScanoutSpin, irql);
    if (a) {
        for (ULONG i = 0u; i < n; ++i) SunxiGpuBoUnpin(&a->Gpu.Mem, unpin[i]);
    }
}

} // namespace sunxi_wddm
