/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * d3d12_video_dec.cpp - Native Video Decode & Video Process DDIs
 * (D3D12DDI_FEATURE_0020_VIDEO), Cedar VE decode execution, and video caps.
 */
#include "d3d12_internal.h"

namespace sunxi_d3d12 {

void FreeVideoDecodePayload(GpuUmdVideoDecodePayload *p)
{
    if (!p) return;
    free(p->PicParams);
    free(p->QMatrix);
    free(p->SliceCtrl);
    free(p);
}

/* ---- D3D12 Extended Feature: Native Video Decode & Video Process (D3D12DDI_FEATURE_0020_VIDEO) ---- */

static constexpr GUID kSunxiD3d12DecodeProfiles[] = {
    /* D3D12_VIDEO_DECODE_PROFILE_H264 */
    { 0x1b81be68u, 0xa0c7u, 0x11d3u, { 0xb9u, 0x84u, 0x00u, 0xc0u, 0x4fu, 0x2eu, 0x73u, 0xc5u } },
    /* D3D12_VIDEO_DECODE_PROFILE_HEVC_MAIN */
    { 0x5b11d51bu, 0x2f4cu, 0x4452u, { 0xbcu, 0xc3u, 0x09u, 0xf2u, 0xa1u, 0x16u, 0x0cu, 0xc0u } },
    /* D3D12_VIDEO_DECODE_PROFILE_HEVC_MAIN10 */
    { 0x107af0e0u, 0xef1au, 0x4d19u, { 0xabu, 0xa8u, 0x67u, 0xa1u, 0x63u, 0x07u, 0x3du, 0x13u } },
    /* D3D12_VIDEO_DECODE_PROFILE_VP8 */
    { 0x90b899eau, 0x3a62u, 0x4705u, { 0x88u, 0xb3u, 0x8du, 0xf0u, 0x4bu, 0x27u, 0x44u, 0xe7u } },
    /* D3D12_VIDEO_DECODE_PROFILE_VP9 */
    { 0x463707f8u, 0xa1d0u, 0x4585u, { 0x87u, 0x6du, 0x83u, 0xaau, 0x6du, 0x60u, 0xb8u, 0x9eu } },
    /* D3D12_VIDEO_DECODE_PROFILE_VP9_10BIT_PROFILE2 */
    { 0xa4c749efu, 0x6ecfu, 0x48aau, { 0x84u, 0x48u, 0x50u, 0xa7u, 0xa1u, 0x16u, 0x5fu, 0xf7u } },
    /* D3D12_VIDEO_DECODE_PROFILE_MPEG2 */
    { 0xee27417fu, 0x5e28u, 0x4e65u, { 0xbeu, 0xeau, 0x1du, 0x26u, 0xb5u, 0x08u, 0xadu, 0xc9u } },
    /* D3D12_VIDEO_DECODE_PROFILE_VC1 */
    { 0x1b81beA3u, 0xa0c7u, 0x11d3u, { 0xb9u, 0x84u, 0x00u, 0xc0u, 0x4fu, 0x2eu, 0x73u, 0xc5u } },
};

static bool IsSupportedD3d12DecodeProfile(const GUID &g)
{
    for (const auto &p : kSunxiD3d12DecodeProfiles) {
        if (memcmp(&p, &g, sizeof(GUID)) == 0) return true;
    }
    return false;
}

static bool Is10BitDecodeProfile(const GUID &g)
{
    return (memcmp(&g, &kSunxiD3d12DecodeProfiles[2], sizeof(GUID)) == 0) ||
           (memcmp(&g, &kSunxiD3d12DecodeProfiles[5], sizeof(GUID)) == 0);
}

static bool IsSupportedVideoProcessFormat(DXGI_FORMAT fmt)
{
    return fmt == DXGI_FORMAT_NV12 || fmt == DXGI_FORMAT_P010 ||
           fmt == DXGI_FORMAT_B8G8R8A8_UNORM || fmt == DXGI_FORMAT_R8G8B8A8_UNORM ||
           fmt == DXGI_FORMAT_B8G8R8X8_UNORM || fmt == DXGI_FORMAT_R10G10B10A2_UNORM;
}

static HRESULT APIENTRY DdiVideoGetCapsImpl(D3D12DDI_HDEVICE, CONST D3D12DDIARG_VIDEO_GETCAPS_0020 *pArgs)
{
    if (!pArgs || !pArgs->pData) return E_INVALIDARG;
    switch (pArgs->Type) {
    case D3D12DDICAPS_TYPE_VIDEO_0053_FEATURE_AREA_SUPPORT: {
        if (pArgs->DataSize < sizeof(D3D12DDI_VIDEO_FEATURE_AREA_SUPPORT_DATA_0053)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDI_VIDEO_FEATURE_AREA_SUPPORT_DATA_0053 *>(pArgs->pData);
        d->VideoDecodeSupport = TRUE;
        d->VideoProcessSupport = TRUE;
        d->VideoEncodeSupport = IsSunxiVeEncoderAvailable() ? TRUE : FALSE;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0032_CONTENT_PROTECTION_SYSTEM_COUNT:
    case D3D12DDICAPS_TYPE_VIDEO_0032_CONTENT_PROTECTION_SYSTEM_SUPPORT: {
        memset(pArgs->pData, 0, pArgs->DataSize);
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0040_DECODE_HISTOGRAM: {
        if (pArgs->DataSize < sizeof(D3D12DDI_VIDEO_DECODE_HISTOGRAM_DATA_0041)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDI_VIDEO_DECODE_HISTOGRAM_DATA_0041 *>(pArgs->pData);
        d->Components = D3D12DDI_VIDEO_DECODE_HISTOGRAM_COMPONENT_FLAG_0041_NONE;
        d->BinCount = 0u;
        d->CounterBitDepth = 0u;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0032_DECODE_PROFILE_COUNT: {
        if (pArgs->DataSize < sizeof(D3D12DDI_VIDEO_DECODE_PROFILE_COUNT_DATA_0032)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDI_VIDEO_DECODE_PROFILE_COUNT_DATA_0032 *>(pArgs->pData);
        d->ProfileCount = static_cast<UINT>(_countof(kSunxiD3d12DecodeProfiles));
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_DECODE_PROFILES: {
        if (pArgs->DataSize < sizeof(D3D12DDI_VIDEO_DECODE_PROFILES_DATA_0020)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDI_VIDEO_DECODE_PROFILES_DATA_0020 *>(pArgs->pData);
        if (!d->pProfiles) return E_INVALIDARG;
        const UINT total = static_cast<UINT>(_countof(kSunxiD3d12DecodeProfiles));
        const UINT n = (d->ProfileCount < total) ? d->ProfileCount : total;
        for (UINT i = 0u; i < n; ++i) d->pProfiles[i] = kSunxiD3d12DecodeProfiles[i];
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0032_DECODE_FORMAT_COUNT: {
        if (pArgs->DataSize < sizeof(D3D12DDI_VIDEO_DECODE_FORMAT_COUNT_DATA_0032)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDI_VIDEO_DECODE_FORMAT_COUNT_DATA_0032 *>(pArgs->pData);
        d->FormatCount = IsSupportedD3d12DecodeProfile(d->Configuration.DecodeProfile)
                             ? (Is10BitDecodeProfile(d->Configuration.DecodeProfile) ? 2u : 1u)
                             : 0u;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_DECODE_FORMATS: {
        if (pArgs->DataSize < sizeof(D3D12DDI_VIDEO_DECODE_FORMATS_DATA_0020)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDI_VIDEO_DECODE_FORMATS_DATA_0020 *>(pArgs->pData);
        if (!d->pOutputFormats) return E_INVALIDARG;
        if (d->FormatCount >= 1u) d->pOutputFormats[0] = DXGI_FORMAT_NV12;
        if (d->FormatCount >= 2u && Is10BitDecodeProfile(d->Configuration.DecodeProfile)) {
            d->pOutputFormats[1] = DXGI_FORMAT_P010;
        }
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_DECODE_SUPPORT: {
        if (pArgs->DataSize < sizeof(D3D12DDI_VIDEO_DECODE_SUPPORT_DATA_0020)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDI_VIDEO_DECODE_SUPPORT_DATA_0020 *>(pArgs->pData);
        const bool okProf = IsSupportedD3d12DecodeProfile(d->Configuration.DecodeProfile);
        const bool okFmt = (d->DecodeFormat == DXGI_FORMAT_NV12) ||
                           (d->DecodeFormat == DXGI_FORMAT_P010 && Is10BitDecodeProfile(d->Configuration.DecodeProfile));
        const bool okDim = (d->Width >= 16u && d->Width <= 4096u && d->Height >= 16u && d->Height <= 2304u);
        d->SupportFlags = (okProf && okFmt && okDim)
                              ? D3D12DDI_VIDEO_DECODE_SUPPORT_FLAG_0020_SUPPORTED
                              : D3D12DDI_VIDEO_DECODE_SUPPORT_FLAG_0020_NONE;
        d->ConfigurationFlags = D3D12DDI_VIDEO_DECODE_CONFIGURATION_FLAG_0020_NONE;
        d->DecodeTier = D3D12DDI_VIDEO_DECODE_TIER_0020_2;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_DECODE_CONVERSION_SUPPORT: {
        if (pArgs->DataSize < sizeof(D3D12DDI_VIDEO_DECODE_CONVERSION_SUPPORT_DATA_0032)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDI_VIDEO_DECODE_CONVERSION_SUPPORT_DATA_0032 *>(pArgs->pData);
        d->SupportFlags = D3D12DDI_VIDEO_DECODE_CONVERSION_SUPPORT_FLAG_0020_NONE;
        memset(&d->ScaleSupport, 0, sizeof(d->ScaleSupport));
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0032_DECODE_BITSTREAM_ENCRYPTION_SCHEME_COUNT: {
        if (pArgs->DataSize < sizeof(D3D12DDI_VIDEO_DECODE_BITSTREAM_ENCRYPTION_SCHEME_COUNT_DATA_0032)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDI_VIDEO_DECODE_BITSTREAM_ENCRYPTION_SCHEME_COUNT_DATA_0032 *>(pArgs->pData);
        d->BitstreamEncryptionSchemeCount = 0u;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_DECODE_BITSTREAM_ENCRYPTION_SCHEMES:
        return S_OK;
    case D3D12DDICAPS_TYPE_VIDEO_0032_DECODER_HEAP_SIZE: {
        if (pArgs->DataSize >= sizeof(D3D12DDI_VIDEO_DECODER_HEAP_SIZE_DATA_0072)) {
            auto *d = static_cast<D3D12DDI_VIDEO_DECODER_HEAP_SIZE_DATA_0072 *>(pArgs->pData);
            const UINT64 frameBytes = static_cast<UINT64>(d->DecodeWidth ? d->DecodeWidth : 1920u) *
                                      static_cast<UINT64>(d->DecodeHeight ? d->DecodeHeight : 1080u) * 3ULL / 2ULL;
            d->MemoryPoolL0Size = (frameBytes * 4ULL + 65535ULL) & ~65535ULL;
            d->MemoryPoolL1Size = 0ULL;
            return S_OK;
        }
        if (pArgs->DataSize >= sizeof(D3D12DDI_VIDEO_DECODER_HEAP_SIZE_DATA_0033)) {
            auto *d = static_cast<D3D12DDI_VIDEO_DECODER_HEAP_SIZE_DATA_0033 *>(pArgs->pData);
            const UINT64 frameBytes = static_cast<UINT64>(d->VideoDecoderHeapDesc.DecodeWidth ? d->VideoDecoderHeapDesc.DecodeWidth : 1920u) *
                                      static_cast<UINT64>(d->VideoDecoderHeapDesc.DecodeHeight ? d->VideoDecoderHeapDesc.DecodeHeight : 1080u) * 3ULL / 2ULL;
            d->MemoryPoolL0Size = (frameBytes * 4ULL + 65535ULL) & ~65535ULL;
            d->MemoryPoolL1Size = 0ULL;
            return S_OK;
        }
        return E_INVALIDARG;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0032_PROCESSOR_SIZE: {
        if (pArgs->DataSize >= sizeof(D3D12DDI_VIDEO_PROCESSOR_SIZE_DATA_0072)) {
            auto *d = static_cast<D3D12DDI_VIDEO_PROCESSOR_SIZE_DATA_0072 *>(pArgs->pData);
            d->MemoryPoolL0Size = 65536ULL;
            d->MemoryPoolL1Size = 0ULL;
            return S_OK;
        }
        if (pArgs->DataSize >= sizeof(D3D12DDI_VIDEO_PROCESSOR_SIZE_DATA_0043)) {
            auto *d = static_cast<D3D12DDI_VIDEO_PROCESSOR_SIZE_DATA_0043 *>(pArgs->pData);
            d->MemoryPoolL0Size = 65536ULL;
            d->MemoryPoolL1Size = 0ULL;
            return S_OK;
        }
        if (pArgs->DataSize >= sizeof(D3D12DDI_VIDEO_PROCESSOR_SIZE_DATA_0032)) {
            auto *d = static_cast<D3D12DDI_VIDEO_PROCESSOR_SIZE_DATA_0032 *>(pArgs->pData);
            d->MemoryPoolL0Size = 65536ULL;
            d->MemoryPoolL1Size = 0ULL;
            return S_OK;
        }
        return E_INVALIDARG;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_PROCESS_SUPPORT: {
        if (pArgs->DataSize < sizeof(D3D12DDI_VIDEO_PROCESS_SUPPORT_DATA_0032)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDI_VIDEO_PROCESS_SUPPORT_DATA_0032 *>(pArgs->pData);
        const bool ok = IsSupportedVideoProcessFormat(d->InputSample.Format.Format) &&
                        IsSupportedVideoProcessFormat(d->OutputFormat.Format);
        d->SupportFlags = ok ? D3D12DDI_VIDEO_PROCESS_SUPPORT_FLAG_0022_SUPPORTED
                             : D3D12DDI_VIDEO_PROCESS_SUPPORT_FLAG_0022_NONE;
        d->ScaleSupport.OutputSizeRange = { 4096u, 2304u, 16u, 16u };
        d->ScaleSupport.Flags = D3D12DDI_VIDEO_SCALE_SUPPORT_FLAG_0022_NONE;
        d->FeatureSupport = static_cast<D3D12DDI_VIDEO_PROCESS_FEATURE_SUPPORT_FLAGS_0020>(
            D3D12DDI_VIDEO_PROCESS_FEATURE_SUPPORT_FLAG_0020_ALPHA_FILL |
            D3D12DDI_VIDEO_PROCESS_FEATURE_SUPPORT_FLAG_0020_ROTATION |
            D3D12DDI_VIDEO_PROCESS_FEATURE_SUPPORT_FLAG_0020_FLIP |
            D3D12DDI_VIDEO_PROCESS_FEATURE_SUPPORT_FLAG_0020_ALPHA_BLENDING |
            D3D12DDI_VIDEO_PROCESS_FEATURE_SUPPORT_FLAG_0020_PIXEL_ASPECT_RATIO);
        d->DeinterlaceSupport = D3D12DDI_VIDEO_PROCESS_DEINTERLACE_FLAG_0020_BOB;
        d->AutoProcessingSupport = D3D12DDI_VIDEO_PROCESS_AUTO_PROCESSING_FLAG_0022_NONE;
        d->FilterSupport = D3D12DDI_VIDEO_PROCESS_FILTER_FLAG_0020_NONE;
        memset(d->FilterRangeSupport, 0, sizeof(d->FilterRangeSupport));
        TraceFmt(L"sunxi_gpu_d3d12: VideoProcessSupport in=%ux%u fmt=%u cs=%u -> outFmt=%u cs=%u sup=0x%x",
                 d->InputSample.Width, d->InputSample.Height,
                 static_cast<UINT>(d->InputSample.Format.Format), static_cast<UINT>(d->InputSample.Format.ColorSpace),
                 static_cast<UINT>(d->OutputFormat.Format), static_cast<UINT>(d->OutputFormat.ColorSpace),
                 static_cast<UINT>(d->SupportFlags));
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_PROCESS_MAX_INPUT_STREAMS: {
        if (pArgs->DataSize < sizeof(D3D12DDI_VIDEO_PROCESS_MAX_INPUT_STREAMS_DATA_0020)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDI_VIDEO_PROCESS_MAX_INPUT_STREAMS_DATA_0020 *>(pArgs->pData);
        d->MaxInputStreams = 2u;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0020_PROCESS_REFERENCE_INFO: {
        if (pArgs->DataSize < sizeof(D3D12DDI_VIDEO_PROCESS_REFERENCE_INFO_DATA_0020)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDI_VIDEO_PROCESS_REFERENCE_INFO_DATA_0020 *>(pArgs->pData);
        d->PastFrames = 0u;
        d->FutureFrames = 0u;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0063_EXTENSION_COMMAND_COUNT: {
        if (pArgs->DataSize < sizeof(D3D12DDI_VIDEO_EXTENSION_COMMAND_COUNT_DATA_0063)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDI_VIDEO_EXTENSION_COMMAND_COUNT_DATA_0063 *>(pArgs->pData);
        d->CommandCount = 0u;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0098_ARCHITECTURE: {
        if (pArgs->DataSize < sizeof(D3D12DDICAPS_TYPE_VIDEO_ARCHITECTURE_DATA_0098)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDICAPS_TYPE_VIDEO_ARCHITECTURE_DATA_0098 *>(pArgs->pData);
        d->IOCoherent = TRUE;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0053_MOTION_ESTIMATOR:
    case D3D12DDICAPS_TYPE_VIDEO_0053_MOTION_ESTIMATOR_SIZE:
    case D3D12DDICAPS_TYPE_VIDEO_0063_EXTENSION_COMMANDS:
    case D3D12DDICAPS_TYPE_VIDEO_0063_EXTENSION_COMMAND_PARAMETER_COUNT:
    case D3D12DDICAPS_TYPE_VIDEO_0063_EXTENSION_COMMAND_PARAMETERS:
    case D3D12DDICAPS_TYPE_VIDEO_0063_EXTENSION_COMMAND_CAPS:
    case D3D12DDICAPS_TYPE_VIDEO_0063_EXTENSION_COMMAND_SIZE:
    case D3D12DDICAPS_TYPE_VIDEO_0072_DECODE_PROTECTED_RESOURCES:
    case D3D12DDICAPS_TYPE_VIDEO_0072_PROCESS_PROTECTED_RESOURCES:
    case D3D12DDICAPS_TYPE_VIDEO_0072_MOTION_ESTIMATOR_PROTECTED_RESOURCES:
        memset(pArgs->pData, 0, pArgs->DataSize);
        return S_OK;
    default:
        return DdiVideoGetEncoderCaps(pArgs);
    }
}

HRESULT APIENTRY DdiVideoGetCaps(D3D12DDI_HDEVICE hDev, CONST D3D12DDIARG_VIDEO_GETCAPS_0020 *pArgs)
{
    HRESULT hr = DdiVideoGetCapsImpl(hDev, pArgs);
    if (pArgs) {
        TraceFmt(L"sunxi_gpu_d3d12: VideoGetCaps type=%u size=%u hr=0x%08lx",
                 static_cast<UINT>(pArgs->Type), pArgs->DataSize, hr);
    }
    return hr;
}

SIZE_T APIENTRY DdiCalcVideoDecoderSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_DECODER_0032 *) { return sizeof(GpuUmdVideoDecoder); }
static void InitVideoDecoderCommon(GpuUmdDevice *dev, GpuUmdVideoDecoder *vd, const GUID &profile, UINT nodeMask)
{
    memset(vd, 0, sizeof(*vd));
    vd->Device = dev;
    vd->Profile = profile;
    vd->NodeMask = nodeMask ? nodeMask : 1u;
    if (memcmp(&profile, &kSunxiD3d12DecodeProfiles[0], sizeof(GUID)) == 0) {
        vd->Codec = SUNXI_D12_VDEC_CODEC_H264;
    } else if (memcmp(&profile, &kSunxiD3d12DecodeProfiles[1], sizeof(GUID)) == 0) {
        vd->Codec = SUNXI_D12_VDEC_CODEC_HEVC_MAIN;
    } else if (memcmp(&profile, &kSunxiD3d12DecodeProfiles[2], sizeof(GUID)) == 0) {
        vd->Codec = SUNXI_D12_VDEC_CODEC_HEVC_MAIN10;
    } else {
        vd->Codec = 0xFFFFFFFFu;
    }
    InitializeCriticalSection(&vd->Lock);
    vd->LockInit = true;
}

HRESULT APIENTRY DdiCreateVideoDecoder(D3D12DDI_HDEVICE hDev, CONST D3D12DDIARG_CREATE_VIDEO_DECODER_0032 *pArgs, D3D12DDI_HVIDEODECODER_0020 hDec)
{
    auto *vd = static_cast<GpuUmdVideoDecoder *>(hDec.pDrvPrivate);
    if (!vd || !pArgs) return E_INVALIDARG;
    InitVideoDecoderCommon(static_cast<GpuUmdDevice *>(hDev.pDrvPrivate), vd,
                           pArgs->Configuration.DecodeProfile, pArgs->NodeMask);
    return S_OK;
}
VOID APIENTRY DdiDestroyVideoDecoder(D3D12DDI_HDEVICE hDev, D3D12DDI_HVIDEODECODER_0020 hDec)
{
    auto *dev = static_cast<GpuUmdDevice *>(hDev.pDrvPrivate);
    auto *vd = static_cast<GpuUmdVideoDecoder *>(hDec.pDrvPrivate);
    if (!vd) return;
    if (vd->PvrDec && dev && dev->PvrCtx && dev->PvrBridge.VideoDecodeDestroy) {
        dev->PvrBridge.VideoDecodeDestroy(dev->PvrCtx, vd->PvrDec);
        vd->PvrDec = nullptr;
    }
    if (vd->LockInit) {
        DeleteCriticalSection(&vd->Lock);
        vd->LockInit = false;
    }
}

SIZE_T APIENTRY DdiCalcVideoDecoderHeapSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_DECODER_HEAP_0033 *) { return sizeof(GpuUmdVideoDecoderHeap); }
HRESULT APIENTRY DdiCreateVideoDecoderHeap(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_DECODER_HEAP_0033 *pArgs, D3D12DDI_HVIDEODECODERHEAP_0032 hHeap)
{
    auto *vh = static_cast<GpuUmdVideoDecoderHeap *>(hHeap.pDrvPrivate);
    if (!vh || !pArgs) return E_INVALIDARG;
    memset(vh, 0, sizeof(*vh));
    vh->Profile = pArgs->Configuration.DecodeProfile;
    vh->DecodeWidth = pArgs->DecodeWidth;
    vh->DecodeHeight = pArgs->DecodeHeight;
    vh->Format = pArgs->Format;
    return S_OK;
}
VOID APIENTRY DdiDestroyVideoDecoderHeap(D3D12DDI_HDEVICE, D3D12DDI_HVIDEODECODERHEAP_0032) {}

SIZE_T APIENTRY DdiCalcVideoProcessorSize0043(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_PROCESSOR_0043 *) { return sizeof(GpuUmdVideoProcessor); }
HRESULT APIENTRY DdiCreateVideoProcessor0043(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_PROCESSOR_0043 *pArgs, D3D12DDI_HVIDEOPROCESSOR_0020 hVp)
{
    auto *vp = static_cast<GpuUmdVideoProcessor *>(hVp.pDrvPrivate);
    if (!vp || !pArgs) return E_INVALIDARG;
    memset(vp, 0, sizeof(*vp));
    vp->NodeMask = pArgs->NodeMask ? pArgs->NodeMask : 1u;
    vp->OutputFormat = pArgs->OutputStream.Format;
    vp->OutputColorSpace = pArgs->OutputStream.ColorSpace;
    return S_OK;
}

SIZE_T APIENTRY DdiCalcVideoProcessorSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_PROCESSOR_0032 *) { return sizeof(GpuUmdVideoProcessor); }
HRESULT APIENTRY DdiCreateVideoProcessor(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_PROCESSOR_0032 *pArgs, D3D12DDI_HVIDEOPROCESSOR_0020 hVp)
{
    auto *vp = static_cast<GpuUmdVideoProcessor *>(hVp.pDrvPrivate);
    if (!vp || !pArgs) return E_INVALIDARG;
    memset(vp, 0, sizeof(*vp));
    vp->NodeMask = pArgs->NodeMask ? pArgs->NodeMask : 1u;
    vp->OutputFormat = pArgs->OutputStream.Format;
    vp->OutputColorSpace = pArgs->OutputStream.ColorSpace;
    return S_OK;
}
SIZE_T APIENTRY DdiCalcVideoDecoderSize0072(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_DECODER_0072 *) { return sizeof(GpuUmdVideoDecoder); }
HRESULT APIENTRY DdiCreateVideoDecoder0072(D3D12DDI_HDEVICE hDev, CONST D3D12DDIARG_CREATE_VIDEO_DECODER_0072 *pArgs, D3D12DDI_HVIDEODECODER_0020 hDec)
{
    auto *vd = static_cast<GpuUmdVideoDecoder *>(hDec.pDrvPrivate);
    if (!vd || !pArgs) return E_INVALIDARG;
    InitVideoDecoderCommon(static_cast<GpuUmdDevice *>(hDev.pDrvPrivate), vd,
                           pArgs->Configuration.DecodeProfile, pArgs->NodeMask);
    return S_OK;
}
SIZE_T APIENTRY DdiCalcVideoDecoderHeapSize0072(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_DECODER_HEAP_0072 *) { return sizeof(GpuUmdVideoDecoderHeap); }
HRESULT APIENTRY DdiCreateVideoDecoderHeap0072(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_DECODER_HEAP_0072 *pArgs, D3D12DDI_HVIDEODECODERHEAP_0032 hHeap)
{
    auto *vh = static_cast<GpuUmdVideoDecoderHeap *>(hHeap.pDrvPrivate);
    if (!vh || !pArgs) return E_INVALIDARG;
    memset(vh, 0, sizeof(*vh));
    vh->Profile = pArgs->Configuration.DecodeProfile;
    vh->DecodeWidth = pArgs->DecodeWidth;
    vh->DecodeHeight = pArgs->DecodeHeight;
    vh->Format = pArgs->Format;
    return S_OK;
}
SIZE_T APIENTRY DdiCalcVideoProcessorSize0072(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_PROCESSOR_0072 *) { return sizeof(GpuUmdVideoProcessor); }
HRESULT APIENTRY DdiCreateVideoProcessor0072(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_PROCESSOR_0072 *pArgs, D3D12DDI_HVIDEOPROCESSOR_0020 hVp)
{
    auto *vp = static_cast<GpuUmdVideoProcessor *>(hVp.pDrvPrivate);
    if (!vp || !pArgs) return E_INVALIDARG;
    memset(vp, 0, sizeof(*vp));
    vp->NodeMask = pArgs->NodeMask ? pArgs->NodeMask : 1u;
    vp->OutputFormat = pArgs->OutputStream.Format;
    vp->OutputColorSpace = pArgs->OutputStream.ColorSpace;
    return S_OK;
}
SIZE_T APIENTRY DdiCalcVidMeSize0060(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_MOTION_ESTIMATOR_0060 *) { return sizeof(GpuUmdDummyObj); }
HRESULT APIENTRY DdiCreateVidMe0060(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_MOTION_ESTIMATOR_0060 *, D3D12DDI_HVIDEOMOTIONESTIMATOR_0053) { return DXGI_ERROR_UNSUPPORTED; }
VOID APIENTRY DdiDestroyVidMe0053(D3D12DDI_HDEVICE, D3D12DDI_HVIDEOMOTIONESTIMATOR_0053) {}
SIZE_T APIENTRY DdiCalcVidMvhSize0060(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_MOTION_VECTOR_HEAP_0060 *) { return sizeof(GpuUmdDummyObj); }
HRESULT APIENTRY DdiCreateVidMvh0060(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_MOTION_VECTOR_HEAP_0060 *, D3D12DDI_HVIDEOMOTIONVECTORHEAP_0053) { return DXGI_ERROR_UNSUPPORTED; }
VOID APIENTRY DdiDestroyVidMvh0053(D3D12DDI_HDEVICE, D3D12DDI_HVIDEOMOTIONVECTORHEAP_0053) {}
SIZE_T APIENTRY DdiCalcVidExtCmdSize0061(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_EXTENSION_COMMAND_0063 *) { return sizeof(GpuUmdDummyObj); }
HRESULT APIENTRY DdiCreateVidExtCmd0063(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_EXTENSION_COMMAND_0063 *, D3D12DDI_HVIDEOEXTENSIONCOMMAND_0063) { return DXGI_ERROR_UNSUPPORTED; }
VOID APIENTRY DdiDestroyVidExtCmd0063(D3D12DDI_HDEVICE, D3D12DDI_HVIDEOEXTENSIONCOMMAND_0063) {}
HRESULT APIENTRY DdiExecDevVidExtCmd0076(D3D12DDI_HDEVICE, D3D12DDI_HVIDEOEXTENSIONCOMMAND_0063, CONST void *, SIZE_T, void *, SIZE_T) { return DXGI_ERROR_UNSUPPORTED; }
HRESULT APIENTRY ClInitVidExtCmd0063(D3D12DDI_HCOMMANDLIST, D3D12DDI_HVIDEOEXTENSIONCOMMAND_0063, CONST void *, SIZE_T) { return DXGI_ERROR_UNSUPPORTED; }
HRESULT APIENTRY ClExecVidExtCmd0063(D3D12DDI_HCOMMANDLIST, D3D12DDI_HVIDEOEXTENSIONCOMMAND_0063, CONST void *, SIZE_T) { return DXGI_ERROR_UNSUPPORTED; }
VOID APIENTRY ClEstMotion0053(D3D12DDI_HCOMMANDLIST, D3D12DDI_HVIDEOMOTIONESTIMATOR_0053, CONST D3D12DDI_VIDEO_MOTION_ESTIMATOR_OUTPUT_0053 *, CONST D3D12DDI_VIDEO_MOTION_ESTIMATOR_INPUT_0053 *) {}
VOID APIENTRY ClResolveMvh0060(D3D12DDI_HCOMMANDLIST, CONST D3D12DDI_RESOLVE_VIDEO_MOTION_VECTOR_HEAP_OUTPUT_0060 *, CONST D3D12DDI_RESOLVE_VIDEO_MOTION_VECTOR_HEAP_INPUT_0053 *) {}
VOID APIENTRY DdiDestroyVideoProcessor(D3D12DDI_HDEVICE, D3D12DDI_HVIDEOPROCESSOR_0020) {}

static UINT64 MakeVideoResKey(GpuUmdResource *res, UINT subres)
{
    if (!res) return 0ULL;
    const UINT64 ptrHash = static_cast<UINT64>(reinterpret_cast<uintptr_t>(res));
    return (ptrHash << 12) ^ static_cast<UINT64>(subres & 0xFFFu) ^ 0xA5A50001ULL;
}

void ExecuteVideoDecodeOp(GpuUmdDevice *dev, const GpuUmdRecordedOp &op)
{
    GpuUmdVideoDecodePayload *p = op.VideoDecPayload;
    if (!p || !p->Decoder || !p->OutTex) return;
    GpuUmdVideoDecoder *vd = p->Decoder;
    GpuUmdResource *dst = p->OutTex;
    vd->DecodeCount++;

    bool decodedOk = false;
    if (dev && dev->PvrCtx && dev->PvrBridge.VideoDecodeCreate &&
        dev->PvrBridge.VideoDecodeFrame && vd->Codec != 0xFFFFFFFFu &&
        p->PicParams && p->SliceCtrl && p->BitstreamBuf && p->BitstreamBuf->CpuBase &&
        p->BitstreamSize > 0ULL && dst->CpuBase &&
        (dst->Format == DXGI_FORMAT_NV12 || dst->Format == DXGI_FORMAT_P010)) {
        const UINT decW = p->CodecWidth ? p->CodecWidth : dst->Width;
        const UINT decH = p->CodecHeight ? p->CodecHeight : dst->Height;
        if (vd->LockInit) EnterCriticalSection(&vd->Lock);
        if (!vd->PvrDec || vd->DecWidth != decW || vd->DecHeight != decH) {
            if (vd->PvrDec && dev->PvrBridge.VideoDecodeDestroy) {
                dev->PvrBridge.VideoDecodeDestroy(dev->PvrCtx, vd->PvrDec);
                vd->PvrDec = nullptr;
            }
            if (dev->PvrBridge.VideoDecodeCreate(dev->PvrCtx, vd->Codec, decW, decH, &vd->PvrDec) == 0) {
                vd->DecWidth = decW;
                vd->DecHeight = decH;
            } else {
                vd->PvrDec = nullptr;
            }
        }
        if (vd->PvrDec &&
            p->BitstreamOffset + p->BitstreamSize <= p->BitstreamBuf->AllocBytes) {
            const UINT mips = dst->MipLevels ? dst->MipLevels : 1u;
            const UINT arr = dst->DepthOrArraySize ? dst->DepthOrArraySize : 1u;
            const UINT slice = (p->OutSubres / mips) % arr;
            const UINT bpc = (dst->Format == DXGI_FORMAT_P010) ? 2u : 1u;
            const UINT rp = (dst->Width * bpc + 255u) & ~255u;
            const UINT64 yBytes = static_cast<UINT64>(rp) * dst->Height;
            const UINT64 uvBytes = static_cast<UINT64>(rp) * ((dst->Height + 1u) / 2u);
            const UINT64 sliceBase = static_cast<UINT64>(slice) * (yBytes + uvBytes);

            if (sliceBase + yBytes + uvBytes <= dst->AllocBytes) {
                SunxiPvrD12VideoDecodeDesc dd = {};
                dd.pic_params = p->PicParams;
                dd.pic_params_bytes = p->PicParamsBytes;
                dd.qmatrix = p->QMatrix;
                dd.qmatrix_bytes = p->QMatrixBytes;
                dd.slice_control = p->SliceCtrl;
                dd.slice_control_bytes = p->SliceCtrlBytes;
                dd.bitstream = static_cast<const BYTE *>(p->BitstreamBuf->CpuBase) + p->BitstreamOffset;
                dd.bitstream_bytes = static_cast<UINT32>(p->BitstreamSize);
                dd.dst_cpu_ptr = dst->CpuBase;
                dd.dst_width = dst->Width;
                dd.dst_height = dst->Height;
                dd.dst_row_pitch = rp;
                dd.dst_is_p010 = (dst->Format == DXGI_FORMAT_P010) ? 1u : 0u;
                dd.dst_y_offset = sliceBase;
                dd.dst_uv_offset = sliceBase + yBytes;
                dd.dst_key = MakeVideoResKey(dst, slice);
                dd.ref_key_count = p->RefKeyCount;
                for (UINT r = 0u; r < p->RefKeyCount && r < SUNXI_D12_VDEC_MAX_REFS; ++r) {
                    dd.ref_keys[r] = p->RefKeys[r];
                }
                const int drc = dev->PvrBridge.VideoDecodeFrame(dev->PvrCtx, vd->PvrDec, &dd);
                if (drc == 0) {
                    decodedOk = true;
                    if (dev->PvrBridge.InvalidateTex) {
                        EnterCriticalSection(&dev->ExecLock);
                        dev->PvrBridge.InvalidateTex(dev->PvrCtx, dst->CpuBase);
                        LeaveCriticalSection(&dev->ExecLock);
                    }
                    TraceFmt(L"sunxi_gpu_d3d12: Cedar VE decode OK codec=%u %ux%u slice=%u bs=%llu",
                             vd->Codec, dst->Width, dst->Height, slice,
                             static_cast<unsigned long long>(p->BitstreamSize));
                } else {
                    TraceFmt(L"sunxi_gpu_d3d12: Cedar VE decode failed codec=%u rc=%d bs=%llu",
                             vd->Codec, drc, static_cast<unsigned long long>(p->BitstreamSize));
                }
            }
        }
        if (vd->LockInit) LeaveCriticalSection(&vd->Lock);
    }

    if (!decodedOk && dst->CpuBase && dst->AllocBytes > 0u && dst->Format == DXGI_FORMAT_NV12) {
        const UINT w = dst->Width ? dst->Width : 16u;
        const UINT h = dst->Height ? dst->Height : 16u;
        const UINT pitch = (w + 255u) & ~255u;
        const SIZE_T yBytes = static_cast<SIZE_T>(pitch) * h;
        const SIZE_T uvBytes = static_cast<SIZE_T>(pitch) * (h / 2u);
        if (yBytes + uvBytes <= dst->AllocBytes) {
            auto *base = static_cast<BYTE *>(dst->CpuBase);
            memset(base, 16, yBytes);
            memset(base + yBytes, 128, uvBytes);
        }
    }
}

static VOID RecordVideoDecodeFrame(
    D3D12DDI_HCOMMANDLIST hCl,
    D3D12DDI_HVIDEODECODER_0020 hDec,
    D3D12DDI_HRESOURCE hOutTex,
    UINT outSubres,
    const D3D12DDI_VIDEO_DECODE_INPUT_STREAM_ARGUMENTS_0032 *pIn)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    auto *vd = static_cast<GpuUmdVideoDecoder *>(hDec.pDrvPrivate);
    auto *dst = static_cast<GpuUmdResource *>(hOutTex.pDrvPrivate);
    if (!cl || !vd || !dst) return;

    auto *opPtr = AllocRecordedOp(cl);
    if (!opPtr) return;
    auto *payload = static_cast<GpuUmdVideoDecodePayload *>(calloc(1, sizeof(GpuUmdVideoDecodePayload)));
    if (!payload) {
        cl->OpCount--;
        return;
    }

    payload->Decoder = vd;
    payload->OutTex = dst;
    payload->OutSubres = outSubres;
    if (pIn) {
        auto *vh = static_cast<GpuUmdVideoDecoderHeap *>(pIn->hDrvVideoDecoderHeap.pDrvPrivate);
        if (vh) {
            payload->CodecWidth = vh->DecodeWidth;
            payload->CodecHeight = vh->DecodeHeight;
        }
        payload->BitstreamBuf = static_cast<GpuUmdResource *>(pIn->CompressedBitstream.hDrvBuffer.pDrvPrivate);
        payload->BitstreamOffset = pIn->CompressedBitstream.Offset;
        payload->BitstreamSize = pIn->CompressedBitstream.Size;

        const UINT nArgs = (pIn->NumFrameArguments <= D3D12DDI_VIDEO_DECODE_MAX_ARGUMENTS_0020)
                               ? pIn->NumFrameArguments
                               : D3D12DDI_VIDEO_DECODE_MAX_ARGUMENTS_0020;
        for (UINT i = 0u; i < nArgs; ++i) {
            const auto &fa = pIn->FrameArguments[i];
            if (!fa.pData || fa.Size == 0u) continue;
            auto *copy = static_cast<BYTE *>(malloc(fa.Size));
            if (!copy) continue;
            memcpy(copy, fa.pData, fa.Size);
            if (fa.Type == D3D12DDI_VIDEO_DECODE_PARAMETER_TYPE_0020_PICTURE_PARAMETERS) {
                free(payload->PicParams);
                payload->PicParams = copy;
                payload->PicParamsBytes = fa.Size;
            } else if (fa.Type == D3D12DDI_VIDEO_DECODE_PARAMETER_TYPE_0020_INVERSE_QUANTIZATION_MATRIX) {
                free(payload->QMatrix);
                payload->QMatrix = copy;
                payload->QMatrixBytes = fa.Size;
            } else if (fa.Type == D3D12DDI_VIDEO_DECODE_PARAMETER_TYPE_0020_SLICE_CONTROL) {
                free(payload->SliceCtrl);
                payload->SliceCtrl = copy;
                payload->SliceCtrlBytes = fa.Size;
            } else {
                free(copy);
            }
        }

        const auto &rf = pIn->ReferenceFrames;
        if (rf.NumTexture2Ds > 0u && rf.hDrvTexture2Ds) {
            const UINT nRefs = (rf.NumTexture2Ds < SUNXI_D12_VDEC_MAX_REFS)
                                   ? rf.NumTexture2Ds
                                   : SUNXI_D12_VDEC_MAX_REFS;
            payload->RefKeyCount = nRefs;
            for (UINT r = 0u; r < nRefs; ++r) {
                auto *rTex = static_cast<GpuUmdResource *>(rf.hDrvTexture2Ds[r].pDrvPrivate);
                const UINT rSub = rf.pSubresources ? rf.pSubresources[r] : 0u;
                payload->RefKeys[r] = MakeVideoResKey(rTex, rSub);
            }
        }
    }

    opPtr->Kind = GpuUmdRecordedOp::OpVideoDecode;
    opPtr->Dst = dst;
    opPtr->DstSubres = outSubres;
    opPtr->VideoDecPayload = payload;
}

VOID APIENTRY ClVideoDecodeFrame(
    D3D12DDI_HCOMMANDLIST hCl,
    D3D12DDI_HVIDEODECODER_0020 hDec,
    const D3D12DDI_VIDEO_DECODE_OUTPUT_STREAM_ARGUMENTS_0021 *pOut,
    const D3D12DDI_VIDEO_DECODE_INPUT_STREAM_ARGUMENTS_0032 *pIn)
{
    if (!pOut) return;
    RecordVideoDecodeFrame(hCl, hDec, pOut->hDrvOutputTexture2D, pOut->OutputSubresource, pIn);
}

VOID APIENTRY ClVideoDecodeFrame0041_1(
    D3D12DDI_HCOMMANDLIST hCl,
    D3D12DDI_HVIDEODECODER_0020 hDec,
    const D3D12DDI_VIDEO_DECODE_OUTPUT_STREAM_ARGUMENTS_0041_1 *pOut,
    const D3D12DDI_VIDEO_DECODE_INPUT_STREAM_ARGUMENTS_0032 *pIn)
{
    if (!pOut) return;
    RecordVideoDecodeFrame(hCl, hDec, pOut->hDrvOutputTexture2D, pOut->OutputSubresource, pIn);
}

static inline BYTE ClampByteInt(int v) { return static_cast<BYTE>(v < 0 ? 0 : (v > 255 ? 255 : v)); }

static VOID ClVideoProcessFrameCore(
    D3D12DDI_HVIDEOPROCESSOR_0020 hVp,
    D3D12DDI_HRESOURCE hDst,
    D3D12DDI_HRESOURCE hSrc)
{
    auto *vp = static_cast<GpuUmdVideoProcessor *>(hVp.pDrvPrivate);
    if (vp) vp->ProcessCount++;
    TraceFmt(L"sunxi_gpu_d3d12: ClVideoProcessFrameCore vp=%p src=%p dst=%p", vp, hSrc.pDrvPrivate, hDst.pDrvPrivate);
    auto *dst = static_cast<GpuUmdResource *>(hDst.pDrvPrivate);
    auto *src = static_cast<GpuUmdResource *>(hSrc.pDrvPrivate);
    if (!dst || !src || !dst->CpuBase || !src->CpuBase) return;
    if (src->Format == DXGI_FORMAT_NV12 &&
        (dst->Format == DXGI_FORMAT_B8G8R8A8_UNORM || dst->Format == DXGI_FORMAT_R8G8B8A8_UNORM)) {
        const UINT sw = src->Width, sh = src->Height;
        const UINT dw = dst->Width, dh = dst->Height;
        if (!sw || !sh || !dw || !dh) return;
        const UINT spitch = (sw + 255u) & ~255u;
        const UINT dpitch = (dw * 4u + 255u) & ~255u;
        const auto *sY = static_cast<const BYTE *>(src->CpuBase);
        const auto *sUV = sY + static_cast<SIZE_T>(spitch) * sh;
        auto *dPx = static_cast<BYTE *>(dst->CpuBase);
        const bool isBgra = (dst->Format == DXGI_FORMAT_B8G8R8A8_UNORM);
        const bool bt709 = (vp && vp->OutputColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        for (UINT y = 0u; y < dh; ++y) {
            const UINT sy = (y * sh) / dh;
            BYTE *row = dPx + static_cast<SIZE_T>(y) * dpitch;
            for (UINT x = 0u; x < dw; ++x) {
                const UINT sx = (x * sw) / dw;
                const int Y = static_cast<int>(sY[static_cast<SIZE_T>(sy) * spitch + sx]) - 16;
                const int U = static_cast<int>(sUV[static_cast<SIZE_T>(sy / 2u) * spitch + (sx & ~1u)]) - 128;
                const int V = static_cast<int>(sUV[static_cast<SIZE_T>(sy / 2u) * spitch + (sx & ~1u) + 1u]) - 128;
                const int c = 298 * Y;
                int r, g, b;
                if (bt709) {
                    r = (c + 459 * V + 128) >> 8;
                    g = (c - 55 * U - 136 * V + 128) >> 8;
                    b = (c + 541 * U + 128) >> 8;
                } else {
                    r = (c + 409 * V + 128) >> 8;
                    g = (c - 100 * U - 208 * V + 128) >> 8;
                    b = (c + 516 * U + 128) >> 8;
                }
                if (isBgra) {
                    row[x * 4u + 0u] = ClampByteInt(b);
                    row[x * 4u + 1u] = ClampByteInt(g);
                    row[x * 4u + 2u] = ClampByteInt(r);
                    row[x * 4u + 3u] = 255u;
                } else {
                    row[x * 4u + 0u] = ClampByteInt(r);
                    row[x * 4u + 1u] = ClampByteInt(g);
                    row[x * 4u + 2u] = ClampByteInt(b);
                    row[x * 4u + 3u] = 255u;
                }
            }
        }
    }
}

VOID APIENTRY ClVideoProcessFrame(
    D3D12DDI_HCOMMANDLIST hCl,
    D3D12DDI_HVIDEOPROCESSOR_0020 hVp,
    const D3D12DDIARG_VIDEO_PROCESS_OUTPUT_STREAM_ARGUMENTS_0032 *pOut,
    const D3D12DDIARG_VIDEO_PROCESS_INPUT_STREAM_ARGUMENTS_0032 *pIn,
    UINT numStreams)
{
    (void)hCl;
    if (!pOut || !pIn || numStreams == 0u) return;
    ClVideoProcessFrameCore(hVp, pOut->OutputStream[0].hDrvTexture2D, pIn[0].InputStream[0].hDrvInputTexture);
}

VOID APIENTRY ClVideoProcessFrame0043(
    D3D12DDI_HCOMMANDLIST hCl,
    D3D12DDI_HVIDEOPROCESSOR_0020 hVp,
    const D3D12DDIARG_VIDEO_PROCESS_OUTPUT_STREAM_ARGUMENTS_0032 *pOut,
    const D3D12DDIARG_VIDEO_PROCESS_INPUT_STREAM_ARGUMENTS_0043 *pIn,
    UINT numStreams)
{
    (void)hCl;
    if (!pOut || !pIn || numStreams == 0u) return;
    ClVideoProcessFrameCore(hVp, pOut->OutputStream[0].hDrvTexture2D, pIn[0].InputStream[0].hDrvInputTexture);
}

VOID APIENTRY ClResetVideo(D3D12DDI_HCOMMANDLIST hCl, CONST D3D12DDIARG_RESETCOMMANDLIST *)
{
    ClReset(hCl, nullptr);
}

} // namespace sunxi_d3d12
