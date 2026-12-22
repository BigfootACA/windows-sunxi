/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * d3d12_adapter_caps.cpp - Adapter capability queries, supported DDI versions,
 * extended feature negotiation, DXGI DDI stubs, and video DDI table population.
 */
#include "d3d12_internal.h"

namespace sunxi_d3d12 {

static constexpr UINT64 kSupportedVersions[] = {
    D3D12DDI_SUPPORTED_0101,
    D3D12DDI_SUPPORTED_0080,
    D3D12DDI_SUPPORTED_0052
};

/* ---------- DXGI Table (minimal stub for 3D device creation) ---------- */

static HRESULT APIENTRY DxgiPresent(DXGI_DDI_ARG_PRESENT *) { return S_OK; }
static HRESULT APIENTRY DxgiGetGammaCaps(DXGI_DDI_ARG_GET_GAMMA_CONTROL_CAPS *p) {
    if (!p || !p->pGammaCapabilities) return E_INVALIDARG;
    auto *c = p->pGammaCapabilities;
    memset(c, 0, sizeof(*c));
    c->ScaleAndOffsetSupported = TRUE;
    c->MinConvertedValue = 0.0f;
    c->MaxConvertedValue = 1.0f;
    c->NumGammaControlPoints = 1025u;
    for (UINT i = 0u; i < 1025u; ++i) {
        c->ControlPointPositions[i] = static_cast<float>(i) / 1024.0f;
    }
    return S_OK;
}
static HRESULT APIENTRY DxgiSetDisplayMode(DXGI_DDI_ARG_SETDISPLAYMODE *) { return S_OK; }
static HRESULT APIENTRY DxgiSetResourcePriority(DXGI_DDI_ARG_SETRESOURCEPRIORITY *) { return S_OK; }
static HRESULT APIENTRY DxgiQueryResourceResidency(DXGI_DDI_ARG_QUERYRESOURCERESIDENCY *p)
{
    if (p && p->pStatus) {
        for (UINT i = 0u; i < p->Resources; ++i) p->pStatus[i] = DXGI_DDI_RESIDENCY_FULLY_RESIDENT;
    }
    return S_OK;
}
static HRESULT APIENTRY DxgiRotateResourceIdentities(DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES *) { return S_OK; }
static HRESULT APIENTRY DxgiBlt(DXGI_DDI_ARG_BLT *) { return S_OK; }
static HRESULT APIENTRY DxgiResolveSharedResource(DXGI_DDI_ARG_RESOLVESHAREDRESOURCE *) { return S_OK; }
static HRESULT APIENTRY DxgiBlt1(DXGI_DDI_ARG_BLT1 *) { return S_OK; }
static HRESULT APIENTRY DxgiOfferResources(DXGI_DDI_ARG_OFFERRESOURCES *) { return S_OK; }
static HRESULT APIENTRY DxgiOfferResources1(DXGI_DDI_ARG_OFFERRESOURCES1 *) { return S_OK; }
static HRESULT APIENTRY DxgiReclaimResources(DXGI_DDI_ARG_RECLAIMRESOURCES *) { return S_OK; }
static HRESULT APIENTRY DxgiReclaimResources1(DXGI_DDI_ARG_RECLAIMRESOURCES1 *) { return S_OK; }
static HRESULT APIENTRY DxgiGetMpoCaps(DXGI_DDI_ARG_GETMULTIPLANEOVERLAYCAPS *p) { if (p) memset(&p->MultiplaneOverlayCaps, 0, sizeof(p->MultiplaneOverlayCaps)); return S_OK; }
static HRESULT APIENTRY DxgiGetMpoGroupCaps(DXGI_DDI_ARG_GETMULTIPLANEOVERLAYGROUPCAPS *p) { if (p) memset(&p->MultiplaneOverlayGroupCaps, 0, sizeof(p->MultiplaneOverlayGroupCaps)); return S_OK; }
static HRESULT APIENTRY DxgiPresentMpo(DXGI_DDI_ARG_PRESENTMULTIPLANEOVERLAY *) { return S_OK; }
static HRESULT APIENTRY DxgiPresent1(DXGI_DDI_ARG_PRESENT1 *) { return S_OK; }
static HRESULT APIENTRY DxgiCheckPresentDuration(DXGI_DDI_ARG_CHECKPRESENTDURATIONSUPPORT *p) { if (p) { p->ClosestSmallerDuration = 0u; p->ClosestLargerDuration = 0u; } return S_OK; }
static HRESULT APIENTRY DxgiTrimResidencySet(DXGI_DDI_ARG_TRIMRESIDENCYSET *) { return S_OK; }
static HRESULT APIENTRY DxgiCheckMpoColorSpace(DXGI_DDI_ARG_CHECKMULTIPLANEOVERLAYCOLORSPACESUPPORT *p) { if (p) p->Supported = FALSE; return S_OK; }
static HRESULT APIENTRY DxgiPresentMpo1(DXGI_DDI_ARG_PRESENTMULTIPLANEOVERLAY1 *) { return S_OK; }

/* ---------- Adapter Versions, Caps & Extended Features ---------- */

HRESULT APIENTRY AdpGetSupportedVersions(
    D3D12DDI_HADAPTER, _Inout_ UINT32 *puEntries, _Out_writes_opt_(*puEntries) UINT64 *pVersions)
{
    if (!puEntries) return E_INVALIDARG;
    const UINT32 total = static_cast<UINT32>(_countof(kSupportedVersions));
    if (!pVersions) {
        *puEntries = total;
        TraceFmt(L"sunxi_gpu_d3d12: GetSupportedVersions count -> %u", total);
        return S_OK;
    }
    UINT32 n = (*puEntries < total) ? *puEntries : total;
    memcpy(pVersions, kSupportedVersions, n * sizeof(UINT64));
    *puEntries = n;
    TraceFmt(L"sunxi_gpu_d3d12: GetSupportedVersions fill -> %u (0x%llx)", n, n ? pVersions[0] : 0ULL);
    return S_OK;
}

static HRESULT APIENTRY AdpGetCapsImpl(D3D12DDI_HADAPTER hAdp, CONST D3D12DDIARG_GETCAPS *pCaps)
{
    if (!pCaps || !pCaps->pData) return E_INVALIDARG;
    const auto *adp = static_cast<const GpuUmdAdapter *>(hAdp.pDrvPrivate);

    switch (pCaps->Type) {
    case D3D12DDICAPS_TYPE_0033_ADAPTER_COMPUTE_ONLY:
        if (pCaps->DataSize < sizeof(BOOL)) return E_INVALIDARG;
        *static_cast<BOOL *>(pCaps->pData) = FALSE;
        return S_OK;

    case D3D12DDICAPS_TYPE_0023_UMD_BASED_COMMAND_QUEUE_PRIORITY:
    case D3D12DDICAPS_TYPE_0050_HARDWARE_SCHEDULING_CAPS:
    case D3D12DDICAPS_TYPE_0022_CPU_PAGE_TABLE_FALSE_POSITIVES:
    case D3D12DDICAPS_TYPE_QUERY_META_COMMAND_CAPS_0061:
    case D3D12DDICAPS_TYPE_EXECUTECOMMANDLISTS_PARALLELISM:
    case D3D12DDICAPS_TYPE_SAMPLER_FEEDBACK_0073:
    case D3D12DDICAPS_TYPE_0073_SUPPORT_BATCHED_MARKERS:
    case D3D12DDICAPS_TYPE_0074_PROTECTED_RESOURCE_SESSION_TYPE_COUNT:
    case D3D12DDICAPS_TYPE_0074_PROTECTED_RESOURCE_SESSION_TYPES:
    case D3D12DDICAPS_TYPE_OPTIONS_0090:
    case D3D12DDICAPS_TYPE_OPTIONS_0091:
    case D3D12DDICAPS_TYPE_OPTIONS_0093:
    case D3D12DDICAPS_TYPE_OPTIONS_0098:
    case D3D12DDICAPS_TYPE_OPTIONS_0101:
        if (pCaps->Type == D3D12DDICAPS_TYPE_OPTIONS_0101 && adp) adp->IsDdi0101 = true;
        if (pCaps->DataSize < sizeof(UINT)) return E_INVALIDARG;
        memset(pCaps->pData, 0, pCaps->DataSize);
        return S_OK;

    case D3D12DDICAPS_TYPE_D3D12_OPTIONS: {
        if (pCaps->DataSize >= sizeof(D3D12DDI_D3D12_OPTIONS_DATA_0089)) {
            if (adp) adp->IsDdi0101 = true;
            auto *opts = static_cast<D3D12DDI_D3D12_OPTIONS_DATA_0089 *>(pCaps->pData);
            memset(opts, 0, pCaps->DataSize);
            opts->ResourceBindingTier = D3D12DDI_RESOURCE_BINDING_TIER_3;
            opts->TiledResourcesTier = D3D12DDI_TILED_RESOURCES_TIER_2;
            opts->ResourceHeapTier = D3D12DDI_RESOURCE_HEAP_TIER_2;
            opts->RenderPassTier = D3D12DDI_RENDER_PASS_TIER_2;
            opts->OutputMergerLogicOp = TRUE;
            opts->CopyQueueTimestampQueriesSupported = TRUE;
            opts->DriverManagedShaderCachePresent = TRUE;
            opts->WriteBufferImmediateQueueFlags =
                static_cast<D3D12DDI_COMMAND_QUEUE_FLAGS>(
                    D3D12DDI_COMMAND_QUEUE_FLAG_3D | D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE | D3D12DDI_COMMAND_QUEUE_FLAG_COPY);
            return S_OK;
        }
        if (pCaps->DataSize >= sizeof(D3D12DDI_D3D12_OPTIONS_DATA_0080)) {
            auto *opts = static_cast<D3D12DDI_D3D12_OPTIONS_DATA_0080 *>(pCaps->pData);
            memset(opts, 0, pCaps->DataSize);
            opts->ResourceBindingTier = D3D12DDI_RESOURCE_BINDING_TIER_3;
            opts->TiledResourcesTier = D3D12DDI_TILED_RESOURCES_TIER_2;
            opts->ResourceHeapTier = D3D12DDI_RESOURCE_HEAP_TIER_2;
            opts->RenderPassTier = D3D12DDI_RENDER_PASS_TIER_2;
            opts->OutputMergerLogicOp = TRUE;
            opts->CopyQueueTimestampQueriesSupported = TRUE;
            opts->DriverManagedShaderCachePresent = TRUE;
            opts->WriteBufferImmediateQueueFlags =
                static_cast<D3D12DDI_COMMAND_QUEUE_FLAGS>(
                    D3D12DDI_COMMAND_QUEUE_FLAG_3D | D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE | D3D12DDI_COMMAND_QUEUE_FLAG_COPY);
            return S_OK;
        }
        if (pCaps->DataSize < sizeof(D3D12DDI_D3D12_OPTIONS_DATA_0052)) return E_INVALIDARG;
        auto *opts = static_cast<D3D12DDI_D3D12_OPTIONS_DATA_0052 *>(pCaps->pData);
        memset(opts, 0, pCaps->DataSize);
        opts->ResourceBindingTier = D3D12DDI_RESOURCE_BINDING_TIER_3;
        opts->TiledResourcesTier = D3D12DDI_TILED_RESOURCES_TIER_2;
        opts->ResourceHeapTier = D3D12DDI_RESOURCE_HEAP_TIER_2;
        opts->OutputMergerLogicOp = TRUE;
        opts->CopyQueueTimestampQueriesSupported = TRUE;
        opts->WriteBufferImmediateQueueFlags =
            static_cast<D3D12DDI_COMMAND_QUEUE_FLAGS>(
                D3D12DDI_COMMAND_QUEUE_FLAG_3D | D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE | D3D12DDI_COMMAND_QUEUE_FLAG_COPY);
        return S_OK;
    }

    case D3D12DDICAPS_TYPE_ARCHITECTURE_INFO: {
        if (pCaps->DataSize < sizeof(D3D12DDI_ARCHITECTURE_INFO_DATA)) return E_INVALIDARG;
        auto *ai = static_cast<D3D12DDI_ARCHITECTURE_INFO_DATA *>(pCaps->pData);
        memset(ai, 0, pCaps->DataSize);
        ai->TileBasedDeferredRenderer = TRUE;
        return S_OK;
    }

    case D3D12DDICAPS_TYPE_SHADER: {
        if (pCaps->DataSize < sizeof(D3D12DDI_SHADER_CAPS_0042)) return E_INVALIDARG;
        auto *sc = static_cast<D3D12DDI_SHADER_CAPS_0042 *>(pCaps->pData);
        memset(sc, 0, pCaps->DataSize);
        /* PowerVR BXM-4-64 MC1: 64 FP32 ALU lanes/cluster.
         * Soft FP64 + 64-bit int + 16-bit types + typed UAV load + scalar subgroup WaveOps. */
        sc->MinPrecision = D3D12DDI_SHADER_MIN_PRECISION_16_BIT;
        sc->DoubleOps = TRUE;
        sc->TypedUAVLoadAdditionalFormats = TRUE;
        sc->WaveOps = FALSE;
        sc->WaveLaneCountMin = 32u;
        sc->WaveLaneCountMax = 32u;
        sc->TotalLaneCount = 64u * ((adp && adp->DevInfo.num_clusters) ? adp->DevInfo.num_clusters : 1u);
        sc->Int64Ops = TRUE;
        sc->Native16BitOps = TRUE;
        return S_OK;
    }

    case D3D12DDICAPS_TYPE_0011_SHADER_MODELS: {
        if (pCaps->DataSize < sizeof(D3D12DDI_D3D12_SHADER_MODELS_DATA_0011)) return E_INVALIDARG;
        auto *m = static_cast<D3D12DDI_D3D12_SHADER_MODELS_DATA_0011 *>(pCaps->pData);
        if (!m->pNumShaderModelsSupported) return E_INVALIDARG;
        static constexpr D3D12DDI_SHADER_MODEL kModels[] = {
            D3D12DDI_SHADER_MODEL_5_1_RELEASE_0011,
            D3D12DDI_SHADER_MODEL_6_0_RELEASE_0011,
            D3D12DDI_SHADER_MODEL_6_1_RELEASE_0033,
            D3D12DDI_SHADER_MODEL_6_2_RELEASE_0042,
            D3D12DDI_SHADER_MODEL_6_3_RELEASE_0054,
            D3D12DDI_SHADER_MODEL_6_4_RELEASE_0062,
            D3D12DDI_SHADER_MODEL_6_5_RELEASE_0071,
        };
        constexpr UINT kCount = static_cast<UINT>(_countof(kModels));
        if (!m->pShaderModelsSupported) {
            *m->pNumShaderModelsSupported = kCount;
        } else {
            const UINT n = (*m->pNumShaderModelsSupported < kCount) ? *m->pNumShaderModelsSupported : kCount;
            for (UINT i = 0u; i < n; ++i) m->pShaderModelsSupported[i] = kModels[i];
            *m->pNumShaderModelsSupported = n;
        }
        return S_OK;
    }

    case D3D12DDICAPS_TYPE_GPUVA_CAPS: {
        if (pCaps->DataSize < sizeof(D3D12DDI_GPUVA_CAPS_0004)) return E_INVALIDARG;
        auto *va = static_cast<D3D12DDI_GPUVA_CAPS_0004 *>(pCaps->pData);
        memset(va, 0, pCaps->DataSize);
        const UINT bits = (adp && adp->DevInfo.virt_bus_width >= 32u) ? adp->DevInfo.virt_bus_width : 40u;
        va->MaxGPUVirtualAddressBitsPerResource = bits;
        return S_OK;
    }

    case D3D12DDICAPS_TYPE_TEXTURE_LAYOUT_SETS: {
        if (pCaps->DataSize < sizeof(D3D12DDI_ROW_MAJOR_LAYOUT_CAPS)) return E_INVALIDARG;
        auto *layout = static_cast<D3D12DDI_ROW_MAJOR_LAYOUT_CAPS *>(pCaps->pData);
        memset(layout, 0, pCaps->DataSize);
        for (auto &sub : layout->SubCaps) sub = { 16u, 512u, 256u, 256u };
        return S_OK;
    }

    case D3D12DDICAPS_TYPE_0022_TEXTURE_LAYOUT: {
        if (!pCaps->pInfo) {
            if (pCaps->DataSize < sizeof(D3D12DDI_TEXTURE_LAYOUT_CAPS_0026)) return E_INVALIDARG;
            auto *tl = static_cast<D3D12DDI_TEXTURE_LAYOUT_CAPS_0026 *>(pCaps->pData);
            memset(tl, 0, pCaps->DataSize);
            tl->SupportsRowMajorTexture = TRUE;
            return S_OK;
        }
        memset(pCaps->pData, 0, pCaps->DataSize);
        return S_OK;
    }

    case D3D12DDICAPS_TYPE_TEXTURE_LAYOUT: {
        memset(pCaps->pData, 0, pCaps->DataSize);
        return S_OK;
    }

    case D3D12DDICAPS_TYPE_MEMORY_ARCHITECTURE: {
        if (pCaps->DataSize < sizeof(D3D12DDI_MEMORY_ARCHITECTURE_CAPS_0041)) return E_INVALIDARG;
        auto *arch = static_cast<D3D12DDI_MEMORY_ARCHITECTURE_CAPS_0041 *>(pCaps->pData);
        memset(arch, 0, pCaps->DataSize);
        arch->UMA = TRUE;
        arch->IOCoherent = TRUE;
        arch->CacheCoherent = (adp && adp->DevInfo.cache_coherent) ? TRUE : FALSE;
        return S_OK;
    }

    case D3D12DDICAPS_TYPE_0081_3DPIPELINESUPPORT1: {
        if (pCaps->DataSize < sizeof(D3D12DDI_3DPIPELINESUPPORT1_DATA_0081)) return E_INVALIDARG;
        auto *lv = static_cast<D3D12DDI_3DPIPELINESUPPORT1_DATA_0081 *>(pCaps->pData);
        lv->MaximumDriverSupportedFeatureLevel = D3D12DDI_3DPIPELINELEVEL_12_0;
        return S_OK;
    }

    case D3D12DDICAPS_TYPE_3DPIPELINESUPPORT:
        if (pCaps->DataSize < sizeof(D3D12DDI_3DPIPELINELEVEL)) return E_INVALIDARG;
        *static_cast<D3D12DDI_3DPIPELINELEVEL *>(pCaps->pData) = D3D12DDI_3DPIPELINELEVEL_12_0;
        return S_OK;

    case D3D12DDICAPS_TYPE_SWIZZLE_PATTERN:
    case D3D12DDICAPS_TYPE_0022_SWIZZLE_PATTERN:
        memset(pCaps->pData, 0, pCaps->DataSize);
        return S_OK;

    default:
        return E_NOTIMPL;
    }
}

HRESULT APIENTRY AdpGetCaps(D3D12DDI_HADAPTER hAdp, CONST D3D12DDIARG_GETCAPS *pCaps)
{
    HRESULT hr = AdpGetCapsImpl(hAdp, pCaps);
    if (pCaps) {
        TraceFmt(L"sunxi_gpu_d3d12: GetCaps type=%u size=%u info=%p hr=0x%08lx",
                 static_cast<UINT>(pCaps->Type), pCaps->DataSize, pCaps->pInfo, hr);
    }
    return hr;
}

HRESULT APIENTRY AdpGetOptionalDdiTables(
    D3D12DDI_HADAPTER, _Inout_ UINT32 *puEntries, _Out_writes_opt_(*puEntries) D3D12DDI_TABLE_REQUEST *pRequests)
{
    static constexpr D3D12DDI_TABLE_REQUEST kOptTables[] = {
        { D3D12DDI_TABLE_TYPE_0020_EXTENDED_FEATURES,             1u },
        { D3D12DDI_TABLE_TYPE_0020_DEVICE_VIDEO,                  1u },
        { D3D12DDI_TABLE_TYPE_0022_COMMAND_QUEUE_VIDEO_DECODE,    1u },
        { D3D12DDI_TABLE_TYPE_0022_COMMAND_LIST_VIDEO_DECODE,     1u },
        { D3D12DDI_TABLE_TYPE_0022_COMMAND_QUEUE_VIDEO_PROCESS,   1u },
        { D3D12DDI_TABLE_TYPE_0022_COMMAND_LIST_VIDEO_PROCESS,    1u },
        { D3D12DDI_TABLE_TYPE_0053_COMMAND_QUEUE_VIDEO_ENCODE,    1u },
        { D3D12DDI_TABLE_TYPE_0053_COMMAND_LIST_VIDEO_ENCODE,     1u },
        { D3D12DDI_TABLE_TYPE_0043_RENDER_PASS,                   1u },
    };
    if (!puEntries) return E_INVALIDARG;
    constexpr UINT32 kTotal = static_cast<UINT32>(_countof(kOptTables));
    if (!pRequests) {
        *puEntries = kTotal;
        TraceFmt(L"sunxi_gpu_d3d12: GetOptionalDdiTables count -> %u", kTotal);
        return S_OK;
    }
    const UINT32 n = (*puEntries < kTotal) ? *puEntries : kTotal;
    memcpy(pRequests, kOptTables, n * sizeof(D3D12DDI_TABLE_REQUEST));
    *puEntries = n;
    TraceFmt(L"sunxi_gpu_d3d12: GetOptionalDdiTables fill -> %u", n);
    return S_OK;
}

static HRESULT APIENTRY ExtendedFeatures(D3D12DDI_HDEVICE, UINT *count, D3D12DDI_FEATURE_0020 *pFeatures)
{
    static constexpr D3D12DDI_FEATURE_0020 kFeats[] = {
        D3D12DDI_FEATURE_0020_VIDEO,
        D3D12DDI_FEATURE_0043_RENDER_PASS,
    };
    constexpr UINT kTotal = static_cast<UINT>(_countof(kFeats));
    if (!count) return E_INVALIDARG;
    if (!pFeatures) {
        *count = kTotal;
        TraceFmt(L"sunxi_gpu_d3d12: ExtendedFeatures count -> %u", kTotal);
        return S_OK;
    }
    const UINT n = (*count < kTotal) ? *count : kTotal;
    for (UINT i = 0u; i < n; ++i) pFeatures[i] = kFeats[i];
    *count = n;
    TraceFmt(L"sunxi_gpu_d3d12: ExtendedFeatures fill -> %u (VIDEO+RENDER_PASS)", *count);
    return S_OK;
}

static HRESULT APIENTRY ExtendedFeatures0096(
    D3D12DDI_HDEVICE hDev, D3D12DDI_FEATURE_0020, UINT *count, D3D12DDI_FEATURE_0020 *pFeatures)
{
    return ExtendedFeatures(hDev, count, pFeatures);
}

static HRESULT APIENTRY FeatureVersions(D3D12DDI_HDEVICE, D3D12DDI_FEATURE_0020 feat, UINT *count, UINT *pVersions)
{
    if (!count) return E_INVALIDARG;
    if (feat == D3D12DDI_FEATURE_0043_RENDER_PASS) {
        static constexpr UINT kRpVers[] = {
            D3D12DDI_FEATURE_VERSION_RENDER_PASS_0053_0,
        };
        constexpr UINT kTotal = static_cast<UINT>(_countof(kRpVers));
        if (!pVersions) {
            *count = kTotal;
            return S_OK;
        }
        const UINT n = (*count < kTotal) ? *count : kTotal;
        for (UINT i = 0u; i < n; ++i) pVersions[i] = kRpVers[i];
        *count = n;
        return S_OK;
    }
    if (feat != D3D12DDI_FEATURE_0020_VIDEO) {
        *count = 0u;
        return S_OK;
    }
    static constexpr UINT kVideoVers[] = {
#ifdef D3D12DDI_FEATURE_VERSION_VIDEO_0101_0
        D3D12DDI_FEATURE_VERSION_VIDEO_0101_0,
#endif
        D3D12DDI_FEATURE_VERSION_VIDEO_0094_0,
        D3D12DDI_FEATURE_VERSION_VIDEO_0082_0,
        D3D12DDI_FEATURE_VERSION_VIDEO_0043_0,
        D3D12DDI_FEATURE_VERSION_VIDEO_0041_1,
        D3D12DDI_FEATURE_VERSION_VIDEO_0040_0,
        D3D12DDI_FEATURE_VERSION_VIDEO_0033_0,
    };
    constexpr UINT kTotal = static_cast<UINT>(_countof(kVideoVers));
    if (!pVersions) {
        *count = kTotal;
        TraceFmt(L"sunxi_gpu_d3d12: FeatureVersions feat=%u count -> %u", static_cast<UINT>(feat), kTotal);
        return S_OK;
    }
    const UINT n = (*count < kTotal) ? *count : kTotal;
    for (UINT i = 0u; i < n; ++i) pVersions[i] = kVideoVers[i];
    *count = n;
    TraceFmt(L"sunxi_gpu_d3d12: FeatureVersions feat=%u fill -> %u (top=%u)", static_cast<UINT>(feat), n, n ? pVersions[0] : 0u);
    return S_OK;
}

static HRESULT APIENTRY EnableFeature(D3D12DDI_HDEVICE hDev, D3D12DDI_FEATURE_0020 feat, UINT ver)
{
    auto *dev = static_cast<GpuUmdDevice *>(hDev.pDrvPrivate);
    if (feat == D3D12DDI_FEATURE_0043_RENDER_PASS &&
        ver == D3D12DDI_FEATURE_VERSION_RENDER_PASS_0053_0) {
        TraceFmt(L"sunxi_gpu_d3d12: EnableFeature RENDER_PASS ver=%u -> S_OK", ver);
        return S_OK;
    }
    if (feat == D3D12DDI_FEATURE_0020_VIDEO &&
        (
#ifdef D3D12DDI_FEATURE_VERSION_VIDEO_0101_0
         ver == D3D12DDI_FEATURE_VERSION_VIDEO_0101_0 ||
#endif
         ver == D3D12DDI_FEATURE_VERSION_VIDEO_0094_0 ||
         ver == D3D12DDI_FEATURE_VERSION_VIDEO_0082_0 ||
         ver == D3D12DDI_FEATURE_VERSION_VIDEO_0043_0 ||
         ver == D3D12DDI_FEATURE_VERSION_VIDEO_0041_1 ||
         ver == D3D12DDI_FEATURE_VERSION_VIDEO_0040_0 ||
         ver == D3D12DDI_FEATURE_VERSION_VIDEO_0033_0)) {
        if (dev && dev->Adapter) dev->Adapter->EnabledVideoVersion = ver;
        TraceFmt(L"sunxi_gpu_d3d12: EnableFeature feat=%u ver=%u -> S_OK", static_cast<UINT>(feat), ver);
        return S_OK;
    }
    TraceFmt(L"sunxi_gpu_d3d12: EnableFeature feat=%u ver=%u -> UNSUPPORTED", static_cast<UINT>(feat), ver);
    return DXGI_ERROR_UNSUPPORTED;
}

static HRESULT APIENTRY SetFeatureCallbacks(D3D12DDI_HDEVICE, D3D12DDI_TABLE_TYPE t, const void *, SIZE_T sz)
{
    TraceFmt(L"sunxi_gpu_d3d12: SetFeatureCallbacks type=%u size=%llu", static_cast<UINT>(t), static_cast<unsigned long long>(sz));
    return S_OK;
}

/* ---------- Extended Features, DXGI & Video DDI Table Helpers ---------- */

HRESULT FillExtendedFeaturesDdiTable(D3D12DDI_TABLE_TYPE tableType, _Inout_ VOID *pTable, SIZE_T tableSize)
{
    if (tableType == D3D12DDI_TABLE_TYPE_0096_EXTENDED_FEATURES) {
        if (tableSize < sizeof(D3D12DDI_EXTENDED_FEATURES_FUNCS_0096)) return E_INVALIDARG;
        auto *t = static_cast<D3D12DDI_EXTENDED_FEATURES_FUNCS_0096 *>(pTable);
        t->pfnGetSupportedExtendedFeatures = ExtendedFeatures0096;
        t->pfnGetSupportedExtendedFeatureVersions = FeatureVersions;
        t->pfnEnableExtendedFeature = EnableFeature;
        t->pfnSetExtendedFeatureCallbacks = SetFeatureCallbacks;
        return S_OK;
    }
    if (tableType == D3D12DDI_TABLE_TYPE_0020_EXTENDED_FEATURES) {
        if (tableSize < sizeof(D3D12DDI_EXTENDED_FEATURES_FUNCS_0021)) return E_INVALIDARG;
        auto *t = static_cast<D3D12DDI_EXTENDED_FEATURES_FUNCS_0021 *>(pTable);
        t->pfnGetSupportedExtendedFeatures = ExtendedFeatures;
        t->pfnGetSupportedExtendedFeatureVersions = FeatureVersions;
        t->pfnEnableExtendedFeature = EnableFeature;
        t->pfnSetExtendedFeatureCallbacks = SetFeatureCallbacks;
        return S_OK;
    }
    return E_NOTIMPL;
}

HRESULT FillDxgiDdiTable(_Inout_ VOID *pTable, SIZE_T tableSize)
{
    if (tableSize >= sizeof(DXGI1_5_DDI_BASE_FUNCTIONS)) {
        memset(pTable, 0, tableSize);
        auto *t = static_cast<DXGI1_5_DDI_BASE_FUNCTIONS *>(pTable);
        t->pfnPresent = DxgiPresent;
        t->pfnGetGammaCaps = DxgiGetGammaCaps;
        t->pfnSetDisplayMode = DxgiSetDisplayMode;
        t->pfnSetResourcePriority = DxgiSetResourcePriority;
        t->pfnQueryResourceResidency = DxgiQueryResourceResidency;
        t->pfnRotateResourceIdentities = DxgiRotateResourceIdentities;
        t->pfnBlt = DxgiBlt;
        t->pfnResolveSharedResource = DxgiResolveSharedResource;
        t->pfnBlt1 = DxgiBlt1;
        t->pfnOfferResources1 = DxgiOfferResources1;
        t->pfnReclaimResources = DxgiReclaimResources;
        t->pfnGetMultiplaneOverlayCaps = DxgiGetMpoCaps;
        t->pfnGetMultiplaneOverlayGroupCaps = DxgiGetMpoGroupCaps;
        t->pfnPresentMultiplaneOverlay = DxgiPresentMpo;
        t->pfnPresent1 = DxgiPresent1;
        t->pfnCheckPresentDurationSupport = DxgiCheckPresentDuration;
        t->pfnTrimResidencySet = DxgiTrimResidencySet;
        t->pfnCheckMultiplaneOverlayColorSpaceSupport = DxgiCheckMpoColorSpace;
        t->pfnPresentMultiplaneOverlay1 = DxgiPresentMpo1;
        t->pfnReclaimResources1 = DxgiReclaimResources1;
        return S_OK;
    }
    if (tableSize >= sizeof(DXGI1_4_DDI_BASE_FUNCTIONS)) {
        memset(pTable, 0, tableSize);
        auto *t = static_cast<DXGI1_4_DDI_BASE_FUNCTIONS *>(pTable);
        t->pfnPresent = DxgiPresent;
        t->pfnGetGammaCaps = DxgiGetGammaCaps;
        t->pfnSetDisplayMode = DxgiSetDisplayMode;
        t->pfnSetResourcePriority = DxgiSetResourcePriority;
        t->pfnQueryResourceResidency = DxgiQueryResourceResidency;
        t->pfnRotateResourceIdentities = DxgiRotateResourceIdentities;
        t->pfnBlt = DxgiBlt;
        t->pfnResolveSharedResource = DxgiResolveSharedResource;
        t->pfnBlt1 = DxgiBlt1;
        t->pfnOfferResources = DxgiOfferResources;
        t->pfnReclaimResources = DxgiReclaimResources;
        t->pfnGetMultiplaneOverlayCaps = DxgiGetMpoCaps;
        t->pfnGetMultiplaneOverlayGroupCaps = DxgiGetMpoGroupCaps;
        t->pfnPresentMultiplaneOverlay = DxgiPresentMpo;
        t->pfnPresent1 = DxgiPresent1;
        t->pfnCheckPresentDurationSupport = DxgiCheckPresentDuration;
        t->pfnTrimResidencySet = DxgiTrimResidencySet;
        t->pfnCheckMultiplaneOverlayColorSpaceSupport = DxgiCheckMpoColorSpace;
        t->pfnPresentMultiplaneOverlay1 = DxgiPresentMpo1;
        return S_OK;
    }
    return E_INVALIDARG;
}

HRESULT FillVideoDdiTable(
    D3D12DDI_HADAPTER adapter,
    D3D12DDI_TABLE_TYPE tableType,
    _Inout_ VOID *pTable,
    SIZE_T tableSize,
    D3D12DDI_HRTTABLE rtTable)
{
    switch (tableType) {
    case D3D12DDI_TABLE_TYPE_0022_COMMAND_QUEUE_VIDEO_DECODE:
    case D3D12DDI_TABLE_TYPE_0022_COMMAND_QUEUE_VIDEO_PROCESS:
    case D3D12DDI_TABLE_TYPE_0053_COMMAND_QUEUE_VIDEO_ENCODE: {
        if (tableSize < sizeof(D3D12DDI_COMMAND_QUEUE_FUNCS_VIDEO_0020)) return E_INVALIDARG;
        auto *t = static_cast<D3D12DDI_COMMAND_QUEUE_FUNCS_VIDEO_0020 *>(pTable);
        memset(t, 0, tableSize);
        t->pfnExecuteCommandLists = CqExecuteCommandLists;
        t->pfnUpdateTileMappings = CqUpdateTileMappings;
        t->pfnCopyTileMappings = CqCopyTileMappings;
        t->pfnSignalFence = CqSignalFence;
        t->pfnWaitForFence = CqWaitForFence;
        return S_OK;
    }

    case D3D12DDI_TABLE_TYPE_0020_DEVICE_VIDEO: {
        auto *adp = static_cast<GpuUmdAdapter *>(adapter.pDrvPrivate);
        const UINT vver = adp ? adp->EnabledVideoVersion : 0u;
        if (vver >= D3D12DDI_FEATURE_VERSION_VIDEO_0082_0) {
            if (tableSize < sizeof(D3D12DDI_DEVICE_FUNCS_VIDEO_0082_0)) return E_INVALIDARG;
            auto *t = static_cast<D3D12DDI_DEVICE_FUNCS_VIDEO_0082_0 *>(pTable);
            memset(t, 0, tableSize);
            t->pfnGetCaps = DdiVideoGetCaps;
            t->pfnCalcPrivateVideoDecoderSize = DdiCalcVideoDecoderSize0072;
            t->pfnCreateVideoDecoder = DdiCreateVideoDecoder0072;
            t->pfnDestroyVideoDecoder = DdiDestroyVideoDecoder;
            t->pfnCalcPrivateVideoDecoderHeapSize = DdiCalcVideoDecoderHeapSize0072;
            t->pfnCreateVideoDecoderHeap = DdiCreateVideoDecoderHeap0072;
            t->pfnDestroyVideoDecoderHeap = DdiDestroyVideoDecoderHeap;
            t->pfnCalcPrivateVideoProcessorSize = DdiCalcVideoProcessorSize0072;
            t->pfnCreateVideoProcessor = DdiCreateVideoProcessor0072;
            t->pfnDestroyVideoProcessor = DdiDestroyVideoProcessor;
            t->pfnCalcPrivateVideoMotionEstimatorSize = DdiCalcVidMeSize0060;
            t->pfnCreateVideoMotionEstimator = DdiCreateVidMe0060;
            t->pfnDestroyVideoMotionEstimator = DdiDestroyVidMe0053;
            t->pfnCalcPrivateVideoMotionVectorHeapSize = DdiCalcVidMvhSize0060;
            t->pfnCreateVideoMotionVectorHeap = DdiCreateVidMvh0060;
            t->pfnDestroyVideoMotionVectorHeap = DdiDestroyVidMvh0053;
            t->pfnCalcPrivateVideoExtensionCommandSize = DdiCalcVidExtCmdSize0061;
            t->pfnCreateVideoExtensionCommand = DdiCreateVidExtCmd0063;
            t->pfnDestroyVideoExtensionCommand = DdiDestroyVidExtCmd0063;
            t->pfnExecuteDeviceVideoExtensionCommand = DdiExecDevVidExtCmd0076;
            t->pfnCalcPrivateVideoEncoderSize = DdiCalcVidEncSize0082;
            t->pfnCreateVideoEncoder = DdiCreateVidEnc0082;
            t->pfnDestroyVideoEncoder = DdiDestroyVidEnc0080;
            t->pfnCalcPrivateVideoEncoderHeapSize = DdiCalcVidEncHeapSize0080;
            t->pfnCreateVideoEncoderHeap = DdiCreateVidEncHeap0080;
            t->pfnDestroyVideoEncoderHeap = DdiDestroyVidEncHeap0080;
            return S_OK;
        }
        if (vver >= D3D12DDI_FEATURE_VERSION_VIDEO_0043_0) {
            if (tableSize < sizeof(D3D12DDI_DEVICE_FUNCS_VIDEO_0043)) return E_INVALIDARG;
            auto *t = static_cast<D3D12DDI_DEVICE_FUNCS_VIDEO_0043 *>(pTable);
            memset(t, 0, tableSize);
            t->pfnGetCaps = DdiVideoGetCaps;
            t->pfnCalcPrivateVideoDecoderSize = DdiCalcVideoDecoderSize;
            t->pfnCreateVideoDecoder = DdiCreateVideoDecoder;
            t->pfnDestroyVideoDecoder = DdiDestroyVideoDecoder;
            t->pfnCalcPrivateVideoDecoderHeapSize = DdiCalcVideoDecoderHeapSize;
            t->pfnCreateVideoDecoderHeap = DdiCreateVideoDecoderHeap;
            t->pfnDestroyVideoDecoderHeap = DdiDestroyVideoDecoderHeap;
            t->pfnCalcPrivateVideoProcessorSize = DdiCalcVideoProcessorSize0043;
            t->pfnCreateVideoProcessor = DdiCreateVideoProcessor0043;
            t->pfnDestroyVideoProcessor = DdiDestroyVideoProcessor;
            return S_OK;
        }
        if (tableSize < sizeof(D3D12DDI_DEVICE_FUNCS_VIDEO_0033)) return E_INVALIDARG;
        auto *t = static_cast<D3D12DDI_DEVICE_FUNCS_VIDEO_0033 *>(pTable);
        memset(t, 0, tableSize);
        t->pfnGetCaps = DdiVideoGetCaps;
        t->pfnCalcPrivateVideoDecoderSize = DdiCalcVideoDecoderSize;
        t->pfnCreateVideoDecoder = DdiCreateVideoDecoder;
        t->pfnDestroyVideoDecoder = DdiDestroyVideoDecoder;
        t->pfnCalcPrivateVideoDecoderHeapSize = DdiCalcVideoDecoderHeapSize;
        t->pfnCreateVideoDecoderHeap = DdiCreateVideoDecoderHeap;
        t->pfnDestroyVideoDecoderHeap = DdiDestroyVideoDecoderHeap;
        t->pfnCalcPrivateVideoProcessorSize = DdiCalcVideoProcessorSize;
        t->pfnCreateVideoProcessor = DdiCreateVideoProcessor;
        t->pfnDestroyVideoProcessor = DdiDestroyVideoProcessor;
        return S_OK;
    }

    case D3D12DDI_TABLE_TYPE_0022_COMMAND_LIST_VIDEO_DECODE: {
        auto *adp = static_cast<GpuUmdAdapter *>(adapter.pDrvPrivate);
        if (!adp || !rtTable.handle) return E_INVALIDARG;
        const UINT vver = adp->EnabledVideoVersion;
        if (vver >= D3D12DDI_FEATURE_VERSION_VIDEO_0094_0) {
            if (tableSize < sizeof(D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_DECODE_0094)) return E_INVALIDARG;
            auto *t = static_cast<D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_DECODE_0094 *>(pTable);
            memset(t, 0, tableSize);
            t->pfnCloseCommandList = ClClose;
            t->pfnResetCommandList = ClReset;
            t->pfnDiscardResource = ClDiscardRes;
            t->pfnSetMarker = ClSetMarker;
            t->pfnSetPredication = ClSetPredication;
            t->pfnBeginQuery = ClBeginQuery;
            t->pfnEndQuery = ClEndQuery;
            t->pfnResolveQueryData = ClResolveQuery;
            t->pfnResourceBarrier = ClResourceBarrier;
            t->pfnDecodeFrame = ClVideoDecodeFrame0041_1;
            t->pfnSetProtectedResourceSession = ClSetProtSession;
            t->pfnWriteBufferImmediate = ClWriteBufferImm;
            t->pfnInitializeVideoExtensionCommand = ClInitVidExtCmd0063;
            t->pfnExecuteVideoExtensionCommand = ClExecVidExtCmd0063;
            t->pfnBarrier = ClBarrier0094;
        } else if (vver >= D3D12DDI_FEATURE_VERSION_VIDEO_0041_1) {
            if (tableSize < sizeof(D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_DECODE_0041_1)) return E_INVALIDARG;
            auto *t = static_cast<D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_DECODE_0041_1 *>(pTable);
            memset(t, 0, tableSize);
            t->pfnCloseCommandList = ClClose;
            t->pfnResetCommandList = ClReset;
            t->pfnDiscardResource = ClDiscardRes;
            t->pfnSetMarker = ClSetMarker;
            t->pfnSetPredication = ClSetPredication;
            t->pfnBeginQuery = ClBeginQuery;
            t->pfnEndQuery = ClEndQuery;
            t->pfnResolveQueryData = ClResolveQuery;
            t->pfnResourceBarrier = ClResourceBarrier;
            t->pfnDecodeFrame = ClVideoDecodeFrame0041_1;
            t->pfnSetProtectedResourceSession = ClSetProtSession;
            t->pfnWriteBufferImmediate = ClWriteBufferImm;
        } else if (vver >= D3D12DDI_FEATURE_VERSION_VIDEO_0040_0) {
            if (tableSize < sizeof(D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_DECODE_0040)) return E_INVALIDARG;
            auto *t = static_cast<D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_DECODE_0040 *>(pTable);
            memset(t, 0, tableSize);
            t->pfnCloseCommandList = ClClose;
            t->pfnResetCommandList = ClReset;
            t->pfnDiscardResource = ClDiscardRes;
            t->pfnSetMarker = ClSetMarker;
            t->pfnSetPredication = ClSetPredication;
            t->pfnBeginQuery = ClBeginQuery;
            t->pfnEndQuery = ClEndQuery;
            t->pfnResolveQueryData = ClResolveQuery;
            t->pfnResourceBarrier = ClResourceBarrier;
            t->pfnDecodeFrame = ClVideoDecodeFrame;
            t->pfnSetProtectedResourceSession = ClSetProtSession;
            t->pfnWriteBufferImmediate = ClWriteBufferImm;
        } else {
            if (tableSize < sizeof(D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_DECODE_0032)) return E_INVALIDARG;
            auto *t = static_cast<D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_DECODE_0032 *>(pTable);
            memset(t, 0, tableSize);
            t->pfnCloseCommandList = ClClose;
            t->pfnResetCommandList = ClResetVideo;
            t->pfnDiscardResource = ClDiscardRes;
            t->pfnSetMarker = ClSetMarker;
            t->pfnSetPredication = ClSetPredication;
            t->pfnBeginQuery = ClBeginQuery;
            t->pfnEndQuery = ClEndQuery;
            t->pfnResolveQueryData = ClResolveQuery;
            t->pfnResourceBarrier = ClResourceBarrier;
            t->pfnDecodeFrame = ClVideoDecodeFrame;
            t->pfnSetProtectedResourceSession = ClSetProtSession;
            t->pfnWriteBufferImmediate = ClWriteBufferImm;
        }
        adp->VideoDecodeCmdListTable = rtTable;
        return S_OK;
    }

    case D3D12DDI_TABLE_TYPE_0022_COMMAND_LIST_VIDEO_PROCESS: {
        auto *adp = static_cast<GpuUmdAdapter *>(adapter.pDrvPrivate);
        if (!adp || !rtTable.handle) return E_INVALIDARG;
        const UINT vver = adp->EnabledVideoVersion;
        if (vver >= D3D12DDI_FEATURE_VERSION_VIDEO_0094_0) {
            if (tableSize < sizeof(D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_PROCESS_0094)) return E_INVALIDARG;
            auto *t = static_cast<D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_PROCESS_0094 *>(pTable);
            memset(t, 0, tableSize);
            t->pfnCloseCommandList = ClClose;
            t->pfnResetCommandList = ClReset;
            t->pfnDiscardResource = ClDiscardRes;
            t->pfnSetMarker = ClSetMarker;
            t->pfnSetPredication = ClSetPredication;
            t->pfnBeginQuery = ClBeginQuery;
            t->pfnEndQuery = ClEndQuery;
            t->pfnResolveQueryData = ClResolveQuery;
            t->pfnResourceBarrier = ClResourceBarrier;
            t->pfnProcessFrame = ClVideoProcessFrame0043;
            t->pfnSetProtectedResourceSession = ClSetProtSession;
            t->pfnWriteBufferImmediate = ClWriteBufferImm;
            t->pfnInitializeVideoExtensionCommand = ClInitVidExtCmd0063;
            t->pfnExecuteVideoExtensionCommand = ClExecVidExtCmd0063;
            t->pfnBarrier = ClBarrier0094;
        } else if (vver >= D3D12DDI_FEATURE_VERSION_VIDEO_0043_0) {
            if (tableSize < sizeof(D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_PROCESS_0043)) return E_INVALIDARG;
            auto *t = static_cast<D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_PROCESS_0043 *>(pTable);
            memset(t, 0, tableSize);
            t->pfnCloseCommandList = ClClose;
            t->pfnResetCommandList = ClReset;
            t->pfnDiscardResource = ClDiscardRes;
            t->pfnSetMarker = ClSetMarker;
            t->pfnSetPredication = ClSetPredication;
            t->pfnBeginQuery = ClBeginQuery;
            t->pfnEndQuery = ClEndQuery;
            t->pfnResolveQueryData = ClResolveQuery;
            t->pfnResourceBarrier = ClResourceBarrier;
            t->pfnProcessFrame = ClVideoProcessFrame0043;
            t->pfnSetProtectedResourceSession = ClSetProtSession;
            t->pfnWriteBufferImmediate = ClWriteBufferImm;
        } else if (vver >= D3D12DDI_FEATURE_VERSION_VIDEO_0040_0) {
            if (tableSize < sizeof(D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_PROCESS_0040)) return E_INVALIDARG;
            auto *t = static_cast<D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_PROCESS_0040 *>(pTable);
            memset(t, 0, tableSize);
            t->pfnCloseCommandList = ClClose;
            t->pfnResetCommandList = ClReset;
            t->pfnDiscardResource = ClDiscardRes;
            t->pfnSetMarker = ClSetMarker;
            t->pfnSetPredication = ClSetPredication;
            t->pfnBeginQuery = ClBeginQuery;
            t->pfnEndQuery = ClEndQuery;
            t->pfnResolveQueryData = ClResolveQuery;
            t->pfnResourceBarrier = ClResourceBarrier;
            t->pfnProcessFrame = ClVideoProcessFrame;
            t->pfnSetProtectedResourceSession = ClSetProtSession;
            t->pfnWriteBufferImmediate = ClWriteBufferImm;
        } else {
            if (tableSize < sizeof(D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_PROCESS_0032)) return E_INVALIDARG;
            auto *t = static_cast<D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_PROCESS_0032 *>(pTable);
            memset(t, 0, tableSize);
            t->pfnCloseCommandList = ClClose;
            t->pfnResetCommandList = ClResetVideo;
            t->pfnDiscardResource = ClDiscardRes;
            t->pfnSetMarker = ClSetMarker;
            t->pfnSetPredication = ClSetPredication;
            t->pfnBeginQuery = ClBeginQuery;
            t->pfnEndQuery = ClEndQuery;
            t->pfnResolveQueryData = ClResolveQuery;
            t->pfnResourceBarrier = ClResourceBarrier;
            t->pfnProcessFrame = ClVideoProcessFrame;
            t->pfnSetProtectedResourceSession = ClSetProtSession;
            t->pfnWriteBufferImmediate = ClWriteBufferImm;
        }
        adp->VideoProcessCmdListTable = rtTable;
        return S_OK;
    }

    case D3D12DDI_TABLE_TYPE_0053_COMMAND_LIST_VIDEO_ENCODE: {
        auto *adp = static_cast<GpuUmdAdapter *>(adapter.pDrvPrivate);
        if (tableSize < sizeof(D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_ENCODE_0082_0)) return E_INVALIDARG;
        memset(pTable, 0, tableSize);
        auto *t = static_cast<D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_ENCODE_0082_0 *>(pTable);
        t->pfnCloseCommandList = ClClose;
        t->pfnResetCommandList = ClReset;
        t->pfnDiscardResource = ClDiscardRes;
        t->pfnSetMarker = ClSetMarker;
        t->pfnSetPredication = ClSetPredication;
        t->pfnBeginQuery = ClBeginQuery;
        t->pfnEndQuery = ClEndQuery;
        t->pfnResolveQueryData = ClResolveQuery;
        t->pfnResourceBarrier = ClResourceBarrier;
        t->pfnEstimateMotion = ClEstMotion0053;
        t->pfnSetProtectedResourceSession = ClSetProtSession;
        t->pfnWriteBufferImmediate = ClWriteBufferImm;
        t->pfnResolveVideoMotionVectorHeap = ClResolveMvh0060;
        t->pfnInitializeVideoExtensionCommand = ClInitVidExtCmd0063;
        t->pfnExecuteVideoExtensionCommand = ClExecVidExtCmd0063;
        t->pfnResolveEncoderOutputMetadata = ClResolveEncMeta0082;
        t->pfnEncodeFrame = ClEncodeFrame0082;
        if (tableSize >= sizeof(D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_ENCODE_0094)) {
            static_cast<D3D12DDI_COMMAND_LIST_FUNCS_VIDEO_ENCODE_0094 *>(pTable)->pfnBarrier = ClBarrier0094;
        }
        adp->VideoEncodeCmdListTable = rtTable;
        return S_OK;
    }

    default:
        return E_NOTIMPL;
    }
}

} // namespace sunxi_d3d12
