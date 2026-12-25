/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * d3d12_descriptors.cpp - Format support queries, descriptor heaps and views,
 * query heaps, command signatures, recorders, and scheduling groups.
 */
#include "d3d12_internal.h"

namespace sunxi_d3d12 {

/* ---------- Format Support & MSAA Queries ---------- */

static bool IsMsaaColorFormat(DXGI_FORMAT fmt)
{
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
    case DXGI_FORMAT_R8_TYPELESS:
        return true;
    default:
        return false;
    }
}

static bool IsMsaaDepthFormat(DXGI_FORMAT fmt)
{
    return fmt == DXGI_FORMAT_D32_FLOAT ||
           fmt == DXGI_FORMAT_D24_UNORM_S8_UINT ||
           fmt == DXGI_FORMAT_R24G8_TYPELESS ||
           fmt == DXGI_FORMAT_D16_UNORM;
}

static bool IsLogicOpFormat(DXGI_FORMAT fmt)
{
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SINT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
        return true;
    default:
        return false;
    }
}

VOID APIENTRY DdiCheckFormatSupport(D3D12DDI_HDEVICE, DXGI_FORMAT fmt, _Out_ UINT *pSupport)
{
    if (!pSupport) return;
    if (fmt == DXGI_FORMAT_UNKNOWN) {
        *pSupport = D3D12DDI_FORMAT_SUPPORT_BUFFER;
        return;
    }
    if (IsMsaaColorFormat(fmt)) {
        UINT sup = D3D12DDI_FORMAT_SUPPORT_BUFFER |
                   D3D12DDI_FORMAT_SUPPORT_VERTEX_BUFFER |
                   D3D12DDI_FORMAT_SUPPORT_SHADER_SAMPLE |
                   D3D12DDI_FORMAT_SUPPORT_SHADER_GATHER |
                   D3D12DDI_FORMAT_SUPPORT_RENDERTARGET |
                   D3D12DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET |
                   D3D12DDI_FORMAT_SUPPORT_MULTISAMPLE_LOAD |
                   D3D12DDI_FORMAT_SUPPORT_BLENDABLE |
                   D3D12DDI_FORMAT_SUPPORT_DISPLAY |
                   D3D12DDI_FORMAT_SUPPORT_TILED |
                   D3D12DDI_FORMAT_SUPPORT_UAV_READS |
                   D3D12DDI_FORMAT_SUPPORT_UAV_WRITES;
        if (IsLogicOpFormat(fmt)) sup |= D3D12DDI_FORMAT_SUPPORT_OUTPUT_MERGER_LOGIC_OP;
        if (fmt == DXGI_FORMAT_B8G8R8A8_UNORM || fmt == DXGI_FORMAT_R8G8B8A8_UNORM ||
            fmt == DXGI_FORMAT_B8G8R8X8_UNORM || fmt == DXGI_FORMAT_R10G10B10A2_UNORM) {
            sup |= D3D12DDI_FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT |
                   D3D12DDI_FORMAT_SUPPORT_VIDEO_PROCESSOR_OUTPUT;
        }
        *pSupport = sup;
        return;
    }
    if (IsMsaaDepthFormat(fmt)) {
        *pSupport = D3D12DDI_FORMAT_SUPPORT_SHADER_SAMPLE |
                    D3D12DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET |
                    D3D12DDI_FORMAT_SUPPORT_TILED;
        return;
    }
    if (fmt == DXGI_FORMAT_NV12 || fmt == DXGI_FORMAT_P010) {
        *pSupport = D3D12DDI_FORMAT_SUPPORT_SHADER_SAMPLE |
                    D3D12DDI_FORMAT_SUPPORT_DISPLAY |
                    D3D12DDI_FORMAT_SUPPORT_DECODER_OUTPUT |
                    D3D12DDI_FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT |
                    D3D12DDI_FORMAT_SUPPORT_VIDEO_PROCESSOR_OUTPUT;
        return;
    }
    if (IsBlockCompressedFormat(fmt)) {
        *pSupport = D3D12DDI_FORMAT_SUPPORT_SHADER_SAMPLE |
                    D3D12DDI_FORMAT_SUPPORT_SHADER_GATHER |
                    D3D12DDI_FORMAT_SUPPORT_TILED;
        return;
    }
    *pSupport = D3D12DDI_FORMAT_SUPPORT_BUFFER |
                D3D12DDI_FORMAT_SUPPORT_SHADER_SAMPLE;
}

VOID APIENTRY DdiCheckMultisampleQualityLevels(
    D3D12DDI_HDEVICE, DXGI_FORMAT fmt, UINT sampleCount, D3D12DDI_MULTISAMPLE_QUALITY_LEVEL_FLAGS, _Out_ UINT *pNum)
{
    if (!pNum) return;
    if (sampleCount == 1u) {
        *pNum = 1u;
    } else if ((sampleCount == 2u || sampleCount == 4u) && (IsMsaaColorFormat(fmt) || IsMsaaDepthFormat(fmt))) {
        *pNum = 1u;
    } else {
        *pNum = 0u;
    }
}

/* ---------- Descriptor Heaps & Views ---------- */

SIZE_T APIENTRY DdiCalcDescHeapSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 *) { return sizeof(GpuUmdDescriptorHeap); }
HRESULT APIENTRY DdiCreateDescHeap(D3D12DDI_HDEVICE hDev, CONST D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 *pArgs, D3D12DDI_HDESCRIPTORHEAP hHeap)
{
    auto *dh = static_cast<GpuUmdDescriptorHeap *>(hHeap.pDrvPrivate);
    memset(dh, 0, sizeof(*dh));
    dh->Device = static_cast<GpuUmdDevice *>(hDev.pDrvPrivate);
    dh->Type = pArgs ? pArgs->Type : D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    dh->NumDescriptors = (pArgs && pArgs->NumDescriptors > 0u) ? pArgs->NumDescriptors : 1u;
    dh->Storage = static_cast<BYTE *>(calloc(dh->NumDescriptors, kDescriptorSizeBytes));
    if (!dh->Storage) return E_OUTOFMEMORY;
    if (dh->Device) {
        AcquireSRWLockExclusive(&dh->Device->HeapLock);
        dh->ListNext = dh->Device->HeapHead;
        if (dh->Device->HeapHead) dh->Device->HeapHead->ListPrev = dh;
        dh->Device->HeapHead = dh;
        dh->InList = true;
        ReleaseSRWLockExclusive(&dh->Device->HeapLock);
    }
    return S_OK;
}
VOID APIENTRY DdiDestroyDescHeap(D3D12DDI_HDEVICE, D3D12DDI_HDESCRIPTORHEAP hHeap)
{
    auto *dh = static_cast<GpuUmdDescriptorHeap *>(hHeap.pDrvPrivate);
    if (!dh) return;
    if (dh->Device && dh->InList) {
        AcquireSRWLockExclusive(&dh->Device->HeapLock);
        if (dh->ListPrev) dh->ListPrev->ListNext = dh->ListNext;
        else if (dh->Device->HeapHead == dh) dh->Device->HeapHead = dh->ListNext;
        if (dh->ListNext) dh->ListNext->ListPrev = dh->ListPrev;
        dh->ListPrev = dh->ListNext = nullptr;
        dh->InList = false;
        ReleaseSRWLockExclusive(&dh->Device->HeapLock);
    }
    if (dh->Storage) {
        free(dh->Storage);
        dh->Storage = nullptr;
    }
}
UINT LookupHeapRemaining(GpuUmdDevice *dev, UINT64 tablePtr, UINT tableOffset)
{
    if (!dev || !tablePtr) return 1u;
    UINT rem = 1u;
    AcquireSRWLockShared(&dev->HeapLock);
    for (GpuUmdDescriptorHeap *h = dev->HeapHead; h; h = h->ListNext) {
        const uintptr_t base = reinterpret_cast<uintptr_t>(h->Storage);
        const uintptr_t end = base + static_cast<SIZE_T>(h->NumDescriptors) * kDescriptorSizeBytes;
        const uintptr_t p = static_cast<uintptr_t>(tablePtr);
        if (base && p >= base && p < end) {
            const UINT startIdx = static_cast<UINT>((p - base) / kDescriptorSizeBytes) + tableOffset;
            rem = (startIdx < h->NumDescriptors) ? (h->NumDescriptors - startIdx) : 0u;
            break;
        }
    }
    ReleaseSRWLockShared(&dev->HeapLock);
    return rem;
}
UINT APIENTRY DdiGetDescSize(D3D12DDI_HDEVICE, D3D12DDI_DESCRIPTOR_HEAP_TYPE) { return kDescriptorSizeBytes; }
D3D12DDI_CPU_DESCRIPTOR_HANDLE APIENTRY DdiGetCpuDescStart(D3D12DDI_HDEVICE, D3D12DDI_HDESCRIPTORHEAP hHeap)
{
    auto *dh = static_cast<GpuUmdDescriptorHeap *>(hHeap.pDrvPrivate);
    D3D12DDI_CPU_DESCRIPTOR_HANDLE h = {};
    h.ptr = reinterpret_cast<SIZE_T>(dh ? dh->Storage : nullptr);
    return h;
}
D3D12DDI_GPU_DESCRIPTOR_HANDLE APIENTRY DdiGetGpuDescStart(D3D12DDI_HDEVICE, D3D12DDI_HDESCRIPTORHEAP hHeap)
{
    auto *dh = static_cast<GpuUmdDescriptorHeap *>(hHeap.pDrvPrivate);
    D3D12DDI_GPU_DESCRIPTOR_HANDLE h = {};
    h.ptr = static_cast<UINT64>(reinterpret_cast<uintptr_t>(dh ? dh->Storage : nullptr));
    return h;
}
VOID APIENTRY DdiCreateSrv(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 *pDesc, D3D12DDI_CPU_DESCRIPTOR_HANDLE dst)
{
    if (!pDesc || !dst.ptr) return;
    auto *out = reinterpret_cast<GpuUmdDescriptor *>(dst.ptr);
    memset(out, 0, sizeof(*out));
    out->Kind = DescSrv;
    out->Res = static_cast<GpuUmdResource *>(pDesc->hDrvResource.pDrvPrivate);
    out->Format = pDesc->Format;
    out->Dim = static_cast<UINT32>(pDesc->ResourceDimension);
    out->Swizzle = pDesc->Shader4ComponentMapping;
    auto clampU16 = [](UINT v) -> UINT16 {
        return (v == 0xFFFFFFFFu || v >= 0xFFFFu) ? static_cast<UINT16>(0xFFFFu) : static_cast<UINT16>(v);
    };
    if (pDesc->ResourceDimension == D3D12DDI_RD_BUFFER) {
        UINT elemStride = pDesc->Buffer.StructureByteStride;
        if (!elemStride) {
            if (pDesc->Format != DXGI_FORMAT_UNKNOWN) {
                elemStride = BytesPerPixel(pDesc->Format);
                if (pDesc->Format != DXGI_FORMAT_R32_TYPELESS) out->Flags = 1u;
            } else {
                elemStride = 4u;
            }
        }
        out->ByteOffset = pDesc->Buffer.FirstElement * elemStride;
        out->ByteSize = static_cast<UINT64>(pDesc->Buffer.NumElements) * elemStride;
    } else if (pDesc->ResourceDimension == D3D12DDI_RD_TEXTURE1D) {
        out->MostDetailedMip = clampU16(pDesc->Tex1D.MostDetailedMip);
        out->MipLevels = clampU16(pDesc->Tex1D.MipLevels);
        out->FirstArraySlice = clampU16(pDesc->Tex1D.FirstArraySlice);
        out->ArraySize = clampU16(pDesc->Tex1D.ArraySize);
        out->MinLodClamp = pDesc->Tex1D.ResourceMinLODClamp;
    } else if (pDesc->ResourceDimension == D3D12DDI_RD_TEXTURE2D) {
        out->MostDetailedMip = clampU16(pDesc->Tex2D.MostDetailedMip);
        out->MipLevels = clampU16(pDesc->Tex2D.MipLevels);
        out->FirstArraySlice = clampU16(pDesc->Tex2D.FirstArraySlice);
        out->ArraySize = clampU16(pDesc->Tex2D.ArraySize);
        out->MinLodClamp = pDesc->Tex2D.ResourceMinLODClamp;
    } else if (pDesc->ResourceDimension == D3D12DDI_RD_TEXTURE3D) {
        out->MostDetailedMip = clampU16(pDesc->Tex3D.MostDetailedMip);
        out->MipLevels = clampU16(pDesc->Tex3D.MipLevels);
        out->MinLodClamp = pDesc->Tex3D.ResourceMinLODClamp;
    } else if (pDesc->ResourceDimension == D3D12DDI_RD_TEXTURECUBE) {
        out->MostDetailedMip = clampU16(pDesc->TexCube.MostDetailedMip);
        out->MipLevels = clampU16(pDesc->TexCube.MipLevels);
        out->FirstArraySlice = clampU16(pDesc->TexCube.First2DArrayFace);
        const UINT faces = pDesc->TexCube.NumCubes ? (pDesc->TexCube.NumCubes * 6u) : 6u;
        out->ArraySize = clampU16(faces);
        out->MinLodClamp = pDesc->TexCube.ResourceMinLODClamp;
    }
}
VOID APIENTRY DdiCreateCbv(D3D12DDI_HDEVICE, CONST D3D12DDI_CONSTANT_BUFFER_VIEW_DESC *pDesc, D3D12DDI_CPU_DESCRIPTOR_HANDLE dst)
{
    if (!pDesc || !dst.ptr) return;
    auto *out = reinterpret_cast<GpuUmdDescriptor *>(dst.ptr);
    memset(out, 0, sizeof(*out));
    out->Kind = DescCbv;
    out->GpuVa = pDesc->BufferLocation;
    out->ByteSize = pDesc->SizeInBytes;
}
VOID APIENTRY DdiCreateSampler(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_SAMPLER *pArgs, D3D12DDI_CPU_DESCRIPTOR_HANDLE dst)
{
    if (!dst.ptr) return;
    auto *out = reinterpret_cast<GpuUmdDescriptor *>(dst.ptr);
    memset(out, 0, sizeof(*out));
    out->Kind = DescSampler;
    if (pArgs && pArgs->pSamplerDesc) {
        const auto *sd = pArgs->pSamplerDesc;
        out->Samp.Filter = static_cast<UINT32>(sd->Filter);
        out->Samp.AddrU = static_cast<UINT8>(sd->AddressU);
        out->Samp.AddrV = static_cast<UINT8>(sd->AddressV);
        out->Samp.AddrW = static_cast<UINT8>(sd->AddressW);
        out->Samp.CmpFunc = static_cast<UINT8>(sd->ComparisonFunc);
        out->Samp.MaxAniso = sd->MaxAnisotropy;
        out->Samp.MipLodBias = sd->MipLODBias;
        out->Samp.MinLod = sd->MinLOD;
        out->Samp.MaxLod = sd->MaxLOD;
        for (int k = 0; k < 4; ++k) out->Samp.BorderColor[k] = sd->BorderColor[k];
    } else {
        out->Samp.Filter = 0x15u; /* MIN_MAG_MIP_LINEAR */
        out->Samp.AddrU = 3u;
        out->Samp.AddrV = 3u;
        out->Samp.AddrW = 3u;
        out->Samp.MaxLod = 3.402823466e+38f;
    }
}
VOID APIENTRY DdiCreateSampler0096(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_SAMPLER_0096 *pArgs, D3D12DDI_CPU_DESCRIPTOR_HANDLE dst)
{
    if (!dst.ptr) return;
    auto *out = reinterpret_cast<GpuUmdDescriptor *>(dst.ptr);
    memset(out, 0, sizeof(*out));
    out->Kind = DescSampler;
    if (pArgs && pArgs->pSamplerDesc) {
        const auto *sd = pArgs->pSamplerDesc;
        out->Samp.Filter = static_cast<UINT32>(sd->Filter);
        out->Samp.AddrU = static_cast<UINT8>(sd->AddressU);
        out->Samp.AddrV = static_cast<UINT8>(sd->AddressV);
        out->Samp.AddrW = static_cast<UINT8>(sd->AddressW);
        out->Samp.CmpFunc = static_cast<UINT8>(sd->ComparisonFunc);
        out->Samp.MaxAniso = sd->MaxAnisotropy;
        out->Samp.MipLodBias = sd->MipLODBias;
        out->Samp.MinLod = sd->MinLOD;
        out->Samp.MaxLod = sd->MaxLOD;
        for (int k = 0; k < 4; ++k) out->Samp.BorderColor[k] = sd->FloatBorderColor[k];
    } else {
        out->Samp.Filter = 0x15u; /* MIN_MAG_MIP_LINEAR */
        out->Samp.AddrU = 3u;
        out->Samp.AddrV = 3u;
        out->Samp.AddrW = 3u;
        out->Samp.MaxLod = 3.402823466e+38f;
    }
}
VOID APIENTRY DdiCreateUav(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 *pDesc, D3D12DDI_CPU_DESCRIPTOR_HANDLE dst)
{
    if (!pDesc || !dst.ptr) return;
    auto *out = reinterpret_cast<GpuUmdDescriptor *>(dst.ptr);
    memset(out, 0, sizeof(*out));
    out->Kind = DescUav;
    out->Res = static_cast<GpuUmdResource *>(pDesc->hDrvResource.pDrvPrivate);
    out->Format = (pDesc->Format != DXGI_FORMAT_UNKNOWN) ? pDesc->Format
                : (out->Res ? out->Res->Format : DXGI_FORMAT_UNKNOWN);
    out->Dim = static_cast<UINT32>(pDesc->ResourceDimension);
    if (pDesc->ResourceDimension == D3D12DDI_RD_BUFFER) {
        const bool isRaw = (pDesc->Buffer.Flags & D3D12DDI_BUFFER_UAV_FLAG_RAW) != 0;
        UINT elemStride = pDesc->Buffer.StructureByteStride;
        if (!elemStride) {
            if (!isRaw && pDesc->Format != DXGI_FORMAT_UNKNOWN) {
                elemStride = BytesPerPixel(pDesc->Format);
                if (pDesc->Format != DXGI_FORMAT_R32_TYPELESS) out->Flags = 1u;
            } else {
                elemStride = 4u;
            }
        }
        out->CounterRes = static_cast<GpuUmdResource *>(pDesc->Buffer.hDrvCounterResource.pDrvPrivate);
        out->CounterOffset = pDesc->Buffer.CounterOffsetInBytes;
        out->ByteOffset = pDesc->Buffer.FirstElement * elemStride;
        out->ByteSize = static_cast<UINT64>(pDesc->Buffer.NumElements) * elemStride;
    } else if (pDesc->ResourceDimension == D3D12DDI_RD_TEXTURE1D) {
        out->MostDetailedMip = static_cast<UINT16>(pDesc->Tex1D.MipSlice);
        out->FirstArraySlice = static_cast<UINT16>(pDesc->Tex1D.FirstArraySlice);
        out->ArraySize = (pDesc->Tex1D.ArraySize == 0xFFFFFFFFu || pDesc->Tex1D.ArraySize >= 0xFFFFu)
            ? static_cast<UINT16>(0xFFFFu) : static_cast<UINT16>(pDesc->Tex1D.ArraySize);
    } else if (pDesc->ResourceDimension == D3D12DDI_RD_TEXTURE2D) {
        out->MostDetailedMip = static_cast<UINT16>(pDesc->Tex2D.MipSlice);
        out->FirstArraySlice = static_cast<UINT16>(pDesc->Tex2D.FirstArraySlice);
        out->ArraySize = (pDesc->Tex2D.ArraySize == 0xFFFFFFFFu || pDesc->Tex2D.ArraySize >= 0xFFFFu)
            ? static_cast<UINT16>(0xFFFFu) : static_cast<UINT16>(pDesc->Tex2D.ArraySize);
    } else if (pDesc->ResourceDimension == D3D12DDI_RD_TEXTURE3D) {
        out->MostDetailedMip = static_cast<UINT16>(pDesc->Tex3D.MipSlice);
        out->FirstArraySlice = static_cast<UINT16>(pDesc->Tex3D.FirstW);
        out->ArraySize = (pDesc->Tex3D.WSize == 0xFFFFFFFFu || pDesc->Tex3D.WSize >= 0xFFFFu)
            ? static_cast<UINT16>(0xFFFFu) : static_cast<UINT16>(pDesc->Tex3D.WSize);
    }
}
VOID APIENTRY DdiCreateRtv(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002 *pDesc, D3D12DDI_CPU_DESCRIPTOR_HANDLE dst)
{
    if (!pDesc || !dst.ptr) return;
    auto *out = reinterpret_cast<GpuUmdDescriptor *>(dst.ptr);
    memset(out, 0, sizeof(*out));
    out->Kind = DescRtv;
    out->Res = static_cast<GpuUmdResource *>(pDesc->hDrvResource.pDrvPrivate);
    out->Format = pDesc->Format;
    out->Dim = static_cast<UINT32>(pDesc->ResourceDimension);
    if (pDesc->ResourceDimension == D3D12DDI_RD_TEXTURE1D) {
        out->MostDetailedMip = static_cast<UINT16>(pDesc->Tex1D.MipSlice);
        out->FirstArraySlice = static_cast<UINT16>(pDesc->Tex1D.FirstArraySlice);
        out->ArraySize = static_cast<UINT16>(pDesc->Tex1D.ArraySize);
    } else if (pDesc->ResourceDimension == D3D12DDI_RD_TEXTURE2D) {
        out->MostDetailedMip = static_cast<UINT16>(pDesc->Tex2D.MipSlice);
        out->FirstArraySlice = static_cast<UINT16>(pDesc->Tex2D.FirstArraySlice);
        out->ArraySize = static_cast<UINT16>(pDesc->Tex2D.ArraySize);
    } else if (pDesc->ResourceDimension == D3D12DDI_RD_TEXTURE3D) {
        out->MostDetailedMip = static_cast<UINT16>(pDesc->Tex3D.MipSlice);
        out->FirstArraySlice = static_cast<UINT16>(pDesc->Tex3D.FirstW);
        out->ArraySize = static_cast<UINT16>(pDesc->Tex3D.WSize);
    } else if (pDesc->ResourceDimension == D3D12DDI_RD_TEXTURECUBE) {
        out->MostDetailedMip = static_cast<UINT16>(pDesc->TexCube.MipSlice);
        out->FirstArraySlice = static_cast<UINT16>(pDesc->TexCube.FirstArraySlice);
        out->ArraySize = static_cast<UINT16>(pDesc->TexCube.ArraySize);
    }
}
VOID APIENTRY DdiCreateDsv(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_DEPTH_STENCIL_VIEW *pDesc, D3D12DDI_CPU_DESCRIPTOR_HANDLE dst)
{
    if (!pDesc || !dst.ptr) return;
    auto *out = reinterpret_cast<GpuUmdDescriptor *>(dst.ptr);
    memset(out, 0, sizeof(*out));
    out->Kind = DescDsv;
    out->Res = static_cast<GpuUmdResource *>(pDesc->hDrvResource.pDrvPrivate);
    out->Format = pDesc->Format;
    out->Dim = static_cast<UINT32>(pDesc->ResourceDimension);
    if (pDesc->ResourceDimension == D3D12DDI_RD_TEXTURE1D) {
        out->MostDetailedMip = static_cast<UINT16>(pDesc->Tex1D.MipSlice);
        out->FirstArraySlice = static_cast<UINT16>(pDesc->Tex1D.FirstArraySlice);
        out->ArraySize = static_cast<UINT16>(pDesc->Tex1D.ArraySize);
    } else if (pDesc->ResourceDimension == D3D12DDI_RD_TEXTURE2D) {
        out->MostDetailedMip = static_cast<UINT16>(pDesc->Tex2D.MipSlice);
        out->FirstArraySlice = static_cast<UINT16>(pDesc->Tex2D.FirstArraySlice);
        out->ArraySize = static_cast<UINT16>(pDesc->Tex2D.ArraySize);
    }
}
VOID APIENTRY DdiCopyDescriptors(
    D3D12DDI_HDEVICE, UINT numDstRanges, CONST D3D12DDI_CPU_DESCRIPTOR_HANDLE *pDstStarts, CONST UINT *pDstSizes,
    UINT numSrcRanges, CONST D3D12DDI_CPU_DESCRIPTOR_HANDLE *pSrcStarts, CONST UINT *pSrcSizes, D3D12DDI_DESCRIPTOR_HEAP_TYPE)
{
    UINT di = 0u, doff = 0u, si = 0u, soff = 0u;
    while (di < numDstRanges && si < numSrcRanges) {
        UINT drem = (pDstSizes ? pDstSizes[di] : 1u) - doff;
        UINT srem = (pSrcSizes ? pSrcSizes[si] : 1u) - soff;
        UINT cnt = (drem < srem) ? drem : srem;
        if (cnt > 0u && pDstStarts[di].ptr && pSrcStarts[si].ptr) {
            memcpy(reinterpret_cast<BYTE *>(pDstStarts[di].ptr) + static_cast<SIZE_T>(doff) * kDescriptorSizeBytes,
                   reinterpret_cast<const BYTE *>(pSrcStarts[si].ptr) + static_cast<SIZE_T>(soff) * kDescriptorSizeBytes,
                   static_cast<SIZE_T>(cnt) * kDescriptorSizeBytes);
        }
        doff += cnt; soff += cnt;
        if (doff >= (pDstSizes ? pDstSizes[di] : 1u)) { ++di; doff = 0u; }
        if (soff >= (pSrcSizes ? pSrcSizes[si] : 1u)) { ++si; soff = 0u; }
    }
}
VOID APIENTRY DdiCopyDescriptorsSimple(
    D3D12DDI_HDEVICE, UINT numDescriptors, D3D12DDI_CPU_DESCRIPTOR_HANDLE dstStart,
    D3D12DDI_CPU_DESCRIPTOR_HANDLE srcStart, D3D12DDI_DESCRIPTOR_HEAP_TYPE)
{
    if (numDescriptors > 0u && dstStart.ptr && srcStart.ptr) {
        memcpy(reinterpret_cast<void *>(dstStart.ptr), reinterpret_cast<const void *>(srcStart.ptr),
               static_cast<SIZE_T>(numDescriptors) * kDescriptorSizeBytes);
    }
}

/* ---------- Query Heaps, Command Signatures, Recorders & Scheduling Groups ---------- */

SIZE_T APIENTRY DdiCalcQueryHeapSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_QUERY_HEAP_0001 *)
{
    return sizeof(GpuUmdQueryHeap);
}

HRESULT APIENTRY DdiCreateQueryHeap(
    D3D12DDI_HDEVICE hDev, CONST D3D12DDIARG_CREATE_QUERY_HEAP_0001 *pArgs, D3D12DDI_HQUERYHEAP hQh)
{
    auto *dev = static_cast<GpuUmdDevice *>(hDev.pDrvPrivate);
    auto *qh = static_cast<GpuUmdQueryHeap *>(hQh.pDrvPrivate);
    if (!dev || !pArgs || !qh) return E_INVALIDARG;
    memset(qh, 0, sizeof(*qh));
    qh->Device = dev;
    qh->Type = pArgs->Type;
    qh->Count = pArgs->Count;
    if (qh->Count > 0u) {
        if (qh->Type == D3D12DDI_QUERY_HEAP_TYPE_PIPELINE_STATISTICS) {
            qh->PipeStats = static_cast<D3D12DDI_QUERY_DATA_PIPELINE_STATISTICS *>(
                HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*qh->PipeStats) * qh->Count));
            if (!qh->PipeStats) return E_OUTOFMEMORY;
        } else {
            qh->Values = static_cast<UINT64 *>(
                HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(UINT64) * qh->Count));
            if (!qh->Values) return E_OUTOFMEMORY;
            if (qh->Type == D3D12DDI_QUERY_HEAP_TYPE_OCCLUSION || qh->Type == D3D12DDI_QUERY_HEAP_TYPE_SO_STATISTICS) {
                qh->Queries = static_cast<void **>(HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(void *) * qh->Count));
                if (!qh->Queries) return E_OUTOFMEMORY;
            }
        }
    }
    return S_OK;
}

VOID APIENTRY DdiDestroyQueryHeap(D3D12DDI_HDEVICE, D3D12DDI_HQUERYHEAP hQh)
{
    auto *qh = static_cast<GpuUmdQueryHeap *>(hQh.pDrvPrivate);
    if (!qh) return;
    if (qh->Queries) {
        for (UINT i = 0u; i < qh->Count; ++i) {
            if (qh->Queries[i]) qh->Device->PvrBridge.QueryDestroy(qh->Device->PvrCtx, qh->Queries[i]);
        }
        HeapFree(GetProcessHeap(), 0, qh->Queries);
    }
    if (qh->Values) HeapFree(GetProcessHeap(), 0, qh->Values);
    if (qh->PipeStats) HeapFree(GetProcessHeap(), 0, qh->PipeStats);
    memset(qh, 0, sizeof(*qh));
}

SIZE_T APIENTRY DdiCalcCmdSigSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 *)
{
    return sizeof(GpuUmdCommandSignature);
}

HRESULT APIENTRY DdiCreateCmdSig(
    D3D12DDI_HDEVICE hDev, CONST D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 *pArgs, D3D12DDI_HCOMMANDSIGNATURE hSig)
{
    auto *dev = static_cast<GpuUmdDevice *>(hDev.pDrvPrivate);
    auto *sig = static_cast<GpuUmdCommandSignature *>(hSig.pDrvPrivate);
    if (!dev || !pArgs || !sig) return E_INVALIDARG;
    memset(sig, 0, sizeof(*sig));
    sig->Device = dev;
    sig->ByteStride = pArgs->ByteStride;
    sig->NumArgs = (pArgs->NumArgumentDescs <= kMaxCmdSigArgs) ? pArgs->NumArgumentDescs : kMaxCmdSigArgs;
    if (sig->NumArgs > 0u && pArgs->pArgumentDescs) {
        memcpy(sig->Args, pArgs->pArgumentDescs, sizeof(sig->Args[0]) * sig->NumArgs);
    }
    return S_OK;
}

VOID APIENTRY DdiDestroyCmdSig(D3D12DDI_HDEVICE, D3D12DDI_HCOMMANDSIGNATURE hSig)
{
    auto *sig = static_cast<GpuUmdCommandSignature *>(hSig.pDrvPrivate);
    if (sig) memset(sig, 0, sizeof(*sig));
}

VOID APIENTRY DdiGetDebugAllocInfo(D3D12DDI_HDEVICE, D3D12DDI_HANDLE_AND_TYPE, _Inout_ UINT *pNum,
    _Out_writes_opt_(*pNum) D3D12DDI_DEBUG_VIRTUAL_ADDRESS_ALLOCATION_INFO_0012 *, _Inout_ UINT *pNum2,
    _Out_writes_opt_(*pNum2) D3D12DDI_DEBUG_KMT_ALLOCATION_INFO_0014 *)
{
    if (pNum) *pNum = 0u;
    if (pNum2) *pNum2 = 0u;
}
SIZE_T APIENTRY DdiCalcCmdRecSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 *) { return sizeof(GpuUmdDummyObj); }
HRESULT APIENTRY DdiCreateCmdRec(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 *, D3D12DDI_HCOMMANDRECORDER_0040) { return S_OK; }
VOID APIENTRY DdiDestroyCmdRec(D3D12DDI_HDEVICE, D3D12DDI_HCOMMANDRECORDER_0040) {}
VOID APIENTRY DdiCmdRecSetPool(D3D12DDI_HDEVICE, D3D12DDI_HCOMMANDRECORDER_0040, D3D12DDI_HCOMMANDPOOL_0040) {}
SIZE_T APIENTRY DdiCalcSchedGroupSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATESCHEDULINGGROUP_0050 *) { return sizeof(GpuUmdDummyObj); }
HRESULT APIENTRY DdiCreateSchedGroup(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATESCHEDULINGGROUP_0050 *, D3D12DDI_HSCHEDULINGGROUP_0050, D3D12DDI_HRTSCHEDULINGGROUP_0050) { return S_OK; }
VOID APIENTRY DdiDestroySchedGroup(D3D12DDI_HDEVICE, D3D12DDI_HSCHEDULINGGROUP_0050) {}

} // namespace sunxi_d3d12
