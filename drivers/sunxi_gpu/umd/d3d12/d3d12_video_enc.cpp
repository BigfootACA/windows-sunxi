/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * d3d12_video_enc.cpp - Hardware VE2 Video Encoder backend (#75):
 * device interface discovery, encoder caps, lifecycle DDIs, command recording,
 * and IOCTL_SUNXI_VE_ENC_* execution + metadata resolution.
 */
#include "d3d12_internal.h"

namespace sunxi_d3d12 {

/* ---------- Hardware VE2 Video Encoder Backend (#75) ---------- */

static constexpr GUID kSunxiVeEncGuid = {
    0x06e9eb3f, 0x7263, 0x46bf, { 0x87, 0x5e, 0x5b, 0x35, 0x33, 0x52, 0xb0, 0xb9 }
};

static HANDLE OpenSunxiVeEncoderDevice()
{
    typedef DWORD (WINAPI *PFN_CM_Get_Device_Interface_List_SizeW)(PULONG, LPGUID, LPCWSTR, ULONG);
    typedef DWORD (WINAPI *PFN_CM_Get_Device_Interface_ListW)(LPGUID, LPCWSTR, LPWSTR, ULONG, ULONG);
    static HMODULE s_cfgmgr = nullptr;
    static PFN_CM_Get_Device_Interface_List_SizeW s_getSize = nullptr;
    static PFN_CM_Get_Device_Interface_ListW s_getList = nullptr;
    if (!s_cfgmgr) {
        s_cfgmgr = LoadLibraryW(L"cfgmgr32.dll");
        if (s_cfgmgr) {
            s_getSize = reinterpret_cast<PFN_CM_Get_Device_Interface_List_SizeW>(
                GetProcAddress(s_cfgmgr, "CM_Get_Device_Interface_List_SizeW"));
            s_getList = reinterpret_cast<PFN_CM_Get_Device_Interface_ListW>(
                GetProcAddress(s_cfgmgr, "CM_Get_Device_Interface_ListW"));
        }
    }
    if (!s_getSize || !s_getList) return INVALID_HANDLE_VALUE;

    GUID guid = kSunxiVeEncGuid;
    ULONG chars = 0u;
    if (s_getSize(&chars, &guid, nullptr, 0u /* CM_GET_DEVICE_INTERFACE_LIST_PRESENT */) != 0u || chars <= 1u) {
        return INVALID_HANDLE_VALUE;
    }
    auto *buf = static_cast<wchar_t *>(calloc(chars, sizeof(wchar_t)));
    if (!buf) return INVALID_HANDLE_VALUE;
    HANDLE h = INVALID_HANDLE_VALUE;
    if (s_getList(&guid, nullptr, buf, chars, 0u) == 0u && buf[0] != L'\0') {
        h = CreateFileW(buf, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        nullptr, OPEN_EXISTING, 0u, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            h = CreateFileW(buf, GENERIC_WRITE, FILE_SHARE_WRITE,
                            nullptr, OPEN_EXISTING, 0u, nullptr);
        }
    }
    free(buf);
    return h;
}

bool IsSunxiVeEncoderAvailable()
{
    static volatile LONG s_avail = 0;
    if (InterlockedCompareExchange(&s_avail, 0, 0) != 0) return true;
    HANDLE h = OpenSunxiVeEncoderDevice();
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        InterlockedExchange(&s_avail, 1);
        return true;
    }
    return false;
}

static bool IsVeEncCodecSupported(D3D12DDI_VIDEO_ENCODER_CODEC_0080 codec)
{
    return codec == D3D12DDI_VIDEO_ENCODER_CODEC_0080_H264 ||
           codec == D3D12DDI_VIDEO_ENCODER_CODEC_0080_HEVC;
}

static bool IsVeEncProfileSupported(D3D12DDI_VIDEO_ENCODER_CODEC_0080 codec,
                                    const D3D12DDI_VIDEO_ENCODER_PROFILE_DESC_0080_2 &prof,
                                    UINT *outEnum = nullptr)
{
    if (codec == D3D12DDI_VIDEO_ENCODER_CODEC_0080_H264) {
        if (!prof.pH264Profile || prof.DataSize < sizeof(D3D12DDI_VIDEO_ENCODER_PROFILE_H264_0080)) return false;
        const auto p = *prof.pH264Profile;
        if (p == D3D12DDI_VIDEO_ENCODER_PROFILE_H264_0080_MAIN ||
            p == D3D12DDI_VIDEO_ENCODER_PROFILE_H264_0080_HIGH) {
            if (outEnum) *outEnum = static_cast<UINT>(p);
            return true;
        }
        return false;
    }
    if (codec == D3D12DDI_VIDEO_ENCODER_CODEC_0080_HEVC) {
        if (!prof.pHEVCProfile || prof.DataSize < sizeof(D3D12DDI_VIDEO_ENCODER_PROFILE_HEVC_0080)) return false;
        const auto p = *prof.pHEVCProfile;
        if (p == D3D12DDI_VIDEO_ENCODER_PROFILE_HEVC_0080_MAIN) {
            if (outEnum) *outEnum = static_cast<UINT>(p);
            return true;
        }
        return false;
    }
    return false;
}

static bool IsVeEncResolutionSupported(UINT w, UINT h)
{
    return w >= 16u && w <= SUNXI_VE_ENC_MAX_WIDTH &&
           h >= 16u && h <= SUNXI_VE_ENC_MAX_HEIGHT &&
           ((w & 1u) == 0u) && ((h & 1u) == 0u);
}

static bool IsVeEncRateControlSupported(D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_MODE_0080 mode)
{
    return mode == D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_MODE_0080_CQP ||
           mode == D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_MODE_0080_CBR;
}

VOID ExecuteVideoEncodeOp(const GpuUmdRecordedOp &op)
{
    GpuUmdVideoEncoder *enc = op.VideoEnc;
    GpuUmdResource *inTex = op.Src;
    GpuUmdResource *bsBuf = op.Dst;
    GpuUmdResource *hwMetaBuf = op.CountBuf;

    SunxiD12EncHwMeta meta = {};
    meta.Magic = kSunxiD12EncHwMetaMagic;
    meta.ErrorFlags = D3D12DDI_VIDEO_ENCODER_ENCODE_ERROR_FLAG_0082_0_CODEC_PICTURE_CONTROL_NOT_SUPPORTED;

    auto writeHwMeta = [&]() {
        if (hwMetaBuf && hwMetaBuf->CpuBase &&
            op.CountOffset + sizeof(meta) <= hwMetaBuf->AllocBytes) {
            memcpy(static_cast<BYTE *>(hwMetaBuf->CpuBase) + op.CountOffset, &meta, sizeof(meta));
        }
    };

    if (!enc || !inTex || !inTex->CpuBase || !bsBuf || !bsBuf->CpuBase) {
        writeHwMeta();
        return;
    }
    if (enc->VeHandle == INVALID_HANDLE_VALUE) {
        enc->VeHandle = OpenSunxiVeEncoderDevice();
        if (enc->VeHandle == INVALID_HANDLE_VALUE) {
            writeHwMeta();
            return;
        }
    }

    const UINT w = op.Width ? op.Width : inTex->Width;
    const UINT h = op.Height ? op.Height : inTex->Height;
    if (!IsVeEncResolutionSupported(w, h) || inTex->Format != DXGI_FORMAT_NV12) {
        writeHwMeta();
        return;
    }

    /* Configure CBR rate control on the encoder file handle when needed. */
    const UINT wantBps = (op.EncRateMode == static_cast<UINT>(D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_MODE_0080_CBR))
                             ? op.EncCbrBps
                             : 0u;
    const UINT wantNum = op.EncFpsNum ? op.EncFpsNum : 30u;
    const UINT wantDen = op.EncFpsDen ? op.EncFpsDen : 1u;
    if (wantBps != enc->LastCbrBps ||
        (wantBps != 0u && (wantNum != enc->LastFpsNum || wantDen != enc->LastFpsDen)) ||
        op.EncSeqReconfig) {
        SUNXI_VE_ENC_RATE_IN rateIn = {};
        rateIn.BitsPerSecond = wantBps;
        rateIn.FrameRateNum = wantBps ? wantNum : 0u;
        rateIn.FrameRateDen = wantBps ? wantDen : 0u;
        DWORD br = 0u;
        if (DeviceIoControl(enc->VeHandle, IOCTL_SUNXI_VE_ENC_RATE,
                            &rateIn, sizeof(rateIn), nullptr, 0u, &br, nullptr)) {
            enc->LastCbrBps = wantBps;
            enc->LastFpsNum = wantNum;
            enc->LastFpsDen = wantDen;
            enc->GopOpen = false;
            enc->GopFrameIdx = 0u;
        }
    }

    const UINT stride = w;
    const UINT frameBytes = stride * (h + h / 2u);
    const SIZE_T minOutPayload = (frameBytes > (2u * 1024u * 1024u))
                                     ? static_cast<SIZE_T>(frameBytes)
                                     : static_cast<SIZE_T>(2u * 1024u * 1024u);
    const SIZE_T needScratch = sizeof(SUNXI_VE_ENC_NV12_OUT) + minOutPayload;
    if (enc->ScratchBytes < needScratch || !enc->ScratchBuf) {
        BYTE *nb = static_cast<BYTE *>(realloc(enc->ScratchBuf, needScratch));
        if (!nb) {
            writeHwMeta();
            return;
        }
        enc->ScratchBuf = nb;
        enc->ScratchBytes = needScratch;
    }

    /* Pack NV12 Y + UV planes from D3D12 texture layout (256-byte aligned row pitch). */
    const UINT subres = op.SrcSubres;
    const UINT mips = inTex->MipLevels ? inTex->MipLevels : 1u;
    const UINT arr = inTex->DepthOrArraySize ? inTex->DepthOrArraySize : 1u;
    const UINT slice = (subres / mips) % arr;
    const UINT srcPitch = (inTex->Width + 255u) & ~255u;
    const UINT64 srcYBytes = static_cast<UINT64>(srcPitch) * inTex->Height;
    const UINT64 srcUvBytes = static_cast<UINT64>(srcPitch) * ((inTex->Height + 1u) / 2u);
    const UINT64 sliceBase = static_cast<UINT64>(slice) * (srcYBytes + srcUvBytes);
    if (sliceBase + srcYBytes + srcUvBytes > inTex->AllocBytes) {
        writeHwMeta();
        return;
    }

    const BYTE *srcY = static_cast<const BYTE *>(inTex->CpuBase) + sliceBase;
    const BYTE *srcUv = srcY + srcYBytes;
    BYTE *dstNv12 = enc->ScratchBuf + sizeof(SUNXI_VE_ENC_NV12_OUT);
    for (UINT y = 0u; y < h; ++y) {
        memcpy(dstNv12 + static_cast<SIZE_T>(y) * stride,
               srcY + static_cast<SIZE_T>(y) * srcPitch, w);
    }
    BYTE *dstUv = dstNv12 + static_cast<SIZE_T>(stride) * h;
    for (UINT y = 0u; y < h / 2u; ++y) {
        memcpy(dstUv + static_cast<SIZE_T>(y) * stride,
               srcUv + static_cast<SIZE_T>(y) * srcPitch, w);
    }

    UINT flags = enc->ProfileFlags;
    const bool isHevc = (enc->Codec == D3D12DDI_VIDEO_ENCODER_CODEC_0080_HEVC);
    const bool isHigh = (enc->ProfileFlags & SUNXI_VE_ENC_NV12_HIGH_PROFILE) != 0u;
    const bool gopCapable = (w <= SUNXI_VE_ENC_GOP_MAX_WIDTH && h <= SUNXI_VE_ENC_GOP_MAX_HEIGHT) && !isHigh;
    const bool wantP = (op.EncFrameType == 1u /* P_FRAME */) && gopCapable && enc->GopOpen &&
                       (enc->GopFrameIdx < SUNXI_VE_ENC_GOP_MAX);
    const bool wantGopStart = gopCapable && !wantP && (op.EncGopLen != 1u);
    if (wantP) {
        flags |= SUNXI_VE_ENC_P_FRAME;
    } else if (wantGopStart) {
        flags |= SUNXI_VE_ENC_GOP_START;
    }

    SUNXI_VE_ENC_NV12_IN inDesc = {};
    inDesc.Width = w;
    inDesc.Height = h;
    inDesc.Stride = stride;
    inDesc.FrameBytes = frameBytes;
    inDesc.Qp = (op.EncQp <= 51u) ? op.EncQp : 26u;
    /* VE2 requires Cabac=1 for HEVC and for GOP sequence (GOP_START / P_FRAME). */
    inDesc.Cabac = (isHevc || wantGopStart || wantP) ? 1u : enc->Cabac;
    inDesc.Flags = flags;

    memset(enc->ScratchBuf, 0, sizeof(SUNXI_VE_ENC_NV12_OUT));
    DWORD retBytes = 0u;
    BOOL ok = DeviceIoControl(
        enc->VeHandle, IOCTL_SUNXI_VE_ENC_APP_INPLACE,
        &inDesc, sizeof(inDesc),
        enc->ScratchBuf, static_cast<DWORD>(enc->ScratchBytes),
        &retBytes, nullptr);
    const auto *outDesc = reinterpret_cast<const SUNXI_VE_ENC_NV12_OUT *>(enc->ScratchBuf);
    if (!ok || outDesc->Status != 0 || outDesc->BitstreamBytes == 0u) {
        enc->GopOpen = false;
        enc->GopFrameIdx = 0u;
        TraceFmt(L"sunxi_gpu_d3d12: VE encode failed ok=%d gle=%lu st=0x%08lx bytes=%lu",
                 ok ? 1 : 0, GetLastError(), static_cast<ULONG>(outDesc->Status), outDesc->BitstreamBytes);
        writeHwMeta();
        return;
    }

    const UINT64 bsAvail = (op.DstOffset < bsBuf->AllocBytes) ? (bsBuf->AllocBytes - op.DstOffset) : 0ULL;
    const UINT64 copyLen = (outDesc->BitstreamBytes <= bsAvail) ? outDesc->BitstreamBytes : bsAvail;
    if (copyLen > 0ULL) {
        memcpy(static_cast<BYTE *>(bsBuf->CpuBase) + op.DstOffset,
               enc->ScratchBuf + sizeof(SUNXI_VE_ENC_NV12_OUT),
               static_cast<SIZE_T>(copyLen));
    }

    if (wantGopStart) {
        enc->GopOpen = true;
        enc->GopFrameIdx = 1u;
    } else if (wantP) {
        enc->GopFrameIdx++;
    } else {
        enc->GopOpen = false;
        enc->GopFrameIdx = 0u;
    }
    enc->FramesEncoded++;

    meta.ErrorFlags = (copyLen == outDesc->BitstreamBytes)
                          ? D3D12DDI_VIDEO_ENCODER_ENCODE_ERROR_FLAG_0082_0_NO_ERROR
                          : D3D12DDI_VIDEO_ENCODER_ENCODE_ERROR_FLAG_0082_0_INVALID_METADATA_BUFFER_SOURCE;
    meta.WrittenBytes = copyLen;
    meta.HeaderBytes = outDesc->HeaderBytes;
    TraceFmt(L"sunxi_gpu_d3d12: VE encode OK codec=%u %ux%u ftype=%u bytes=%llu hdr=%lu",
             static_cast<UINT>(enc->Codec), w, h, op.EncFrameType,
             static_cast<unsigned long long>(copyLen), outDesc->HeaderBytes);
    writeHwMeta();
}

VOID ExecuteVideoResolveEncMetaOp(const GpuUmdRecordedOp &op)
{
    GpuUmdResource *hwBuf = op.Src;
    GpuUmdResource *resBuf = op.Dst;
    if (!hwBuf || !hwBuf->CpuBase || !resBuf || !resBuf->CpuBase) return;
    if (op.SrcOffset + sizeof(SunxiD12EncHwMeta) > hwBuf->AllocBytes) return;

    SunxiD12EncHwMeta hw = {};
    memcpy(&hw, static_cast<const BYTE *>(hwBuf->CpuBase) + op.SrcOffset, sizeof(hw));

    D3D12DDI_VIDEO_ENCODER_OUTPUT_METADATA_0083_0 outMeta = {};
    D3D12DDI_VIDEO_ENCODER_FRAME_SUBREGION_METADATA_0083_0 subMeta = {};
    if (hw.Magic == kSunxiD12EncHwMetaMagic) {
        outMeta.EncodeErrorFlags = static_cast<UINT64>(hw.ErrorFlags);
        outMeta.EncodedBitstreamWrittenBytesCount = hw.WrittenBytes;
        outMeta.WrittenSubregionsCount = (hw.WrittenBytes > 0ULL) ? 1ULL : 0ULL;
        subMeta.bSize = hw.WrittenBytes;
        subMeta.bStartOffset = 0ULL;
        subMeta.bHeaderSize = hw.HeaderBytes;
    } else {
        outMeta.EncodeErrorFlags = static_cast<UINT64>(
            D3D12DDI_VIDEO_ENCODER_ENCODE_ERROR_FLAG_0082_0_INVALID_METADATA_BUFFER_SOURCE);
        outMeta.EncodedBitstreamWrittenBytesCount = 0ULL;
        outMeta.WrittenSubregionsCount = 0ULL;
    }

    if (op.DstOffset + sizeof(outMeta) <= resBuf->AllocBytes) {
        memcpy(static_cast<BYTE *>(resBuf->CpuBase) + op.DstOffset, &outMeta, sizeof(outMeta));
    }
    if (outMeta.WrittenSubregionsCount > 0u &&
        op.DstOffset + sizeof(outMeta) + sizeof(subMeta) <= resBuf->AllocBytes) {
        memcpy(static_cast<BYTE *>(resBuf->CpuBase) + op.DstOffset + sizeof(outMeta), &subMeta, sizeof(subMeta));
    }
}

HRESULT DdiVideoGetEncoderCaps(CONST D3D12DDIARG_VIDEO_GETCAPS_0020 *pArgs)
{
    switch (pArgs->Type) {
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_CODEC: {
        if (pArgs->DataSize < sizeof(D3D12DDICAPS_VIDEO_ENCODER_CODEC_DATA_0080)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDICAPS_VIDEO_ENCODER_CODEC_DATA_0080 *>(pArgs->pData);
        d->IsSupported = (IsSunxiVeEncoderAvailable() && IsVeEncCodecSupported(d->Codec)) ? TRUE : FALSE;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_PROFILE_LEVEL: {
        if (pArgs->DataSize < sizeof(D3D12DDICAPS_VIDEO_ENCODER_PROFILE_LEVEL_DATA_0080_2)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDICAPS_VIDEO_ENCODER_PROFILE_LEVEL_DATA_0080_2 *>(pArgs->pData);
        d->IsSupported = (IsSunxiVeEncoderAvailable() && IsVeEncProfileSupported(d->Codec, d->Profile)) ? TRUE : FALSE;
        if (d->IsSupported) {
            if (d->Codec == D3D12DDI_VIDEO_ENCODER_CODEC_0080_H264) {
                if (d->MinSupportedLevel.pH264LevelSetting) {
                    *d->MinSupportedLevel.pH264LevelSetting = D3D12DDI_VIDEO_ENCODER_LEVELS_H264_0080_1;
                }
                if (d->MaxSupportedLevel.pH264LevelSetting) {
                    *d->MaxSupportedLevel.pH264LevelSetting = D3D12DDI_VIDEO_ENCODER_LEVELS_H264_0080_51;
                }
            } else if (d->Codec == D3D12DDI_VIDEO_ENCODER_CODEC_0080_HEVC) {
                if (d->MinSupportedLevel.pHEVCLevelSetting) {
                    d->MinSupportedLevel.pHEVCLevelSetting->Level = D3D12DDI_VIDEO_ENCODER_LEVELS_HEVC_0080_1;
                    d->MinSupportedLevel.pHEVCLevelSetting->Tier = D3D12DDI_VIDEO_ENCODER_TIER_HEVC_0080_MAIN;
                }
                if (d->MaxSupportedLevel.pHEVCLevelSetting) {
                    d->MaxSupportedLevel.pHEVCLevelSetting->Level = D3D12DDI_VIDEO_ENCODER_LEVELS_HEVC_0080_51;
                    d->MaxSupportedLevel.pHEVCLevelSetting->Tier = D3D12DDI_VIDEO_ENCODER_TIER_HEVC_0080_MAIN;
                }
            }
        }
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_OUTPUT_RESOLUTION_RATIOS_COUNT: {
        if (pArgs->DataSize < sizeof(D3D12DDICAPS_VIDEO_ENCODER_OUTPUT_RESOLUTION_RATIOS_COUNT_DATA_0080_2)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDICAPS_VIDEO_ENCODER_OUTPUT_RESOLUTION_RATIOS_COUNT_DATA_0080_2 *>(pArgs->pData);
        d->ResolutionRatiosCount = 0u;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_OUTPUT_RESOLUTION: {
        if (pArgs->DataSize < sizeof(D3D12DDICAPS_VIDEO_ENCODER_OUTPUT_RESOLUTION_DATA_0080_2)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDICAPS_VIDEO_ENCODER_OUTPUT_RESOLUTION_DATA_0080_2 *>(pArgs->pData);
        d->IsSupported = (IsSunxiVeEncoderAvailable() && IsVeEncCodecSupported(d->Codec)) ? TRUE : FALSE;
        d->MinResolutionSupported = { 16u, 16u };
        d->MaxResolutionSupported = { SUNXI_VE_ENC_MAX_WIDTH, SUNXI_VE_ENC_MAX_HEIGHT };
        d->ResolutionWidthMultipleRequirement = 2u;
        d->ResolutionHeightMultipleRequirement = 2u;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_INPUT_FORMAT: {
        if (pArgs->DataSize < sizeof(D3D12DDICAPS_VIDEO_ENCODER_INPUT_FORMAT_DATA_0080_2)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDICAPS_VIDEO_ENCODER_INPUT_FORMAT_DATA_0080_2 *>(pArgs->pData);
        d->IsSupported = (IsSunxiVeEncoderAvailable() &&
                          IsVeEncProfileSupported(d->Codec, d->Profile) &&
                          d->Format == DXGI_FORMAT_NV12) ? TRUE : FALSE;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_RATE_CONTROL_MODE: {
        if (pArgs->DataSize < sizeof(D3D12DDICAPS_VIDEO_ENCODER_RATE_CONTROL_MODE_DATA_0080)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDICAPS_VIDEO_ENCODER_RATE_CONTROL_MODE_DATA_0080 *>(pArgs->pData);
        d->IsSupported = (IsSunxiVeEncoderAvailable() &&
                          IsVeEncCodecSupported(d->Codec) &&
                          IsVeEncRateControlSupported(d->RateControlMode)) ? TRUE : FALSE;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_INTRA_REFRESH_MODE: {
        if (pArgs->DataSize < sizeof(D3D12DDICAPS_VIDEO_ENCODER_INTRA_REFRESH_MODE_DATA_0080_2)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDICAPS_VIDEO_ENCODER_INTRA_REFRESH_MODE_DATA_0080_2 *>(pArgs->pData);
        d->IsSupported = (IsSunxiVeEncoderAvailable() &&
                          IsVeEncProfileSupported(d->Codec, d->Profile) &&
                          d->IntraRefreshMode == D3D12DDI_VIDEO_ENCODER_INTRA_REFRESH_MODE_NONE_0080) ? TRUE : FALSE;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_FRAME_SUBREGION_LAYOUT_MODE: {
        if (pArgs->DataSize < sizeof(D3D12DDICAPS_VIDEO_ENCODER_FRAME_SUBREGION_LAYOUT_MODE_DATA_0080_2)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDICAPS_VIDEO_ENCODER_FRAME_SUBREGION_LAYOUT_MODE_DATA_0080_2 *>(pArgs->pData);
        d->IsSupported = (IsSunxiVeEncoderAvailable() &&
                          IsVeEncProfileSupported(d->Codec, d->Profile) &&
                          d->SubregionMode == D3D12DDI_VIDEO_ENCODER_FRAME_SUBREGION_LAYOUT_MODE_0080_FULL_FRAME) ? TRUE : FALSE;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_HEAP_SIZE: {
        if (pArgs->DataSize < sizeof(D3D12DDICAPS_VIDEO_ENCODER_HEAP_SIZE_DATA_0080_2)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDICAPS_VIDEO_ENCODER_HEAP_SIZE_DATA_0080_2 *>(pArgs->pData);
        const bool ok = IsSunxiVeEncoderAvailable() &&
                        IsVeEncProfileSupported(d->HeapDesc.EncodeCodec, d->HeapDesc.EncodeProfile) &&
                        d->HeapDesc.ResolutionsListCount > 0u && d->HeapDesc.pResolutionList != nullptr;
        UINT maxW = 0u, maxH = 0u;
        bool dimOk = ok;
        if (ok) {
            for (UINT i = 0u; i < d->HeapDesc.ResolutionsListCount; ++i) {
                const auto &r = d->HeapDesc.pResolutionList[i];
                if (!IsVeEncResolutionSupported(r.Width, r.Height)) { dimOk = false; break; }
                if (r.Width > maxW) maxW = r.Width;
                if (r.Height > maxH) maxH = r.Height;
            }
        }
        d->IsSupported = dimOk ? TRUE : FALSE;
        if (dimOk) {
            const UINT64 frameBytes = static_cast<UINT64>(maxW) * static_cast<UINT64>(maxH) * 3ULL / 2ULL;
            d->MemoryPoolL0Size = ((frameBytes * 2ULL) + 65535ULL) & ~65535ULL;
            if (d->MemoryPoolL0Size < 65536ULL) d->MemoryPoolL0Size = 65536ULL;
            d->MemoryPoolL1Size = 0ULL;
        } else {
            d->MemoryPoolL0Size = 0ULL;
            d->MemoryPoolL1Size = 0ULL;
        }
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_CODEC_PICTURE_CONTROL_SUPPORT: {
        if (pArgs->DataSize < sizeof(D3D12DDICAPS_VIDEO_ENCODER_CODEC_PICTURE_CONTROL_SUPPORT_DATA_0080_2)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDICAPS_VIDEO_ENCODER_CODEC_PICTURE_CONTROL_SUPPORT_DATA_0080_2 *>(pArgs->pData);
        d->IsSupported = (IsSunxiVeEncoderAvailable() && IsVeEncProfileSupported(d->Codec, d->Profile)) ? TRUE : FALSE;
        if (d->IsSupported) {
            if (d->Codec == D3D12DDI_VIDEO_ENCODER_CODEC_0080_H264 && d->PictureSupport.pH264Support) {
                d->PictureSupport.pH264Support->MaxL0ReferencesForP = 1u;
                d->PictureSupport.pH264Support->MaxL0ReferencesForB = 0u;
                d->PictureSupport.pH264Support->MaxL1ReferencesForB = 0u;
                d->PictureSupport.pH264Support->MaxLongTermReferences = 0u;
                d->PictureSupport.pH264Support->MaxDPBCapacity = 1u;
            } else if (d->Codec == D3D12DDI_VIDEO_ENCODER_CODEC_0080_HEVC && d->PictureSupport.pHEVCSupport) {
                d->PictureSupport.pHEVCSupport->MaxL0ReferencesForP = 1u;
                d->PictureSupport.pHEVCSupport->MaxL0ReferencesForB = 0u;
                d->PictureSupport.pHEVCSupport->MaxL1ReferencesForB = 0u;
                d->PictureSupport.pHEVCSupport->MaxLongTermReferences = 0u;
                d->PictureSupport.pHEVCSupport->MaxDPBCapacity = 1u;
            }
        }
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_CODEC_CONFIGURATION_SUPPORT: {
        if (pArgs->DataSize >= sizeof(D3D12DDICAPS_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_DATA_0082_0)) {
            auto *d = static_cast<D3D12DDICAPS_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_DATA_0082_0 *>(pArgs->pData);
            d->IsSupported = (IsSunxiVeEncoderAvailable() && IsVeEncProfileSupported(d->Codec, d->Profile)) ? TRUE : FALSE;
            if (d->IsSupported) {
                if (d->Codec == D3D12DDI_VIDEO_ENCODER_CODEC_0080_H264 && d->CodecSupportLimits.pH264Support) {
                    d->CodecSupportLimits.pH264Support->SupportFlags =
                        D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_H264_FLAG_0080_CABAC_ENCODING_SUPPORT;
                    d->CodecSupportLimits.pH264Support->DisableDeblockingFilterSupportedModes =
                        D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_H264_SLICES_DEBLOCKING_MODE_0082_0_FLAG_0_ALL_LUMA_CHROMA_SLICE_BLOCK_EDGES_ALWAYS_FILTERED;
                } else if (d->Codec == D3D12DDI_VIDEO_ENCODER_CODEC_0080_HEVC && d->CodecSupportLimits.pHEVCSupport) {
                    auto *hs = d->CodecSupportLimits.pHEVCSupport;
                    hs->SupportFlags = D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_SUPPORT_HEVC_FLAG_0082_0_NONE;
                    hs->MinLumaCodingUnitSize = D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_0080_CUSIZE_8x8;
                    hs->MaxLumaCodingUnitSize = D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_0080_CUSIZE_32x32;
                    hs->MinLumaTransformUnitSize = D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_0082_0_4x4;
                    hs->MaxLumaTransformUnitSize = D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_TUSIZE_0082_0_32x32;
                    hs->max_transform_hierarchy_depth_inter = 1u;
                    hs->max_transform_hierarchy_depth_intra = 1u;
                }
            }
            return S_OK;
        }
        return E_INVALIDARG;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_SUPPORT:
    case D3D12DDICAPS_TYPE_VIDEO_0096_ENCODER_SUPPORT1: {
        if (pArgs->DataSize < sizeof(D3D12DDICAPS_VIDEO_ENCODER_SUPPORT_DATA_0082_0)) return E_INVALIDARG;
        /* D3D12DDICAPS_VIDEO_ENCODER_SUPPORT_DATA_0082_0, _0083_0, and SUPPORT1_DATA_0096
         * share an identical prefix through pResolutionDependentSupport. */
        auto *d = static_cast<D3D12DDICAPS_VIDEO_ENCODER_SUPPORT_DATA_0082_0 *>(pArgs->pData);
        D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAGS_0082_0 vf = D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_NONE;
        if (!IsSunxiVeEncoderAvailable() || !IsVeEncCodecSupported(d->Codec)) {
            vf |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_CODEC_NOT_SUPPORTED;
        }
        if (d->InputFormat != DXGI_FORMAT_NV12) {
            vf |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_INPUT_FORMAT_NOT_SUPPORTED;
        }
        if (!IsVeEncRateControlSupported(d->RateControl.Mode)) {
            vf |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_RATE_CONTROL_MODE_NOT_SUPPORTED;
        }
        if (d->IntraRefresh != D3D12DDI_VIDEO_ENCODER_INTRA_REFRESH_MODE_NONE_0080) {
            vf |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_INTRA_REFRESH_MODE_NOT_SUPPORTED;
        }
        if (d->SubregionFrameEncoding != D3D12DDI_VIDEO_ENCODER_FRAME_SUBREGION_LAYOUT_MODE_0080_FULL_FRAME) {
            vf |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_SUBREGION_LAYOUT_MODE_NOT_SUPPORTED;
        }
        bool anyAboveGopDim = false;
        if (d->ResolutionsListCount == 0u || !d->pResolutionList) {
            vf |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_RESOLUTION_NOT_SUPPORTED_IN_LIST;
        } else {
            for (UINT i = 0u; i < d->ResolutionsListCount; ++i) {
                const auto &r = d->pResolutionList[i];
                if (!IsVeEncResolutionSupported(r.Width, r.Height)) {
                    vf |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_RESOLUTION_NOT_SUPPORTED_IN_LIST;
                }
                if (r.Width > SUNXI_VE_ENC_GOP_MAX_WIDTH || r.Height > SUNXI_VE_ENC_GOP_MAX_HEIGHT) {
                    anyAboveGopDim = true;
                }
            }
        }
        /* Validate GOP structure honestly against VE2 limits (no B-frames; inter P only <= 768x432). */
        UINT gopLen = 1u, pPer = 0u;
        if (d->Codec == D3D12DDI_VIDEO_ENCODER_CODEC_0080_H264 && d->CodecGopSequence.pH264GroupOfPictures) {
            gopLen = d->CodecGopSequence.pH264GroupOfPictures->GOPLength;
            pPer = d->CodecGopSequence.pH264GroupOfPictures->PPicturePeriod;
        } else if (d->Codec == D3D12DDI_VIDEO_ENCODER_CODEC_0080_HEVC && d->CodecGopSequence.pHEVCGroupOfPictures) {
            gopLen = d->CodecGopSequence.pHEVCGroupOfPictures->GOPLength;
            pPer = d->CodecGopSequence.pHEVCGroupOfPictures->PPicturePeriod;
        }
        if (pPer > 1u) {
            vf |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_GOP_STRUCTURE_NOT_SUPPORTED; /* no B-frames */
        }
        if (anyAboveGopDim && pPer > 0u && gopLen != 1u) {
            vf |= D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_GOP_STRUCTURE_NOT_SUPPORTED;
        }
        d->ValidationFlags = vf;
        d->SupportFlags = (vf == D3D12DDI_VIDEO_ENCODER_VALIDATION_FLAG_0082_0_NONE)
                              ? (D3D12DDI_VIDEO_ENCODER_SUPPORT_FLAG_0082_0_GENERAL_SUPPORT_OK |
                                 D3D12DDI_VIDEO_ENCODER_SUPPORT_FLAG_0082_0_RATE_CONTROL_RECONFIGURATION_AVAILABLE)
                              : D3D12DDI_VIDEO_ENCODER_SUPPORT_FLAG_0082_0_NONE;
        if (d->Codec == D3D12DDI_VIDEO_ENCODER_CODEC_0080_H264) {
            if (d->SuggestedProfile.pH264Profile) {
                *d->SuggestedProfile.pH264Profile = D3D12DDI_VIDEO_ENCODER_PROFILE_H264_0080_MAIN;
            }
            if (d->SuggestedLevel.pH264LevelSetting) {
                *d->SuggestedLevel.pH264LevelSetting = D3D12DDI_VIDEO_ENCODER_LEVELS_H264_0080_51;
            }
        } else if (d->Codec == D3D12DDI_VIDEO_ENCODER_CODEC_0080_HEVC) {
            if (d->SuggestedProfile.pHEVCProfile) {
                *d->SuggestedProfile.pHEVCProfile = D3D12DDI_VIDEO_ENCODER_PROFILE_HEVC_0080_MAIN;
            }
            if (d->SuggestedLevel.pHEVCLevelSetting) {
                d->SuggestedLevel.pHEVCLevelSetting->Level = D3D12DDI_VIDEO_ENCODER_LEVELS_HEVC_0080_51;
                d->SuggestedLevel.pHEVCLevelSetting->Tier = D3D12DDI_VIDEO_ENCODER_TIER_HEVC_0080_MAIN;
            }
        }
        if (d->pResolutionDependentSupport && d->ResolutionsListCount > 0u) {
            UINT blockPx = 16u;
            if (d->Codec == D3D12DDI_VIDEO_ENCODER_CODEC_0080_HEVC) {
                blockPx = 32u;
                if (d->CodecConfiguration.pHEVCConfig &&
                    d->CodecConfiguration.DataSize >= sizeof(D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_0080_2)) {
                    switch (d->CodecConfiguration.pHEVCConfig->MaxLumaCodingUnitSize) {
                    case D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_0080_CUSIZE_8x8:   blockPx = 8u;  break;
                    case D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_0080_CUSIZE_16x16: blockPx = 16u; break;
                    case D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_0080_CUSIZE_32x32: blockPx = 32u; break;
                    case D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_HEVC_0080_CUSIZE_64x64: blockPx = 64u; break;
                    default: blockPx = 32u; break;
                    }
                }
            }
            for (UINT i = 0u; i < d->ResolutionsListCount; ++i) {
                d->pResolutionDependentSupport[i].MaxSubregionsNumber = 1u;
                d->pResolutionDependentSupport[i].MaxIntraRefreshFrameDuration = 0u;
                d->pResolutionDependentSupport[i].SubregionBlockPixelsSize = blockPx;
                d->pResolutionDependentSupport[i].QPMapRegionPixelsSize = 0u;
            }
        }
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0080_ENCODER_RESOURCE_REQUIREMENTS:
#ifdef D3D12DDI_FEATURE_VERSION_VIDEO_0101_0
    case D3D12DDICAPS_TYPE_VIDEO_0102_ENCODER_RESOURCE_REQUIREMENTS1:
#endif
    {
        if (pArgs->DataSize < sizeof(D3D12DDICAPS_VIDEO_ENCODER_RESOURCE_REQUIREMENTS_DATA_0080_2)) return E_INVALIDARG;
        auto *d = static_cast<D3D12DDICAPS_VIDEO_ENCODER_RESOURCE_REQUIREMENTS_DATA_0080_2 *>(pArgs->pData);
        const bool ok = IsSunxiVeEncoderAvailable() &&
                        IsVeEncProfileSupported(d->Codec, d->Profile) &&
                        d->InputFormat == DXGI_FORMAT_NV12 &&
                        IsVeEncResolutionSupported(d->PictureTargetResolution.Width, d->PictureTargetResolution.Height);
        d->IsSupported = ok ? TRUE : FALSE;
        d->CompressedBitstreamBufferAccessAlignment = 1u;
        d->EncoderMetadataBufferAccessAlignment = 16u;
        d->MaxEncoderOutputMetadataBufferSize = 256u;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_VIDEO_0095_ENCODER_FRAME_SUBREGION_LAYOUT_CONFIG:
        /* Preserve leading NodeIndex/input fields where applicable; return S_OK with unsupported/zero caps. */
        if (pArgs->DataSize > sizeof(UINT)) {
            memset(static_cast<BYTE *>(pArgs->pData) + sizeof(UINT), 0, pArgs->DataSize - sizeof(UINT));
        }
        return S_OK;
    default:
        return E_NOTIMPL;
    }
}

SIZE_T APIENTRY DdiCalcVidEncSize0082(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_VIDEO_ENCODER_0082_0 *)
{
    return sizeof(GpuUmdVideoEncoder);
}

HRESULT APIENTRY DdiCreateVidEnc0082(
    D3D12DDI_HDEVICE hDev,
    const D3D12DDIARG_CREATE_VIDEO_ENCODER_0082_0 *pArgs,
    D3D12DDI_HVIDEOENCODER_0080 hEnc)
{
    if (!pArgs || !hEnc.pDrvPrivate) return E_INVALIDARG;
    UINT profEnum = 0u;
    if (!IsSunxiVeEncoderAvailable() ||
        !IsVeEncProfileSupported(pArgs->EncodeCodec, pArgs->EncodeProfile, &profEnum) ||
        pArgs->InputFormat != DXGI_FORMAT_NV12) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    auto *enc = static_cast<GpuUmdVideoEncoder *>(hEnc.pDrvPrivate);
    memset(enc, 0, sizeof(*enc));
    enc->Device = static_cast<GpuUmdDevice *>(hDev.pDrvPrivate);
    enc->Codec = pArgs->EncodeCodec;
    enc->ProfileEnum = profEnum;
    enc->InputFormat = pArgs->InputFormat;
    enc->VeHandle = OpenSunxiVeEncoderDevice();
    if (enc->VeHandle == INVALID_HANDLE_VALUE) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (enc->Codec == D3D12DDI_VIDEO_ENCODER_CODEC_0080_H264) {
        enc->Cabac = 1u;
        if (pArgs->CodecConfiguration.pH264Config &&
            pArgs->CodecConfiguration.DataSize >= sizeof(D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_H264_0082_0)) {
            enc->Cabac = (pArgs->CodecConfiguration.pH264Config->ConfigurationFlags &
                          D3D12DDI_VIDEO_ENCODER_CODEC_CONFIGURATION_H264_FLAG_ENABLE_CABAC_ENCODING_0080) ? 1u : 0u;
        }
        enc->ProfileFlags = (profEnum == static_cast<UINT>(D3D12DDI_VIDEO_ENCODER_PROFILE_H264_0080_HIGH))
                                ? SUNXI_VE_ENC_NV12_HIGH_PROFILE
                                : 0u;
    } else {
        enc->Cabac = 1u; /* HEVC always requires CABAC=1 in VE2 */
        enc->ProfileFlags = SUNXI_VE_ENC_HEVC;
    }
    TraceFmt(L"sunxi_gpu_d3d12: CreateVideoEncoder codec=%u prof=%u cabac=%u flags=0x%x",
             static_cast<UINT>(enc->Codec), enc->ProfileEnum, enc->Cabac, enc->ProfileFlags);
    return S_OK;
}

VOID APIENTRY DdiDestroyVidEnc0080(D3D12DDI_HDEVICE, D3D12DDI_HVIDEOENCODER_0080 hEnc)
{
    auto *enc = static_cast<GpuUmdVideoEncoder *>(hEnc.pDrvPrivate);
    if (!enc) return;
    if (enc->VeHandle && enc->VeHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(enc->VeHandle);
        enc->VeHandle = INVALID_HANDLE_VALUE;
    }
    if (enc->ScratchBuf) {
        free(enc->ScratchBuf);
        enc->ScratchBuf = nullptr;
        enc->ScratchBytes = 0u;
    }
}

SIZE_T APIENTRY DdiCalcVidEncHeapSize0080(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_VIDEO_ENCODER_HEAP_0080_2 *)
{
    return sizeof(GpuUmdVideoEncoderHeap);
}

HRESULT APIENTRY DdiCreateVidEncHeap0080(
    D3D12DDI_HDEVICE hDev,
    const D3D12DDIARG_CREATE_VIDEO_ENCODER_HEAP_0080_2 *pArgs,
    D3D12DDI_HVIDEOENCODERHEAP_0080 hHeap)
{
    if (!pArgs || !hHeap.pDrvPrivate) return E_INVALIDARG;
    if (!IsSunxiVeEncoderAvailable() ||
        !IsVeEncProfileSupported(pArgs->EncodeCodec, pArgs->EncodeProfile) ||
        pArgs->ResolutionsListCount == 0u || !pArgs->pResolutionList) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    UINT maxW = 0u, maxH = 0u;
    for (UINT i = 0u; i < pArgs->ResolutionsListCount; ++i) {
        const auto &r = pArgs->pResolutionList[i];
        if (!IsVeEncResolutionSupported(r.Width, r.Height)) return DXGI_ERROR_UNSUPPORTED;
        if (r.Width > maxW) maxW = r.Width;
        if (r.Height > maxH) maxH = r.Height;
    }
    auto *vh = static_cast<GpuUmdVideoEncoderHeap *>(hHeap.pDrvPrivate);
    memset(vh, 0, sizeof(*vh));
    vh->Device = static_cast<GpuUmdDevice *>(hDev.pDrvPrivate);
    vh->Codec = pArgs->EncodeCodec;
    vh->Width = maxW;
    vh->Height = maxH;
    return S_OK;
}

VOID APIENTRY DdiDestroyVidEncHeap0080(D3D12DDI_HDEVICE, D3D12DDI_HVIDEOENCODERHEAP_0080) {}

VOID APIENTRY ClResolveEncMeta0082(
    D3D12DDI_HCOMMANDLIST hCl,
    const D3D12DDI_VIDEO_ENCODER_RESOLVE_METADATA_INPUT_ARGUMENTS_0080_2 *pIn,
    const D3D12DDI_VIDEO_ENCODER_RESOLVE_METADATA_OUTPUT_ARGUMENTS_0082_0 *pOut)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (!cl || !pIn || !pOut) return;
    auto *opPtr = AllocRecordedOp(cl);
    if (!opPtr) return;
    GpuUmdRecordedOp &op = *opPtr;
    op.Kind = GpuUmdRecordedOp::OpVideoResolveEncMeta;
    op.Src = static_cast<GpuUmdResource *>(pIn->HWLayoutEncoderMetadataDrvBuffer.hDrvBuffer.pDrvPrivate);
    op.SrcOffset = pIn->HWLayoutEncoderMetadataDrvBuffer.Offset;
    op.Dst = static_cast<GpuUmdResource *>(pOut->ResolvedLayoutEncoderMetadataDrvBuffer.hDrvBuffer.pDrvPrivate);
    op.DstOffset = pOut->ResolvedLayoutEncoderMetadataDrvBuffer.Offset;
}

VOID APIENTRY ClEncodeFrame0082(
    D3D12DDI_HCOMMANDLIST hCl,
    D3D12DDI_HVIDEOENCODER_0080 hEnc,
    D3D12DDI_HVIDEOENCODERHEAP_0080 hHeap,
    const D3D12DDI_VIDEO_ENCODER_ENCODEFRAME_INPUT_STREAM_ARGUMENTS_0082_0 *pIn,
    const D3D12DDI_VIDEO_ENCODER_ENCODEFRAME_OUTPUT_STREAM_ARGUMENTS_0080_2 *pOut)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (!cl || !pIn || !pOut) return;
    auto *enc = static_cast<GpuUmdVideoEncoder *>(hEnc.pDrvPrivate);
    auto *heap = static_cast<GpuUmdVideoEncoderHeap *>(hHeap.pDrvPrivate);

    auto *opPtr = AllocRecordedOp(cl);
    if (!opPtr) return;
    GpuUmdRecordedOp &op = *opPtr;
    op.Kind = GpuUmdRecordedOp::OpVideoEncode;
    op.VideoEnc = enc;
    op.VideoEncHeap = heap;
    op.Src = static_cast<GpuUmdResource *>(pIn->hDrvInputTexture2D.pDrvPrivate);
    op.SrcSubres = pIn->InputFrameSubresource;
    op.Dst = static_cast<GpuUmdResource *>(pOut->CompressedBitstream.hDrvBuffer.pDrvPrivate);
    op.DstOffset = pOut->CompressedBitstream.Offset;
    op.CountBuf = static_cast<GpuUmdResource *>(pOut->HWLayoutEncoderMetadataDrvBuffer.hDrvBuffer.pDrvPrivate);
    op.CountOffset = pOut->HWLayoutEncoderMetadataDrvBuffer.Offset;
    op.Width = pIn->SequenceControlDesc.PictureTargetResolution.Width;
    op.Height = pIn->SequenceControlDesc.PictureTargetResolution.Height;
    op.EncSeqReconfig = (pIn->SequenceControlDesc.Flags != D3D12DDI_VIDEO_ENCODER_SEQUENCE_CONTROL_FLAG_0082_0_NONE);

    const auto &rc = pIn->SequenceControlDesc.RateControl;
    op.EncRateMode = static_cast<UINT>(rc.Mode);
    op.EncFpsNum = rc.TargetFrameRate.Numerator ? rc.TargetFrameRate.Numerator : 30u;
    op.EncFpsDen = rc.TargetFrameRate.Denominator ? rc.TargetFrameRate.Denominator : 1u;
    op.EncQp = 26u;
    op.EncFrameType = 3u; /* default IDR */

    if (enc && enc->Codec == D3D12DDI_VIDEO_ENCODER_CODEC_0080_H264) {
        if (pIn->PictureControlDesc.PictureControlCodecData.pH264PicData) {
            op.EncFrameType = static_cast<UINT>(pIn->PictureControlDesc.PictureControlCodecData.pH264PicData->FrameType);
        }
        if (pIn->SequenceControlDesc.CodecGopSequence.pH264GroupOfPictures) {
            op.EncGopLen = pIn->SequenceControlDesc.CodecGopSequence.pH264GroupOfPictures->GOPLength;
            op.EncPPeriod = pIn->SequenceControlDesc.CodecGopSequence.pH264GroupOfPictures->PPicturePeriod;
        }
    } else if (enc && enc->Codec == D3D12DDI_VIDEO_ENCODER_CODEC_0080_HEVC) {
        if (pIn->PictureControlDesc.PictureControlCodecData.pHEVCPicData) {
            op.EncFrameType = static_cast<UINT>(pIn->PictureControlDesc.PictureControlCodecData.pHEVCPicData->FrameType);
        }
        if (pIn->SequenceControlDesc.CodecGopSequence.pHEVCGroupOfPictures) {
            op.EncGopLen = pIn->SequenceControlDesc.CodecGopSequence.pHEVCGroupOfPictures->GOPLength;
            op.EncPPeriod = pIn->SequenceControlDesc.CodecGopSequence.pHEVCGroupOfPictures->PPicturePeriod;
        }
    }

    if (rc.Mode == D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_MODE_0080_CQP && rc.ConfigParams.pConfiguration_CQP) {
        op.EncQp = (op.EncFrameType == 1u)
                       ? rc.ConfigParams.pConfiguration_CQP->ConstantQP_InterPredictedFrame_PrevRefOnly
                       : rc.ConfigParams.pConfiguration_CQP->ConstantQP_FullIntracodedFrame;
    } else if (rc.Mode == D3D12DDI_VIDEO_ENCODER_RATE_CONTROL_MODE_0080_CBR && rc.ConfigParams.pConfiguration_CBR) {
        const UINT64 bps = rc.ConfigParams.pConfiguration_CBR->TargetBitRate;
        op.EncCbrBps = (bps > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : static_cast<UINT>(bps);
        if (rc.ConfigParams.pConfiguration_CBR->InitialQP <= 51u && rc.ConfigParams.pConfiguration_CBR->InitialQP > 0u) {
            op.EncQp = rc.ConfigParams.pConfiguration_CBR->InitialQP;
        }
    }
}

} // namespace sunxi_d3d12
