/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "wddm_render_internal.hxx"

namespace sunxi_wddm {

NTSTATUS APIENTRY WddmCreateProcess(HANDLE hAdapter, DXGKARG_CREATEPROCESS *p)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a || !p) return STATUS_INVALID_PARAMETER;
    auto *proc = static_cast<WddmProcess *>(
        ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(WddmProcess), kWddmPoolTag));
    if (!proc) return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(proc, sizeof(*proc));
    proc->Owner = a;
    proc->DxgkProcess = p->hDxgkProcess;
    proc->Flags = p->Flags.Value;
    p->hKmdProcess = proc;
    static volatile LONG s_procLog = 0;
    if (InterlockedIncrement(&s_procLog) <= 16) {
        SunxiGpuLog("SUNXI_KMD: CreateProcess #%ld hKmd=%p flags=0x%lx\n",
                    s_procLog, proc, p->Flags.Value);
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmDestroyProcess(HANDLE hAdapter, HANDLE hKmdProcess)
{
    auto *proc = static_cast<WddmProcess *>(hKmdProcess);
    if (!proc || proc->Owner != static_cast<Adapter *>(hAdapter)) return STATUS_INVALID_PARAMETER;
    ExFreePoolWithTag(proc, kWddmPoolTag);
    return STATUS_SUCCESS;
}

SIZE_T APIENTRY WddmGetRootPageTableSize(HANDLE hAdapter, DXGKARG_GETROOTPAGETABLESIZE *p)
{
    if (!hAdapter || !p || p->PhysicalAdapterIndex != 0u) return 0u;
    if (p->NumberOfPte > PVR_MMU_PC_ENTRIES) return 0u;
    p->NumberOfPte = PVR_MMU_PC_ENTRIES;
    return PAGE_SIZE;
}

VOID APIENTRY WddmSetRootPageTable(HANDLE hAdapter, const DXGKARG_SETROOTPAGETABLE *p)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!p || !p->hContext) return;
    auto *ctx = static_cast<WddmContext *>(p->hContext);
    ctx->RootPageTable = p->Address;
    ctx->RootEntries = p->NumEntries;
    static volatile LONG s_rootLog = 0;
    if (InterlockedIncrement(&s_rootLog) <= 16) {
        SunxiGpuLog("SUNXI_KMD: SetRootPageTable #%ld ctx=%p seg=%lu off=0x%llx entries=%u\n",
                    s_rootLog, ctx, p->Address.SegmentId, p->Address.SegmentOffset, p->NumEntries);
    }
}

VOID PteReleaseBacking(WddmAllocation *alloc)
{
    if (!alloc) return;
    PMDL oldMdl = nullptr;
    PVOID oldVa = nullptr;
    PPFN_NUMBER oldPfns = nullptr;
    if (g_ShareInit) ExAcquireFastMutex(&g_ShareLock);
    oldMdl = alloc->PteMdl;
    oldVa = alloc->PteVa;
    oldPfns = alloc->PtePfns;
    alloc->PteMdl = nullptr;
    alloc->PteVa = nullptr;
    alloc->PtePfns = nullptr;
    alloc->PteTotalPages = 0u;
    alloc->PteValidPages = 0u;
    alloc->PtePass = {};
    if (g_ShareInit) ExReleaseFastMutex(&g_ShareLock);
    if (oldVa && oldMdl) MmUnmapLockedPages(oldVa, oldMdl);
    if (oldMdl) IoFreeMdl(oldMdl);
    if (oldPfns) ExFreePoolWithTag(oldPfns, kWddmPoolTag);
}

NTSTATUS WddmUpdatePageTable(Adapter *a, const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *u)
{
    if (!a || !u) return STATUS_INVALID_PARAMETER;
    if (!GpuMmuActive() || u->UpdateMode != DXGK_PAGETABLEUPDATE_CPU_VIRTUAL ||
        u->PageTableLevel >= 3u || u->Flags.Use64KBPages) {
        return STATUS_NOT_SUPPORTED;
    }
    const UINT maxEntries = (u->PageTableLevel == 2u) ? PVR_MMU_PC_ENTRIES : PVR_MMU_PD_ENTRIES;
    if (!u->PageTableAddress.CpuVirtual || !u->pPageTableEntries ||
        u->StartIndex > maxEntries || u->NumPageTableEntries > maxEntries - u->StartIndex) {
        return STATUS_INVALID_PARAMETER;
    }

    static volatile LONG s_uptLog = 0;
    const LONG logIdx = InterlockedIncrement(&s_uptLog);
    if (logIdx <= 24) {
        const DXGK_PTE &first = u->pPageTableEntries[0];
        SunxiGpuLog(
            "SUNXI_KMD: UpdatePT #%ld lvl=%u start=%u cnt=%u rep=%u valid=%u seg=%u pa=0x%llx va=0x%llx\n",
            logIdx, u->PageTableLevel, u->StartIndex, u->NumPageTableEntries,
            u->Flags.Repeat ? 1u : 0u, static_cast<UINT>(first.Valid),
            static_cast<UINT>(first.Segment), static_cast<ULONGLONG>(first.PageAddress),
            static_cast<ULONGLONG>(u->FirstPteVirtualAddress));
    }

    if (u->PageTableLevel == 2u) {
        auto *dst = static_cast<uint32_t *>(u->PageTableAddress.CpuVirtual) + u->StartIndex;
        for (UINT i = 0u; i < u->NumPageTableEntries; ++i) {
            const DXGK_PTE *src = u->pPageTableEntries + (u->Flags.Repeat ? 0u : i);
            if (!src->Valid || src->Zero) {
                dst[i] = 0u;
            } else {
                const uint64_t pdPhys = static_cast<uint64_t>(src->PageTableAddress) << PVR_MMU_PAGE_SHIFT;
                dst[i] = PvrMmuEncodePce(pdPhys);
            }
        }
    } else if (u->PageTableLevel == 1u) {
        auto *dst = static_cast<uint64_t *>(u->PageTableAddress.CpuVirtual) + u->StartIndex;
        for (UINT i = 0u; i < u->NumPageTableEntries; ++i) {
            const DXGK_PTE *src = u->pPageTableEntries + (u->Flags.Repeat ? 0u : i);
            if (!src->Valid || src->Zero) {
                dst[i] = 0ULL;
            } else {
                const uint64_t ptPhys = static_cast<uint64_t>(src->PageTableAddress) << PVR_MMU_PAGE_SHIFT;
                dst[i] = PvrMmuEncodePde4k(ptPhys);
            }
        }
    } else {
        auto *dst = static_cast<uint64_t *>(u->PageTableAddress.CpuVirtual) + u->StartIndex;
        for (UINT i = 0u; i < u->NumPageTableEntries; ++i) {
            const DXGK_PTE *src = u->pPageTableEntries + (u->Flags.Repeat ? 0u : i);
            if (!src->Valid || src->Zero) {
                dst[i] = 0ULL;
            } else {
                uint64_t pagePhys = static_cast<uint64_t>(src->PageAddress) << PVR_MMU_PAGE_SHIFT;
                if (src->Segment == kWddmLocalVramSegId && HasLocalVramSegment(a)) {
                    pagePhys += static_cast<uint64_t>(a->VramPhys.QuadPart);
                }
                uint32_t flags = 0u;
                if (src->ReadOnly) flags |= PVR_MMU_FLAG_READ_ONLY;
                if (!src->CacheCoherent) flags |= PVR_MMU_FLAG_SLC_BYPASS;
                dst[i] = PvrMmuEncodePte4k(pagePhys, flags);
            }
        }
        /* Capture leaf PFNs of standard/redirection allocations (ShareToken bit 63), of shared Direct3D surfaces (they
         * get GPU addresses when GDI opens them, IDXGISurface1::GetDC: its commands run on these pages)
         * or Mesa VidMm-backed BOs (SUNXI_WDDM_ALLOC_MESA_BO) under GpuMmu. */
        WddmAllocation *stdAlloc = AsValidWddmAlloc(u->hAllocation);
        const bool isStdAlloc = stdAlloc && ((stdAlloc->ShareToken >> 63) != 0u ||
            (stdAlloc->ShareToken != 0u && !(stdAlloc->Flags & (SUNXI_WDDM_ALLOC_MESA_BO | SUNXI_WDDM_ALLOC_PRIMARY))));
        const bool isMesaVidMm = stdAlloc && ((stdAlloc->Flags & SUNXI_WDDM_ALLOC_MESA_BO) != 0u);
        if ((isStdAlloc || isMesaVidMm) &&
            stdAlloc->SizeBytes > 0u && stdAlloc->SizeBytes <= (64u << 20) && g_ShareInit) {
            ULONG totalPages = static_cast<ULONG>((stdAlloc->SizeBytes + PAGE_SIZE - 1u) >> PAGE_SHIFT);
            const ULONG startPage = static_cast<ULONG>(u->AllocationOffsetInBytes >> PAGE_SHIFT);
            if ((stdAlloc->Flags & SUNXI_WDDM_ALLOC_GDI) &&
                stdAlloc->GdiType == static_cast<ULONG>(D3DKMDT_GDISURFACE_EXISTINGSYSMEM)) {
                /* GDI's own memory need not start on a page: its rows can reach into one page more. */
                totalPages = stdAlloc->PteTotalPages ? stdAlloc->PteTotalPages
                                                     : max(totalPages, startPage + u->NumPageTableEntries);
            }
            if (isStdAlloc) {
                static volatile LONG s_stdPtLog = 0;
                if (InterlockedIncrement(&s_stdPtLog) <= 24) {
                    const DXGK_PTE &f0 = u->pPageTableEntries[0];
                    SunxiGpuLog(
                        "SUNXI_KMD: StdUpdatePT alloc=%p tok=0x%llx offPg=%lu cnt=%u/%lu rep=%u valid=%u zero=%u seg=%u cc=%u pfn=0x%llx\n",
                        stdAlloc, stdAlloc->ShareToken, startPage, u->NumPageTableEntries, totalPages,
                        u->Flags.Repeat ? 1u : 0u, static_cast<UINT>(f0.Valid), static_cast<UINT>(f0.Zero),
                        static_cast<UINT>(f0.Segment), static_cast<UINT>(f0.CacheCoherent),
                        static_cast<ULONGLONG>(f0.PageAddress));
                }
            }
            PMDL oldMdl = nullptr;
            PVOID oldVa = nullptr;
            bool needBuild = false;
            bool cacheCoherent = true;
            ULONG mesaRetargetBo = 0u;
            bool mesaPark = false;
            PPFN_NUMBER mesaPfnSnap = nullptr;
            ExAcquireFastMutex(&g_ShareLock);
            if (!stdAlloc->PtePfns && totalPages > 0u) {
                stdAlloc->PtePfns = static_cast<PPFN_NUMBER>(
                    ExAllocatePool2(POOL_FLAG_NON_PAGED, totalPages * sizeof(PFN_NUMBER), kWddmPoolTag));
                if (stdAlloc->PtePfns) {
                    stdAlloc->PteTotalPages = totalPages;
                    stdAlloc->PteValidPages = 0u;
                }
            }
            if (stdAlloc->PtePfns && stdAlloc->PteTotalPages == totalPages) {
                bool dirty = false;
                if (isStdAlloc) {
                    /* One list for all mappings of the surface: never mixes placements (wddm_pte_track.hxx). */
                    auto pfnOf = [u](unsigned long i) -> PFN_NUMBER {
                        const DXGK_PTE *src = u->pPageTableEntries + (u->Flags.Repeat ? 0u : i);
                        return (src->Valid && !src->Zero && src->Segment == 0u)
                            ? static_cast<PFN_NUMBER>(src->PageAddress) : 0u;
                    };
                    dirty = PteTrackUpdate(
                        &stdAlloc->PtePass, stdAlloc->PtePfns, totalPages, &stdAlloc->PteValidPages, u->hProcess,
                        static_cast<ULONGLONG>(u->FirstPteVirtualAddress) - (static_cast<ULONGLONG>(startPage) << PAGE_SHIFT),
                        startPage, u->NumPageTableEntries, pfnOf);
                    if (u->NumPageTableEntries && pfnOf(0u)) {
                        stdAlloc->PteCacheCoherent = (u->pPageTableEntries[0].CacheCoherent != 0u);
                    }
                    TraceLoggingWrite(SunxiTrace, "StdPte",
                        TraceLoggingHexUInt64(stdAlloc->ShareToken, "Token"), TraceLoggingPointer(u->hProcess, "Process"),
                        TraceLoggingHexUInt64(static_cast<ULONGLONG>(u->FirstPteVirtualAddress), "Va"),
                        TraceLoggingUInt32(startPage, "Page"), TraceLoggingUInt32(u->NumPageTableEntries, "Count"),
                        TraceLoggingUInt32(u->Flags.Repeat, "Repeat"), TraceLoggingHexUInt64(pfnOf(0u), "Pfn"),
                        TraceLoggingUInt32(static_cast<UINT>(u->pPageTableEntries[0].Segment), "Segment"),
                        TraceLoggingUInt32(stdAlloc->PteValidPages, "Valid"), TraceLoggingUInt32(totalPages, "Total"),
                        TraceLoggingBoolean(stdAlloc->PteMdl != nullptr, "Mapped"), TraceLoggingBoolean(dirty, "Lost"));
                }
                for (UINT i = 0u; !isStdAlloc && i < u->NumPageTableEntries; ++i) {
                    const ULONG pg = startPage + i;
                    if (pg >= totalPages) break;
                    const DXGK_PTE *src = u->pPageTableEntries + (u->Flags.Repeat ? 0u : i);
                    if (src->Valid && !src->Zero && src->Segment == 0u) {
                        const PFN_NUMBER pfn = static_cast<PFN_NUMBER>(src->PageAddress);
                        if (stdAlloc->PtePfns[pg] == 0u) {
                            ++stdAlloc->PteValidPages;
                        } else if (stdAlloc->PtePfns[pg] != pfn) {
                            dirty = true;
                        }
                        stdAlloc->PtePfns[pg] = pfn;
                        stdAlloc->PteCacheCoherent = (src->CacheCoherent != 0u);
                    } else {
                        if (stdAlloc->PtePfns[pg] != 0u) {
                            --stdAlloc->PteValidPages;
                            stdAlloc->PtePfns[pg] = 0u;
                            dirty = true;
                        }
                    }
                }
                if (isStdAlloc) {
                    if (dirty && stdAlloc->PteMdl) {
                        oldMdl = stdAlloc->PteMdl;
                        oldVa = stdAlloc->PteVa;
                        stdAlloc->PteMdl = nullptr;
                        stdAlloc->PteVa = nullptr;
                    }
                    if (!stdAlloc->PteMdl && stdAlloc->PteValidPages == totalPages) {
                        needBuild = true;
                        cacheCoherent = stdAlloc->PteCacheCoherent;
                    }
                } else if (isMesaVidMm && stdAlloc->MesaBoHandle != 0u && dirty) {
                    mesaRetargetBo = stdAlloc->MesaBoHandle;
                    if (stdAlloc->PteValidPages == totalPages) {
                        mesaPfnSnap = static_cast<PPFN_NUMBER>(
                            ExAllocatePool2(POOL_FLAG_NON_PAGED, totalPages * sizeof(PFN_NUMBER), kWddmPoolTag));
                        if (mesaPfnSnap) {
                            RtlCopyMemory(mesaPfnSnap, stdAlloc->PtePfns, totalPages * sizeof(PFN_NUMBER));
                        } else {
                            mesaPark = true;
                        }
                    } else {
                        mesaPark = true;
                    }
                }
            }
            ExReleaseFastMutex(&g_ShareLock);
            if (mesaRetargetBo != 0u) {
                const ULONG ch = SunxiGpuBoRetargetVidMm(
                    &a->Gpu.Mem, mesaRetargetBo, mesaPark ? nullptr : mesaPfnSnap, mesaPark ? 0u : totalPages);
                if (ch) SunxiGpuSubmitMarkMmuDirty(&a->Gpu, PVR_MMU_CACHE_FLAG_ALL);
                if (mesaPfnSnap) ExFreePoolWithTag(mesaPfnSnap, kWddmPoolTag);
            }
            if (oldMdl) {
                /* The GPU stops writing the old pages before DXGKRNL gets them back. */
                ZcRetargetGpuDst(a, stdAlloc, true);
                ZcReleaseIova(stdAlloc);
                if (oldVa) MmUnmapLockedPages(oldVa, oldMdl);
                IoFreeMdl(oldMdl);
            }
            if (needBuild) {
                PMDL mdl = IoAllocateMdl(nullptr, totalPages << PAGE_SHIFT, FALSE, FALSE, nullptr);
                if (mdl) {
                    mdl->MdlFlags = MDL_PAGES_LOCKED;
                    ExAcquireFastMutex(&g_ShareLock);
                    const bool stillReady = (stdAlloc->PtePfns && stdAlloc->PteTotalPages == totalPages &&
                                             stdAlloc->PteValidPages == totalPages && !stdAlloc->PteMdl);
                    if (stillReady) {
                        RtlCopyMemory(MmGetMdlPfnArray(mdl), stdAlloc->PtePfns, totalPages * sizeof(PFN_NUMBER));
                    }
                    ExReleaseFastMutex(&g_ShareLock);
                    PVOID va = nullptr;
                    if (stillReady) {
                        va = MmMapLockedPagesSpecifyCache(
                            mdl, KernelMode, cacheCoherent ? MmCached : MmWriteCombined,
                            nullptr, FALSE, NormalPagePriority | MdlMappingNoExecute);
                    }
                    if (va) {
                        bool published = false;
                        ExAcquireFastMutex(&g_ShareLock);
                        if (stdAlloc->PtePfns && stdAlloc->PteTotalPages == totalPages &&
                            stdAlloc->PteValidPages == totalPages && !stdAlloc->PteMdl) {
                            stdAlloc->PteMdl = mdl;
                            stdAlloc->PteVa = va;
                            published = true;
                        }
                        ExReleaseFastMutex(&g_ShareLock);
                        if (published) {
                            ZcRetargetGpuDst(a, stdAlloc, false);   /* offered pages follow to the new ones */
                            static volatile LONG s_stdMapLog = 0;
                            if (InterlockedIncrement(&s_stdMapLog) <= 16) {
                                SunxiGpuLog("SUNXI_KMD: StdPteBacked alloc=%p tok=0x%llx pages=%lu va=%p cc=%u\n",
                                            stdAlloc, stdAlloc->ShareToken, totalPages, va, cacheCoherent ? 1u : 0u);
                            }
                        } else {
                            MmUnmapLockedPages(va, mdl);
                            IoFreeMdl(mdl);
                        }
                    } else {
                        IoFreeMdl(mdl);
                        /* Not mapped: start again with the next mapping, not with these pages. */
                        ExAcquireFastMutex(&g_ShareLock);
                        if (!stdAlloc->PteMdl && stdAlloc->PtePfns) {
                            RtlZeroMemory(stdAlloc->PtePfns, stdAlloc->PteTotalPages * sizeof(PFN_NUMBER));
                            stdAlloc->PteValidPages = 0u;
                            stdAlloc->PtePass = {};
                        }
                        ExReleaseFastMutex(&g_ShareLock);
                    }
                }
            }
        }
    }
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmUpdateMonitorLinkInfo(HANDLE hAdapter, DXGKARG_UPDATEMONITORLINKINFO *p)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a || !p) return STATUS_INVALID_PARAMETER;
    if (p->VideoPresentTargetId < a->OutputCount) {
        const OutputSlot &out = a->Outputs[p->VideoPresentTargetId];
        auto &caps = p->MonitorLinkInfo.Capabilities;
        if (out.ColorCaps.bt2020_rgb || out.ColorCaps.dci_p3) {
            caps.WideColorSpace = 1u;
        }
        if (out.ColorCaps.hdr_st2084 || out.ColorCaps.hdr_hlg) {
            caps.HighColorSpace = 1u;
        }
        if (out.IsHdmi && (out.ColorCaps.bt2020_rgb || out.ColorCaps.hdr_st2084 || out.ColorCaps.hdr_hlg)) {
            caps.DynamicColorSpace = 1u;
        }
        SunxiGpuLog(
            "SUNXI_KMD: UpdateMonitorLinkInfo tgt=%lu bt2020=%u hdr10=%u hlg=%u dc10=%u caps=0x%lx\n",
            p->VideoPresentTargetId,
            out.ColorCaps.bt2020_rgb ? 1u : 0u,
            out.ColorCaps.hdr_st2084 ? 1u : 0u,
            out.ColorCaps.hdr_hlg ? 1u : 0u,
            out.ColorCaps.deep_color_10b ? 1u : 0u,
            caps.Value);
    }
    return STATUS_SUCCESS;
}

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_5)
NTSTATUS APIENTRY WddmSetTargetAdjustedColorimetry2(
    HANDLE hAdapter,
    DXGKARG_SETTARGETADJUSTEDCOLORIMETRY2 *p)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a || !p || p->TargetId >= a->OutputCount) return STATUS_INVALID_PARAMETER;

    OutputSlot &out = a->Outputs[p->TargetId];
    const DXGK_COLORIMETRY &c = p->AdjustedColorimetry;
    DOD_HDMI_COLOR_STATE cs = {};
    cs.Bt2020 = (c.StandardColorimetryFlags.BT2020RGB != 0u || c.StandardColorimetryFlags.BT2020YCC != 0u);
    cs.Hdr10 = (c.StandardColorimetryFlags.ST2084 != 0u);
    cs.Hlg = false;
    cs.DeepColor10 = out.ColorCaps.deep_color_10b;
    cs.SdrWhiteNits = p->SdrWhiteLevel;
    cs.MaxLuminanceNits = c.MaxLuminance / 10000u;
    cs.MinLuminanceTenThous = c.MinLuminance;
    cs.MaxFallNits = c.MaxFullFrameLuminance / 10000u;
    /* Convert WDDM 12-bit 0..4095 (0.000244) or 10-bit chromaticity to CTA-861.3 0.00002 units (0..50000). */
    auto toCta = [](UINT v) -> USHORT {
        if (v == 0u) return 0u;
        const ULONGLONG scaled = (static_cast<ULONGLONG>(v) * 50000ULL + 2047ULL) / 4095ULL;
        return static_cast<USHORT>(scaled > 50000ULL ? 50000ULL : scaled);
    };
    cs.Rx = toCta(c.RedPoint.cx);   cs.Ry = toCta(c.RedPoint.cy);
    cs.Gx = toCta(c.GreenPoint.cx); cs.Gy = toCta(c.GreenPoint.cy);
    cs.Bx = toCta(c.BluePoint.cx);  cs.By = toCta(c.BluePoint.cy);
    cs.Wx = toCta(c.WhitePoint.cx); cs.Wy = toCta(c.WhitePoint.cy);
    out.ActiveColor = cs;

    if (p->TargetId == a->HdmiTargetId && a->Pipe.MappedAll && a->Pipe.Hdmi) {
        PipelineProgramHdmiColorimetry(&a->Pipe, out.IsHdmi, &out.ActiveColor);
    }
    SunxiGpuLog(
        "SUNXI_KMD: SetTargetAdjustedColorimetry2 tgt=%lu bt2020=%u hdr10=%u sdrWhite=%u maxLum=%lu maxFall=%lu\n",
        p->TargetId, cs.Bt2020 ? 1u : 0u, cs.Hdr10 ? 1u : 0u,
        p->SdrWhiteLevel, cs.MaxLuminanceNits, cs.MaxFallNits);
    return STATUS_SUCCESS;
}
#endif

NTSTATUS APIENTRY WddmValidateUpdateAllocationProperty(
    HANDLE hAdapter,
    const DXGKARG_VALIDATEUPDATEALLOCPROPERTY *p)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(p);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmCreateDevice(HANDLE hAdapter, DXGKARG_CREATEDEVICE *p)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a || !p) return STATUS_INVALID_PARAMETER;

    auto *dev = static_cast<WddmDevice *>(
        ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(WddmDevice), kWddmPoolTag));
    if (!dev) return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(dev, sizeof(*dev));

    dev->Owner = a;
    dev->DxgkDevice = p->hDevice;
    dev->Process = GpuMmuActive() ? static_cast<WddmProcess *>(p->hKmdProcess) : nullptr;
    dev->Flags = p->Flags.Value;
    p->hDevice = dev;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmDestroyDevice(HANDLE hDevice)
{
    if (hDevice) ExFreePoolWithTag(hDevice, kWddmPoolTag);
    return STATUS_SUCCESS;
}

} // namespace sunxi_wddm
