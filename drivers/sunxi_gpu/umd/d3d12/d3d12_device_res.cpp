/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * d3d12_device_res.cpp - Device heap/resource management, residency,
 * allocation info queries, and command queue/pool/list/fence lifecycle.
 */
#include "d3d12_internal.h"

namespace sunxi_d3d12 {

static volatile LONG64 g_ReservedVaCursor = 0x002000000000LL; /* 128 GiB.. inside 40-bit VA */

template <typename CreateResT>
static UINT64 CalcResourceBytes(CONST CreateResT *desc, UINT *outPitch)
{
    if (!desc) {
        if (outPitch) *outPitch = 256u;
        return kGpuPageBytes;
    }
    if (desc->ResourceType == D3D12DDI_RT_BUFFER) {
        UINT64 w = desc->Width ? desc->Width : 4096ULL;
        if (outPitch) *outPitch = static_cast<UINT>(w > 0xFFFFFFFFULL ? 0xFFFFFFFFu : w);
        return (w + kGpuPageBytes - 1ULL) & ~(kGpuPageBytes - 1ULL);
    }
    if (desc->Format == DXGI_FORMAT_NV12 || desc->Format == DXGI_FORMAT_P010) {
        const UINT w = desc->Width ? static_cast<UINT>(desc->Width) : 16u;
        const UINT h = desc->Height ? desc->Height : 16u;
        const UINT arr = desc->DepthOrArraySize ? desc->DepthOrArraySize : 1u;
        const UINT bpc = (desc->Format == DXGI_FORMAT_P010) ? 2u : 1u;
        const UINT rp = (w * bpc + 255u) & ~255u;
        if (outPitch) *outPitch = rp;
        const UINT64 frameBytes = static_cast<UINT64>(rp) * h + static_cast<UINT64>(rp) * ((h + 1u) / 2u);
        const UINT64 bytes = frameBytes * arr;
        return (bytes + kGpuPageBytes - 1ULL) & ~(kGpuPageBytes - 1ULL);
    }
    const UINT bpp = BytesPerPixel(desc->Format);
    const UINT w = desc->Width ? static_cast<UINT>(desc->Width) : 1u;
    const UINT h = (desc->ResourceType == D3D12DDI_RT_TEXTURE1D) ? 1u : (desc->Height ? desc->Height : 1u);
    const UINT d = desc->DepthOrArraySize ? desc->DepthOrArraySize : 1u;
    const UINT mips = desc->MipLevels ? desc->MipLevels : 1u;
    const bool is3d = (desc->ResourceType == D3D12DDI_RT_TEXTURE3D);
    const UINT samples = (desc->SampleDesc.Count > 1u) ? desc->SampleDesc.Count : 1u;
    UINT64 total = 0ULL;
    GpuSubresLayout mip0 = CalcSubresLayoutRaw(w, h, d, mips, is3d, bpp, 0u, 0u, &total, desc->Format);
    if (outPitch) *outPitch = mip0.RowPitch;
    UINT64 bytes = total * samples;
    return (bytes + kGpuPageBytes - 1ULL) & ~(kGpuPageBytes - 1ULL);
}

static UINT32 TextureFlags(D3D12DDI_RESOURCE_FLAGS_0003 flags, bool shared)
{
    UINT32 f = shared ? SUNXI_D12_TEX_SHARED : 0u;
    if (flags & D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET) f |= SUNXI_D12_TEX_RENDER_TARGET;
    if (flags & D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL) f |= SUNXI_D12_TEX_DEPTH_STENCIL;
    if (flags & D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS) f |= SUNXI_D12_TEX_UNORDERED;
    return f;
}

/* ---------- Command Queue / Pool / List / Fence Lifecycle ---------- */

SIZE_T APIENTRY DdiCalcCmdQueueSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATECOMMANDQUEUE_0050 *)
{
    return sizeof(GpuUmdCommandQueue);
}

HRESULT APIENTRY DdiCreateCmdQueue(
    D3D12DDI_HDEVICE hDev,
    CONST D3D12DDIARG_CREATECOMMANDQUEUE_0050 *pArgs,
    D3D12DDI_HCOMMANDQUEUE hQueue,
    D3D12DDI_HRTCOMMANDQUEUE runtimeQueue)
{
    auto *dev = static_cast<GpuUmdDevice *>(hDev.pDrvPrivate);
    auto *q = static_cast<GpuUmdCommandQueue *>(hQueue.pDrvPrivate);
    memset(q, 0, sizeof(*q));
    q->Device = dev;
    q->RuntimeQueue = runtimeQueue;
    q->NodeOrdinal = 0u;
    if (pArgs) {
        q->Flags = pArgs->QueueFlags;
        q->NodeMask = pArgs->NodeMask ? pArgs->NodeMask : 1u;
        if (pArgs->QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_3D) q->NodeOrdinal = 0u;
        else if (pArgs->QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE) q->NodeOrdinal = 1u;
        else if (pArgs->QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_COPY) q->NodeOrdinal = 2u;
        else if (pArgs->QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_0022_VIDEO_DECODE) q->NodeOrdinal = 3u;
        else if (pArgs->QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_0022_VIDEO_PROCESS) q->NodeOrdinal = 4u;
        else if (pArgs->QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_0053_VIDEO_ENCODE) q->NodeOrdinal = 5u;
    }

    D3DDDICB_CREATECONTEXTVIRTUAL ctx = {};
    ctx.NodeOrdinal = q->NodeOrdinal;
    ctx.EngineAffinity = 1u;
    HRESULT hr = dev->UMCallbacks.pfnCreateContextVirtualCb(runtimeQueue, &ctx);
    if (FAILED(hr)) {
        TraceFmt(L"sunxi_gpu_d3d12: CreateContextVirtual node=%u failed 0x%08lx", q->NodeOrdinal, hr);
        return hr;
    }
    q->KmtContext = ctx.hContext;

    D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 sync = {};
    sync.Info.Type = D3DDDI_MONITORED_FENCE;
    hr = dev->KTCallbacks.pfnCreateSynchronizationObject2Cb(dev->hRTDevice.handle, &sync);
    if (SUCCEEDED(hr)) {
        q->Fence = sync.hSyncObject;
        q->Progress = static_cast<const volatile UINT64 *>(sync.Info.MonitoredFence.FenceValueCPUVirtualAddress);
        hr = AllocVidMmResource(dev, kGpuPageBytes, 4096u, 1u, 4096u, DXGI_FORMAT_UNKNOWN,
                                D3D12DDI_RT_BUFFER, nullptr, 0u, &q->CmdBuf);
    }
    if (FAILED(hr)) {
        TraceFmt(L"sunxi_gpu_d3d12: CreateCmdQueue node=%u failed 0x%08lx", q->NodeOrdinal, hr);
        ReleaseQueue(q);
    } else {
        TraceFmt(L"sunxi_gpu_d3d12: CreateCmdQueue node=%u ctx=%p cmdVa=0x%llx",
                 q->NodeOrdinal, q->KmtContext, q->CmdBuf.GpuVa);
    }
    return hr;
}

VOID APIENTRY DdiDestroyCmdQueue(D3D12DDI_HDEVICE, D3D12DDI_HCOMMANDQUEUE hQueue)
{
    ReleaseQueue(static_cast<GpuUmdCommandQueue *>(hQueue.pDrvPrivate));
}

SIZE_T APIENTRY DdiCalcCmdPoolSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_COMMAND_POOL_0040 *) { return sizeof(GpuUmdCommandPool); }
HRESULT APIENTRY DdiCreateCmdPool(D3D12DDI_HDEVICE hDev, CONST D3D12DDIARG_CREATE_COMMAND_POOL_0040 *, D3D12DDI_HCOMMANDPOOL_0040 hPool)
{
    auto *p = static_cast<GpuUmdCommandPool *>(hPool.pDrvPrivate);
    memset(p, 0, sizeof(*p));
    p->Device = static_cast<GpuUmdDevice *>(hDev.pDrvPrivate);
    p->NodeMask = 1u;
    return S_OK;
}
VOID APIENTRY DdiDestroyCmdPool(D3D12DDI_HDEVICE, D3D12DDI_HCOMMANDPOOL_0040) {}
VOID APIENTRY DdiResetCmdPool(D3D12DDI_HDEVICE, D3D12DDI_HCOMMANDPOOL_0040) {}

SIZE_T APIENTRY DdiCalcCmdListSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_COMMAND_LIST_0040 *) { return sizeof(GpuUmdCommandList); }
HRESULT APIENTRY DdiCreateCmdList(
    D3D12DDI_HDEVICE hDev,
    CONST D3D12DDIARG_CREATE_COMMAND_LIST_0040 *pArgs,
    D3D12DDI_HCOMMANDLIST hCl,
    D3D12DDI_HRTCOMMANDLIST rtList)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    memset(cl, 0, sizeof(*cl));
    cl->Device = static_cast<GpuUmdDevice *>(hDev.pDrvPrivate);
    auto *dev = cl->Device;
    if (!dev || !dev->Adapter || !dev->UMCallbacks.pfnSetCommandListDDITableCb) return E_INVALIDARG;
    D3D12DDI_HRTTABLE tbl = dev->Adapter->CommandListTable;
    if (pArgs && (pArgs->QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_0022_VIDEO_DECODE) &&
        dev->Adapter->VideoDecodeCmdListTable.handle) {
        tbl = dev->Adapter->VideoDecodeCmdListTable;
    } else if (pArgs && (pArgs->QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_0022_VIDEO_PROCESS) &&
               dev->Adapter->VideoProcessCmdListTable.handle) {
        tbl = dev->Adapter->VideoProcessCmdListTable;
    } else if (pArgs && (pArgs->QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_0053_VIDEO_ENCODE) &&
               dev->Adapter->VideoEncodeCmdListTable.handle) {
        tbl = dev->Adapter->VideoEncodeCmdListTable;
    }
    if (!tbl.handle) return E_INVALIDARG;
    cl->OpCap = kMaxCmdListOps;
    cl->Ops = static_cast<GpuUmdRecordedOp *>(calloc(cl->OpCap, sizeof(GpuUmdRecordedOp)));
    if (!cl->Ops) return E_OUTOFMEMORY;
    TraceFmt(L"sunxi_gpu_d3d12: CreateCmdList type=%u qflags=0x%x tbl=%p",
             pArgs ? static_cast<UINT>(pArgs->Type) : 0u,
             pArgs ? static_cast<UINT>(pArgs->QueueFlags) : 0u,
             tbl.handle);
    dev->UMCallbacks.pfnSetCommandListDDITableCb(rtList, tbl);
    return S_OK;
}
void FreeRecordedOpPayloads(GpuUmdCommandList *cl)
{
    if (!cl || !cl->Ops) return;
    for (UINT i = 0u; i < cl->OpCount; ++i) {
        free(cl->Ops[i].Rects);
        cl->Ops[i].Rects = nullptr;
        if (cl->Ops[i].VideoDecPayload) {
            FreeVideoDecodePayload(cl->Ops[i].VideoDecPayload);
            cl->Ops[i].VideoDecPayload = nullptr;
        }
        if (cl->Ops[i].VideoProcPayload) {
            free(cl->Ops[i].VideoProcPayload);
            cl->Ops[i].VideoProcPayload = nullptr;
        }
    }
}

VOID APIENTRY DdiDestroyCmdList(D3D12DDI_HDEVICE, D3D12DDI_HCOMMANDLIST hCl)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    if (cl && cl->Ops) {
        if (ReleaseOps(cl)) free(cl->Ops);
        cl->Ops = nullptr;
        cl->OpCap = 0u;
        cl->OpCount = 0u;
    }
}

SIZE_T APIENTRY DdiCalcFenceSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_FENCE *) { return sizeof(GpuUmdFence); }
HRESULT APIENTRY DdiCreateFence(D3D12DDI_HDEVICE hDev, D3D12DDI_HFENCE hFence, CONST D3D12DDIARG_CREATE_FENCE *)
{
    auto *f = static_cast<GpuUmdFence *>(hFence.pDrvPrivate);
    memset(f, 0, sizeof(*f));
    f->Device = static_cast<GpuUmdDevice *>(hDev.pDrvPrivate);
    return S_OK;
}
VOID APIENTRY DdiDestroyFence(D3D12DDI_HDEVICE, D3D12DDI_HFENCE) {}

/* ---------- Heaps, Resources, Residency & Allocation Info ---------- */

HRESULT APIENTRY DdiMapHeap(D3D12DDI_HDEVICE, D3D12DDI_HHEAP hHeap, _Out_ VOID **ppData)
{
    auto *r = static_cast<GpuUmdResource *>(hHeap.pDrvPrivate);
    if (r && r->CpuBase && r->Device && r->Device->PvrCtx && r->Device->PvrBridge.SyncCpu) {
        r->Device->PvrBridge.SyncCpu(r->Device->PvrCtx, r->CpuBase, 0u);
    }
    if (ppData) *ppData = r ? r->CpuBase : nullptr;
    return (r && r->CpuBase) ? S_OK : E_FAIL;
}
VOID APIENTRY DdiUnmapHeap(D3D12DDI_HDEVICE, D3D12DDI_HHEAP) {}

D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY DdiCalcHeapAndResSizes(
    D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATEHEAP_0001 *pCreateHeap, CONST D3D12DDIARG_CREATERESOURCE_0003 *pCreateRes,
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030)
{
    D3D12DDI_HEAP_AND_RESOURCE_SIZES sz = {};
    sz.Heap = pCreateHeap ? sizeof(GpuUmdResource) : 0u;
    sz.Resource = pCreateRes ? sizeof(GpuUmdResource) : 0u;
    return sz;
}
D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY DdiCalcHeapAndResSizes0075(
    D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATEHEAP_0001 *pCreateHeap, CONST D3D12DDIARG_CREATERESOURCE_0075 *pCreateRes,
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030)
{
    D3D12DDI_HEAP_AND_RESOURCE_SIZES sz = {};
    sz.Heap = pCreateHeap ? sizeof(GpuUmdResource) : 0u;
    sz.Resource = pCreateRes ? sizeof(GpuUmdResource) : 0u;
    return sz;
}
D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY DdiCalcHeapAndResSizes0088(
    D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATEHEAP_0001 *pCreateHeap, CONST D3D12DDIARG_CREATERESOURCE_0088 *pCreateRes,
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030)
{
    D3D12DDI_HEAP_AND_RESOURCE_SIZES sz = {};
    sz.Heap = pCreateHeap ? sizeof(GpuUmdResource) : 0u;
    sz.Resource = pCreateRes ? sizeof(GpuUmdResource) : 0u;
    return sz;
}

template <typename CreateResT>
static HRESULT DdiCreateHeapAndResourceImpl(
    D3D12DDI_HDEVICE hDev,
    CONST D3D12DDIARG_CREATEHEAP_0001 *pCreateHeap,
    D3D12DDI_HHEAP hHeap,
    D3D12DDI_HRTRESOURCE hRtRes,
    CONST CreateResT *pCreateRes,
    D3D12DDI_HRESOURCE hRes)
{
    auto *dev = static_cast<GpuUmdDevice *>(hDev.pDrvPrivate);
    auto *heap = static_cast<GpuUmdResource *>(hHeap.pDrvPrivate);
    auto *res = static_cast<GpuUmdResource *>(hRes.pDrvPrivate);
    if (!dev) return E_INVALIDARG;

    if (pCreateHeap && heap) {
        UINT pitch = 0u;
        UINT64 bytes = 0ULL;
        UINT w = 0u, h = 1u;
        DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
        D3D12DDI_RESOURCE_TYPE rtype = D3D12DDI_RT_BUFFER;
        if (pCreateRes) {
            bytes = CalcResourceBytes(pCreateRes, &pitch);
            w = static_cast<UINT>(pCreateRes->Width);
            h = pCreateRes->Height ? pCreateRes->Height : 1u;
            fmt = pCreateRes->Format;
            rtype = pCreateRes->ResourceType;
        }
        if (pCreateHeap->ByteSize != UINT64_MAX && pCreateHeap->ByteSize > bytes) {
            bytes = pCreateHeap->ByteSize;
        }
        if (!bytes) bytes = kGpuPageBytes;
        HRESULT hr = AllocVidMmResource(dev, bytes, w, h, pitch, fmt, rtype,
                                        hRtRes.handle, static_cast<UINT32>(pCreateHeap->Flags), heap);
        if (FAILED(hr)) return hr;
        const UINT sc = (pCreateRes && pCreateRes->SampleDesc.Count > 1u) ? pCreateRes->SampleDesc.Count : 1u;
        const UINT da = (pCreateRes && pCreateRes->DepthOrArraySize) ? pCreateRes->DepthOrArraySize : 1u;
        const UINT ml = (pCreateRes && pCreateRes->MipLevels) ? pCreateRes->MipLevels : 1u;
        heap->SampleCount = sc;
        heap->DepthOrArraySize = da;
        heap->MipLevels = ml;
        heap->HeapBase = static_cast<BYTE *>(heap->CpuBase);
        heap->HeapBytes = heap->AllocBytes;
        /* The interface does not tell which resources are shared or shown: those that can be. */
        const bool shown = pCreateRes && heap->ShareToken && heap->Type == D3D12DDI_RT_TEXTURE2D && ml == 1u && da == 1u && sc == 1u &&
            heap->Bpp == 4u && (pCreateRes->Flags & (D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET | D3D12DDI_RESOURCE_FLAG_0003_SIMULTANEOUS_ACCESS));
        if (!shown) heap->ShareToken = 0u;
        heap->TexFlags = pCreateRes ? TextureFlags(pCreateRes->Flags, shown) : 0u;
        heap->IsDefaultHeap = (pCreateHeap->CPUPageProperty == D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE);
        heap->IsUploadHeap = (pCreateHeap->CPUPageProperty == D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE);
        heap->IsReadbackHeap = (pCreateHeap->CPUPageProperty == D3D12DDI_CPU_PAGE_PROPERTY_WRITE_BACK);
        if (pCreateRes && res) {
            *res = *heap;
            res->ListPrev = nullptr;
            res->ListNext = nullptr;
            res->InResList = false;
            res->SampleCount = sc;
            res->DepthOrArraySize = da;
            res->MipLevels = ml;
            if (pCreateRes->ResourceType == D3D12DDI_RT_BUFFER) {
                res->LogicalBytes = pCreateRes->Width;
            }
        }
        /* Eagerly export shared/presentable 2D textures so DWM or another process calling
         * OpenSharedHandle / OpenSharedResource1 can import the PowerVR BO zero-copy immediately. */
        if (shown && heap->CpuBase && dev->PvrCtx) {
            int erc = dev->PvrBridge.ShareExport(
                dev->PvrCtx, heap->CpuBase, heap->ShareToken,
                heap->Width, heap->Height, heap->RowPitch, static_cast<UINT32>(heap->Format),
                heap->IsPresentable ? 1u : 0u);
            TraceFmt(L"sunxi_gpu_d3d12: EagerShareExport tok=0x%llx %ux%u pitch=%u pres=%u -> rc=%d",
                     static_cast<unsigned long long>(heap->ShareToken), heap->Width, heap->Height,
                     heap->SharePitch, heap->IsPresentable ? 1u : 0u, erc);
        }
        TraceFmt(L"sunxi_gpu_d3d12: CreateHeap heap=%p res=%p bytes=%llu cpu=%p va=0x%llx hasRes=%u",
                 heap, res, static_cast<unsigned long long>(bytes), heap->CpuBase,
                 static_cast<unsigned long long>(heap->GpuVa), pCreateRes ? 1u : 0u);
        return S_OK;
    }

    /* Placed resource on an existing heap (hHeap or ReuseBufferGPUVA.hResource) */
    if (pCreateRes && res) {
        GpuUmdResource *backing = (heap && heap->CpuBase) ? heap : nullptr;
        if (!backing && pCreateRes->ReuseBufferGPUVA.BaseAddress.UMD.hResource.pDrvPrivate) {
            auto *cand = static_cast<GpuUmdResource *>(pCreateRes->ReuseBufferGPUVA.BaseAddress.UMD.hResource.pDrvPrivate);
            if (cand && cand->CpuBase) backing = cand;
        }
        TraceFmt(L"sunxi_gpu_d3d12: PlacedResEntry heap=%p(cpu=%p) reuseHRes=%p off=%llu backing=%p type=%u fmt=%u",
                 heap, heap ? heap->CpuBase : nullptr,
                 pCreateRes->ReuseBufferGPUVA.BaseAddress.UMD.hResource.pDrvPrivate,
                 static_cast<unsigned long long>(pCreateRes->ReuseBufferGPUVA.BaseAddress.UMD.Offset),
                 backing, static_cast<UINT>(pCreateRes->ResourceType), static_cast<UINT>(pCreateRes->Format));
        if (backing && backing->CpuBase) {
            UINT pitch = 0u;
            const UINT64 bytes = CalcResourceBytes(pCreateRes, &pitch);
            UINT64 heapOffset = pCreateRes->ReuseBufferGPUVA.BaseAddress.UMD.Offset;
            if (backing->GpuVa && heapOffset >= backing->GpuVa && heapOffset < backing->GpuVa + backing->AllocBytes) {
                heapOffset -= backing->GpuVa;
            }
            if (heapOffset > backing->AllocBytes) return E_INVALIDARG;
            *res = *backing;
            res->ListPrev = nullptr;
            res->ListNext = nullptr;
            res->InResList = false;
            res->KmtAlloc = 0u; /* owned by heap */
            res->CpuBase = static_cast<BYTE *>(backing->CpuBase) + heapOffset;
            res->GpuVa = backing->GpuVa + heapOffset;
            res->AllocBytes = backing->AllocBytes - heapOffset;
            res->Type = pCreateRes->ResourceType;
            res->Format = pCreateRes->Format;
            res->Width = static_cast<UINT>(pCreateRes->Width);
            res->Height = (pCreateRes->ResourceType == D3D12DDI_RT_TEXTURE1D)
                ? 1u : (pCreateRes->Height ? pCreateRes->Height : 1u);
            res->DepthOrArraySize = pCreateRes->DepthOrArraySize ? pCreateRes->DepthOrArraySize : 1u;
            res->MipLevels = pCreateRes->MipLevels ? pCreateRes->MipLevels : 1u;
            res->RowPitch = pitch;
            res->Bpp = BytesPerPixel(pCreateRes->Format);
            res->SampleCount = (pCreateRes->SampleDesc.Count > 1u) ? pCreateRes->SampleDesc.Count : 1u;
            res->LogicalBytes = (pCreateRes->ResourceType == D3D12DDI_RT_BUFFER) ? pCreateRes->Width : bytes;
            res->TexFlags = TextureFlags(pCreateRes->Flags, res->ShareToken != 0u);
            /* The CPU memory of upload heaps is copied when it is used: know where a buffer ends. */
            if (res->Type == D3D12DDI_RT_BUFFER && !res->IsDefaultHeap) RegisterVidMmResource(dev, res);
            TraceFmt(L"sunxi_gpu_d3d12: PlacedRes OK backing=%p off=%llu bytes=%llu type=%u fmt=%u w=%u h=%u va=0x%llx",
                     backing, static_cast<unsigned long long>(heapOffset), static_cast<unsigned long long>(bytes),
                     static_cast<UINT>(res->Type), static_cast<UINT>(res->Format),
                     res->Width, res->Height, static_cast<unsigned long long>(res->GpuVa));
            return S_OK;
        }

        /* Reserved (Tiled) Resource: no backing heap yet; virtual sparse backing + per-tile map. */
        UINT pitch = 0u;
        const UINT64 rawBytes = CalcResourceBytes(pCreateRes, &pitch);
        const UINT sc = (pCreateRes->SampleDesc.Count > 1u) ? pCreateRes->SampleDesc.Count : 1u;
        const UINT da = pCreateRes->DepthOrArraySize ? pCreateRes->DepthOrArraySize : 1u;
        const UINT ml = pCreateRes->MipLevels ? pCreateRes->MipLevels : 1u;
        GpuTileMeta tm = CalcResourceTileMetaRaw(
            pCreateRes->ResourceType, pCreateRes->Format, pCreateRes->Width,
            pCreateRes->Height ? pCreateRes->Height : 1u, da, ml, sc);
        const UINT64 tiledBytes = static_cast<UINT64>(tm.TotalTiles) * kTileBytes;
        const UINT64 allocBytes = ((rawBytes > tiledBytes ? rawBytes : tiledBytes) + kTileBytes - 1ULL) & ~(kTileBytes - 1ULL);
        void *vmem = VirtualAlloc(nullptr, static_cast<SIZE_T>(allocBytes), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!vmem) return E_OUTOFMEMORY;
        auto *tileMap = static_cast<GpuUmdTileMapping *>(
            HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(GpuUmdTileMapping) * (tm.TotalTiles ? tm.TotalTiles : 1u)));
        if (!tileMap) {
            VirtualFree(vmem, 0, MEM_RELEASE);
            return E_OUTOFMEMORY;
        }
        const LONG64 vaBase = InterlockedExchangeAdd64(&g_ReservedVaCursor, static_cast<LONG64>(allocBytes));
        memset(res, 0, sizeof(*res));
        res->Device = dev;
        res->CpuBase = vmem;
        res->AllocBytes = allocBytes;
        res->LogicalBytes = (pCreateRes->ResourceType == D3D12DDI_RT_BUFFER) ? pCreateRes->Width : rawBytes;
        res->GpuVa = static_cast<D3D12DDI_GPU_VIRTUAL_ADDRESS>(vaBase);
        res->KmtAlloc = 0u;
        res->Type = pCreateRes->ResourceType;
        res->Format = pCreateRes->Format;
        res->Width = static_cast<UINT>(pCreateRes->Width);
        res->Height = (pCreateRes->ResourceType == D3D12DDI_RT_TEXTURE1D)
            ? 1u : (pCreateRes->Height ? pCreateRes->Height : 1u);
        res->DepthOrArraySize = da;
        res->MipLevels = ml;
        res->RowPitch = pitch;
        res->Bpp = BytesPerPixel(pCreateRes->Format);
        res->SampleCount = sc;
        res->IsReserved = true;
        res->IsDefaultHeap = true;
        res->HeapBase = static_cast<BYTE *>(vmem);
        res->HeapBytes = allocBytes;
        res->TexFlags = TextureFlags(pCreateRes->Flags, false);
        res->TileWidth = tm.TileWidth;
        res->TileHeight = tm.TileHeight;
        res->TileDepth = tm.TileDepth;
        res->TotalTiles = tm.TotalTiles;
        res->NumStandardMips = tm.NumStandardMips;
        res->NumPackedMips = tm.NumPackedMips;
        res->NumTilesForPackedMips = tm.NumTilesForPackedMips;
        res->TileMap = tileMap;
        InterlockedIncrement(&dev->NumReserved);
        RegisterVidMmResource(dev, res);
        TraceFmt(L"sunxi_gpu_d3d12: ReservedRes OK res=%p type=%u fmt=%u %ux%u mips=%u tiles=%u(pack=%u/%u) bytes=%llu va=0x%llx",
                 res, static_cast<UINT>(res->Type), static_cast<UINT>(res->Format),
                 res->Width, res->Height, res->MipLevels, res->TotalTiles,
                 res->NumPackedMips, res->NumTilesForPackedMips,
                 static_cast<unsigned long long>(allocBytes), static_cast<unsigned long long>(res->GpuVa));
        return S_OK;
    }
    return DXGI_ERROR_UNSUPPORTED;
}

HRESULT APIENTRY DdiCreateHeapAndResource(
    D3D12DDI_HDEVICE hDev,
    CONST D3D12DDIARG_CREATEHEAP_0001 *pCreateHeap,
    D3D12DDI_HHEAP hHeap,
    D3D12DDI_HRTRESOURCE hRtRes,
    CONST D3D12DDIARG_CREATERESOURCE_0003 *pCreateRes,
    CONST D3D12DDI_CLEAR_VALUES *,
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030,
    D3D12DDI_HRESOURCE hRes)
{
    return DdiCreateHeapAndResourceImpl(hDev, pCreateHeap, hHeap, hRtRes, pCreateRes, hRes);
}

HRESULT APIENTRY DdiCreateHeapAndResource0075(
    D3D12DDI_HDEVICE hDev,
    CONST D3D12DDIARG_CREATEHEAP_0001 *pCreateHeap,
    D3D12DDI_HHEAP hHeap,
    D3D12DDI_HRTRESOURCE hRtRes,
    CONST D3D12DDIARG_CREATERESOURCE_0075 *pCreateRes,
    CONST D3D12DDI_CLEAR_VALUES *,
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030,
    D3D12DDI_HRESOURCE hRes)
{
    return DdiCreateHeapAndResourceImpl(hDev, pCreateHeap, hHeap, hRtRes, pCreateRes, hRes);
}
HRESULT APIENTRY DdiCreateHeapAndResource0088(
    D3D12DDI_HDEVICE hDev,
    CONST D3D12DDIARG_CREATEHEAP_0001 *pCreateHeap,
    D3D12DDI_HHEAP hHeap,
    D3D12DDI_HRTRESOURCE hRtRes,
    CONST D3D12DDIARG_CREATERESOURCE_0088 *pCreateRes,
    CONST D3D12DDI_CLEAR_VALUES *,
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030,
    D3D12DDI_HRESOURCE hRes)
{
    return DdiCreateHeapAndResourceImpl(hDev, pCreateHeap, hHeap, hRtRes, pCreateRes, hRes);
}

VOID APIENTRY DdiDestroyHeapAndResource(D3D12DDI_HDEVICE, D3D12DDI_HHEAP hHeap, D3D12DDI_HRESOURCE hRes)
{
    if (hHeap.pDrvPrivate) {
        FreeVidMmResource(static_cast<GpuUmdResource *>(hHeap.pDrvPrivate));
    }
    if (hRes.pDrvPrivate) {
        auto *r = static_cast<GpuUmdResource *>(hRes.pDrvPrivate);
        if (!hHeap.pDrvPrivate && r->CpuBase && r->Device && r->Device->PvrCtx) {
            /* A placed resource: only its own image goes, others may use the memory. */
            if (r->Type != D3D12DDI_RT_BUFFER) {
                const SunxiD12Tex tex = TextureOf(r);
                r->Device->PvrBridge.Evict(r->Device->PvrCtx, r->CpuBase, 0u, &tex);
            } else if (r->IsReserved) {
                r->Device->PvrBridge.Evict(r->Device->PvrCtx, r->CpuBase, r->AllocBytes, nullptr);
            }
        }
        if (r->InResList && r->Device && !r->IsReserved) UnregisterVidMmResource(r->Device, r);
        if (r->IsReserved) {
            if (r->Device) InterlockedDecrement(&r->Device->NumReserved);
            if (r->Device) UnregisterVidMmResource(r->Device, r);
            if (r->TileMap) HeapFree(GetProcessHeap(), 0, r->TileMap);
            if (r->CpuBase) VirtualFree(r->CpuBase, 0, MEM_RELEASE);
        }
        memset(hRes.pDrvPrivate, 0, sizeof(GpuUmdResource));
    }
}

static HRESULT CollectKmtHandles(const D3D12DDI_HANDLE_AND_TYPE *objects, UINT count, D3DKMT_HANDLE *list, UINT &used)
{
    used = 0u;
    if (!count) return S_OK;
    if (!objects || count > 64u) return E_INVALIDARG;
    for (UINT i = 0u; i < count; ++i) {
        if (objects[i].Type == D3D12DDI_HT_HEAP && objects[i].Handle) {
            auto *r = static_cast<GpuUmdResource *>(objects[i].Handle);
            if (r->KmtAlloc) list[used++] = r->KmtAlloc;
        }
    }
    return S_OK;
}

HRESULT APIENTRY DdiMakeResident(D3D12DDI_HDEVICE hDev, D3D12DDIARG_MAKERESIDENT_0001 *args)
{
    if (!args) return E_INVALIDARG;
    D3DKMT_HANDLE handles[64];
    UINT used = 0u;
    HRESULT hr = CollectKmtHandles(args->pObjects, args->NumObjects, handles, used);
    if (FAILED(hr)) return hr;
    args->WaitMask = 0u;
    if (!used) return S_OK;
    return MakeResidentSync(static_cast<GpuUmdDevice *>(hDev.pDrvPrivate), handles, used, args->Flags);
}

HRESULT APIENTRY DdiEvict(D3D12DDI_HDEVICE hDev, CONST D3D12DDIARG_EVICT *args)
{
    if (!args) return E_INVALIDARG;
    auto *dev = static_cast<GpuUmdDevice *>(hDev.pDrvPrivate);
    D3DKMT_HANDLE handles[64];
    UINT used = 0u;
    HRESULT hr = CollectKmtHandles(args->pObjects, args->NumObjects, handles, used);
    if (FAILED(hr) || !used) return hr;
    D3DDDICB_EVICT req = {};
    req.NumAllocations = used;
    req.AllocationList = handles;
    req.Flags = args->Flags;
    return dev->KTCallbacks.pfnEvictCb(dev->hRTDevice.handle, &req);
}

D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY DdiCalcOpenedHeapAndResSizes(
    D3D12DDI_HDEVICE, CONST D3D12DDIARG_OPENHEAP_0003 *, D3D12DDI_HPROTECTEDRESOURCESESSION_0030)
{
    D3D12DDI_HEAP_AND_RESOURCE_SIZES sz = {};
    sz.Heap = sizeof(GpuUmdResource);
    sz.Resource = sizeof(GpuUmdResource);
    return sz;
}
HRESULT APIENTRY DdiOpenHeapAndResource(
    D3D12DDI_HDEVICE hDev, CONST D3D12DDIARG_OPENHEAP_0003 *pOpenHeap, D3D12DDI_HHEAP hHeap,
    D3D12DDI_HRTRESOURCE, D3D12DDI_HPROTECTEDRESOURCESESSION_0030, D3D12DDI_HRESOURCE hRes)
{
    auto *dev = static_cast<GpuUmdDevice *>(hDev.pDrvPrivate);
    auto *heap = static_cast<GpuUmdResource *>(hHeap.pDrvPrivate);
    auto *res = static_cast<GpuUmdResource *>(hRes.pDrvPrivate);
    if (!dev || !pOpenHeap || !pOpenHeap->NumAllocations || !pOpenHeap->pOpenAllocationInfo)
        return E_INVALIDARG;

    const auto &ai = pOpenHeap->pOpenAllocationInfo[0];
    if (!ai.hAllocation || !ai.pPrivateDriverData || ai.PrivateDriverDataSize < sizeof(SUNXI_WDDM_ALLOC_PRIV))
        return E_INVALIDARG;
    const auto *priv = static_cast<const SUNXI_WDDM_ALLOC_PRIV *>(ai.pPrivateDriverData);
    if (priv->magic != SUNXI_WDDM_ALLOC_MAGIC)
        return E_INVALIDARG;

    GpuUmdResource *dst = heap ? heap : res;
    if (!dst) return E_INVALIDARG;
    memset(dst, 0, sizeof(*dst));

    const DXGI_FORMAT fmt = static_cast<DXGI_FORMAT>(priv->dxgi_format);
    const UINT bpp = BytesPerPixel(fmt);
    const UINT w = priv->width ? priv->width : 1u;
    const UINT h = priv->height ? priv->height : 1u;
    const bool isTex2d = (fmt != DXGI_FORMAT_UNKNOWN) || (priv->height > 1u);
    const UINT rowPitch = isTex2d ? ((w * bpp + 255u) & ~255u) : w;
    UINT64 allocBytes = priv->size_bytes ? priv->size_bytes : (static_cast<UINT64>(rowPitch) * h);
    const UINT64 minCpuBytes = static_cast<UINT64>(rowPitch) * h;
    if (allocBytes < minCpuBytes) allocBytes = minCpuBytes;
    allocBytes = (allocBytes + kGpuPageBytes - 1ULL) & ~(kGpuPageBytes - 1ULL);

    dst->Device = dev;
    dst->KmtAlloc = ai.hAllocation;
    dst->AllocBytes = allocBytes;
    dst->LogicalBytes = priv->size_bytes ? priv->size_bytes : allocBytes;
    dst->Type = isTex2d ? D3D12DDI_RT_TEXTURE2D : D3D12DDI_RT_BUFFER;
    dst->Format = fmt;
    dst->Width = w;
    dst->Height = h;
    dst->DepthOrArraySize = priv->array_size ? priv->array_size : 1u;
    dst->MipLevels = priv->mip_levels ? priv->mip_levels : 1u;
    dst->RowPitch = rowPitch;
    dst->SharePitch = priv->pitch ? priv->pitch : ((w * bpp + 63u) & ~63u);
    dst->Bpp = bpp;
    dst->SampleCount = 1u;
    dst->ShareToken = priv->share_token;
    dst->IsOpened = true;
    dst->IsPresentable = (priv->flags & SUNXI_WDDM_ALLOC_PRESENTABLE) != 0u;

    /* Map GPUVA & make resident */
    D3DDDI_MAPGPUVIRTUALADDRESS map = {};
    map.hPagingQueue = dev->Paging.hPagingQueue;
    map.hAllocation = ai.hAllocation;
    map.SizeInPages = allocBytes >> 12;
    map.MinimumAddress = kMinGpuVa;
    map.MaximumAddress = kMaxGpuVa;
    map.Protection.Write = 1u;
    HRESULT hr = dev->KTCallbacks.pfnMapGpuVirtualAddressCb(dev->hRTDevice.handle, &map);
    if (SUCCEEDED(hr) || hr == E_PENDING) {
        dst->GpuVa = map.VirtualAddress;
        if (hr == E_PENDING) {
            hr = WaitSyncFromCpu(dev, dev->Paging.hSyncObject, map.PagingFenceValue);
        }
    }
    if (SUCCEEDED(hr)) {
        hr = MakeResidentSync(dev, &dst->KmtAlloc, 1u, {});
    }
    if (FAILED(hr)) {
        FreeVidMmResource(dst);
        return hr;
    }

    /* Try Lock2Cb first (works same-process); fall back to shadow VA for cross-process opens
     * where WDDM rejects Lock2Cb on opened allocations and GPU accesses the imported PowerVR BO. */
    D3DDDICB_LOCK2 lock = {};
    lock.hAllocation = ai.hAllocation;
    HRESULT hrLock = dev->KTCallbacks.pfnLock2Cb(dev->hRTDevice.handle, &lock);
    if (SUCCEEDED(hrLock) && lock.pData) {
        dst->CpuBase = lock.pData;
        dst->OpenedLocked = true;
    } else {
        dst->CpuBase = VirtualAlloc(nullptr, static_cast<SIZE_T>(allocBytes), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!dst->CpuBase) {
            FreeVidMmResource(dst);
            return E_OUTOFMEMORY;
        }
        dst->OpenedShadowCpu = true;
    }

    RegisterVidMmResource(dev, dst);

    /* Zero-copy PowerVR BO import by share_token (works both cross-process D3D12<->D3D12 and D3D11<->D3D12) */
    int irc = -99;
    if (dst->ShareToken && isTex2d && dev->PvrCtx && dev->PvrBridge.ShareImport) {
        irc = dev->PvrBridge.ShareImport(
            dev->PvrCtx, dst->CpuBase, dst->ShareToken,
            dst->Width, dst->Height, dst->SharePitch, dst->RowPitch, static_cast<UINT32>(dst->Format));
        if (irc != 0) {
            dst->ShareImportPending = true;
        }
    }

    if (heap && res) {
        *res = *heap;
        res->ListPrev = nullptr;
        res->ListNext = nullptr;
        res->InResList = false;
    }

    TraceFmt(L"sunxi_gpu_d3d12: OpenHeapAndRes OK tok=0x%llx %ux%u fmt=%u spitch=%u shadow=%u irc=%d va=0x%llx",
             static_cast<unsigned long long>(dst->ShareToken), dst->Width, dst->Height,
             static_cast<UINT>(dst->Format), dst->SharePitch, dst->OpenedShadowCpu ? 1u : 0u,
             irc, static_cast<unsigned long long>(dst->GpuVa));
    return S_OK;
}

D3D12DDI_GPU_VIRTUAL_ADDRESS APIENTRY DdiCheckResGpuVa(D3D12DDI_HDEVICE, D3D12DDI_HRESOURCE hRes)
{
    auto *r = static_cast<GpuUmdResource *>(hRes.pDrvPrivate);
    return r ? r->GpuVa : 0ULL;
}

VOID APIENTRY DdiCheckResAllocInfo(
    D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATERESOURCE_0003 *pDesc,
    D3D12DDI_RESOURCE_OPTIMIZATION_FLAGS, UINT32 alignReq, UINT,
    _Out_ D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *pOut)
{
    if (!pOut) return;
    memset(pOut, 0, sizeof(*pOut));
    UINT pitch = 0u;
    UINT64 align = (pDesc && pDesc->SampleDesc.Count > 1u) ? 4194304ULL : 65536ULL;
    if (alignReq > align && (alignReq & (alignReq - 1u)) == 0u) align = alignReq;
    const UINT64 rawSz = CalcResourceBytes(pDesc, &pitch);
    UINT64 reqSz = rawSz;
    if (pDesc && pDesc->Layout == D3D12DDI_TL_64KB_TILE_UNDEFINED_SWIZZLE) {
        GpuTileMeta tm = CalcResourceTileMetaRaw(
            pDesc->ResourceType, pDesc->Format, pDesc->Width, pDesc->Height ? pDesc->Height : 1u,
            pDesc->DepthOrArraySize ? pDesc->DepthOrArraySize : 1u,
            pDesc->MipLevels ? pDesc->MipLevels : 1u,
            pDesc->SampleDesc.Count > 1u ? pDesc->SampleDesc.Count : 1u);
        const UINT64 tiledSz = static_cast<UINT64>(tm.TotalTiles) * kTileBytes;
        if (tiledSz > reqSz) reqSz = tiledSz;
    }
    pOut->ResourceDataSize = (reqSz + align - 1ULL) & ~(align - 1ULL);
    pOut->ResourceDataAlignment = static_cast<UINT32>(align);
    pOut->AdditionalDataHeaderAlignment = 1u;
    pOut->AdditionalDataAlignment = 1u;
    pOut->Layout = (pDesc && (pDesc->ResourceType == D3D12DDI_RT_BUFFER || pDesc->Layout == D3D12DDI_TL_ROW_MAJOR))
        ? D3D12DDI_TL_ROW_MAJOR
        : D3D12DDI_TL_64KB_TILE_UNDEFINED_SWIZZLE;
}
template <typename CreateResT>
static VOID DdiCheckResAllocInfoImpl(
    CONST CreateResT *pDesc, UINT32 alignReq,
    _Out_ D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *pOut)
{
    if (!pOut) return;
    memset(pOut, 0, sizeof(*pOut));
    UINT pitch = 0u;
    UINT64 align = (pDesc && pDesc->SampleDesc.Count > 1u) ? 4194304ULL : 65536ULL;
    if (alignReq > align && (alignReq & (alignReq - 1u)) == 0u) align = alignReq;
    const UINT64 rawSz = CalcResourceBytes(pDesc, &pitch);
    UINT64 reqSz = rawSz;
    if (pDesc && pDesc->Layout == D3D12DDI_TL_64KB_TILE_UNDEFINED_SWIZZLE) {
        GpuTileMeta tm = CalcResourceTileMetaRaw(
            pDesc->ResourceType, pDesc->Format, pDesc->Width, pDesc->Height ? pDesc->Height : 1u,
            pDesc->DepthOrArraySize ? pDesc->DepthOrArraySize : 1u,
            pDesc->MipLevels ? pDesc->MipLevels : 1u,
            pDesc->SampleDesc.Count > 1u ? pDesc->SampleDesc.Count : 1u);
        const UINT64 tiledSz = static_cast<UINT64>(tm.TotalTiles) * kTileBytes;
        if (tiledSz > reqSz) reqSz = tiledSz;
    }
    pOut->ResourceDataSize = (reqSz + align - 1ULL) & ~(align - 1ULL);
    pOut->ResourceDataAlignment = static_cast<UINT32>(align);
    pOut->AdditionalDataHeaderAlignment = 1u;
    pOut->AdditionalDataAlignment = 1u;
    pOut->Layout = (pDesc && (pDesc->ResourceType == D3D12DDI_RT_BUFFER || pDesc->Layout == D3D12DDI_TL_ROW_MAJOR))
        ? D3D12DDI_TL_ROW_MAJOR
        : D3D12DDI_TL_64KB_TILE_UNDEFINED_SWIZZLE;
}
VOID APIENTRY DdiCheckResAllocInfo0075(
    D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATERESOURCE_0075 *pDesc,
    D3D12DDI_RESOURCE_OPTIMIZATION_FLAGS, UINT32 alignReq, UINT,
    _Out_ D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *pOut)
{
    DdiCheckResAllocInfoImpl(pDesc, alignReq, pOut);
}
VOID APIENTRY DdiCheckResAllocInfo0088(
    D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATERESOURCE_0088 *pDesc,
    D3D12DDI_RESOURCE_OPTIMIZATION_FLAGS, UINT32 alignReq, UINT,
    _Out_ D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *pOut)
{
    DdiCheckResAllocInfoImpl(pDesc, alignReq, pOut);
}

VOID APIENTRY DdiCheckSubresInfo(D3D12DDI_HDEVICE, D3D12DDI_HRESOURCE hRes, UINT subresIdx, _Out_ D3D12DDI_SUBRESOURCE_INFO *pInfo)
{
    auto *r = static_cast<GpuUmdResource *>(hRes.pDrvPrivate);
    if (!pInfo) return;
    memset(pInfo, 0, sizeof(*pInfo));
    if (r) {
        GpuSubresLayout sl = CalcResourceSubresLayout(r, subresIdx);
        pInfo->Offset = sl.Offset;
        pInfo->RowStride = sl.RowPitch;
        pInfo->DepthStride = sl.SlicePitch;
    } else {
        pInfo->Offset = 0ULL;
        pInfo->RowStride = 256ULL;
        pInfo->DepthStride = 256ULL;
    }
}

VOID APIENTRY DdiCheckExistingResAllocInfo(D3D12DDI_HDEVICE, D3D12DDI_HRESOURCE hRes, _Out_ D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *pOut)
{
    auto *r = static_cast<GpuUmdResource *>(hRes.pDrvPrivate);
    if (!pOut) return;
    memset(pOut, 0, sizeof(*pOut));
    const UINT64 align = (r && r->SampleCount > 1u) ? 4194304ULL : 65536ULL;
    const UINT64 rawSz = r ? r->AllocBytes : align;
    pOut->ResourceDataSize = (rawSz + align - 1ULL) & ~(align - 1ULL);
    pOut->ResourceDataAlignment = static_cast<UINT32>(align);
    pOut->AdditionalDataHeaderAlignment = 1u;
    pOut->AdditionalDataAlignment = 1u;
    pOut->Layout = (r && r->Type == D3D12DDI_RT_BUFFER)
        ? D3D12DDI_TL_ROW_MAJOR
        : D3D12DDI_TL_64KB_TILE_UNDEFINED_SWIZZLE;
}

HRESULT APIENTRY DdiOfferResources(D3D12DDI_HDEVICE, CONST D3D12DDIARG_OFFERRESOURCES *) { return S_OK; }
HRESULT APIENTRY DdiReclaimResources(D3D12DDI_HDEVICE, D3D12DDIARG_RECLAIMRESOURCES_0001 *) { return S_OK; }
UINT APIENTRY DdiGetImplicitPhysAdapterMask(D3D12DDI_HDEVICE) { return 1u; }
UINT APIENTRY DdiGetPresentPrivSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_PRESENT_0001 *) { return 0u; }
VOID APIENTRY DdiQueryNodeMap(D3D12DDI_HDEVICE, UINT numPhysical, _Out_writes_(numPhysical) UINT *pNodeMap)
{
    for (UINT i = 0u; i < numPhysical; ++i) pNodeMap[i] = 0u;
}
D3DKMT_HANDLE APIENTRY DdiCheckResAllocHandle(D3D12DDI_HDEVICE, D3D12DDI_HRESOURCE hRes)
{
    auto *r = static_cast<GpuUmdResource *>(hRes.pDrvPrivate);
    return r ? r->KmtAlloc : 0u;
}

} // namespace sunxi_d3d12
