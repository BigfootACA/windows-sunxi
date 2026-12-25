/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * d3d12_vidmm.cpp - WDDM 2.x VidMm paging, GPUVA mapping, PowerVR bridge loader,
 * subresource layout calculations, and Tier 2 tiled/reserved resource helpers.
 */
#include "d3d12_internal.h"

namespace sunxi_d3d12 {

static volatile LONG g_ShareSeq = 0;

bool LoadPvrBridge(PvrD12Bridge &b)
{
    memset(&b, 0, sizeof(b));
    HMODULE selfMod = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&LoadPvrBridge), &selfMod)) {
        return false;
    }
    wchar_t path[MAX_PATH] = {};
    DWORD len = GetModuleFileNameW(selfMod, path, _countof(path));
    if (!len || len >= _countof(path)) return false;
    wchar_t *slash = wcsrchr(path, L'\\');
    if (!slash) return false;
#if defined(_M_IX86) || defined(__i386__)
    static const wchar_t kUmdDllName[] = L"sunxi_gpu_umd_x86.dll";
#else
    static const wchar_t kUmdDllName[] = L"sunxi_gpu_umd.dll";
#endif
    wcscpy_s(slash + 1, _countof(path) - static_cast<size_t>((slash + 1) - path), kUmdDllName);
    HMODULE mod = LoadLibraryW(path);
    if (!mod) {
        TraceFmt(L"sunxi_gpu_d3d12: LoadLibrary(%ls) failed err=%lu", path, GetLastError());
        return false;
    }
    b.Module = mod;
    bool complete = true;
#define LOAD(member, name) do { \
        b.member = reinterpret_cast<PFN_##name>(reinterpret_cast<void *>(GetProcAddress(mod, #name))); \
        complete = complete && b.member; \
    } while (0)
    LOAD(CreateContext, SunxiPvrD12CreateContext);
    LOAD(DestroyContext, SunxiPvrD12DestroyContext);
    LOAD(CompileShader, SunxiD12CompileShader);
    LOAD(DestroyShader, SunxiPvrD12DestroyShader);
    LOAD(ShaderUsed, SunxiD12ShaderUsed);
    LOAD(VertexStreamOut, SunxiD12VertexStreamOut);
    LOAD(Dispatch, SunxiD12Dispatch);
    LOAD(Draw, SunxiD12Draw);
    LOAD(ClearRtv, SunxiD12ClearRtv);
    LOAD(ClearDsv, SunxiD12ClearDsv);
    LOAD(ClearUav, SunxiD12ClearUav);
    LOAD(CopyBuffer, SunxiD12CopyBuffer);
    LOAD(CopyTexture, SunxiD12CopyTexture);
    LOAD(Resolve, SunxiD12Resolve);
    LOAD(QueryCreate, SunxiD12QueryCreate);
    LOAD(QueryDestroy, SunxiD12QueryDestroy);
    LOAD(QueryBegin, SunxiD12QueryBegin);
    LOAD(QueryEnd, SunxiD12QueryEnd);
    LOAD(QueryResult, SunxiD12QueryResult);
    LOAD(Barrier, SunxiD12Barrier);
    LOAD(EndExecute, SunxiD12EndExecute);
    LOAD(SyncCpu, SunxiPvrD12SyncCpu);
    LOAD(Evict, SunxiD12Evict);
    LOAD(InvalidateTex, SunxiPvrD12InvalidateTex);
    LOAD(ShareExport, SunxiPvrD12ShareExport);
    LOAD(ShareImport, SunxiPvrD12ShareImport);
    LOAD(Present, SunxiPvrD12Present);
    LOAD(CacheControl, SunxiPvrD12CacheControl);
    LOAD(CacheStats, SunxiPvrD12CacheStats);
    LOAD(VideoDecodeCreate, SunxiPvrD12VideoDecodeCreate);
    LOAD(VideoDecodeDestroy, SunxiPvrD12VideoDecodeDestroy);
    LOAD(VideoDecodeFrame, SunxiPvrD12VideoDecodeFrame);
#undef LOAD
    if (!complete) {
        TraceFmt(L"sunxi_gpu_d3d12: %ls is not of the same version", kUmdDllName);
        FreeLibrary(mod);
        memset(&b, 0, sizeof(b));
        return false;
    }
    TraceFmt(L"sunxi_gpu_d3d12: loaded PowerVR bridge from %ls", path);
    return true;
}

UINT BytesPerPixel(DXGI_FORMAT fmt)
{
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
        return 16u;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
        return 8u;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
        return 2u;
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
    case DXGI_FORMAT_A8_UNORM:
        return 1u;
    default:
        return 4u;
    }
}

D3DDDIFORMAT ToD3dDdiFormat(DXGI_FORMAT fmt)
{
    switch (fmt) {
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return D3DDDIFMT_A8R8G8B8;
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return D3DDDIFMT_X8R8G8B8;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return D3DDDIFMT_A8B8G8R8;
    default:
        return D3DDDIFMT_A8B8G8R8;
    }
}

bool IsBlockCompressedFormat(DXGI_FORMAT fmt)
{
    switch (fmt) {
    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_TYPELESS:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        return true;
    default:
        return false;
    }
}

UINT BlockBytes(DXGI_FORMAT fmt)
{
    switch (fmt) {
    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
        return 8u;
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_TYPELESS:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        return 16u;
    default:
        return BytesPerPixel(fmt);
    }
}

GpuSubresLayout CalcSubresLayoutRaw(
    UINT w0, UINT h0, UINT depthOrArr, UINT mipLevels, bool is3d, UINT bpp,
    UINT targetMip, UINT targetSlice, UINT64 *outTotalBytes,
    DXGI_FORMAT fmt)
{
    w0 = w0 ? w0 : 1u;
    h0 = h0 ? h0 : 1u;
    const bool isBc = (fmt != DXGI_FORMAT_UNKNOWN) && IsBlockCompressedFormat(fmt);
    const UINT bpb = isBc ? BlockBytes(fmt) : (bpp ? bpp : 4u);
    const UINT mips = mipLevels ? mipLevels : 1u;
    const UINT arr = is3d ? 1u : (depthOrArr ? depthOrArr : 1u);
    const UINT d0 = is3d ? (depthOrArr ? depthOrArr : 1u) : 1u;
    if (targetMip >= mips) targetMip = mips - 1u;
    if (targetSlice >= arr) targetSlice = arr - 1u;

    GpuSubresLayout found = {};
    UINT64 off = 0ULL;
    for (UINT s = 0u; s < arr; ++s) {
        for (UINT m = 0u; m < mips; ++m) {
            const UINT mw = (w0 >> m) ? (w0 >> m) : 1u;
            const UINT mh = (h0 >> m) ? (h0 >> m) : 1u;
            const UINT md = is3d ? ((d0 >> m) ? (d0 >> m) : 1u) : 1u;
            const UINT nbw = isBc ? ((mw + 3u) / 4u) : mw;
            const UINT nbh = isBc ? ((mh + 3u) / 4u) : mh;
            const UINT rp = (nbw * bpb + 255u) & ~255u;
            const UINT64 sp = static_cast<UINT64>(rp) * nbh;
            if (s == targetSlice && m == targetMip) {
                found = { off, rp, sp, mw, mh, md };
                if (!outTotalBytes) return found;
            }
            off += sp * md;
        }
    }
    if (outTotalBytes) *outTotalBytes = off;
    return found;
}

GpuSubresLayout CalcResourceSubresLayout(const GpuUmdResource *r, UINT subresIdx)
{
    if (!r) return { 0ULL, 256u, 256ULL, 1u, 1u, 1u };
    if (r->Format == DXGI_FORMAT_NV12 || r->Format == DXGI_FORMAT_P010) {
        const UINT w = r->Width ? r->Width : 16u;
        const UINT h = r->Height ? r->Height : 16u;
        const UINT mips = r->MipLevels ? r->MipLevels : 1u;
        const UINT arr = r->DepthOrArraySize ? r->DepthOrArraySize : 1u;
        const UINT bpc = (r->Format == DXGI_FORMAT_P010) ? 2u : 1u;
        const UINT rp = (w * bpc + 255u) & ~255u;
        const UINT64 yBytes = static_cast<UINT64>(rp) * h;
        const UINT64 uvBytes = static_cast<UINT64>(rp) * ((h + 1u) / 2u);
        const UINT plane = subresIdx / (mips * arr);
        const UINT slice = (subresIdx / mips) % arr;
        const UINT64 sliceBase = static_cast<UINT64>(slice) * (yBytes + uvBytes);
        if (plane == 0u) {
            return { sliceBase, rp, yBytes, w, h, 1u };
        }
        return { sliceBase + yBytes, rp, uvBytes, (w + 1u) / 2u, (h + 1u) / 2u, 1u };
    }
    const bool is3d = (r->Type == D3D12DDI_RT_TEXTURE3D);
    const UINT mips = r->MipLevels ? r->MipLevels : 1u;
    const UINT mip = subresIdx % mips;
    const UINT slice = is3d ? 0u : (subresIdx / mips);
    const UINT h0 = (r->Type == D3D12DDI_RT_TEXTURE1D) ? 1u : (r->Height ? r->Height : 1u);
    return CalcSubresLayoutRaw(r->Width, h0,
                               r->DepthOrArraySize ? r->DepthOrArraySize : 1u,
                               mips, is3d, r->Bpp ? r->Bpp : 4u, mip, slice, nullptr, r->Format);
}

/* ---------- VidMm Helpers ---------- */

HRESULT WaitSyncFromCpu(GpuUmdDevice *dev, D3DKMT_HANDLE fence, UINT64 value)
{
    D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU wait = {};
    wait.ObjectCount = 1u;
    wait.ObjectHandleArray = &fence;
    wait.FenceValueArray = &value;
    return dev->KTCallbacks.pfnWaitForSynchronizationObjectFromCpuCb(dev->hRTDevice.handle, &wait);
}

HRESULT MakeResidentSync(GpuUmdDevice *dev, const D3DKMT_HANDLE *handles, UINT count,
                         D3DDDI_MAKERESIDENT_FLAGS flags)
{
    D3DDDI_MAKERESIDENT req = {};
    req.hPagingQueue = dev->Paging.hPagingQueue;
    req.NumAllocations = count;
    req.AllocationList = handles;
    req.Flags = flags;
    HRESULT hr = dev->KTCallbacks.pfnMakeResidentCb(dev->hRTDevice.handle, &req);
    if (hr == E_PENDING) {
        hr = WaitSyncFromCpu(dev, dev->Paging.hSyncObject, req.PagingFenceValue);
    }
    return hr;
}

void RegisterVidMmResource(GpuUmdDevice *dev, GpuUmdResource *r)
{
    if (!dev || !r || r->InResList || !r->GpuVa || !r->CpuBase) return;
    AcquireSRWLockExclusive(&dev->ResLock);
    r->ListPrev = nullptr;
    r->ListNext = dev->ResHead;
    if (dev->ResHead) dev->ResHead->ListPrev = r;
    dev->ResHead = r;
    r->InResList = true;
    ReleaseSRWLockExclusive(&dev->ResLock);
}

void UnregisterVidMmResource(GpuUmdDevice *dev, GpuUmdResource *r)
{
    if (!dev || !r || !r->InResList) return;
    AcquireSRWLockExclusive(&dev->ResLock);
    if (r->ListPrev) r->ListPrev->ListNext = r->ListNext;
    else if (dev->ResHead == r) dev->ResHead = r->ListNext;
    if (r->ListNext) r->ListNext->ListPrev = r->ListPrev;
    r->ListPrev = nullptr;
    r->ListNext = nullptr;
    r->InResList = false;
    ReleaseSRWLockExclusive(&dev->ResLock);
}

/* The resource at a GPU address: the smallest that contains it, a buffer rather than its heap. */
static bool FindGpuVa(GpuUmdDevice *dev, D3D12DDI_GPU_VIRTUAL_ADDRESS va, GpuUmdResource *out, UINT64 *offset)
{
    if (!dev || !va) return false;
    const GpuUmdResource *best = nullptr;
    AcquireSRWLockShared(&dev->ResLock);
    for (const GpuUmdResource *r = dev->ResHead; r; r = r->ListNext) {
        const UINT64 bytes = r->LogicalBytes ? r->LogicalBytes : r->AllocBytes;
        if (r->CpuBase && va >= r->GpuVa && va < r->GpuVa + bytes &&
            (!best || bytes < (best->LogicalBytes ? best->LogicalBytes : best->AllocBytes))) best = r;
    }
    if (best) {
        *out = *best;
        *offset = va - best->GpuVa;
    }
    ReleaseSRWLockShared(&dev->ResLock);
    return best != nullptr;
}

bool ResolveGpuVa(GpuUmdDevice *dev, D3D12DDI_GPU_VIRTUAL_ADDRESS va,
                  void **outCpu, UINT64 *outAvailBytes)
{
    GpuUmdResource r;
    UINT64 off = 0u;
    if (!FindGpuVa(dev, va, &r, &off)) return false;
    if (outCpu) *outCpu = static_cast<BYTE *>(r.CpuBase) + off;
    if (outAvailBytes) *outAvailBytes = (r.LogicalBytes ? r.LogicalBytes : r.AllocBytes) - off;
    return true;
}

/* ---------- Memory as the bridge wants it ---------- */

UINT32 MemoryKind(const GpuUmdResource *r)
{
    return r->IsUploadHeap ? SUNXI_D12_MEM_UPLOAD : r->IsReadbackHeap ? SUNXI_D12_MEM_READBACK : SUNXI_D12_MEM_DEFAULT;
}

/* bytes from offset on in a buffer; cut at its end */
SunxiD12BufView BufferRange(const GpuUmdResource *r, UINT64 offset, UINT64 bytes)
{
    SunxiD12BufView v = {};
    if (!r || !r->CpuBase || !r->HeapBase) return v;
    const UINT64 total = r->LogicalBytes ? r->LogicalBytes : r->AllocBytes;
    if (offset >= total) return v;
    v.base = r->HeapBase;
    v.base_bytes = r->HeapBytes;
    v.offset = static_cast<UINT64>(static_cast<BYTE *>(r->CpuBase) - r->HeapBase) + offset;
    v.bytes = (bytes < total - offset) ? bytes : (total - offset);
    v.kind = MemoryKind(r);
    return v;
}

SunxiD12BufView BufferAt(GpuUmdDevice *dev, D3D12DDI_GPU_VIRTUAL_ADDRESS va, UINT64 bytes)
{
    GpuUmdResource r;
    UINT64 off = 0u;
    return FindGpuVa(dev, va, &r, &off) ? BufferRange(&r, off, bytes) : SunxiD12BufView{};
}

SunxiD12Tex TextureOf(const GpuUmdResource *r)
{
    SunxiD12Tex t = {};
    if (!r || !r->CpuBase || r->Type == D3D12DDI_RT_BUFFER) return t;
    t.key = r->CpuBase;
    t.type = (r->Type == D3D12DDI_RT_TEXTURE1D) ? 1u : (r->Type == D3D12DDI_RT_TEXTURE3D) ? 3u : 2u;
    t.width = r->Width ? r->Width : 1u;
    t.height = (t.type == 1u || !r->Height) ? 1u : r->Height;
    t.depth_or_array = r->DepthOrArraySize ? r->DepthOrArraySize : 1u;
    t.mips = r->MipLevels ? r->MipLevels : 1u;
    t.samples = r->SampleCount > 1u ? r->SampleCount : 1u;
    t.dxgi_format = static_cast<UINT32>(r->Format);
    t.flags = r->TexFlags;
    t.row_pitch = r->RowPitch;
    t.alloc_bytes = r->AllocBytes;
    return t;
}

void FreeVidMmResource(GpuUmdResource *r)
{
    if (!r || !r->Device) return;
    GpuUmdDevice *dev = r->Device;
    if (r->CpuBase && dev->PvrCtx) {
        dev->PvrBridge.Evict(dev->PvrCtx, r->CpuBase, r->AllocBytes, nullptr);
    }
    if (!r->KmtAlloc) {
        if (r->OpenedShadowCpu && r->CpuBase) {
            VirtualFree(r->CpuBase, 0, MEM_RELEASE);
        }
        memset(r, 0, sizeof(*r));
        return;
    }
    UnregisterVidMmResource(dev, r);
    const auto &cb = dev->KTCallbacks;
    if (r->CpuBase) {
        if (r->OpenedShadowCpu) {
            VirtualFree(r->CpuBase, 0, MEM_RELEASE);
        } else if (!r->IsOpened || r->OpenedLocked) {
            D3DDDICB_UNLOCK2 u = {};
            u.hAllocation = r->KmtAlloc;
            cb.pfnUnlock2Cb(dev->hRTDevice.handle, &u);
        }
    }
    if (r->GpuVa) {
        D3DDDICB_FREEGPUVIRTUALADDRESS f = {};
        f.BaseAddress = r->GpuVa;
        f.Size = r->AllocBytes;
        cb.pfnFreeGpuVirtualAddressCb(dev->hRTDevice.handle, &f);
    }
    if (!r->IsOpened) {
        D3D12DDICB_DEALLOCATE_0022 dealloc = {};
        dealloc.NumAllocations = 1u;
        dealloc.HandleList = &r->KmtAlloc;
        dev->UMCallbacks.pfnDeallocateCb(dev->hRTDevice, &dealloc);
    }
    memset(r, 0, sizeof(*r));
}

HRESULT AllocVidMmResource(GpuUmdDevice *dev, UINT64 bytes, UINT width, UINT height,
                           UINT pitch, DXGI_FORMAT fmt, D3D12DDI_RESOURCE_TYPE type,
                           HANDLE hRtResource, UINT32 heapFlags,
                           GpuUmdResource *out)
{
    if (!dev || !bytes || !out) return E_INVALIDARG;
    const UINT64 allocBytes = (bytes + kGpuPageBytes - 1ULL) & ~(kGpuPageBytes - 1ULL);
    const bool isPrimary = (heapFlags & D3D12DDI_HEAP_FLAG_PRIMARY) != 0u;
    const UINT bpp = BytesPerPixel(fmt);
    const UINT w = width ? width : static_cast<UINT>(MinSize(static_cast<size_t>(allocBytes), 4096u));
    const UINT sharePitch = (type == D3D12DDI_RT_TEXTURE2D && width)
        ? ((width * bpp + 63u) & ~63u)
        : (pitch ? pitch : w * 4u);

    SUNXI_WDDM_ALLOC_PRIV priv = {};
    priv.magic = SUNXI_WDDM_ALLOC_MAGIC;
    priv.width = w;
    priv.height = height ? height : 1u;
    priv.pitch = sharePitch;
    priv.dxgi_format = static_cast<uint32_t>(fmt);
    priv.d3dddi_format = static_cast<uint32_t>(ToD3dDdiFormat(fmt));
    priv.size_bytes = allocBytes;
    priv.mip_levels = 1u;
    priv.array_size = 1u;
    if (isPrimary) {
        priv.flags |= SUNXI_WDDM_ALLOC_PRIMARY | SUNXI_WDDM_ALLOC_PRESENTABLE;
    }
    if (hRtResource) {
        priv.flags |= SUNXI_WDDM_ALLOC_SHARED | SUNXI_WDDM_ALLOC_PRESENTABLE;
        const LONG seq = InterlockedIncrement(&g_ShareSeq);
        priv.share_token = (static_cast<UINT64>(GetCurrentProcessId()) << 32) | static_cast<UINT32>(seq);
    }

    D3D12DDI_ALLOCATION_INFO_0022 info = {};
    info.pPrivateDriverData = &priv;
    info.PrivateDriverDataSize = sizeof(priv);
    if (isPrimary) {
        info.Flags = D3D12DDI_ALLOCATION_INFO_FLAGS_0022_PRIMARY;
    }

    D3D12DDICB_ALLOCATE_0022 alloc = {};
    alloc.hResource = hRtResource;
    alloc.pAllocationInfo = &info;
    alloc.NumAllocations = 1u;
    HRESULT hr = dev->UMCallbacks.pfnAllocateCb(dev->hRTDevice, &alloc);
    if (FAILED(hr)) {
        TraceFmt(L"sunxi_gpu_d3d12: pfnAllocateCb failed hr=0x%08lx bytes=%llu hRt=%p flags=0x%x",
                 hr, allocBytes, hRtResource, heapFlags);
        return hr;
    }

    memset(out, 0, sizeof(*out));
    out->Device = dev;
    out->AllocBytes = allocBytes;
    out->LogicalBytes = bytes;
    out->KmtAlloc = info.hAllocation;
    out->Type = type;
    out->Format = fmt;
    out->Width = width;
    out->Height = height;
    out->DepthOrArraySize = 1u;
    out->MipLevels = 1u;
    out->RowPitch = pitch;
    out->SharePitch = sharePitch;
    out->Bpp = bpp;
    out->ShareToken = priv.share_token;
    out->IsPresentable = (hRtResource != nullptr);

    D3DDDI_MAPGPUVIRTUALADDRESS map = {};
    map.hPagingQueue = dev->Paging.hPagingQueue;
    map.hAllocation = info.hAllocation;
    map.SizeInPages = allocBytes >> 12;
    map.MinimumAddress = kMinGpuVa;
    map.MaximumAddress = kMaxGpuVa;
    map.Protection.Write = 1u;
    hr = dev->KTCallbacks.pfnMapGpuVirtualAddressCb(dev->hRTDevice.handle, &map);
    if (SUCCEEDED(hr) || hr == E_PENDING) {
        out->GpuVa = map.VirtualAddress;
        if (hr == E_PENDING) {
            hr = WaitSyncFromCpu(dev, dev->Paging.hSyncObject, map.PagingFenceValue);
        }
        if (SUCCEEDED(hr) && !out->GpuVa) hr = E_FAIL;
    }
    if (SUCCEEDED(hr)) {
        hr = MakeResidentSync(dev, &out->KmtAlloc, 1u, {});
    }
    if (SUCCEEDED(hr)) {
        D3DDDICB_LOCK2 lock = {};
        lock.hAllocation = info.hAllocation;
        hr = dev->KTCallbacks.pfnLock2Cb(dev->hRTDevice.handle, &lock);
        if (SUCCEEDED(hr)) {
            out->CpuBase = lock.pData;
            if (!out->CpuBase) hr = E_FAIL;
        }
    }
    if (FAILED(hr)) {
        FreeVidMmResource(out);
    } else {
        RegisterVidMmResource(dev, out);
    }
    return hr;
}

HRESULT SubmitVirtualMarker(GpuUmdCommandQueue *q, UINT opCount)
{
    if (!q || !q->Device || !q->KmtContext || !q->CmdBuf.CpuBase || !q->CmdBuf.GpuVa) {
        return E_FAIL;
    }
    auto *marker = static_cast<SunxiD3d12DmaMarker *>(q->CmdBuf.CpuBase);
    marker->magic = 0x32315853u; /* 'SX12' */
    marker->op_count = opCount;
    marker->seq = q->FenceValue + 1ULL;
    MemoryBarrier();

    D3DDDICB_SUBMITCOMMAND sub = {};
    sub.Commands = q->CmdBuf.GpuVa;
    sub.CommandLength = sizeof(SunxiD3d12DmaMarker);
    sub.BroadcastContextCount = 1u;
    sub.BroadcastContext[0] = q->KmtContext;
    HRESULT hr = q->Device->KTCallbacks.pfnSubmitCommandCb(q->Device->hRTDevice.handle, &sub);
    if (FAILED(hr)) return hr;

    D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU sig = {};
    sig.hContext = q->KmtContext;
    sig.ObjectCount = 1u;
    sig.ObjectHandleArray = &q->Fence;
    ++q->FenceValue;
    sig.MonitoredFenceValueArray = &q->FenceValue;
    hr = q->Device->KTCallbacks.pfnSignalSynchronizationObjectFromGpuCb(q->Device->hRTDevice.handle, &sig);
    if (SUCCEEDED(hr)) {
        hr = WaitSyncFromCpu(q->Device, q->Fence, q->FenceValue);
    }
    return hr;
}

void ReleaseQueue(GpuUmdCommandQueue *q)
{
    if (!q || !q->Device) return;
    GpuUmdDevice *dev = q->Device;
    DestroyQueueWorker(q);
    if (q->KmtContext) {
        D3DDDICB_DESTROYCONTEXT d = {};
        d.hContext = q->KmtContext;
        dev->UMCallbacks.pfnDestroyContextCb(q->RuntimeQueue, &d);
    }
    if (q->Fence) {
        D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT d = {};
        d.hSyncObject = q->Fence;
        dev->KTCallbacks.pfnDestroySynchronizationObjectCb(dev->hRTDevice.handle, &d);
    }
    FreeVidMmResource(&q->CmdBuf);
    memset(q, 0, sizeof(*q));
}

/* ---------- Tiled / Reserved Resources (Tier 2) Helpers ---------- */

static void CalcStandardTileShape(
    D3D12DDI_RESOURCE_TYPE type, DXGI_FORMAT fmt, UINT sampleCount,
    UINT &outTw, UINT &outTh, UINT &outTd)
{
    outTd = 1u;
    if (type == D3D12DDI_RT_BUFFER) {
        outTw = static_cast<UINT>(kTileBytes);
        outTh = 1u;
        return;
    }
    if (IsBlockCompressedFormat(fmt)) {
        const UINT bpb = BlockBytes(fmt);
        outTw = (bpb <= 8u) ? 512u : 256u;
        outTh = 256u;
        return;
    }
    const UINT bpp = BytesPerPixel(fmt) ? BytesPerPixel(fmt) : 4u;
    if (type == D3D12DDI_RT_TEXTURE1D) {
        outTw = static_cast<UINT>(kTileBytes / bpp);
        if (!outTw) outTw = 1u;
        outTh = 1u;
        return;
    }
    if (type == D3D12DDI_RT_TEXTURE3D) {
        if (bpp <= 1u) { outTw = 64u; outTh = 32u; outTd = 32u; }
        else if (bpp == 2u) { outTw = 32u; outTh = 32u; outTd = 32u; }
        else if (bpp == 4u) { outTw = 32u; outTh = 32u; outTd = 16u; }
        else if (bpp == 8u) { outTw = 32u; outTh = 16u; outTd = 16u; }
        else { outTw = 16u; outTh = 16u; outTd = 16u; }
        return;
    }
    /* Texture2D standard 64 KiB tile shape per D3D12 spec */
    if (bpp <= 1u) { outTw = 256u; outTh = 256u; }
    else if (bpp == 2u) { outTw = 256u; outTh = 128u; }
    else if (bpp == 4u) { outTw = 128u; outTh = 128u; }
    else if (bpp == 8u) { outTw = 128u; outTh = 64u; }
    else { outTw = 64u; outTh = 64u; }
    if (sampleCount == 2u) {
        if (outTw > 1u) outTw >>= 1;
    } else if (sampleCount >= 4u) {
        if (outTw > 1u) outTw >>= 1;
        if (outTh > 1u) outTh >>= 1;
    }
}

GpuTileMeta CalcResourceTileMetaRaw(
    D3D12DDI_RESOURCE_TYPE type, DXGI_FORMAT fmt, UINT64 width, UINT height,
    UINT depthOrArr, UINT mipLevels, UINT sampleCount)
{
    GpuTileMeta m = {};
    CalcStandardTileShape(type, fmt, sampleCount ? sampleCount : 1u, m.TileWidth, m.TileHeight, m.TileDepth);
    if (type == D3D12DDI_RT_BUFFER) {
        const UINT64 bytes = width ? width : kTileBytes;
        const UINT tiles = static_cast<UINT>((bytes + kTileBytes - 1ULL) / kTileBytes);
        m.NumStandardMips = 1u;
        m.NumPackedMips = 0u;
        m.NumTilesForPackedMips = 0u;
        m.TilesPerSlice = tiles ? tiles : 1u;
        m.TotalTiles = m.TilesPerSlice;
        return m;
    }
    const UINT w0 = width ? static_cast<UINT>(width) : 1u;
    const UINT h0 = (type == D3D12DDI_RT_TEXTURE1D) ? 1u : (height ? height : 1u);
    const bool is3d = (type == D3D12DDI_RT_TEXTURE3D);
    const UINT arr = is3d ? 1u : (depthOrArr ? depthOrArr : 1u);
    const UINT d0 = is3d ? (depthOrArr ? depthOrArr : 1u) : 1u;
    const UINT mips = mipLevels ? mipLevels : 1u;
    const UINT bpp = BytesPerPixel(fmt) ? BytesPerPixel(fmt) : 4u;

    UINT firstPacked = mips;
    UINT stdTilesPerSlice = 0u;
    for (UINT mip = 0u; mip < mips; ++mip) {
        const UINT mw = (w0 >> mip) ? (w0 >> mip) : 1u;
        const UINT mh = (type == D3D12DDI_RT_TEXTURE1D) ? 1u : ((h0 >> mip) ? (h0 >> mip) : 1u);
        const UINT md = is3d ? ((d0 >> mip) ? (d0 >> mip) : 1u) : 1u;
        if (mw < m.TileWidth || (type != D3D12DDI_RT_TEXTURE1D && mh < m.TileHeight) || (is3d && md < m.TileDepth)) {
            firstPacked = mip;
            break;
        }
        const UINT tw = (mw + m.TileWidth - 1u) / m.TileWidth;
        const UINT th = (type == D3D12DDI_RT_TEXTURE1D) ? 1u : ((mh + m.TileHeight - 1u) / m.TileHeight);
        const UINT td = is3d ? ((md + m.TileDepth - 1u) / m.TileDepth) : 1u;
        stdTilesPerSlice += tw * th * td;
    }
    m.NumStandardMips = firstPacked;
    m.NumPackedMips = mips - firstPacked;
    if (m.NumPackedMips > 0u) {
        UINT64 packedBytes = 0ULL;
        const bool isBc = IsBlockCompressedFormat(fmt);
        const UINT bpb = isBc ? BlockBytes(fmt) : bpp;
        for (UINT mip = firstPacked; mip < mips; ++mip) {
            const UINT mw = (w0 >> mip) ? (w0 >> mip) : 1u;
            const UINT mh = (type == D3D12DDI_RT_TEXTURE1D) ? 1u : ((h0 >> mip) ? (h0 >> mip) : 1u);
            const UINT md = is3d ? ((d0 >> mip) ? (d0 >> mip) : 1u) : 1u;
            const UINT nbw = isBc ? ((mw + 3u) / 4u) : mw;
            const UINT nbh = isBc ? ((mh + 3u) / 4u) : mh;
            const UINT rp = (nbw * bpb + 255u) & ~255u;
            packedBytes += static_cast<UINT64>(rp) * nbh * md;
        }
        m.NumTilesForPackedMips = static_cast<UINT>((packedBytes + kTileBytes - 1ULL) / kTileBytes);
        if (!m.NumTilesForPackedMips) m.NumTilesForPackedMips = 1u;
    }
    m.TilesPerSlice = stdTilesPerSlice + m.NumTilesForPackedMips;
    if (!m.TilesPerSlice) m.TilesPerSlice = 1u;
    m.TotalTiles = m.TilesPerSlice * arr;
    return m;
}

bool TileCoordToLinearIndex(
    const GpuUmdResource *r, UINT subres, UINT x, UINT y, UINT z,
    UINT &outIdx, UINT &outTilesW, UINT &outTilesH, UINT &outTilesD, bool &outIsPacked)
{
    outIdx = 0u; outTilesW = 1u; outTilesH = 1u; outTilesD = 1u; outIsPacked = false;
    if (!r || !r->TotalTiles) return false;
    if (r->Type == D3D12DDI_RT_BUFFER) {
        outTilesW = r->TotalTiles;
        if (x >= r->TotalTiles) return false;
        outIdx = x;
        return true;
    }
    const UINT mips = r->MipLevels ? r->MipLevels : 1u;
    const bool is3d = (r->Type == D3D12DDI_RT_TEXTURE3D);
    const UINT arr = is3d ? 1u : (r->DepthOrArraySize ? r->DepthOrArraySize : 1u);
    const UINT slice = subres / mips;
    const UINT mip = subres % mips;
    if (slice >= arr) return false;

    const UINT tw = r->TileWidth ? r->TileWidth : 128u;
    const UINT th = r->TileHeight ? r->TileHeight : 128u;
    const UINT td = r->TileDepth ? r->TileDepth : 1u;
    const UINT d0 = is3d ? (r->DepthOrArraySize ? r->DepthOrArraySize : 1u) : 1u;
    const UINT tilesPerSlice = r->TotalTiles / arr;
    UINT sliceBase = slice * tilesPerSlice;

    if (mip >= r->NumStandardMips) {
        UINT stdCount = tilesPerSlice - r->NumTilesForPackedMips;
        outTilesW = r->NumTilesForPackedMips ? r->NumTilesForPackedMips : 1u;
        outIsPacked = true;
        if (x >= outTilesW) return false;
        outIdx = sliceBase + stdCount + x;
        return outIdx < r->TotalTiles;
    }

    UINT offInSlice = 0u;
    for (UINT m = 0u; m < mip; ++m) {
        const UINT mw = (r->Width >> m) ? (r->Width >> m) : 1u;
        const UINT mh = (r->Type == D3D12DDI_RT_TEXTURE1D) ? 1u : ((r->Height >> m) ? (r->Height >> m) : 1u);
        const UINT md = is3d ? ((d0 >> m) ? (d0 >> m) : 1u) : 1u;
        offInSlice += ((mw + tw - 1u) / tw) *
                      ((r->Type == D3D12DDI_RT_TEXTURE1D) ? 1u : ((mh + th - 1u) / th)) *
                      (is3d ? ((md + td - 1u) / td) : 1u);
    }
    const UINT mw = (r->Width >> mip) ? (r->Width >> mip) : 1u;
    const UINT mh = (r->Type == D3D12DDI_RT_TEXTURE1D) ? 1u : ((r->Height >> mip) ? (r->Height >> mip) : 1u);
    const UINT md = is3d ? ((d0 >> mip) ? (d0 >> mip) : 1u) : 1u;
    outTilesW = (mw + tw - 1u) / tw;
    outTilesH = (r->Type == D3D12DDI_RT_TEXTURE1D) ? 1u : ((mh + th - 1u) / th);
    outTilesD = is3d ? ((md + td - 1u) / td) : 1u;
    if (x >= outTilesW || y >= outTilesH || z >= outTilesD) return false;
    outIdx = sliceBase + offInSlice + (z * outTilesH + y) * outTilesW + x;
    return outIdx < r->TotalTiles;
}

bool LinearIndexToTileCoord(
    const GpuUmdResource *r, UINT tileIdx,
    UINT &outSubres, UINT &outX, UINT &outY, UINT &outZ, bool &outIsPacked)
{
    outSubres = 0u; outX = 0u; outY = 0u; outZ = 0u; outIsPacked = false;
    if (!r || tileIdx >= r->TotalTiles) return false;
    if (r->Type == D3D12DDI_RT_BUFFER) {
        outX = tileIdx;
        return true;
    }
    const UINT mips = r->MipLevels ? r->MipLevels : 1u;
    const bool is3d = (r->Type == D3D12DDI_RT_TEXTURE3D);
    const UINT arr = is3d ? 1u : (r->DepthOrArraySize ? r->DepthOrArraySize : 1u);
    const UINT tilesPerSlice = r->TotalTiles / arr;
    const UINT slice = tileIdx / tilesPerSlice;
    UINT rem = tileIdx % tilesPerSlice;
    const UINT tw = r->TileWidth ? r->TileWidth : 128u;
    const UINT th = r->TileHeight ? r->TileHeight : 128u;
    const UINT td = r->TileDepth ? r->TileDepth : 1u;
    const UINT d0 = is3d ? (r->DepthOrArraySize ? r->DepthOrArraySize : 1u) : 1u;

    for (UINT m = 0u; m < r->NumStandardMips; ++m) {
        const UINT mw = (r->Width >> m) ? (r->Width >> m) : 1u;
        const UINT mh = (r->Type == D3D12DDI_RT_TEXTURE1D) ? 1u : ((r->Height >> m) ? (r->Height >> m) : 1u);
        const UINT md = is3d ? ((d0 >> m) ? (d0 >> m) : 1u) : 1u;
        const UINT cw = (mw + tw - 1u) / tw;
        const UINT ch = (r->Type == D3D12DDI_RT_TEXTURE1D) ? 1u : ((mh + th - 1u) / th);
        const UINT cd = is3d ? ((md + td - 1u) / td) : 1u;
        const UINT cnt = cw * ch * cd;
        if (rem < cnt) {
            outSubres = slice * mips + m;
            outX = rem % cw;
            outY = (rem / cw) % ch;
            outZ = rem / (cw * ch);
            return true;
        }
        rem -= cnt;
    }
    outSubres = slice * mips + r->NumStandardMips;
    outX = rem;
    outIsPacked = true;
    return true;
}

void TransferSingleTile(
    GpuUmdResource *res, UINT subres, UINT tx, UINT ty, UINT tz, bool isPacked,
    BYTE *tileBuf, bool toRes)
{
    if (!res || !res->CpuBase) return;
    auto *resCpu = static_cast<BYTE *>(res->CpuBase);
    if (res->Type == D3D12DDI_RT_BUFFER) {
        const UINT64 off = static_cast<UINT64>(tx) * kTileBytes;
        if (off >= res->AllocBytes) return;
        const SIZE_T len = static_cast<SIZE_T>(MinSize(static_cast<size_t>(kTileBytes),
                                                       static_cast<size_t>(res->AllocBytes - off)));
        if (toRes) {
            if (tileBuf) memcpy(resCpu + off, tileBuf, len);
            else memset(resCpu + off, 0, len);
        } else if (tileBuf) {
            memcpy(tileBuf, resCpu + off, len);
        }
        return;
    }
    if (isPacked) {
        const UINT mips = res->MipLevels ? res->MipLevels : 1u;
        const UINT slice = subres / mips;
        GpuSubresLayout firstPack = CalcResourceSubresLayout(res, slice * mips + res->NumStandardMips);
        UINT64 sliceEnd = res->AllocBytes;
        if (slice + 1u < (res->DepthOrArraySize ? res->DepthOrArraySize : 1u)) {
            sliceEnd = CalcResourceSubresLayout(res, (slice + 1u) * mips).Offset;
        }
        const UINT64 off = firstPack.Offset + static_cast<UINT64>(tx) * kTileBytes;
        if (off >= sliceEnd || off >= res->AllocBytes) return;
        const UINT64 lim = (sliceEnd < res->AllocBytes) ? sliceEnd : res->AllocBytes;
        const SIZE_T len = static_cast<SIZE_T>(MinSize(static_cast<size_t>(kTileBytes),
                                                       static_cast<size_t>(lim - off)));
        if (toRes) {
            if (tileBuf) memcpy(resCpu + off, tileBuf, len);
            else memset(resCpu + off, 0, len);
        } else if (tileBuf) {
            memcpy(tileBuf, resCpu + off, len);
        }
        return;
    }
    GpuSubresLayout sl = CalcResourceSubresLayout(res, subres);
    const bool isBc = IsBlockCompressedFormat(res->Format);
    const UINT bpb = isBc ? BlockBytes(res->Format) : (res->Bpp ? res->Bpp : 4u);
    const UINT tw = res->TileWidth ? res->TileWidth : 128u;
    const UINT th = (res->Type == D3D12DDI_RT_TEXTURE1D) ? 1u : (res->TileHeight ? res->TileHeight : 128u);
    const UINT tileCols = isBc ? (tw / 4u) : tw;
    const UINT tileRows = isBc ? (th / 4u) : th;
    const UINT subCols = isBc ? ((sl.Width + 3u) / 4u) : sl.Width;
    const UINT subRows = isBc ? ((sl.Height + 3u) / 4u) : sl.Height;
    const UINT x0 = tx * tileCols;
    const UINT y0 = ty * tileRows;
    if (x0 >= subCols || y0 >= subRows) return;
    const UINT copyCols = (x0 + tileCols <= subCols) ? tileCols : (subCols - x0);
    const UINT copyRows = (y0 + tileRows <= subRows) ? tileRows : (subRows - y0);
    const UINT tileRowBytes = tileCols * bpb;
    const UINT copyRowBytes = copyCols * bpb;
    const UINT64 zOff = static_cast<UINT64>(tz) * sl.SlicePitch;

    for (UINT row = 0u; row < copyRows; ++row) {
        const UINT64 dstOff = sl.Offset + zOff + static_cast<UINT64>(y0 + row) * sl.RowPitch +
                              static_cast<UINT64>(x0) * bpb;
        if (dstOff + copyRowBytes > res->AllocBytes) break;
        if (toRes) {
            if (tileBuf) memcpy(resCpu + dstOff, tileBuf + static_cast<SIZE_T>(row) * tileRowBytes, copyRowBytes);
            else memset(resCpu + dstOff, 0, copyRowBytes);
        } else if (tileBuf) {
            memcpy(tileBuf + static_cast<SIZE_T>(row) * tileRowBytes, resCpu + dstOff, copyRowBytes);
        }
    }
}

static BYTE *GetHeapTilePtr(GpuUmdResource *heap, UINT heapTileOffset)
{
    if (!heap || !heap->CpuBase) return nullptr;
    const UINT64 off = static_cast<UINT64>(heapTileOffset) * kTileBytes;
    if (off + kTileBytes > heap->AllocBytes) return nullptr;
    return static_cast<BYTE *>(heap->CpuBase) + off;
}

void FlushTileToHeap(GpuUmdResource *res, UINT tileIdx)
{
    if (!res || !res->IsReserved || !res->TileMap || tileIdx >= res->TotalTiles) return;
    const auto &tm = res->TileMap[tileIdx];
    BYTE *hp = GetHeapTilePtr(tm.Heap, tm.HeapTileOffset);
    if (!hp) return;
    UINT subres = 0u, tx = 0u, ty = 0u, tz = 0u;
    bool isPacked = false;
    if (!LinearIndexToTileCoord(res, tileIdx, subres, tx, ty, tz, isPacked)) return;
    TransferSingleTile(res, subres, tx, ty, tz, isPacked, hp, false);
}

void LoadTileFromHeapOrZero(GpuUmdResource *res, UINT tileIdx)
{
    if (!res || !res->IsReserved || !res->TileMap || tileIdx >= res->TotalTiles) return;
    UINT subres = 0u, tx = 0u, ty = 0u, tz = 0u;
    bool isPacked = false;
    if (!LinearIndexToTileCoord(res, tileIdx, subres, tx, ty, tz, isPacked)) return;
    const auto &tm = res->TileMap[tileIdx];
    BYTE *hp = GetHeapTilePtr(tm.Heap, tm.HeapTileOffset);
    TransferSingleTile(res, subres, tx, ty, tz, isPacked, hp, true);
}

VOID APIENTRY DdiGetMipPacking(
    D3D12DDI_HDEVICE, D3D12DDI_HRESOURCE hRes, _Out_ UINT *pNumPackedMips, _Out_ UINT *pNumTilesForPackedMips)
{
    const auto *r = static_cast<const GpuUmdResource *>(hRes.pDrvPrivate);
    if (!r) {
        if (pNumPackedMips) *pNumPackedMips = 0u;
        if (pNumTilesForPackedMips) *pNumTilesForPackedMips = 0u;
        return;
    }
    GpuTileMeta m = CalcResourceTileMetaRaw(
        r->Type, r->Format, r->Type == D3D12DDI_RT_BUFFER ? r->LogicalBytes : r->Width,
        r->Height, r->DepthOrArraySize ? r->DepthOrArraySize : 1u,
        r->MipLevels ? r->MipLevels : 1u, r->SampleCount ? r->SampleCount : 1u);
    if (pNumPackedMips) *pNumPackedMips = m.NumPackedMips;
    if (pNumTilesForPackedMips) *pNumTilesForPackedMips = m.NumTilesForPackedMips;
}

} // namespace sunxi_d3d12
