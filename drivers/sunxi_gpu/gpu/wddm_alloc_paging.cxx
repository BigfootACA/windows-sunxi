/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "wddm_render_internal.hxx"

namespace sunxi_wddm {

/* Kernel time per DDI (us summed and calls), traced with every "console frames" line. */
volatile LONG64 g_DdiUs[kDdiCount];
volatile LONG g_DdiCalls[kDdiCount];

NTSTATUS APIENTRY WddmCreateContext(HANDLE hDevice, DXGKARG_CREATECONTEXT *p)
{
    auto *dev = static_cast<WddmDevice *>(hDevice);
    if (!dev || !p) return STATUS_INVALID_PARAMETER;

    auto *ctx = static_cast<WddmContext *>(
        ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(WddmContext), kWddmPoolTag));
    if (!ctx) return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(ctx, sizeof(*ctx));

    const ULONG apSeg = ApertureSegmentId(dev->Owner);
    ctx->Magic = kWddmCtxMagic;
    ctx->Device = dev;
    ctx->OwnerPid = PsGetCurrentProcessId();
    ctx->NodeOrdinal = p->NodeOrdinal;
    ctx->EngineAffinity = p->EngineAffinity;
    ctx->Flags = p->Flags.Value;
    if (p->Flags.GdiContext) dev->Gdi = true;

    bool isVidSch = false;
    if (p->Flags.VirtualAddressing && p->pPrivateDriverData &&
        p->PrivateDriverDataSize >= sizeof(SUNXI_WDDM_VIDSCH_CTX_PRIV)) {
        const auto *cp = static_cast<const SUNXI_WDDM_VIDSCH_CTX_PRIV *>(p->pPrivateDriverData);
        if (cp->magic == SUNXI_WDDM_VIDSCH_CTX_MAGIC && cp->version == 1u) {
            if (VidSchEnsureWorker()) {
                isVidSch = true;
                ctx->IsVidSchSubmit = true;
                InterlockedIncrement(&g_VidSchActiveContexts);
            }
        }
    }

    p->hContext = ctx;
    p->ContextInfo.DmaBufferSize = kWddmDmaBufBytes;
    p->ContextInfo.DmaBufferSegmentSet = (1u << (apSeg - 1u));
    /* GDI contexts: WddmRenderGdi hands its batch over in the private data. */
    p->ContextInfo.DmaBufferPrivateDataSize =
        isVidSch ? 4096u : (p->Flags.VirtualAddressing && !p->Flags.GdiContext ? 0u : 64u);
    p->ContextInfo.AllocationListSize = 64u;
    p->ContextInfo.PatchLocationListSize = 64u;
    if (GpuMmuActive() && p->Flags.VirtualAddressing) {
        static volatile LONG s_vctxLog = 0;
        if (InterlockedIncrement(&s_vctxLog) <= 16) {
            SunxiGpuLog("SUNXI_KMD: CreateContextVirtual #%ld ctx=%p node=%u flags=0x%lx vidsch=%u pid=%lu\n",
                        s_vctxLog, ctx, p->NodeOrdinal, p->Flags.Value, isVidSch ? 1u : 0u,
                        HandleToULong(ctx->OwnerPid));
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmDestroyContext(HANDLE hContext)
{
    if (hContext) {
        auto *ctx = static_cast<WddmContext *>(hContext);
        if (ctx->Magic == kWddmCtxMagic) {
            if (ctx->IsVidSchSubmit) InterlockedDecrement(&g_VidSchActiveContexts);
            ctx->Magic = 0u;
        }
        ExFreePoolWithTag(hContext, kWddmPoolTag);
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmGetStandardAllocationDriverData(
    HANDLE hAdapter,
    DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *p)
{
    UNREFERENCED_PARAMETER(hAdapter);
    if (!p) return STATUS_INVALID_PARAMETER;
    p->AllocationPrivateDriverDataSize = sizeof(SUNXI_WDDM_ALLOC_PRIV);
    p->ResourcePrivateDriverDataSize = 0u;
    if (p->pAllocationPrivateDriverData) {
        auto *priv = static_cast<SUNXI_WDDM_ALLOC_PRIV *>(p->pAllocationPrivateDriverData);
        RtlZeroMemory(priv, sizeof(*priv));
        priv->magic = SUNXI_WDDM_ALLOC_MAGIC;
        priv->mip_levels = 1u;
        priv->array_size = 1u;
        if (p->StandardAllocationType == D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE &&
            p->pCreateSharedPrimarySurfaceData) {
            const auto *s = p->pCreateSharedPrimarySurfaceData;
            priv->flags = SUNXI_WDDM_ALLOC_PRIMARY | SUNXI_WDDM_ALLOC_SHARED;
            priv->width = s->Width;
            priv->height = s->Height;
            priv->d3dddi_format = static_cast<uint32_t>(s->Format);
            priv->vidpn_source_id = s->VidPnSourceId;
            priv->pitch = (s->Width * 4u + 63u) & ~63u;
            priv->size_bytes = (static_cast<uint64_t>(priv->pitch) * priv->height + 4095ull) & ~4095ull;
        } else if (p->StandardAllocationType == D3DKMDT_STANDARDALLOCATION_SHADOWSURFACE &&
                   p->pCreateShadowSurfaceData) {
            auto *s = p->pCreateShadowSurfaceData;
            priv->flags = SUNXI_WDDM_ALLOC_SHADOW;
            priv->width = s->Width;
            priv->height = s->Height;
            priv->d3dddi_format = static_cast<uint32_t>(s->Format);
            priv->pitch = (s->Width * 4u + 63u) & ~63u;
            priv->size_bytes = (static_cast<uint64_t>(priv->pitch) * priv->height + 4095ull) & ~4095ull;
            s->Pitch = priv->pitch;
        } else if (p->StandardAllocationType == D3DKMDT_STANDARDALLOCATION_STAGINGSURFACE &&
                   p->pCreateStagingSurfaceData) {
            auto *s = p->pCreateStagingSurfaceData;
            priv->flags = SUNXI_WDDM_ALLOC_STAGING;
            priv->width = s->Width;
            priv->height = s->Height;
            priv->d3dddi_format = static_cast<uint32_t>(D3DDDIFMT_A8R8G8B8);
            priv->pitch = (s->Width * 4u + 63u) & ~63u;
            priv->size_bytes = (static_cast<uint64_t>(priv->pitch) * priv->height + 4095ull) & ~4095ull;
            s->Pitch = priv->pitch;
        } else if (p->StandardAllocationType == D3DKMDT_STANDARDALLOCATION_GDISURFACE &&
                   p->pCreateGdiSurfaceData) {
            /* GDI hardware acceleration: every type lives in the aperture (CPU-visible
             * pages the GDI commands are run on). EXISTINGSYSMEM wraps GDI's own DIB
             * memory, so its pitch is the DIB's (DWORD-aligned rows, AlignmentShift 2);
             * the others get 64-byte rows, which the GPU can import (DWM samples TEXTURE). */
            auto *s = p->pCreateGdiSurfaceData;
            const ULONG bpp = GdiBytesPerPixel(s->Format);
            priv->flags = SUNXI_WDDM_ALLOC_GDI;
            priv->bind_flags = static_cast<uint32_t>(s->Type);
            priv->width = s->Width;
            priv->height = s->Height;
            priv->d3dddi_format = static_cast<uint32_t>(s->Format);
            const bool sysmem = s->Type == D3DKMDT_GDISURFACE_EXISTINGSYSMEM;
            priv->pitch = sysmem ? ((s->Width * bpp + 3u) & ~3u) : ((s->Width * bpp + 63u) & ~63u);
            priv->size_bytes = static_cast<uint64_t>(priv->pitch) * priv->height;
            if (!sysmem) priv->size_bytes = (priv->size_bytes + 4095ull) & ~4095ull;
            s->Pitch = priv->pitch;
        }
        /*
         * Shadow/staging standard allocations are what DXGKRNL hands the
         * KMD as the destination of a blt-model present (the window's
         * redirection surface). Name them in the share store so WddmPresent
         * can publish the back buffer into them and DWM can read them back
         * by token. Bit 63 keeps these apart from UMD-chosen tokens.
         */
        if (priv->flags & (SUNXI_WDDM_ALLOC_SHADOW | SUNXI_WDDM_ALLOC_STAGING | SUNXI_WDDM_ALLOC_GDI)) {
            static volatile LONG64 s_stdTokenSeq = 0;
            priv->share_token = 0x8000000000000000ull |
                static_cast<UINT64>(InterlockedIncrement64(&s_stdTokenSeq));
        }
        static volatile LONG s_stdLog = 0;
        if (InterlockedIncrement(&s_stdLog) <= 32) {
            SunxiGpuLog(
                "SUNXI_KMD: StdAlloc type=%u %lux%lu fmt=%lu flags=0x%lx token=0x%llx\n",
                static_cast<ULONG>(p->StandardAllocationType), priv->width, priv->height,
                priv->d3dddi_format, priv->flags, priv->share_token);
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmCreateAllocation(HANDLE hAdapter, DXGKARG_CREATEALLOCATION *p)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a || !p || !p->pAllocationInfo) return STATUS_INVALID_PARAMETER;

    const bool hasLocalVram = HasLocalVramSegment(a);
    const ULONG apSeg = ApertureSegmentId(a);

    for (UINT i = 0; i < p->NumAllocations; ++i) {
        auto &info = p->pAllocationInfo[i];
        auto *alloc = static_cast<WddmAllocation *>(
            ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(WddmAllocation), kWddmPoolTag));
        if (!alloc) {
            for (UINT j = 0; j < i; ++j) {
                /* The full way: they are in the token and GDI tables already. */
                HANDLE made = p->pAllocationInfo[j].hAllocation;
                DXGKARG_DESTROYALLOCATION undo = {};
                undo.NumAllocations = 1u;
                undo.pAllocationList = &made;
                (void)WddmDestroyAllocation(hAdapter, &undo);
                p->pAllocationInfo[j].hAllocation = nullptr;
            }
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlZeroMemory(alloc, sizeof(*alloc));
        alloc->Magic = kWddmAllocMagic;

        bool isPrimary = false;
        if (info.pPrivateDriverData && info.PrivateDriverDataSize >= sizeof(SUNXI_WDDM_ALLOC_PRIV)) {
            const auto *priv = static_cast<const SUNXI_WDDM_ALLOC_PRIV *>(info.pPrivateDriverData);
            if (priv->magic == SUNXI_WDDM_ALLOC_MAGIC) {
                alloc->Flags = priv->flags;
                alloc->Width = priv->width;
                alloc->Height = priv->height;
                alloc->Pitch = priv->pitch;
                alloc->VidPnSourceId = priv->vidpn_source_id;
                alloc->Format = priv->d3dddi_format
                    ? static_cast<D3DDDIFORMAT>(priv->d3dddi_format)
                    : D3DDDIFMT_A8R8G8B8;
                alloc->SizeBytes = static_cast<SIZE_T>(priv->size_bytes);
                if (priv->flags & SUNXI_WDDM_ALLOC_SCANOUT_KEY) {
                    alloc->ScanoutKey = priv->share_token;   /* not a share-store token */
                } else if (priv->flags & SUNXI_WDDM_ALLOC_MESA_BO) {
                    alloc->ShareToken = priv->share_token;
                    alloc->MesaOwnerPid = PsGetCurrentProcessId();
                } else {
                    alloc->ShareToken = priv->share_token;
                    ShareAclAdd(alloc->ShareToken, PsGetCurrentProcessId());
                }
                if (priv->flags & SUNXI_WDDM_ALLOC_PRIMARY) {
                    isPrimary = true;
                }
                if (priv->flags & SUNXI_WDDM_ALLOC_GDI) alloc->GdiType = priv->bind_flags;
            }
        }

        /* GDI's own DIB memory (EXISTINGSYSMEM): exactly its rows, at its address. */
        const bool gdiSysmem = (alloc->Flags & SUNXI_WDDM_ALLOC_GDI) &&
                               alloc->GdiType == static_cast<ULONG>(D3DKMDT_GDISURFACE_EXISTINGSYSMEM);
        if (alloc->SizeBytes == 0u) alloc->SizeBytes = 4096u;
        if (!gdiSysmem) alloc->SizeBytes = (alloc->SizeBytes + 4095u) & ~static_cast<SIZE_T>(4095u);
        if (alloc->Flags & SUNXI_WDDM_ALLOC_GDI) GdiSurfaceAdd(alloc);
        if ((alloc->Flags & SUNXI_WDDM_ALLOC_MESA_BO) && alloc->ShareToken && g_ShareInit) {
            ExAcquireFastMutex(&g_ShareLock);
            MesaVidMmAddLocked(alloc->ShareToken, alloc);
            ExReleaseFastMutex(&g_ShareLock);
        }

        const ULONG targetSeg = (isPrimary && hasLocalVram) ? kWddmLocalVramSegId : apSeg;
        const UINT segBit = (1u << (targetSeg - 1u));

        info.hAllocation = alloc;
        info.Alignment = gdiSysmem ? 0u : 4096u;
        info.Size = alloc->SizeBytes;
        info.PitchAlignedSize = alloc->SizeBytes;
        info.HintedBank.Value = 0u;
        info.PreferredSegment.Value = 0u;
        info.PreferredSegment.SegmentId0 = targetSeg;
        info.PreferredSegment.Direction0 = 0u;
        info.SupportedReadSegmentSet = segBit;
        info.SupportedWriteSegmentSet = segBit;
        info.EvictionSegmentSet = 0u;
        info.Flags.CpuVisible = 1u;
        /*
         * With GPU virtual addressing VidMm leaves an aperture allocation in
         * system memory (segment 0, no MAP_APERTURE_SEGMENT) unless it is said
         * to be read by physical address. A primary is: the display engine, or
         * the copy into the carve-out, needs its pages at the flip.
         */
        if (isPrimary && GpuMmuActive()) info.FlagsWddm2.AccessedPhysically = 1u;
        /* Cached needs a CacheCoherent aperture segment: see g_SunxiApertureCached. */
        if (alloc->Flags & SUNXI_WDDM_ALLOC_MESA_BO) {
            info.Flags.Cached = (alloc->Flags & SUNXI_WDDM_ALLOC_CACHED) ? 1u : 0u;
        } else {
            info.Flags.Cached =
                (targetSeg == apSeg && (g_SunxiApertureCached >= 2u || (g_SunxiApertureCached == 1u && !isPrimary)))
                    ? 1u : 0u;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmDestroyAllocation(HANDLE hAdapter, const DXGKARG_DESTROYALLOCATION *p)
{
    if (!p) return STATUS_INVALID_PARAMETER;
    for (UINT i = 0; i < p->NumAllocations; ++i) {
        if (p->pAllocationList && p->pAllocationList[i]) {
            if (auto *alloc = AsValidWddmAlloc(p->pAllocationList[i])) {
                if (alloc->Flags & SUNXI_WDDM_ALLOC_MESA_BO) {
                    ULONG boToPark = 0u;
                    if (g_ShareInit) {
                        ExAcquireFastMutex(&g_ShareLock);
                        MesaVidMmRemoveLocked(alloc);
                        boToPark = alloc->MesaBoHandle;
                        alloc->MesaBoHandle = 0u;
                        ExReleaseFastMutex(&g_ShareLock);
                    }
                    if (boToPark && hAdapter) {
                        auto *adp = static_cast<Adapter *>(hAdapter);
                        if (SunxiGpuBoRetargetVidMm(&adp->Gpu.Mem, boToPark, nullptr, 0u)) {
                            SunxiGpuSubmitMarkMmuDirty(&adp->Gpu, PVR_MMU_CACHE_FLAG_ALL);
                        }
                    }
                } else {
                    ShareRemove(alloc->ShareToken);
                    ShareAclRemove(alloc->ShareToken);
                }
                if (alloc->Flags & SUNXI_WDDM_ALLOC_GDI) GdiSurfaceRemove(alloc);
                ZcDropGpuDst(static_cast<Adapter *>(hAdapter), alloc, true);
                ZcReleaseIova(alloc);
                PteReleaseBacking(alloc);
                /* The owner died or forgot: its BO may still be on screen, the pin then retires. */
                if (alloc->ScanoutKey) (void)ScanoutUnbind(static_cast<Adapter *>(hAdapter), alloc->ScanoutKey);
                if (alloc->ShareToken && !(alloc->Flags & SUNXI_WDDM_ALLOC_MESA_BO)) {
                    (void)ScanoutUnbind(static_cast<Adapter *>(hAdapter), alloc->ShareToken);
                }
                alloc->Magic = 0u;
                ExFreePoolWithTag(alloc, kWddmPoolTag);
            }
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmDescribeAllocation(HANDLE hAdapter, DXGKARG_DESCRIBEALLOCATION *p)
{
    if (!p || !p->hAllocation) return STATUS_INVALID_PARAMETER;
    auto *alloc = AsValidWddmAlloc(p->hAllocation);
    if (!alloc) return STATUS_INVALID_PARAMETER;
    p->Width = alloc->Width;
    p->Height = alloc->Height;
    p->Format = alloc->Format ? alloc->Format : D3DDDIFMT_A8R8G8B8;
    p->MultisampleMethod.NumSamples = 1u;
    p->MultisampleMethod.NumQualityLevels = 0u;
    p->RefreshRate.Numerator = 60u;
    p->RefreshRate.Denominator = 1u;
    auto *a = static_cast<Adapter *>(hAdapter);
    if (a && a->OutputCount > 0u) {
        const OutputSlot *match = nullptr;
        for (ULONG i = 0u; i < a->OutputCount; ++i) {
            if (a->Outputs[i].BoundSource == alloc->VidPnSourceId && a->Outputs[i].CurrentTiming.hz > 0u) {
                match = &a->Outputs[i];
                break;
            }
        }
        if (!match && a->Outputs[0].CurrentTiming.hz > 0u) {
            match = &a->Outputs[0];
        }
        if (match) {
            const DOD_TIMING &t = match->CurrentTiming;
            const ULONG htotal = t.width + t.hfront + t.hsync + t.hback;
            const ULONG vtotal = t.height + t.vfront + t.vsync + t.vback;
            const ULONGLONG totalPx = static_cast<ULONGLONG>(htotal) * vtotal;
            if (t.hz > 0u && totalPx > 0ULL && totalPx <= MAXULONG) {
                ULONG num = t.hz;
                ULONG den = static_cast<ULONG>(totalPx);
                ULONG x = num, y = den;
                while (y != 0u) { ULONG r = x % y; x = y; y = r; }
                if (x > 0u) {
                    p->RefreshRate.Numerator = num / x;
                    p->RefreshRate.Denominator = den / x;
                }
            }
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmOpenAllocation(HANDLE hDevice, const DXGKARG_OPENALLOCATION *p)
{
    auto *dev = static_cast<WddmDevice *>(hDevice);
    if (!dev || !dev->Owner || !p) return STATUS_INVALID_PARAMETER;
    Adapter *a = dev->Owner;
    for (UINT i = 0; i < p->NumAllocations; ++i) {
        VOID *allocPtr = nullptr;
        DXGKARGCB_GETHANDLEDATA ghd = {};
        ghd.hObject = p->pOpenAllocation[i].hAllocation;
        ghd.Type = DXGK_HANDLE_ALLOCATION;
        ghd.Flags.DeviceSpecific = 0u;
        if (g_WddmV2) {
            /*
             * On a WDDMv2 adapter DxgkCbGetHandleData returns NULL; the
             * private data has to be taken with Acquire/ReleaseHandleData.
             * Our WddmAllocation outlives the open (DXGKRNL destroys it only
             * after every open is closed), so releasing at once is safe.
             */
            if (a->Dxg.DxgkCbAcquireHandleData && a->Dxg.DxgkCbReleaseHandleData) {
                DXGKARG_RELEASE_HANDLE rel = nullptr;
                allocPtr = a->Dxg.DxgkCbAcquireHandleData(&ghd, &rel);
                if (rel) {
                    DXGKARGCB_RELEASEHANDLEDATA rh = {};
                    rh.ReleaseHandle = rel;
                    rh.Type = DXGK_HANDLE_ALLOCATION;
                    a->Dxg.DxgkCbReleaseHandleData(rh);
                }
            }
        } else if (a->Dxg.DxgkCbGetHandleData) {
            allocPtr = a->Dxg.DxgkCbGetHandleData(&ghd);
        }
        p->pOpenAllocation[i].hDeviceSpecificAllocation = AsValidWddmAlloc(allocPtr);
        if (auto *opened = AsValidWddmAlloc(allocPtr)) {
            if (!(opened->Flags & SUNXI_WDDM_ALLOC_MESA_BO)) {
                ShareAclAdd(opened->ShareToken, PsGetCurrentProcessId());   /* may import its BO */
                /* IDXGISurface1::GetDC: from now on GDI may draw into the surface. */
                if (dev->Gdi && !(opened->Flags & SUNXI_WDDM_ALLOC_GDI)) ShareNoteGdiOpen(opened->ShareToken);
                /* Pre-bind shared swapchain buffers at PASSIVE_LEVEL so MPO3 Layer >= 1
                 * never misses ScanoutLookup at DIRQL on backbuffers 1..N. */
                if (opened->ShareToken && !opened->ScanoutKey && MpoActive()) {
                    DE352_PIXEL_FORMAT tmpFmt = De352FmtXrgb8888;
                    bool tmpAlpha = false;
                    ULONG tmpBpp = 4u;
                    if (WddmFormatToDe352(opened->Format, &tmpFmt, &tmpAlpha, &tmpBpp)) {
                        (void)ScanoutBindExported(a, opened);
                    }
                }
            }
        }
        /*
         * Consumers (DWM) cannot pfnLockCb what they opened (E_INVALIDARG for
         * every flag set, 1.0.0.37): show whether the open hands DXGKRNL a
         * real device-specific allocation or NULL.
         */
        if (InterlockedIncrement(&g_LogOpenAllocDbg) <= 24) {
            const auto *wa = AsValidWddmAlloc(allocPtr);
            SunxiGpuLog(
                "SUNXI_KMD: OpenAllocation #%u h=0x%p data=%p valid=%u magic=0x%08lx seg=%lu %lux%lu\n",
                i, p->pOpenAllocation[i].hAllocation, allocPtr, wa ? 1u : 0u,
                allocPtr ? *static_cast<const ULONG *>(allocPtr) : 0ul,
                wa ? wa->SegmentId : 0ul, wa ? wa->Width : 0ul, wa ? wa->Height : 0ul);
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmCloseAllocation(HANDLE hDevice, const DXGKARG_CLOSEALLOCATION *p)
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(p);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY WddmBuildPagingBuffer(HANDLE hAdapter, DXGKARG_BUILDPAGINGBUFFER *p)
{
    DdiTimer ddiTimer(kDdiPaging);
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a || !p) return STATUS_INVALID_PARAMETER;

    switch (p->Operation) {
    case DXGK_OPERATION_MAP_APERTURE_SEGMENT:
    case DXGK_OPERATION_UNMAP_APERTURE_SEGMENT:
        if (auto *alloc = AsValidWddmAlloc(p->MapApertureSegment.hAllocation)) {
            if ((alloc->ShareToken >> 63) != 0u) {
                static volatile LONG s_stdApLog = 0;
                if (InterlockedIncrement(&s_stdApLog) <= 24) {
                    SunxiGpuLog("SUNXI_KMD: StdAp%s alloc=%p tok=0x%llx seg=%lu off=0x%llx mdl=%p\n",
                                p->Operation == DXGK_OPERATION_MAP_APERTURE_SEGMENT ? "Map" : "Unmap",
                                alloc, alloc->ShareToken, p->MapApertureSegment.SegmentId,
                                static_cast<ULONGLONG>(p->MapApertureSegment.OffsetInPages) << 12,
                                p->MapApertureSegment.pMdl);
                }
            }
            if (p->Operation == DXGK_OPERATION_MAP_APERTURE_SEGMENT) {
                ZcReleaseIova(alloc);   /* new pages: a G2D present maps them again */
                alloc->SegmentId = p->MapApertureSegment.SegmentId;
                alloc->SegmentAddr.QuadPart =
                    static_cast<LONGLONG>(p->MapApertureSegment.OffsetInPages) << 12;
                alloc->ApertureMdl = p->MapApertureSegment.pMdl;
                alloc->ApertureMdlOffsetBytes =
                    static_cast<SIZE_T>(p->MapApertureSegment.MdlOffset) << 12;
                ZcRetargetGpuDst(a, alloc, false);   /* offered pages follow to the new ones */
                /*
                 * WDDM 2.x primaries are copied into the carve-out at flip
                 * time, possibly above DISPATCH_LEVEL: give the MDL its
                 * system mapping now, at PASSIVE_LEVEL.
                 */
                /* GDI surfaces too: the deferred-job worker runs GDI commands on them. */
                if (((g_WddmV2 && (alloc->Flags & SUNXI_WDDM_ALLOC_PRIMARY)) || (alloc->Flags & SUNXI_WDDM_ALLOC_GDI)) &&
                    alloc->ApertureMdl) {
                    (void)MmGetSystemAddressForMdlSafe(alloc->ApertureMdl, NormalPagePriority);
                }
            } else {
                /*
                 * Only forget the mapping this unmap is about: DXGKRNL can
                 * map an allocation at its new offset before unmapping the
                 * old one, and clearing unconditionally then left a resident
                 * allocation looking unmapped (blt-model presents found
                 * src/dst with segment 0 and no MDL at submit time).
                 */
                const LONGLONG off = static_cast<LONGLONG>(p->MapApertureSegment.OffsetInPages) << 12;
                if (alloc->SegmentId == p->MapApertureSegment.SegmentId && alloc->SegmentAddr.QuadPart == off) {
                    ZcRetargetGpuDst(a, alloc, true);   /* parked on the dummy page until mapped again */
                    ZcReleaseIova(alloc);
                    alloc->SegmentId = 0u;
                    alloc->SegmentAddr.QuadPart = 0LL;
                    alloc->ApertureMdl = nullptr;
                    alloc->ApertureMdlOffsetBytes = 0u;
                } else {
                    static volatile LONG s_staleUnmap = 0;
                    if (InterlockedIncrement(&s_staleUnmap) <= 16) {
                        SunxiGpuLog(
                            "SUNXI_KMD: unmap of old mapping ignored alloc=%p seg %lu off 0x%llx (current seg %lu off 0x%llx)\n",
                            alloc, p->MapApertureSegment.SegmentId, static_cast<ULONGLONG>(off),
                            alloc->SegmentId, static_cast<ULONGLONG>(alloc->SegmentAddr.QuadPart));
                    }
                }
            }
            static volatile LONG s_mapLog = 0;
            if (alloc->Width == 320u && InterlockedIncrement(&s_mapLog) <= 24) {
                SunxiGpuLog(
                    "SUNXI_KMD: %s alloc=%p 320x%lu seg %lu off 0x%llx mdl %p\n",
                    p->Operation == DXGK_OPERATION_MAP_APERTURE_SEGMENT ? "MAP" : "UNMAP",
                    alloc, alloc->Height, p->MapApertureSegment.SegmentId,
                    static_cast<ULONGLONG>(p->MapApertureSegment.OffsetInPages) << 12, p->MapApertureSegment.pMdl);
            }
        }
        /* PowerVR page tables are only touched above by ZcRetargetGpuDst(), which
         * calls SunxiGpuSubmitMarkMmuDirty() whenever an actual GPU mapping changed. */
        return STATUS_SUCCESS;

    case DXGK_OPERATION_TRANSFER: {
        const SIZE_T xferBytes = p->Transfer.TransferSize;
        const SIZE_T mdlOff = static_cast<SIZE_T>(p->Transfer.MdlOffset) << 12;
        const UCHAR *srcPtr = nullptr;
        UCHAR *dstPtr = nullptr;

        if (p->Transfer.Source.SegmentId == kWddmLocalVramSegId && HasLocalVramSegment(a)) {
            srcPtr = ResolveVramPtr(a, static_cast<ULONGLONG>(p->Transfer.Source.SegmentAddress.QuadPart), xferBytes);
        } else if (p->Transfer.Source.SegmentId == 0u && p->Transfer.Source.pMdl) {
            PVOID va = MmGetSystemAddressForMdlSafe(p->Transfer.Source.pMdl, NormalPagePriority);
            const SIZE_T len = MmGetMdlByteCount(p->Transfer.Source.pMdl);
            if (va && mdlOff <= len && xferBytes <= len - mdlOff) {
                srcPtr = static_cast<const UCHAR *>(va) + mdlOff;
            }
        }

        if (p->Transfer.Destination.SegmentId == kWddmLocalVramSegId && HasLocalVramSegment(a)) {
            dstPtr = ResolveVramPtr(a, static_cast<ULONGLONG>(p->Transfer.Destination.SegmentAddress.QuadPart), xferBytes);
        } else if (p->Transfer.Destination.SegmentId == 0u && p->Transfer.Destination.pMdl) {
            PVOID va = MmGetSystemAddressForMdlSafe(p->Transfer.Destination.pMdl, NormalPagePriority);
            const SIZE_T len = MmGetMdlByteCount(p->Transfer.Destination.pMdl);
            if (va && mdlOff <= len && xferBytes <= len - mdlOff) {
                dstPtr = static_cast<UCHAR *>(va) + mdlOff;
            }
        }

        if (srcPtr && dstPtr && xferBytes > 0u) {
            RtlCopyMemory(dstPtr, srcPtr, xferBytes);
            KeMemoryBarrier();
        }
        if (InterlockedIncrement(&g_LogPagingCount) <= 16) {
            TraceLoggingWrite(SunxiTrace, "WddmPaging",
                TraceLoggingString("Transfer", "Op"),
                TraceLoggingUInt32(p->Transfer.Source.SegmentId, "SrcSeg"),
                TraceLoggingUInt32(p->Transfer.Destination.SegmentId, "DstSeg"),
                TraceLoggingUInt64(xferBytes, "Bytes"),
                TraceLoggingBoolean(srcPtr != nullptr && dstPtr != nullptr, "Copied"));
        }
        return STATUS_SUCCESS;
    }

    case DXGK_OPERATION_FILL: {
        const SIZE_T fillBytes = p->Fill.FillSize;
        if (p->Fill.Destination.SegmentId == kWddmLocalVramSegId && HasLocalVramSegment(a) && fillBytes > 0u) {
            UCHAR *dstPtr = ResolveVramPtr(
                a, static_cast<ULONGLONG>(p->Fill.Destination.SegmentAddress.QuadPart), fillBytes);
            if (dstPtr) {
                const ULONG pat = p->Fill.FillPattern;
                if (pat == 0u) {
                    RtlZeroMemory(dstPtr, fillBytes);
                } else {
                    auto *dw = reinterpret_cast<ULONG *>(dstPtr);
                    const SIZE_T cnt = fillBytes / sizeof(ULONG);
                    for (SIZE_T i = 0; i < cnt; ++i) dw[i] = pat;
                }
                KeMemoryBarrier();
            }
        }
        return STATUS_SUCCESS;
    }

    case DXGK_OPERATION_UPDATE_PAGE_TABLE:
        return WddmUpdatePageTable(a, &p->UpdatePageTable);

    case DXGK_OPERATION_FLUSH_TLB:
        KeMemoryBarrier();
        /* PowerVR HW never walks WDDM's RootPageTable; WddmUpdatePageTable() already
         * marks GPU MMU dirty whenever a Mesa VidMm BO retargets PowerVR PTEs. */
        return STATUS_SUCCESS;

    case DXGK_OPERATION_VIRTUAL_TRANSFER:
    case DXGK_OPERATION_VIRTUAL_FILL:
    case DXGK_OPERATION_COPY_PAGE_TABLE_ENTRIES:
    case DXGK_OPERATION_NOTIFY_RESIDENCY:
    case DXGK_OPERATION_INIT_CONTEXT_RESOURCE:
    case DXGK_OPERATION_UPDATE_CONTEXT_ALLOCATION: {
        if (p->Operation == DXGK_OPERATION_NOTIFY_RESIDENCY) {
            if (auto *ra = AsValidWddmAlloc(p->NotifyResidency.hAllocation)) {
                if ((ra->ShareToken >> 63) != 0u) {
                    static volatile LONG s_stdResLog = 0;
                    if (InterlockedIncrement(&s_stdResLog) <= 24) {
                        SunxiGpuLog("SUNXI_KMD: StdNotifyRes alloc=%p tok=0x%llx res=%u seg=%lu off=0x%llx\n",
                                    ra, ra->ShareToken, static_cast<UINT>(p->NotifyResidency.Resident),
                                    p->NotifyResidency.PhysicalAddress.SegmentId,
                                    p->NotifyResidency.PhysicalAddress.SegmentOffset);
                    }
                }
            }
        }
        static volatile LONG s_vpgLog = 0;
        if (InterlockedIncrement(&s_vpgLog) <= 16) {
            SunxiGpuLog("SUNXI_KMD: BuildPagingBuffer virtual op=%u\n", static_cast<ULONG>(p->Operation));
        }
        return STATUS_SUCCESS;
    }

    case DXGK_OPERATION_DISCARD_CONTENT:
        return STATUS_SUCCESS;

    default: {
        static volatile LONG s_defPgLog = 0;
        if (InterlockedIncrement(&s_defPgLog) <= 16) {
            SunxiGpuLog("SUNXI_KMD: BuildPagingBuffer unhandled op=%u\n", static_cast<ULONG>(p->Operation));
        }
        return STATUS_SUCCESS;
    }
    }
}

} // namespace sunxi_wddm
