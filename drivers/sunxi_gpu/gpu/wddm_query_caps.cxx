/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "wddm_render_internal.hxx"

namespace sunxi_wddm {

/* GPU core clock now running (the governor's level, GovernorApply), 0 without a power lease. */
ULONGLONG GpuCoreClockHz(const Adapter *a)
{
    return a->Gpu.PowerLeaseHeld ? static_cast<ULONGLONG>(a->Gpu.Lease.CoreClockHz) : 0ULL;
}

/* Fastest DVFS level (levels ascend); without DVFS the running clock is the only one. */
ULONGLONG GpuMaxClockHz(const Adapter *a)
{
    const ULONG n = a->Gpu.Perf.LevelCount;
    if (n > 0u && n <= SUNXI_GPU_PERF_MAX_LEVELS) return 1000ULL * a->Gpu.Perf.LevelKhz[n - 1u];
    return GpuCoreClockHz(a);
}

/* Appends the decimal v at out[*pos], stopping one short of cap (room for the NUL). */
VOID AppendDecimal(WCHAR *out, ULONG cap, ULONG *pos, ULONG v)
{
    WCHAR tmp[10];
    ULONG n = 0u;
    do {
        tmp[n++] = static_cast<WCHAR>(L'0' + v % 10u);
        v /= 10u;
    } while (v && n < ARRAYSIZE(tmp));
    while (n && *pos + 1u < cap) out[(*pos)++] = tmp[--n];
}

/* DXGK_GPUVERSION::GpuArchitecture: the core named by its BVNC (read from the GPU). */
VOID GpuArchitectureName(const Adapter *a, WCHAR *out, ULONG cap)
{
    if (!out || cap == 0u) return;
    const ULONGLONG bvnc = a->Gpu.Ready ? a->Gpu.Profile.packed_bvnc : 0ULL;
    const WCHAR *prefix = bvnc == ((36ULL << 48) | (56ULL << 32) | (104ULL << 16) | 183ULL)
        ? L"PowerVR BXM-4-64 " : L"PowerVR ";
    ULONG pos = 0u;
    for (ULONG i = 0u; prefix[i] && pos + 1u < cap; ++i) out[pos++] = prefix[i];
    if (bvnc) {
        for (ULONG part = 0u; part < 4u; ++part) {
            if (part && pos + 1u < cap) out[pos++] = L'.';
            AppendDecimal(out, cap, &pos, static_cast<ULONG>((bvnc >> (48u - 16u * part)) & 0xFFFFu));
        }
    }
    while (pos > 0u && out[pos - 1u] == L' ') --pos;
    out[pos] = L'\0';
}

NTSTATUS APIENTRY WddmQueryAdapterInfo(HANDLE hAdapter, const DXGKARG_QUERYADAPTERINFO *q)
{
    auto *a = static_cast<Adapter *>(hAdapter);
    if (!a || !q) return STATUS_INVALID_PARAMETER;

    NTSTATUS st = STATUS_NOT_SUPPORTED;
    switch (q->Type) {
    case DXGKQAITYPE_DRIVERCAPS: {
        constexpr SIZE_T kWddm13DriverCapsSize =
            RTL_SIZEOF_THROUGH_FIELD(DXGK_DRIVERCAPS, MaxOverlayPlanes);
        if (!q->pOutputData || q->OutputDataSize < kWddm13DriverCapsSize) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        auto *caps = static_cast<DXGK_DRIVERCAPS *>(q->pOutputData);
        RtlZeroMemory(caps, q->OutputDataSize);
        caps->HighestAcceptableAddress.QuadPart = 0xFFFFFFFFFLL; /* 36-bit A733 physical bus */
        caps->MaxAllocationListSlotId = 64u;
        caps->ApertureSegmentCommitLimit = static_cast<SIZE_T>(kWddmApertureBytes);
        caps->MaxPointerWidth = 64u;
        caps->MaxPointerHeight = 64u;
        caps->PointerCaps.Monochrome = 1u;
        caps->PointerCaps.Color = 1u;
        caps->PointerCaps.MaskedColor = 1u;
        caps->InterruptMessageNumber = 0u;
        caps->NumberOfSwizzlingRanges = 0u;
        caps->MaxOverlays = 0u;
        if (a->Pipe.MappedAll) {
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_2)
            caps->ColorTransformCaps.Gamma_Rgb256x3x16 = 1u;
            caps->ColorTransformCaps.Gamma_Dxgi1 = 1u;
#else
            caps->GammaRampCaps.Gamma_Rgb256x3x16 = 1u;
#endif
        }
        caps->PresentationCaps.DriverSupportsCddDwmInterop = 1u;
        /* GDI hardware acceleration (Parameters\GdiAccel): GDI draws into GDI surfaces
         * through DxgkDdiRenderKm (run on the CPU by the deferred-job worker, in
         * submission order) and windowed presents go to DWM's redirection surface.
         * Needs a cache-coherent aperture segment (the GDI surfaces live there). */
        g_GdiAccelActive = (!GpuMmuActive() && g_SunxiGdiAccel &&
                            (g_SunxiApertureCached || (a->Gpu.PowerLeaseHeld && a->Gpu.Lease.CacheCoherent))) ? 1 : 0;
        if (g_GdiAccelActive) {
            caps->PresentationCaps.DriverSupportsCddDwmInterop = 0u;
            caps->PresentationCaps.SupportKernelModeCommandBuffer = 1u;
            caps->PresentationCaps.AlignmentShift = 2u;          /* CPU-visible pitches: DWORD, as GDI's DIBs */
            caps->PresentationCaps.MaxTextureWidthShift = 2u;    /* 8192 */
            caps->PresentationCaps.MaxTextureHeightShift = 2u;
            caps->PresentationCaps.NoTempSurfaceForClearTypeBlend = 1u;
            /* Nearest sampling in place would read pixels it already wrote. */
            caps->PresentationCaps.NoSameBitmapOverlappedAlphaBlend = 1u;
            caps->PresentationCaps.NoSameBitmapOverlappedStretchBlt = 1u;
        }
        caps->MaxQueuedFlipOnVSync = 1u;
        caps->FlipCaps.FlipOnVSyncWithNoWait = 1u;
        caps->FlipCaps.FlipOnVSyncMmIo = 1u;
        caps->FlipCaps.FlipImmediateMmIo = 1u;
        caps->FlipCaps.FlipInterval = 1u;
        if (MpoActive()) {
            caps->FlipCaps.FlipIndependent = 1u;
        }
        caps->SchedulingCaps.MultiEngineAware = 1u;
        caps->SchedulingCaps.VSyncPowerSaveAware = 1u;
        caps->SchedulingCaps.PreemptionAware = 1u;
        caps->SchedulingCaps.CancelCommandAware = 1u;
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_3)
        if (g_ActiveWddmVersion >= DXGKDDI_WDDMv2_3) {
            /* Allow VidSch to pipeline up to 8 DMA packets per node into our 64-slot ring (#77). */
            caps->SchedulingCaps.HwQueuePacketCap = 8u;
        }
#endif
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM3_1)
        if (NativeFenceActive() && g_OsNativeFenceEnabled) {
            caps->SchedulingCaps.NativeGpuFence = 1u;
            caps->SchedulingCaps.OptimizedNativeFenceSignaledInterrupt = 0u;
        }
#endif
        caps->MemoryManagementCaps.PagingNode = 2u; /* Copy/TDM node */
        if (GpuMmuActive()) {
            caps->MemoryManagementCaps.VirtualAddressingSupported = 1u;
            caps->MemoryManagementCaps.GpuMmuSupported = 1u;
        }
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_9)
        if (g_ActiveWddmVersion >= DXGKDDI_WDDMv2_9) {
            /*
             * D3D12Core!CDevice::CacheHeapCaps on WDDM 3.0+ requires
             * KMTQAITYPE_CROSSADAPTERRESOURCE_SUPPORT >= TIER_TEXTURE (2) when
             * the D3D12 UMD reports SupportsRowMajorTexture=TRUE. dxgkrnl
             * requires CrossAdapterResource=1 whenever CrossAdapterResourceTexture=1.
             */
            caps->MemoryManagementCaps.CrossAdapterResource = 1u;
            caps->MemoryManagementCaps.CrossAdapterResourceTexture = 1u;
        }
#endif
        caps->GpuEngineTopology.NbAsymetricProcessingNodes = kWddmEngineNodeCount;
        caps->WDDMVersion = g_ActiveWddmVersion;
        caps->PreemptionCaps.GraphicsPreemptionGranularity =
            (g_SunxiGpuFwCtxSwitch != 0u)
                ? D3DKMDT_GRAPHICS_PREEMPTION_PRIMITIVE_BOUNDARY
                : D3DKMDT_GRAPHICS_PREEMPTION_DMA_BUFFER_BOUNDARY;
        caps->PreemptionCaps.ComputePreemptionGranularity =
            (g_SunxiGpuFwCtxSwitch != 0u)
                ? D3DKMDT_COMPUTE_PREEMPTION_THREAD_GROUP_BOUNDARY
                : D3DKMDT_COMPUTE_PREEMPTION_DMA_BUFFER_BOUNDARY;
        caps->SupportNonVGA = TRUE;
        caps->SupportSmoothRotation = FALSE;
        caps->SupportPerEngineTDR = TRUE;
        caps->SupportRuntimePowerManagement = a->Gpu.PmEnabled ? TRUE : FALSE;
        caps->HybridDiscrete = FALSE;
        const bool mpoOn = MpoActive();
        const bool mpoHasExt =
            q->OutputDataSize >= RTL_SIZEOF_THROUGH_FIELD(DXGK_DRIVERCAPS, MaxQueuedMultiPlaneOverlayFlipVSync);
        if (mpoOn) {
            caps->SupportDirectFlip = TRUE;
            caps->SupportMultiPlaneOverlay = TRUE;
            caps->MaxOverlayPlanes = kMpoMaxPlanes;
            if (mpoHasExt) {
                caps->SupportMultiPlaneOverlayImmediateFlip = TRUE;
                caps->CursorScaledWithMultiPlaneOverlayPlane0 = FALSE;
                caps->MaxQueuedMultiPlaneOverlayFlipVSync = 1u;
            }
        } else {
            caps->MaxOverlayPlanes = 0u;
        }
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_7)
        if (g_ActiveWddmVersion >= DXGKDDI_WDDMv2_7 &&
            q->OutputDataSize >= RTL_SIZEOF_THROUGH_FIELD(DXGK_DRIVERCAPS, MiscCaps)) {
            caps->MiscCaps.IndependentVidPnVSyncControl = 1u;
        }
#endif
        g_DriverCapsDiag =
            (mpoOn ? 1u : 0u) |
            (a->Pipe.MappedAll ? 2u : 0u) |
            (a->Pipe.De ? 4u : 0u) |
            (mpoHasExt ? 8u : 0u) |
            (g_Wddm22Active ? 16u : 0u) |
            ((static_cast<ULONG>(InterlockedCompareExchange(&g_StatMpoCapsCalls, 0, 0)) & 0xFFu) << 8) |
            ((static_cast<ULONG>(q->OutputDataSize) & 0xFFFFu) << 16);
        st = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_64BITONLYCAPS: {
        if (!q->pOutputData || q->OutputDataSize < sizeof(DXGK_64_BIT_ONLY_CAPS)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        auto *c64 = static_cast<DXGK_64_BIT_ONLY_CAPS *>(q->pOutputData);
        c64->Value = 0u;
        st = STATUS_SUCCESS;
        break;
    }

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_5)
    case DXGKQAITYPE_DEVICE_TYPE_CAPS: {
        if (!q->pOutputData || q->OutputDataSize < sizeof(DXGK_DEVICE_TYPE_CAPS)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        auto *dt = static_cast<DXGK_DEVICE_TYPE_CAPS *>(q->pOutputData);
        dt->Value = 0u; /* Integrated SoC PowerVR GPU: Discrete=0, Detachable=0 */
        st = STATUS_SUCCESS;
        break;
    }
#endif

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_6)
    case DXGKQAITYPE_WDDMDEVICECAPS: {
        /* Queried between AddDevice and StartDevice on WDDM 2.6+. */
        if (!q->pOutputData || q->OutputDataSize < sizeof(DXGK_WDDMDEVICECAPS)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        auto *wc = static_cast<DXGK_WDDMDEVICECAPS *>(q->pOutputData);
        RtlZeroMemory(wc, q->OutputDataSize);
        wc->WDDMVersion = g_ActiveWddmVersion;
        SunxiGpuLog("SUNXI_KMD: WDDMDEVICECAPS returning WDDMVersion=0x%04lx\n",
                    static_cast<ULONG>(wc->WDDMVersion));
        st = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_SCANOUT_CAPS: {
        if (!q->pOutputData || q->OutputDataSize < sizeof(DXGK_QUERY_SCANOUT_CAPS_OUT)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        auto *sc = static_cast<DXGK_QUERY_SCANOUT_CAPS_OUT *>(q->pOutputData);
        RtlZeroMemory(sc, q->OutputDataSize);
        sc->Caps = 0u;
        st = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_GPUPCAPS:
    case DXGKQAITYPE_QUERYTARGETGAMMACAPS:
        st = STATUS_NOT_SUPPORTED;
        break;
#endif

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_9)
    case DXGKQAITYPE_PHYSICAL_MEMORY_CAPS: {
        if (!q->pOutputData || q->OutputDataSize < sizeof(DXGK_PHYSICAL_MEMORY_CAPS)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        auto *pmc = static_cast<DXGK_PHYSICAL_MEMORY_CAPS *>(q->pOutputData);
        RtlZeroMemory(pmc, q->OutputDataSize);
        pmc->HighestVisibleAddress.QuadPart = 0xFFFFFFFFFLL; /* 36-bit A733 physical bus */
        st = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_IOMMU_CAPS: {
        if (!q->pOutputData || q->OutputDataSize < sizeof(DXGK_IOMMU_CAPS)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        auto *ic = static_cast<DXGK_IOMMU_CAPS *>(q->pOutputData);
        ic->Value = 0u; /* GPU has no IOMMU isolation (3-level PowerVR MMU only) */
        st = STATUS_SUCCESS;
        break;
    }
#endif

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM3_1)
    case DXGKQAITYPE_NATIVE_FENCE_CAPS: {
        if (!NativeFenceActive() || !g_OsNativeFenceEnabled) {
            st = STATUS_NOT_SUPPORTED;
            break;
        }
        if (!q->pOutputData || q->OutputDataSize < sizeof(DXGK_NATIVE_FENCE_CAPS)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        auto *nfc = static_cast<DXGK_NATIVE_FENCE_CAPS *>(q->pOutputData);
        RtlZeroMemory(nfc, q->OutputDataSize);
        nfc->MapToGpuSystemProcess = FALSE;
        nfc->MinimumAddress = 0ULL;
        nfc->MaximumAddress = 0ULL;
        st = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_HARDWARERESERVEDRANGES2:
    case DXGKQAITYPE_USERMODESUBMISSION_CAPS:
        st = STATUS_NOT_SUPPORTED;
        break;
#endif

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM3_2)
    case DXGKQAITYPE_DIRTYBITTRACKINGCAPS:
    case DXGKQAITYPE_DIRTYBITTRACKINGSEGMENTCAPS:
    case DXGKQAITYPE_SCATTER_RESERVE:
    case DXGKQAITYPE_QUERYPAGINGBUFFERINFO:
    case DXGKQAITYPE_QUERYSEGMENTCOUNT:
    case DXGKQAITYPE_QUERYSEGMENT5:
    case DXGKQAITYPE_QUERYMMUCOUNT:
    case DXGKQAITYPE_QUERYMMUS:
        st = STATUS_NOT_SUPPORTED;
        break;
#endif

    case DXGKQAITYPE_NUMPOWERCOMPONENTS: {
        if (!q->pOutputData || q->OutputDataSize < sizeof(UINT)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        if (a->Gpu.PmEnabled) {
            /* Component 0 = PowerVR_GPU_Core (OTHER, F0/F1); Components 1..N = display outputs (MONITOR, F0). */
            *static_cast<UINT *>(q->pOutputData) = 1u + a->OutputCount;
        } else {
            *static_cast<UINT *>(q->pOutputData) = 0u;
        }
        st = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_POWERCOMPONENTINFO: {
        if (!a->Gpu.PmEnabled || !q->pInputData || q->InputDataSize < sizeof(UINT)) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }
        if (!q->pOutputData || q->OutputDataSize < sizeof(DXGK_POWER_RUNTIME_COMPONENT)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        const UINT compIdx = *static_cast<const UINT *>(q->pInputData);
        const UINT totalComps = 1u + a->OutputCount;
        if (compIdx >= totalComps) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }
        auto *comp = static_cast<DXGK_POWER_RUNTIME_COMPONENT *>(q->pOutputData);
        RtlZeroMemory(comp, sizeof(*comp));
        if (compIdx == 0u) {
            /* PowerVR BXM-4-64 GPU_CORE power domain (PCK-600 domain 6 + PLL_GPU0). */
            comp->StateCount = 2u;
            comp->States[0].TransitionLatency = 0ULL;
            comp->States[0].ResidencyRequirement = 0ULL;
            comp->States[0].NominalPower = 1500000u;        /* 1.5 W active nominal */
            comp->States[1].TransitionLatency = 50000ULL;   /* 5 ms wake latency (100 ns units) */
            comp->States[1].ResidencyRequirement = 500000ULL; /* 50 ms min residency */
            comp->States[1].NominalPower = 0u;              /* power-gated OFF */
            comp->ComponentMapping.ComponentType = DXGK_POWER_COMPONENT_OTHER;
            comp->Flags.DriverCompletesFStateTransition = 1u;
            comp->Flags.TransitionTo_F0_OnDx = 1u;
            /* {A7330001-554E-5849-4750-55434F524500} */
            static constexpr GUID kGpuCoreGuid = {
                0xA7330001u, 0x554Eu, 0x5849u, { 0x47, 0x50, 0x55, 0x43, 0x4F, 0x52, 0x45, 0x00 }
            };
            comp->ComponentGuid = kGpuCoreGuid;
            static constexpr char kName[] = "PowerVR_GPU_Core";
            RtlCopyMemory(comp->ComponentName, kName, sizeof(kName));
            comp->ProviderCount = 0u;
        } else {
            const UINT targetId = compIdx - 1u;
            comp->StateCount = 1u;
            comp->States[0].TransitionLatency = 0ULL;
            comp->States[0].ResidencyRequirement = 0ULL;
            comp->States[0].NominalPower = 500000u;         /* 0.5 W display output */
            comp->ComponentMapping.ComponentType = DXGK_POWER_COMPONENT_MONITOR;
            comp->ComponentMapping.MonitorDesc.VidPnTargetID = targetId;
            comp->Flags.Value = 0u;
            GUID monGuid = {
                0xA7330002u, 0x554Eu, 0x5849u,
                { 0x44, 0x49, 0x53, 0x50, 0x4C, 0x41, 0x59, static_cast<UCHAR>(targetId & 0xFFu) }
            };
            comp->ComponentGuid = monGuid;
            static constexpr char kMonPrefix[] = "DE352_Display_0";
            RtlCopyMemory(comp->ComponentName, kMonPrefix, sizeof(kMonPrefix));
            comp->ComponentName[14] = static_cast<UCHAR>('0' + (targetId % 10u));
            comp->ProviderCount = 0u;
        }
        st = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_PREFERREDGPUNODE: {
        if (!q->pOutputData || q->OutputDataSize < sizeof(UINT)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        RtlZeroMemory(q->pOutputData, q->OutputDataSize);
        st = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_HISTORYBUFFERPRECISION: {
        if (!q->pOutputData || q->OutputDataSize < sizeof(UINT)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        *static_cast<UINT *>(q->pOutputData) = 64u;
        st = STATUS_SUCCESS;
        break;
    }

    /*
     * Performance data (WDDM 2.4 query types; docs/gpu-perf-counters.md).
     * DXGKRNL samples them for Task Manager's GPU page. Every node runs on
     * the one GPU core clock, so the node ordinal in the input (format not
     * documented) is not needed. Only values with a real source are given:
     * the core clock and its DVFS range. No voltage (the PEP owns the GPU
     * rail and does not report it), no memory clock, bandwidth, power or
     * temperature (no readout in this driver): those stay 0 = unknown.
     */
    case DXGKQAITYPE_NODEPERFDATA: {
        if (!q->pOutputData || q->OutputDataSize < RTL_SIZEOF_THROUGH_FIELD(DXGK_NODE_PERFDATA, VoltageMaxOC)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        auto *np = static_cast<DXGK_NODE_PERFDATA *>(q->pOutputData);
        RtlZeroMemory(np, q->OutputDataSize);
        np->Frequency = GpuCoreClockHz(a);
        np->MaxFrequency = GpuMaxClockHz(a);
        st = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_ADAPTERPERFDATA: {
        if (!q->pOutputData || q->OutputDataSize < RTL_SIZEOF_THROUGH_FIELD(DXGK_ADAPTER_PERFDATA, Temperature)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        auto *pd = static_cast<DXGK_ADAPTER_PERFDATA *>(q->pOutputData);
        RtlZeroMemory(pd, q->OutputDataSize);
        const ULONG dk = SunxiGpuThermalReadDeciK();
        if (dk > 2732u) {
            pd->Temperature = dk - 2732u;   /* tenths of deg C (0.1 C units) */
        }
        st = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_ADAPTERPERFDATA_CAPS: {
        if (!q->pOutputData || q->OutputDataSize < sizeof(DXGK_ADAPTER_PERFDATACAPS)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        auto *pc = static_cast<DXGK_ADAPTER_PERFDATACAPS *>(q->pOutputData);
        RtlZeroMemory(pc, q->OutputDataSize);
        pc->TemperatureWarning = 900u;      /* 90.0 C, sun60iw2p1 gpu_target */
        pc->TemperatureMax     = 1100u;     /* 110.0 C, sun60iw2p1 gpu_crit */
        st = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_GPUVERSION: {
        if (!q->pOutputData || q->OutputDataSize < sizeof(DXGK_GPUVERSION)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        auto *gv = static_cast<DXGK_GPUVERSION *>(q->pOutputData);
        RtlZeroMemory(gv, q->OutputDataSize);
        GpuArchitectureName(a, gv->GpuArchitecture, DXGK_MAX_GPUVERSION_NAME_LENGTH);
        st = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_QUERYSEGMENT3: {
        if (!q->pOutputData || q->OutputDataSize < sizeof(DXGK_QUERYSEGMENTOUT3)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        auto *out = static_cast<DXGK_QUERYSEGMENTOUT3 *>(q->pOutputData);
        const bool hasLocalVram = HasLocalVramSegment(a);
        const UINT segCount = hasLocalVram ? 2u : 1u;
        if (!out->pSegmentDescriptor) {
            out->NbSegment = segCount;
            st = STATUS_SUCCESS;
            break;
        }
        if (out->NbSegment < segCount) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }

        RtlZeroMemory(out->pSegmentDescriptor, sizeof(DXGK_SEGMENTDESCRIPTOR3) * segCount);

        UINT idx = 0u;
        if (hasLocalVram) {
            /* Segment 1: Contiguous CPU-visible WC local VRAM for Primary scanout allocations. */
            auto *vram = &out->pSegmentDescriptor[idx++];
            vram->Flags.Aperture = 0u;
            vram->Flags.CpuVisible = 1u;
            vram->Flags.CacheCoherent = 0u;
            vram->BaseAddress = a->VramPhys;
            vram->CpuTranslatedAddress = a->VramPhys;
            vram->Size = a->VramBytes;
            vram->NbOfBanks = 0u;
            vram->pBankRangeTable = nullptr;
            vram->CommitLimit = a->VramBytes;
            vram->SystemMemoryEndAddress = 0xFFFFFFFFFULL;
        }

        /* Aperture segment: system memory pages for non-primary, staging, and paging buffers. */
        auto *ap = &out->pSegmentDescriptor[idx++];
        ap->Flags.Aperture = 1u;
        ap->Flags.CpuVisible = 1u;
        ap->Flags.CacheCoherent =
            (g_SunxiApertureCached || (a->Gpu.PowerLeaseHeld && a->Gpu.Lease.CacheCoherent)) ? 1u : 0u;
        if (MpoActive()) {
            ap->Flags.DirectFlip = 1u;
        }
        ap->BaseAddress.QuadPart = 0LL;
        ap->CpuTranslatedAddress.QuadPart = 0LL;
        ap->Size = kWddmApertureBytes;
        ap->NbOfBanks = 0u;
        ap->pBankRangeTable = nullptr;
        ap->CommitLimit = kWddmApertureBytes;
        ap->SystemMemoryEndAddress = 0xFFFFFFFFFULL;

        out->PagingBufferSegmentId = ApertureSegmentId(a);
        out->PagingBufferSize = kWddmDmaBufBytes;
        out->PagingBufferPrivateDataSize = 64u;
        st = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_QUERYSEGMENT4: {
        /*
         * WDDM 2.x form of QUERYSEGMENT3. Same segments; every segment is in
         * the local budget group: on an integrated adapter VidMm divides by
         * the local group's budget, and an empty one ends in a divide by
         * zero in dxgmms2 (0x7E). Count pass = NbSegment 0.
         */
        if (!g_WddmV2) {
            st = STATUS_NOT_SUPPORTED;
            break;
        }
        if (!q->pOutputData || q->OutputDataSize < sizeof(DXGK_QUERYSEGMENTOUT4)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        if (q->pInputData && q->InputDataSize >= sizeof(DXGK_QUERYSEGMENTIN4) &&
            static_cast<const DXGK_QUERYSEGMENTIN4 *>(q->pInputData)->PhysicalAdapterIndex != 0u) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }
        auto *out = static_cast<DXGK_QUERYSEGMENTOUT4 *>(q->pOutputData);
        const bool hasLocalVram = HasLocalVramSegment(a);
        const UINT segCount = hasLocalVram ? 2u : 1u;
        out->SegmentDescriptorStride = sizeof(DXGK_SEGMENTDESCRIPTOR4);
        out->PagingBufferSegmentId = ApertureSegmentId(a);
        out->PagingBufferSize = kWddmDmaBufBytes;
        out->PagingBufferPrivateDataSize = 64u;
        if (out->NbSegment == 0u || !out->pSegmentDescriptor) {
            out->NbSegment = segCount;
            st = STATUS_SUCCESS;
            break;
        }
        if (out->NbSegment < segCount) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        RtlZeroMemory(out->pSegmentDescriptor, sizeof(DXGK_SEGMENTDESCRIPTOR4) * segCount);
        auto *desc = reinterpret_cast<DXGK_SEGMENTDESCRIPTOR4 *>(out->pSegmentDescriptor);
        UINT idx = 0u;
        if (hasLocalVram) {
            auto *vram = &desc[idx++];
            vram->Flags.CpuVisible = 1u;
            vram->Flags.PopulatedFromSystemMemory = 1u; /* carved out of system RAM by the firmware */
            vram->Flags.LocalBudgetGroup = 1u;
            vram->BaseAddress = a->VramPhys;
            vram->CpuTranslatedAddress = a->VramPhys;
            vram->Size = a->VramBytes;
            vram->CommitLimit = a->VramBytes;
            vram->SystemMemoryEndAddress = 0xFFFFFFFFFULL;
        }
        auto *ap = &desc[idx++];
        ap->Flags.Aperture = 1u;
        ap->Flags.CpuVisible = 1u;
        ap->Flags.CacheCoherent =
            (g_SunxiApertureCached || (a->Gpu.PowerLeaseHeld && a->Gpu.Lease.CacheCoherent)) ? 1u : 0u;
        if (MpoActive()) {
            ap->Flags.DirectFlip = 1u;
        }
        ap->Flags.ApplicationTarget = 1u;
        ap->Flags.LocalBudgetGroup = 1u;
        ap->BaseAddress.QuadPart = 0LL;
        ap->CpuTranslatedAddress.QuadPart = 0LL;
        ap->Size = kWddmApertureBytes;
        ap->CommitLimit = kWddmApertureBytes;
        ap->SystemMemoryEndAddress = 0xFFFFFFFFFULL;
        out->NbSegment = segCount;
        st = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_PHYSICALADAPTERCAPS: {
        /*
         * The paging node must be a COPY node of its own below
         * NumExecutionNodes (node 2, TDM; GetNodeMetadata says COPY), and the
         * handle is DXGKRNL's DeviceHandle from StartDevice, not our context.
         * Older DXGKRNLs ask with a buffer that ends at Flags.
         */
        if (!g_WddmV2) {
            st = STATUS_NOT_SUPPORTED;
            break;
        }
        constexpr SIZE_T kMin = RTL_SIZEOF_THROUGH_FIELD(DXGK_PHYSICALADAPTERCAPS, Flags);
        if (!q->pOutputData || q->OutputDataSize < kMin) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        if (q->pInputData && q->InputDataSize >= sizeof(DXGK_QUERYPHYSICALADAPTERCAPSIN) &&
            static_cast<const DXGK_QUERYPHYSICALADAPTERCAPSIN *>(q->pInputData)->PhysicalAdapterIndex != 0u) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }
        if (!a->Dxg.DeviceHandle) {
            st = STATUS_DEVICE_NOT_READY;
            break;
        }
        auto *pc = static_cast<DXGK_PHYSICALADAPTERCAPS *>(q->pOutputData);
        RtlZeroMemory(pc, q->OutputDataSize);
        pc->NumExecutionNodes = static_cast<WORD>(kWddmEngineNodeCount);
        pc->PagingNodeIndex = 2u;
        pc->DxgkPhysicalAdapterHandle = a->Dxg.DeviceHandle;
        pc->Flags.GpuMmuSupported = GpuMmuActive() ? 1u : 0u;
        if (q->OutputDataSize >= RTL_SIZEOF_THROUGH_FIELD(DXGK_PHYSICALADAPTERCAPS, VPRPagingNode)) {
            pc->VPRPagingNode = 2u;
        }
        st = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_GPUMMUCAPS: {
        if (!GpuMmuActive()) {
            st = STATUS_NOT_SUPPORTED;
            break;
        }
        if (q->pInputData && q->InputDataSize >= sizeof(DXGK_QUERYGPUMMUCAPSIN) &&
            static_cast<const DXGK_QUERYGPUMMUCAPSIN *>(q->pInputData)->PhysicalAdapterIndex != 0u) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }
        if (!q->pOutputData || q->OutputDataSize < sizeof(DXGK_GPUMMUCAPS)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        auto *mmu = static_cast<DXGK_GPUMMUCAPS *>(q->pOutputData);
        RtlZeroMemory(mmu, q->OutputDataSize);
        mmu->ReadOnlyMemorySupported = 1u;
        mmu->CacheCoherentMemorySupported =
            (g_SunxiApertureCached || (a->Gpu.PowerLeaseHeld && a->Gpu.Lease.CacheCoherent)) ? 1u : 0u;
        mmu->PageTableUpdateRequireAddressSpaceIdle = 1u;
        mmu->PageTableUpdateMode = DXGK_PAGETABLEUPDATE_CPU_VIRTUAL;
        mmu->VirtualAddressBitCount = 40u;  /* PowerVR BXM-4-64 40-bit VA: 10+9+9+12 */
        mmu->PageTableLevelCount = 3u;      /* Level 0=PT, Level 1=PD, Level 2=PC */
        mmu->LeafPageTableSizeFor64KPagesInBytes = 0u;
        st = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_PAGETABLELEVELDESC: {
        if (!GpuMmuActive()) {
            st = STATUS_NOT_SUPPORTED;
            break;
        }
        if (!q->pInputData || q->InputDataSize < sizeof(DXGK_QUERYPAGETABLELEVELDESCIN)) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }
        const auto *in = static_cast<const DXGK_QUERYPAGETABLELEVELDESCIN *>(q->pInputData);
        if (in->PhysicalAdapterIndex != 0u || in->LevelIndex >= 3u) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }
        if (!q->pOutputData || q->OutputDataSize < sizeof(DXGK_PAGE_TABLE_LEVEL_DESC)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        auto *level = static_cast<DXGK_PAGE_TABLE_LEVEL_DESC *>(q->pOutputData);
        RtlZeroMemory(level, q->OutputDataSize);
        /* System memory page tables (segment 0): PC=1024x4B, PD=512x8B, PT=512x8B (all 4 KiB). */
        level->PageTableSegmentId = 0u;
        level->PagingProcessPageTableSegmentId = 0u;
        level->PageTableIndexBitCount = (in->LevelIndex == 2u) ? 10u : 9u;
        level->PageTableSizeInBytes = PAGE_SIZE;
        level->PageTableAlignmentInBytes = PAGE_SIZE;
        st = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_DISPLAY_DRIVERCAPS_EXTENSION: {
        if (!g_WddmV2) {
            st = STATUS_NOT_SUPPORTED;
            break;
        }
        if (!q->pOutputData || q->OutputDataSize < sizeof(DXGK_DISPLAY_DRIVERCAPS_EXTENSION)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        auto *ext = static_cast<DXGK_DISPLAY_DRIVERCAPS_EXTENSION *>(q->pOutputData);
        RtlZeroMemory(ext, q->OutputDataSize);
        if (a->Pipe.MappedAll) {
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_5)
            ext->HdrARGB10ScanoutSupport = 1u;
#endif
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_7)
            ext->Hdr10MetadataSupport = 1u;
#endif
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_9)
            ext->VirtualRefreshRateSupport = 1u;
#endif
        }
        st = STATUS_SUCCESS;
        break;
    }

    case DXGKQAITYPE_UMDRIVERPRIVATE: {
        if (!q->pOutputData || q->OutputDataSize < sizeof(SUNXI_GPU_ESC_DEV_QUERY)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        auto *dq = static_cast<SUNXI_GPU_ESC_DEV_QUERY *>(q->pOutputData);
        RtlZeroMemory(dq, sizeof(*dq));
        dq->hdr.magic = SUNXI_GPU_UAPI_MAGIC;
        dq->hdr.version = SUNXI_GPU_UAPI_VERSION;
        dq->hdr.op = SunxiGpuEscDevQuery;
        dq->hdr.reserved = SUNXI_GPU_DEV_CAP_TRACK;
        dq->arch = static_cast<uint32_t>(a->Gpu.Arch);
        dq->feature_mask = a->FeatureMask;
        dq->power_ready = (a->Gpu.Ready && a->Gpu.PowerLeaseHeld) ? 1u : 0u;
        dq->fw_booted = a->Gpu.FwBooted ? 1u : 0u;
        dq->bvnc = a->Gpu.Ready ? a->Gpu.Profile.packed_bvnc : 0ULL;
        dq->core_clock_hz = a->Gpu.PowerLeaseHeld ? a->Gpu.Lease.CoreClockHz : 0u;
        dq->phys_bus_width = a->Gpu.Ready ? a->Gpu.Profile.phys_bus_width : 36u;
        dq->virt_bus_width = a->Gpu.Ready ? a->Gpu.Profile.virt_bus_width : 40u;
        dq->slc_cache_line_bytes = a->Gpu.Ready ? a->Gpu.Profile.slc_cache_line_bytes : 64u;
        dq->num_clusters = a->Gpu.Ready ? a->Gpu.Profile.num_clusters : 1u;
        dq->cache_coherent = (a->Gpu.PowerLeaseHeld && a->Gpu.Lease.CacheCoherent) ? 1u : 0u;
        st = STATUS_SUCCESS;
        break;
    }

    default:
        if (g_DodQueryAdapterInfo) {
            st = g_DodQueryAdapterInfo(hAdapter, q);
        } else {
            st = STATUS_NOT_SUPPORTED;
        }
        break;
    }

    /* The perf data is sampled about every second: kept out of both logs. */
    const bool sampled = q->Type == DXGKQAITYPE_NODEPERFDATA || q->Type == DXGKQAITYPE_ADAPTERPERFDATA;
    if (sampled) {
        static volatile LONG s_perfLog = 0;
        if (InterlockedIncrement(&s_perfLog) <= 4 || !NT_SUCCESS(st)) {
            SunxiGpuLog("SUNXI_KMD: perf data QAI type=%u in=%u out=%u status=0x%08lx core %llu Hz max %llu Hz\n",
                        static_cast<ULONG>(q->Type), q->InputDataSize, q->OutputDataSize, static_cast<ULONG>(st),
                        GpuCoreClockHz(a), GpuMaxClockHz(a));
        }
        return st;
    }
    {
        TraceLoggingWrite(SunxiTrace, "WddmQai",
            TraceLoggingUInt32(static_cast<ULONG>(q->Type), "Type"),
            TraceLoggingUInt32(q->InputDataSize, "InBytes"),
            TraceLoggingUInt32(q->OutputDataSize, "OutBytes"),
            TraceLoggingNTStatus(st, "Status"));
    }
    if (g_WddmV2) {
        static volatile LONG s_qaiLog = 0;
        if (InterlockedIncrement(&s_qaiLog) <= 64 || !NT_SUCCESS(st)) {
            SunxiGpuLog(
                "SUNXI_KMD: WDDM2 QAI type=%u in=%u out=%u status=0x%08lx\n",
                static_cast<ULONG>(q->Type), q->InputDataSize, q->OutputDataSize, static_cast<ULONG>(st));
        }
    }
    return st;
}

} // namespace sunxi_wddm
