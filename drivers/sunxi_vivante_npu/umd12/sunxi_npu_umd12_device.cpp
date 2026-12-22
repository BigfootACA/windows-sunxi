/* SPDX-License-Identifier: GPL-2.0-or-later */
/* A733 D3D12 compute UMD device core DDIs and KMT buffer/residency management. */
#include "npu_umd12_internal.h"

static inline size_t MinSize(size_t a, size_t b) { return (a < b) ? a : b; }

HRESULT WaitFence(NpuUmdDevice *dev, D3DKMT_HANDLE fence, UINT64 value)
{
    D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU wait = {};
    wait.ObjectCount = 1;
    wait.ObjectHandleArray = &fence;
    wait.FenceValueArray = &value;
    return dev->KTCallbacks.pfnWaitForSynchronizationObjectFromCpuCb(dev->hRTDevice.handle, &wait);
}

static HRESULT Resident(NpuUmdDevice *dev, const D3DKMT_HANDLE *handles, UINT count,
                        D3DDDI_MAKERESIDENT_FLAGS flags)
{
    D3DDDI_MAKERESIDENT request = {};
    request.hPagingQueue = dev->Paging.hPagingQueue;
    request.NumAllocations = count;
    request.AllocationList = handles;
    request.Flags = flags;
    HRESULT hr = dev->KTCallbacks.pfnMakeResidentCb(dev->hRTDevice.handle, &request);
    if (hr == E_PENDING) hr = WaitFence(dev, dev->Paging.hSyncObject, request.PagingFenceValue);
    return hr;
}

void ReleaseBuffer(NpuUmdHeapResource *resource)
{
    if (!resource || !resource->KmtAlloc) return;
    auto *dev = resource->Device;
    const auto &cb = dev->KTCallbacks;
    if (resource->CpuBase) {
        D3DDDICB_UNLOCK2 unlock = {};
        unlock.hAllocation = resource->KmtAlloc;
        cb.pfnUnlock2Cb(dev->hRTDevice.handle, &unlock);
    }
    if (resource->GpuVa) {
        D3DDDICB_FREEGPUVIRTUALADDRESS release = {};
        release.BaseAddress = resource->GpuVa;
        release.Size = resource->SizeBytes;
        cb.pfnFreeGpuVirtualAddressCb(dev->hRTDevice.handle, &release);
    }
    D3D12DDICB_DEALLOCATE_0022 dealloc = {};
    dealloc.NumAllocations = 1;
    dealloc.HandleList = &resource->KmtAlloc;
    dev->UMCallbacks.pfnDeallocateCb(dev->hRTDevice, &dealloc);
    *resource = {};
}

HRESULT AllocateBuffer(NpuUmdDevice *dev, UINT64 bytes, NpuUmdHeapResource *resource)
{
    if (!bytes || bytes > dev->Adapter->Info.SharedSysMemBytes) return E_INVALIDARG;
    const auto &cb = dev->KTCallbacks;
    SUNXI_NPU_ALLOC_PRIVATE_DATA data = {};
    data.Magic = SUNXI_NPU_UAPI_MAGIC;
    data.Version = SUNXI_NPU_UAPI_VERSION;
    data.Flags = SUNXI_NPU_ALLOC_FLAG_TENSOR;
    data.Alignment = 4096;
    data.SizeBytes = (bytes + 4095u) & ~4095ULL;
    // DDI 0052 routes allocations through the D3D12 core layer.
    D3D12DDI_ALLOCATION_INFO_0022 info = {};
    info.pPrivateDriverData = &data;
    info.PrivateDriverDataSize = sizeof(data);
    D3D12DDICB_ALLOCATE_0022 alloc = {};
    alloc.pAllocationInfo = &info;
    alloc.NumAllocations = 1;
    HRESULT hr = dev->UMCallbacks.pfnAllocateCb(dev->hRTDevice, &alloc);
    if (FAILED(hr)) return hr;
    *resource = {};
    resource->Device = dev;
    resource->SizeBytes = data.SizeBytes;
    resource->KmtAlloc = info.hAllocation;
    D3DDDI_MAPGPUVIRTUALADDRESS map = {};
    map.hPagingQueue = dev->Paging.hPagingQueue;
    map.hAllocation = info.hAllocation;
    map.SizeInPages = data.SizeBytes >> 12;
    map.MinimumAddress = 0x02000000;
    map.MaximumAddress = 0xffffffff;
    map.Protection.Write = 1;
    hr = cb.pfnMapGpuVirtualAddressCb(dev->hRTDevice.handle, &map);
    if (SUCCEEDED(hr) || hr == E_PENDING) {
        resource->GpuVa = map.VirtualAddress;
        if (hr == E_PENDING) hr = WaitFence(dev, dev->Paging.hSyncObject, map.PagingFenceValue);
        if (SUCCEEDED(hr) && !resource->GpuVa) hr = E_FAIL;
    }
    if (SUCCEEDED(hr)) hr = Resident(dev, &resource->KmtAlloc, 1, {});
    if (SUCCEEDED(hr)) {
        D3DDDICB_LOCK2 lock = {};
        lock.hAllocation = info.hAllocation;
        hr = cb.pfnLock2Cb(dev->hRTDevice.handle, &lock);
        if (SUCCEEDED(hr)) {
            resource->CpuBase = lock.pData;
            if (!lock.pData) hr = E_FAIL;
        }
    }
    if (FAILED(hr)) ReleaseBuffer(resource);
    return hr;
}

static void ReleaseQueue(NpuUmdCommandQueue *q)
{
    auto *dev = q->Device;
    if (q->KmtContext) {
        D3DDDICB_DESTROYCONTEXT destroy = {};
        destroy.hContext = q->KmtContext;
        dev->UMCallbacks.pfnDestroyContextCb(q->RuntimeQueue, &destroy);
    }
    if (q->Fence) {
        D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT destroy = {};
        destroy.hSyncObject = q->Fence;
        dev->KTCallbacks.pfnDestroySynchronizationObjectCb(dev->hRTDevice.handle, &destroy);
    }
    // Context teardown retires any outstanding packet references before
    // the VA mappings and their storage are returned to VidMm.
    while (q->Command.next) {
        auto *p = q->Command.next;
        q->Command.next = p->next;
        ReleaseBuffer(&p->memory);
        free(p);
    }
    ReleaseBuffer(&q->Command.memory);
    *q = {};
}

/* ---------- Device Core DDI (0052) ---------- */

static VOID APIENTRY DdiCheckFormatSupport(D3D12DDI_HDEVICE hDevice, DXGI_FORMAT fmt, _Out_ UINT *pSupport)
{
    if (!pSupport) return;
    const auto *device = static_cast<const NpuUmdDevice *>(hDevice.pDrvPrivate);
    const bool writes = device && device->Adapter &&
        (device->Adapter->Info.Capabilities & SUNXI_NPU_CAP_ORDERED_FILL);
    switch (fmt) {
    case DXGI_FORMAT_UNKNOWN:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SINT:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
        *pSupport = D3D12DDI_FORMAT_SUPPORT_BUFFER |
                    D3D12DDI_FORMAT_SUPPORT_UAV_READS |
                    (writes ? D3D12DDI_FORMAT_SUPPORT_UAV_WRITES : 0u);
        break;
    default:
        *pSupport = D3D12DDI_FORMAT_SUPPORT_BUFFER;
        break;
    }
}

static VOID APIENTRY DdiCheckMultisampleQualityLevels(
    D3D12DDI_HDEVICE, DXGI_FORMAT, UINT sampleCount, D3D12DDI_MULTISAMPLE_QUALITY_LEVEL_FLAGS, _Out_ UINT *pNum)
{
    if (pNum) *pNum = (sampleCount == 1u) ? 1u : 0u;
}

static VOID APIENTRY DdiGetMipPacking(
    D3D12DDI_HDEVICE, D3D12DDI_HRESOURCE, _Out_ UINT *pNumPackedMips, _Out_ UINT *pNumTilesForPackedMips)
{
    if (pNumPackedMips) *pNumPackedMips = 0u;
    if (pNumTilesForPackedMips) *pNumTilesForPackedMips = 0u;
}

/* Dummy graphics state objects (unused on ComputeOnly, provided for DDI completeness) */
static SIZE_T APIENTRY DdiCalcDummySize1(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATEELEMENTLAYOUT_0010 *) { return sizeof(NpuUmdDummyObj); }
static VOID   APIENTRY DdiCreateElemLayout(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATEELEMENTLAYOUT_0010 *, D3D12DDI_HELEMENTLAYOUT) {}
static VOID   APIENTRY DdiDestroyElemLayout(D3D12DDI_HDEVICE, D3D12DDI_HELEMENTLAYOUT) {}

static SIZE_T APIENTRY DdiCalcBlendSize(D3D12DDI_HDEVICE, CONST D3D12DDI_BLEND_DESC_0010 *) { return sizeof(NpuUmdDummyObj); }
static VOID   APIENTRY DdiCreateBlend(D3D12DDI_HDEVICE, CONST D3D12DDI_BLEND_DESC_0010 *, D3D12DDI_HBLENDSTATE) {}
static VOID   APIENTRY DdiDestroyBlend(D3D12DDI_HDEVICE, D3D12DDI_HBLENDSTATE) {}

static SIZE_T APIENTRY DdiCalcDsSize(D3D12DDI_HDEVICE, CONST D3D12DDI_DEPTH_STENCIL_DESC_0025 *) { return sizeof(NpuUmdDummyObj); }
static VOID   APIENTRY DdiCreateDs(D3D12DDI_HDEVICE, CONST D3D12DDI_DEPTH_STENCIL_DESC_0025 *, D3D12DDI_HDEPTHSTENCILSTATE) {}
static VOID   APIENTRY DdiDestroyDs(D3D12DDI_HDEVICE, D3D12DDI_HDEPTHSTENCILSTATE) {}

static SIZE_T APIENTRY DdiCalcRastSize(D3D12DDI_HDEVICE, CONST D3D12DDI_RASTERIZER_DESC_0010 *) { return sizeof(NpuUmdDummyObj); }
static VOID   APIENTRY DdiCreateRast(D3D12DDI_HDEVICE, CONST D3D12DDI_RASTERIZER_DESC_0010 *, D3D12DDI_HRASTERIZERSTATE) {}
static VOID   APIENTRY DdiDestroyRast(D3D12DDI_HDEVICE, D3D12DDI_HRASTERIZERSTATE) {}

static SIZE_T APIENTRY DdiCalcShaderSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_SHADER_0026 *) { return sizeof(NpuUmdDummyObj); }
static VOID   APIENTRY DdiCreateShader(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_SHADER_0026 *, D3D12DDI_HSHADER) {}
static SIZE_T APIENTRY DdiCalcGsSoSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_GEOMETRY_SHADER_WITH_STREAM_OUTPUT_0026 *) { return sizeof(NpuUmdDummyObj); }
static VOID   APIENTRY DdiCreateGsSo(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_GEOMETRY_SHADER_WITH_STREAM_OUTPUT_0026 *, D3D12DDI_HSHADER) {}
static VOID   APIENTRY DdiDestroyShader(D3D12DDI_HDEVICE, D3D12DDI_HSHADER) {}

/* Command Queue */
static SIZE_T APIENTRY DdiCalcCmdQueueSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATECOMMANDQUEUE_0050 *)
{
    return sizeof(NpuUmdCommandQueue);
}

static HRESULT APIENTRY DdiCreateCmdQueue(
    D3D12DDI_HDEVICE hDev,
    CONST D3D12DDIARG_CREATECOMMANDQUEUE_0050 *pArgs,
    D3D12DDI_HCOMMANDQUEUE hQueue,
    D3D12DDI_HRTCOMMANDQUEUE runtimeQueue)
{
    auto *dev = static_cast<NpuUmdDevice *>(hDev.pDrvPrivate);
    auto *q = static_cast<NpuUmdCommandQueue *>(hQueue.pDrvPrivate);
    memset(q, 0, sizeof(*q));
    q->Device = dev;
    // D3D12 needs the association between queue and context to signal
    // application fences. A device-wide context does not establish it.
    q->RuntimeQueue = runtimeQueue;
    if (pArgs) {
        q->Flags = pArgs->QueueFlags;
        q->NodeMask = pArgs->NodeMask;
    }
    D3DDDICB_CREATECONTEXTVIRTUAL ctx = {};
    ctx.EngineAffinity = 1;
    HRESULT hr = dev->UMCallbacks.pfnCreateContextVirtualCb(runtimeQueue, &ctx);
    if (FAILED(hr)) return hr;
    q->KmtContext = ctx.hContext;
    D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 sync = {};
    sync.Info.Type = D3DDDI_MONITORED_FENCE;
    hr = dev->KTCallbacks.pfnCreateSynchronizationObject2Cb(dev->hRTDevice.handle, &sync);
    if (SUCCEEDED(hr)) {
        q->Fence = sync.hSyncObject;
        if (dev->Adapter->Info.Capabilities & SUNXI_NPU_CAP_ORDERED_COPY) {
            q->Progress = static_cast<const volatile UINT64 *>(sync.Info.MonitoredFence.FenceValueCPUVirtualAddress);
            // Never mix synchronous and asynchronous waits on one adapter.
            if (!q->Progress) hr = DXGI_ERROR_UNSUPPORTED;
        }
        if (SUCCEEDED(hr)) hr = AllocateBuffer(dev, GpuPageBytes, &q->Command.memory);
    }
    if (FAILED(hr)) ReleaseQueue(q);
    return hr;
}

static VOID APIENTRY DdiDestroyCmdQueue(D3D12DDI_HDEVICE, D3D12DDI_HCOMMANDQUEUE queue)
{
    ReleaseQueue(static_cast<NpuUmdCommandQueue *>(queue.pDrvPrivate));
}

/* Command Pool */
static SIZE_T APIENTRY DdiCalcCmdPoolSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_COMMAND_POOL_0040 *)
{
    return sizeof(NpuUmdCommandPool);
}

static HRESULT APIENTRY DdiCreateCmdPool(
    D3D12DDI_HDEVICE hDev,
    CONST D3D12DDIARG_CREATE_COMMAND_POOL_0040 *pArgs,
    D3D12DDI_HCOMMANDPOOL_0040 hPool)
{
    auto *pool = static_cast<NpuUmdCommandPool *>(hPool.pDrvPrivate);
    memset(pool, 0, sizeof(*pool));
    pool->Device = static_cast<NpuUmdDevice *>(hDev.pDrvPrivate);
    if (pArgs) pool->NodeMask = 1u;
    return S_OK;
}

static VOID APIENTRY DdiDestroyCmdPool(D3D12DDI_HDEVICE, D3D12DDI_HCOMMANDPOOL_0040) {}
static VOID APIENTRY DdiResetCmdPool(D3D12DDI_HDEVICE, D3D12DDI_HCOMMANDPOOL_0040) {}

/* Pipeline State */
static SIZE_T APIENTRY DdiCalcPsoSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_PIPELINE_STATE_0033 *) { return sizeof(NpuUmdDummyObj); }
static HRESULT APIENTRY DdiCreatePso(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_PIPELINE_STATE_0033 *, D3D12DDI_HPIPELINESTATE, D3D12DDI_HRTPIPELINESTATE) { return S_OK; }
static VOID APIENTRY DdiDestroyPso(D3D12DDI_HDEVICE, D3D12DDI_HPIPELINESTATE) {}

/* Command List */
static SIZE_T APIENTRY DdiCalcCmdListSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_COMMAND_LIST_0040 *)
{
    return sizeof(NpuUmdCommandList);
}

static HRESULT APIENTRY DdiCreateCmdList(
    D3D12DDI_HDEVICE hDev,
    CONST D3D12DDIARG_CREATE_COMMAND_LIST_0040 *,
    D3D12DDI_HCOMMANDLIST hCl,
    D3D12DDI_HRTCOMMANDLIST rtList)
{
    auto *cl = static_cast<NpuUmdCommandList *>(hCl.pDrvPrivate);
    memset(cl, 0, sizeof(*cl));
    cl->Device = static_cast<NpuUmdDevice *>(hDev.pDrvPrivate);
    auto *dev = cl->Device;
    if (!dev || !dev->Adapter || !dev->UMCallbacks.pfnSetCommandListDDITableCb ||
        !dev->Adapter->CommandListTable.handle) return E_INVALIDARG;
    dev->UMCallbacks.pfnSetCommandListDDITableCb(rtList, dev->Adapter->CommandListTable);
    return S_OK;
}

static VOID APIENTRY DdiDestroyCmdList(D3D12DDI_HDEVICE, D3D12DDI_HCOMMANDLIST) {}

/* Fence */
static SIZE_T APIENTRY DdiCalcFenceSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_FENCE *)
{
    return sizeof(NpuUmdFence);
}

static HRESULT APIENTRY DdiCreateFence(D3D12DDI_HDEVICE hDev, D3D12DDI_HFENCE hFence, CONST D3D12DDIARG_CREATE_FENCE *)
{
    auto *f = static_cast<NpuUmdFence *>(hFence.pDrvPrivate);
    memset(f, 0, sizeof(*f));
    f->Device = static_cast<NpuUmdDevice *>(hDev.pDrvPrivate);
    f->Value = 0ULL;
    return S_OK;
}

static VOID APIENTRY DdiDestroyFence(D3D12DDI_HDEVICE, D3D12DDI_HFENCE) {}

/* Descriptor Heap */
static SIZE_T APIENTRY DdiCalcDescHeapSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 *)
{
    return sizeof(NpuUmdDescriptorHeap);
}

static HRESULT APIENTRY DdiCreateDescHeap(
    D3D12DDI_HDEVICE hDev,
    CONST D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 *pArgs,
    D3D12DDI_HDESCRIPTORHEAP hHeap)
{
    auto *dh = static_cast<NpuUmdDescriptorHeap *>(hHeap.pDrvPrivate);
    memset(dh, 0, sizeof(*dh));
    dh->Device = static_cast<NpuUmdDevice *>(hDev.pDrvPrivate);
    dh->NumDescriptors = (pArgs && pArgs->NumDescriptors > 0u) ? pArgs->NumDescriptors : 1u;
    dh->Storage = static_cast<BYTE *>(calloc(dh->NumDescriptors, kDescriptorSizeBytes));
    return dh->Storage ? S_OK : E_OUTOFMEMORY;
}

static VOID APIENTRY DdiDestroyDescHeap(D3D12DDI_HDEVICE, D3D12DDI_HDESCRIPTORHEAP hHeap)
{
    auto *dh = static_cast<NpuUmdDescriptorHeap *>(hHeap.pDrvPrivate);
    if (dh && dh->Storage) {
        free(dh->Storage);
        dh->Storage = nullptr;
    }
}

static UINT APIENTRY DdiGetDescSize(D3D12DDI_HDEVICE, D3D12DDI_DESCRIPTOR_HEAP_TYPE) { return kDescriptorSizeBytes; }

static D3D12DDI_CPU_DESCRIPTOR_HANDLE APIENTRY DdiGetCpuDescStart(D3D12DDI_HDEVICE, D3D12DDI_HDESCRIPTORHEAP hHeap)
{
    auto *dh = static_cast<NpuUmdDescriptorHeap *>(hHeap.pDrvPrivate);
    D3D12DDI_CPU_DESCRIPTOR_HANDLE h = {};
    h.ptr = reinterpret_cast<SIZE_T>(dh ? dh->Storage : nullptr);
    return h;
}

static D3D12DDI_GPU_DESCRIPTOR_HANDLE APIENTRY DdiGetGpuDescStart(D3D12DDI_HDEVICE, D3D12DDI_HDESCRIPTORHEAP hHeap)
{
    auto *dh = static_cast<NpuUmdDescriptorHeap *>(hHeap.pDrvPrivate);
    D3D12DDI_GPU_DESCRIPTOR_HANDLE h = {};
    h.ptr = static_cast<UINT64>(reinterpret_cast<uintptr_t>(dh ? dh->Storage : nullptr));
    return h;
}

static VOID APIENTRY DdiCreateSrv(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 *pDesc, D3D12DDI_CPU_DESCRIPTOR_HANDLE dst)
{
    if (pDesc && dst.ptr) {
        memcpy(reinterpret_cast<void *>(dst.ptr), pDesc, MinSize(sizeof(*pDesc), kDescriptorSizeBytes));
    }
}

static VOID APIENTRY DdiCreateCbv(D3D12DDI_HDEVICE, CONST D3D12DDI_CONSTANT_BUFFER_VIEW_DESC *pDesc, D3D12DDI_CPU_DESCRIPTOR_HANDLE dst)
{
    if (pDesc && dst.ptr) {
        memcpy(reinterpret_cast<void *>(dst.ptr), pDesc, MinSize(sizeof(*pDesc), kDescriptorSizeBytes));
    }
}

static VOID APIENTRY DdiCreateSampler(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_SAMPLER *, D3D12DDI_CPU_DESCRIPTOR_HANDLE) {}

static VOID APIENTRY DdiCreateUav(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 *pDesc, D3D12DDI_CPU_DESCRIPTOR_HANDLE dst)
{
    if (pDesc && dst.ptr) {
        memcpy(reinterpret_cast<void *>(dst.ptr), pDesc, MinSize(sizeof(*pDesc), kDescriptorSizeBytes));
    }
}

static VOID APIENTRY DdiCreateRtv(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002 *, D3D12DDI_CPU_DESCRIPTOR_HANDLE) {}
static VOID APIENTRY DdiCreateDsv(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_DEPTH_STENCIL_VIEW *, D3D12DDI_CPU_DESCRIPTOR_HANDLE) {}

static VOID APIENTRY DdiCopyDescriptors(
    D3D12DDI_HDEVICE,
    UINT numDstRanges,
    CONST D3D12DDI_CPU_DESCRIPTOR_HANDLE *pDstStarts,
    CONST UINT *pDstSizes,
    UINT numSrcRanges,
    CONST D3D12DDI_CPU_DESCRIPTOR_HANDLE *pSrcStarts,
    CONST UINT *pSrcSizes,
    D3D12DDI_DESCRIPTOR_HEAP_TYPE)
{
    UINT di = 0u, doff = 0u, si = 0u, soff = 0u;
    while (di < numDstRanges && si < numSrcRanges) {
        UINT drem = (pDstSizes ? pDstSizes[di] : 1u) - doff;
        UINT srem = (pSrcSizes ? pSrcSizes[si] : 1u) - soff;
        UINT cnt = (drem < srem) ? drem : srem;
        if (cnt > 0u && pDstStarts[di].ptr && pSrcStarts[si].ptr) {
            memcpy(
                reinterpret_cast<BYTE *>(pDstStarts[di].ptr) + static_cast<SIZE_T>(doff) * kDescriptorSizeBytes,
                reinterpret_cast<const BYTE *>(pSrcStarts[si].ptr) + static_cast<SIZE_T>(soff) * kDescriptorSizeBytes,
                static_cast<SIZE_T>(cnt) * kDescriptorSizeBytes);
        }
        doff += cnt; soff += cnt;
        if (doff >= (pDstSizes ? pDstSizes[di] : 1u)) { ++di; doff = 0u; }
        if (soff >= (pSrcSizes ? pSrcSizes[si] : 1u)) { ++si; soff = 0u; }
    }
}

static VOID APIENTRY DdiCopyDescriptorsSimple(
    D3D12DDI_HDEVICE,
    UINT numDescriptors,
    D3D12DDI_CPU_DESCRIPTOR_HANDLE dstStart,
    D3D12DDI_CPU_DESCRIPTOR_HANDLE srcStart,
    D3D12DDI_DESCRIPTOR_HEAP_TYPE)
{
    if (numDescriptors > 0u && dstStart.ptr && srcStart.ptr) {
        memcpy(
            reinterpret_cast<void *>(dstStart.ptr),
            reinterpret_cast<const void *>(srcStart.ptr),
            static_cast<SIZE_T>(numDescriptors) * kDescriptorSizeBytes);
    }
}

/* Root Signature */
static SIZE_T APIENTRY DdiCalcRootSigSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_ROOT_SIGNATURE_0013 *) { return sizeof(NpuUmdDummyObj); }
static HRESULT APIENTRY DdiCreateRootSig(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_ROOT_SIGNATURE_0013 *, D3D12DDI_HROOTSIGNATURE) { return S_OK; }
static VOID APIENTRY DdiDestroyRootSig(D3D12DDI_HDEVICE, D3D12DDI_HROOTSIGNATURE) {}

/* Heap & Resource */
static HRESULT APIENTRY DdiMapHeap(D3D12DDI_HDEVICE, D3D12DDI_HHEAP hHeap, _Out_ VOID **ppData)
{
    auto *hr = static_cast<NpuUmdHeapResource *>(hHeap.pDrvPrivate);
    if (ppData) *ppData = hr ? hr->CpuBase : nullptr;
    return (hr && hr->CpuBase) ? S_OK : E_FAIL;
}

static VOID APIENTRY DdiUnmapHeap(D3D12DDI_HDEVICE, D3D12DDI_HHEAP) {}

static D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY DdiCalcHeapAndResSizes(
    D3D12DDI_HDEVICE,
    CONST D3D12DDIARG_CREATEHEAP_0001 *,
    CONST D3D12DDIARG_CREATERESOURCE_0003 *,
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030)
{
    D3D12DDI_HEAP_AND_RESOURCE_SIZES sz = {};
    sz.Heap = sizeof(NpuUmdHeapResource);
    sz.Resource = sizeof(NpuUmdHeapResource);
    return sz;
}

static HRESULT APIENTRY DdiCreateHeapAndResource(
    D3D12DDI_HDEVICE hDev,
    CONST D3D12DDIARG_CREATEHEAP_0001 *pCreateHeap,
    D3D12DDI_HHEAP hHeap,
    D3D12DDI_HRTRESOURCE,
    CONST D3D12DDIARG_CREATERESOURCE_0003 *pCreateRes,
    CONST D3D12DDI_CLEAR_VALUES *,
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030,
    D3D12DDI_HRESOURCE hRes)
{
    auto *dev = static_cast<NpuUmdDevice *>(hDev.pDrvPrivate);
    auto *heap = static_cast<NpuUmdHeapResource *>(hHeap.pDrvPrivate);
    auto *res = static_cast<NpuUmdHeapResource *>(hRes.pDrvPrivate);
    if (!dev || !pCreateHeap || !heap) return DXGI_ERROR_UNSUPPORTED;
    if (pCreateRes && (!res || pCreateRes->ResourceType != D3D12DDI_RT_BUFFER ||
                       pCreateRes->Width > pCreateHeap->ByteSize)) return DXGI_ERROR_UNSUPPORTED;
    // The runtime uses UINT64_MAX for the implicit heap of a committed
    // resource. AllocateBuffer rounds the buffer's byte width to pages.
    const UINT64 bytes = pCreateRes && pCreateHeap->ByteSize == UINT64_MAX
        ? pCreateRes->Width : pCreateHeap->ByteSize;
    HRESULT hr = AllocateBuffer(dev, bytes, heap);
    if (SUCCEEDED(hr) && pCreateRes) {
        *res = *heap;
        // Keep the allocation rounded for teardown, but copy only the
        // application's resource bytes, never the final page padding.
        res->SizeBytes = pCreateRes->Width;
    }
    return hr;
}

static VOID APIENTRY DdiDestroyHeapAndResource(D3D12DDI_HDEVICE, D3D12DDI_HHEAP heap,
                                              D3D12DDI_HRESOURCE res)
{
    // Committed resources borrow their heap's one mapping and allocation.
    ReleaseBuffer(static_cast<NpuUmdHeapResource *>(heap.pDrvPrivate));
    if (res.pDrvPrivate) *static_cast<NpuUmdHeapResource *>(res.pDrvPrivate) = {};
}

static HRESULT GetHandles(const D3D12DDI_HANDLE_AND_TYPE *objects, UINT count, D3DKMT_HANDLE *list, UINT &used)
{
    used = 0;
    if (!count) return S_OK;
    if (!objects || count > 64) return E_INVALIDARG;
    for (UINT i = 0; i < count; ++i) {
        // These objects have UMD metadata only. GPUVA operations capture
        // the validated view and address when recorded. Residency and
        // eviction apply to the underlying KMT resource heaps separately.
        if (objects[i].Handle && (objects[i].Type == D3D12DDI_HT_METACOMMAND ||
            objects[i].Type == D3D12DDI_HT_DESCRIPTOR_HEAP)) continue;
        if (objects[i].Type != D3D12DDI_HT_HEAP || !objects[i].Handle)
            return DXGI_ERROR_UNSUPPORTED;
        list[used++] = static_cast<NpuUmdHeapResource *>(objects[i].Handle)->KmtAlloc;
    }
    return S_OK;
}

static HRESULT APIENTRY DdiMakeResident(D3D12DDI_HDEVICE device, D3D12DDIARG_MAKERESIDENT_0001 *args)
{
    if (!args) return E_INVALIDARG;
    D3DKMT_HANDLE handles[64];
    UINT used;
    HRESULT hr = GetHandles(args->pObjects, args->NumObjects, handles, used);
    if (FAILED(hr)) return hr;
    args->WaitMask = 0;
    if (!used) return S_OK;
    return Resident(static_cast<NpuUmdDevice *>(device.pDrvPrivate), handles, used, args->Flags);
}

static HRESULT APIENTRY DdiEvict(D3D12DDI_HDEVICE device, CONST D3D12DDIARG_EVICT *args)
{
    if (!args) return E_INVALIDARG;
    auto *dev = static_cast<NpuUmdDevice *>(device.pDrvPrivate);
    D3DKMT_HANDLE handles[64];
    UINT used;
    HRESULT hr = GetHandles(args->pObjects, args->NumObjects, handles, used);
    if (FAILED(hr) || !used) return hr;
    D3DDDICB_EVICT request = {};
    request.NumAllocations = used;
    request.AllocationList = handles;
    request.Flags = args->Flags;
    return dev->KTCallbacks.pfnEvictCb(dev->hRTDevice.handle, &request);
}

static D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY DdiCalcOpenedHeapAndResSizes(
    D3D12DDI_HDEVICE, CONST D3D12DDIARG_OPENHEAP_0003 *, D3D12DDI_HPROTECTEDRESOURCESESSION_0030)
{
    D3D12DDI_HEAP_AND_RESOURCE_SIZES sz = {};
    sz.Heap = sizeof(NpuUmdHeapResource);
    sz.Resource = sizeof(NpuUmdHeapResource);
    return sz;
}

static HRESULT APIENTRY DdiOpenHeapAndResource(
    D3D12DDI_HDEVICE, CONST D3D12DDIARG_OPENHEAP_0003 *, D3D12DDI_HHEAP,
    D3D12DDI_HRTRESOURCE, D3D12DDI_HPROTECTEDRESOURCESESSION_0030, D3D12DDI_HRESOURCE)
{
    return DXGI_ERROR_UNSUPPORTED;
}

static D3D12DDI_GPU_VIRTUAL_ADDRESS APIENTRY DdiCheckResGpuVa(D3D12DDI_HDEVICE, D3D12DDI_HRESOURCE hRes)
{
    auto *rr = static_cast<NpuUmdHeapResource *>(hRes.pDrvPrivate);
    return rr ? rr->GpuVa : 0ULL;
}

static VOID APIENTRY DdiCheckResAllocInfo(
    D3D12DDI_HDEVICE,
    CONST D3D12DDIARG_CREATERESOURCE_0003 *pDesc,
    D3D12DDI_RESOURCE_OPTIMIZATION_FLAGS,
    UINT32,
    UINT,
    _Out_ D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *pOut)
{
    if (!pOut) return;
    memset(pOut, 0, sizeof(*pOut));
    UINT64 bytes = 4096ULL;
    if (pDesc && pDesc->Width > 0ULL) {
        bytes = (pDesc->Width + 4095ULL) & ~4095ULL;
    }
    pOut->ResourceDataSize = bytes;
    pOut->ResourceDataAlignment = 4096ULL;
}

static VOID APIENTRY DdiCheckSubresInfo(
    D3D12DDI_HDEVICE, D3D12DDI_HRESOURCE hRes, UINT, _Out_ D3D12DDI_SUBRESOURCE_INFO *pInfo)
{
    auto *rr = static_cast<NpuUmdHeapResource *>(hRes.pDrvPrivate);
    if (pInfo) {
        memset(pInfo, 0, sizeof(*pInfo));
        pInfo->Offset = 0ULL;
        pInfo->RowStride = rr ? rr->SizeBytes : 4096ULL;
        pInfo->DepthStride = pInfo->RowStride;
    }
}

static VOID APIENTRY DdiCheckExistingResAllocInfo(
    D3D12DDI_HDEVICE, D3D12DDI_HRESOURCE hRes, _Out_ D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *pOut)
{
    auto *rr = static_cast<NpuUmdHeapResource *>(hRes.pDrvPrivate);
    if (!pOut) return;
    memset(pOut, 0, sizeof(*pOut));
    pOut->ResourceDataSize = rr ? rr->SizeBytes : 4096ULL;
    pOut->ResourceDataAlignment = 4096ULL;
}

static HRESULT APIENTRY DdiOfferResources(D3D12DDI_HDEVICE, CONST D3D12DDIARG_OFFERRESOURCES *) { return S_OK; }
static HRESULT APIENTRY DdiReclaimResources(D3D12DDI_HDEVICE, D3D12DDIARG_RECLAIMRESOURCES_0001 *) { return S_OK; }
static UINT APIENTRY DdiGetImplicitPhysAdapterMask(D3D12DDI_HDEVICE) { return 1u; }
static UINT APIENTRY DdiGetPresentPrivSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_PRESENT_0001 *) { return 0u; }
static VOID APIENTRY DdiQueryNodeMap(D3D12DDI_HDEVICE, UINT numPhysical, _Out_writes_(numPhysical) UINT *pNodeMap)
{
    for (UINT i = 0u; i < numPhysical; ++i) pNodeMap[i] = 0u;
}
static HRESULT APIENTRY DdiRetrieveShaderComment(D3D12DDI_HDEVICE, D3D12DDI_HPIPELINESTATE, _Out_writes_z_(*pSize) WCHAR *pBuf, _Inout_ SIZE_T *pSize)
{
    if (pBuf && pSize && *pSize > 0u) pBuf[0] = L'\0';
    if (pSize) *pSize = 0u;
    return S_OK;
}
static D3DKMT_HANDLE APIENTRY DdiCheckResAllocHandle(D3D12DDI_HDEVICE, D3D12DDI_HRESOURCE hRes)
{
    auto *rr = static_cast<NpuUmdHeapResource *>(hRes.pDrvPrivate);
    return rr ? rr->KmtAlloc : 0u;
}

/* Query Heap, Command Signature, Pipeline Library, Command Recorder, Scheduling Group */
static SIZE_T APIENTRY DdiCalcQueryHeapSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_QUERY_HEAP_0001 *) { return sizeof(NpuUmdDummyObj); }
static HRESULT APIENTRY DdiCreateQueryHeap(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_QUERY_HEAP_0001 *, D3D12DDI_HQUERYHEAP) { return S_OK; }
static VOID APIENTRY DdiDestroyQueryHeap(D3D12DDI_HDEVICE, D3D12DDI_HQUERYHEAP) {}

static SIZE_T APIENTRY DdiCalcCmdSigSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 *) { return sizeof(NpuUmdDummyObj); }
static HRESULT APIENTRY DdiCreateCmdSig(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 *, D3D12DDI_HCOMMANDSIGNATURE) { return S_OK; }
static VOID APIENTRY DdiDestroyCmdSig(D3D12DDI_HDEVICE, D3D12DDI_HCOMMANDSIGNATURE) {}

static SIZE_T APIENTRY DdiCalcPipeLibSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_PIPELINE_LIBRARY_0010 *) { return sizeof(NpuUmdDummyObj); }
static HRESULT APIENTRY DdiCreatePipeLib(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_PIPELINE_LIBRARY_0010 *, D3D12DDI_HPIPELINELIBRARY) { return S_OK; }
static VOID APIENTRY DdiDestroyPipeLib(D3D12DDI_HDEVICE, D3D12DDI_HPIPELINELIBRARY) {}
static HRESULT APIENTRY DdiAddPsoToLib(D3D12DDI_HDEVICE, D3D12DDI_HPIPELINELIBRARY, D3D12DDI_HPIPELINESTATE, UINT) { return S_OK; }
static SIZE_T APIENTRY DdiCalcSerializedLibSize(D3D12DDI_HDEVICE, D3D12DDI_HPIPELINELIBRARY) { return 0u; }
static HRESULT APIENTRY DdiSerializeLib(D3D12DDI_HDEVICE, D3D12DDI_HPIPELINELIBRARY, VOID *) { return S_OK; }
static VOID APIENTRY DdiGetDebugAllocInfo(D3D12DDI_HDEVICE, D3D12DDI_HANDLE_AND_TYPE, _Inout_ UINT *pNum, _Out_writes_opt_(*pNum) D3D12DDI_DEBUG_VIRTUAL_ADDRESS_ALLOCATION_INFO_0012 *, _Inout_ UINT *pNum2, _Out_writes_opt_(*pNum2) D3D12DDI_DEBUG_KMT_ALLOCATION_INFO_0014 *)
{
    if (pNum) *pNum = 0u;
    if (pNum2) *pNum2 = 0u;
}

static SIZE_T APIENTRY DdiCalcCmdRecSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 *) { return sizeof(NpuUmdDummyObj); }
static HRESULT APIENTRY DdiCreateCmdRec(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 *, D3D12DDI_HCOMMANDRECORDER_0040) { return S_OK; }
static VOID APIENTRY DdiDestroyCmdRec(D3D12DDI_HDEVICE, D3D12DDI_HCOMMANDRECORDER_0040) {}
static VOID APIENTRY DdiCmdRecSetPool(D3D12DDI_HDEVICE, D3D12DDI_HCOMMANDRECORDER_0040, D3D12DDI_HCOMMANDPOOL_0040) {}

static SIZE_T APIENTRY DdiCalcSchedGroupSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATESCHEDULINGGROUP_0050 *) { return sizeof(NpuUmdDummyObj); }
static HRESULT APIENTRY DdiCreateSchedGroup(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATESCHEDULINGGROUP_0050 *, D3D12DDI_HSCHEDULINGGROUP_0050, D3D12DDI_HRTSCHEDULINGGROUP_0050) { return S_OK; }
static VOID APIENTRY DdiDestroySchedGroup(D3D12DDI_HDEVICE, D3D12DDI_HSCHEDULINGGROUP_0050) {}

void FillDeviceCoreDdiTable(D3D12DDI_DEVICE_FUNCS_CORE_0052 *t)
{
    t->pfnCheckFormatSupport = DdiCheckFormatSupport;
    t->pfnCheckMultisampleQualityLevels = DdiCheckMultisampleQualityLevels;
    t->pfnGetMipPacking = DdiGetMipPacking;
    t->pfnCalcPrivateElementLayoutSize = DdiCalcDummySize1;
    t->pfnCreateElementLayout = DdiCreateElemLayout;
    t->pfnDestroyElementLayout = DdiDestroyElemLayout;
    t->pfnCalcPrivateBlendStateSize = DdiCalcBlendSize;
    t->pfnCreateBlendState = DdiCreateBlend;
    t->pfnDestroyBlendState = DdiDestroyBlend;
    t->pfnCalcPrivateDepthStencilStateSize = DdiCalcDsSize;
    t->pfnCreateDepthStencilState = DdiCreateDs;
    t->pfnDestroyDepthStencilState = DdiDestroyDs;
    t->pfnCalcPrivateRasterizerStateSize = DdiCalcRastSize;
    t->pfnCreateRasterizerState = DdiCreateRast;
    t->pfnDestroyRasterizerState = DdiDestroyRast;
    t->pfnCalcPrivateShaderSize = DdiCalcShaderSize;
    t->pfnCreateVertexShader = DdiCreateShader;
    t->pfnCreatePixelShader = DdiCreateShader;
    t->pfnCreateGeometryShader = DdiCreateShader;
    t->pfnCreateComputeShader = DdiCreateShader;
    t->pfnCalcPrivateGeometryShaderWithStreamOutput = DdiCalcGsSoSize;
    t->pfnCreateGeometryShaderWithStreamOutput = DdiCreateGsSo;
    t->pfnCalcPrivateTessellationShaderSize = DdiCalcShaderSize;
    t->pfnCreateHullShader = DdiCreateShader;
    t->pfnCreateDomainShader = DdiCreateShader;
    t->pfnDestroyShader = DdiDestroyShader;
    t->pfnCalcPrivateCommandQueueSize = DdiCalcCmdQueueSize;
    t->pfnCreateCommandQueue = DdiCreateCmdQueue;
    t->pfnDestroyCommandQueue = DdiDestroyCmdQueue;
    t->pfnCalcPrivateCommandPoolSize = DdiCalcCmdPoolSize;
    t->pfnCreateCommandPool = DdiCreateCmdPool;
    t->pfnDestroyCommandPool = DdiDestroyCmdPool;
    t->pfnResetCommandPool = DdiResetCmdPool;
    t->pfnCalcPrivatePipelineStateSize = DdiCalcPsoSize;
    t->pfnCreatePipelineState = DdiCreatePso;
    t->pfnDestroyPipelineState = DdiDestroyPso;
    t->pfnCalcPrivateCommandListSize = DdiCalcCmdListSize;
    t->pfnCreateCommandList = DdiCreateCmdList;
    t->pfnDestroyCommandList = DdiDestroyCmdList;
    t->pfnCalcPrivateFenceSize = DdiCalcFenceSize;
    t->pfnCreateFence = DdiCreateFence;
    t->pfnDestroyFence = DdiDestroyFence;
    t->pfnCalcPrivateDescriptorHeapSize = DdiCalcDescHeapSize;
    t->pfnCreateDescriptorHeap = DdiCreateDescHeap;
    t->pfnDestroyDescriptorHeap = DdiDestroyDescHeap;
    t->pfnGetDescriptorSizeInBytes = DdiGetDescSize;
    t->pfnGetCPUDescriptorHandleForHeapStart = DdiGetCpuDescStart;
    t->pfnGetGPUDescriptorHandleForHeapStart = DdiGetGpuDescStart;
    t->pfnCreateShaderResourceView = DdiCreateSrv;
    t->pfnCreateConstantBufferView = DdiCreateCbv;
    t->pfnCreateSampler = DdiCreateSampler;
    t->pfnCreateUnorderedAccessView = DdiCreateUav;
    t->pfnCreateRenderTargetView = DdiCreateRtv;
    t->pfnCreateDepthStencilView = DdiCreateDsv;
    t->pfnCalcPrivateRootSignatureSize = DdiCalcRootSigSize;
    t->pfnCreateRootSignature = DdiCreateRootSig;
    t->pfnDestroyRootSignature = DdiDestroyRootSig;
    t->pfnMapHeap = DdiMapHeap;
    t->pfnUnmapHeap = DdiUnmapHeap;
    t->pfnCalcPrivateHeapAndResourceSizes = DdiCalcHeapAndResSizes;
    t->pfnCreateHeapAndResource = DdiCreateHeapAndResource;
    t->pfnDestroyHeapAndResource = DdiDestroyHeapAndResource;
    t->pfnMakeResident = DdiMakeResident;
    t->pfnEvict = DdiEvict;
    t->pfnCalcPrivateOpenedHeapAndResourceSizes = DdiCalcOpenedHeapAndResSizes;
    t->pfnOpenHeapAndResource = DdiOpenHeapAndResource;
    t->pfnCopyDescriptors = DdiCopyDescriptors;
    t->pfnCopyDescriptorsSimple = DdiCopyDescriptorsSimple;
    t->pfnCalcPrivateQueryHeapSize = DdiCalcQueryHeapSize;
    t->pfnCreateQueryHeap = DdiCreateQueryHeap;
    t->pfnDestroyQueryHeap = DdiDestroyQueryHeap;
    t->pfnCalcPrivateCommandSignatureSize = DdiCalcCmdSigSize;
    t->pfnCreateCommandSignature = DdiCreateCmdSig;
    t->pfnDestroyCommandSignature = DdiDestroyCmdSig;
    t->pfnCheckResourceVirtualAddress = DdiCheckResGpuVa;
    t->pfnCheckResourceAllocationInfo = DdiCheckResAllocInfo;
    t->pfnCheckSubresourceInfo = DdiCheckSubresInfo;
    t->pfnCheckExistingResourceAllocationInfo = DdiCheckExistingResAllocInfo;
    t->pfnOfferResources = DdiOfferResources;
    t->pfnReclaimResources = DdiReclaimResources;
    t->pfnGetImplicitPhysicalAdapterMask = DdiGetImplicitPhysAdapterMask;
    t->pfnGetPresentPrivateDriverDataSize = DdiGetPresentPrivSize;
    t->pfnQueryNodeMap = DdiQueryNodeMap;
    t->pfnRetrieveShaderComment = DdiRetrieveShaderComment;
    t->pfnCheckResourceAllocationHandle = DdiCheckResAllocHandle;
    t->pfnCalcPrivatePipelineLibrarySize = DdiCalcPipeLibSize;
    t->pfnCreatePipelineLibrary = DdiCreatePipeLib;
    t->pfnDestroyPipelineLibrary = DdiDestroyPipeLib;
    t->pfnAddPipelineStateToLibrary = DdiAddPsoToLib;
    t->pfnCalcSerializedLibrarySize = DdiCalcSerializedLibSize;
    t->pfnSerializeLibrary = DdiSerializeLib;
    t->pfnGetDebugAllocationInfo = DdiGetDebugAllocInfo;
    t->pfnCalcPrivateCommandRecorderSize = DdiCalcCmdRecSize;
    t->pfnCreateCommandRecorder = DdiCreateCmdRec;
    t->pfnDestroyCommandRecorder = DdiDestroyCmdRec;
    t->pfnCommandRecorderSetCommandPoolAsTarget = DdiCmdRecSetPool;
    t->pfnCalcPrivateSchedulingGroupSize = DdiCalcSchedGroupSize;
    t->pfnCreateSchedulingGroup = DdiCreateSchedGroup;
    t->pfnDestroySchedulingGroup = DdiDestroySchedGroup;
}
