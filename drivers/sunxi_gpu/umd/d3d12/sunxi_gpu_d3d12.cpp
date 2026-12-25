/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sunxi_gpu_d3d12.dll - Direct3D 12 User-Mode Driver (DDI 0101/0080/0052) for sunxi_gpu
 * (PowerVR BXM-4-64 MC1, WDDM 2.1 + 40-bit 3-level GpuMmu).
 *
 * Adapter lifecycle, core/3D DDI table wiring, ETW/stderr tracing,
 * OpenAdapter12 export, and DllMain.
 */
#include "d3d12_internal.h"

namespace sunxi_d3d12 {

static const GUID kProvider = {
    0x683e834b, 0xe81c, 0x4186,
    { 0x98, 0x17, 0x33, 0x45, 0xf4, 0xde, 0x20, 0x81 }
};

static REGHANDLE g_Etw = 0;
static volatile LONG g_OpenAdapter12Calls = 0;
static bool g_TraceStderr = false;

void TraceFmt(const wchar_t *fmt, ...)
{
    if (!g_Etw && !g_TraceStderr) return;
    wchar_t buf[256];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    if (g_Etw) {
        EventWriteString(g_Etw, 4 /* WINEVENT_LEVEL_INFO */, 0, buf);
    }
    if (g_TraceStderr) {
        fwprintf(stderr, L"[d3d12-umd] %ls\n", buf);
        fflush(stderr);
    }
}

/* ---------- Adapter DDIs ---------- */

static SIZE_T APIENTRY AdpCalcPrivateDeviceSize(D3D12DDI_HADAPTER, CONST D3D12DDIARG_CALCPRIVATEDEVICESIZE *p)
{
    TraceFmt(L"sunxi_gpu_d3d12: CalcPrivateDeviceSize if=0x%x ver=0x%x -> %llu",
             p ? p->Interface : 0u, p ? p->Version : 0u, static_cast<unsigned long long>(sizeof(GpuUmdDevice)));
    return sizeof(GpuUmdDevice);
}

static void DestroyDeviceParts(GpuUmdDevice *dev)
{
    if (dev->PvrCtx && dev->PvrBridge.DestroyContext) {
        dev->PvrBridge.DestroyContext(dev->PvrCtx);
        dev->PvrCtx = nullptr;
    }
    if (dev->PvrBridge.Module) {
        FreeLibrary(dev->PvrBridge.Module);
        memset(&dev->PvrBridge, 0, sizeof(dev->PvrBridge));
    }
    if (dev->Paging.hPagingQueue) {
        D3DDDI_DESTROYPAGINGQUEUE d = {};
        d.hPagingQueue = dev->Paging.hPagingQueue;
        dev->KTCallbacks.pfnDestroyPagingQueueCb(dev->hRTDevice.handle, &d);
        dev->Paging.hPagingQueue = 0u;
    }
    free(dev->Bindings);
    dev->Bindings = nullptr;
    DeleteCriticalSection(&dev->ExecLock);
}

static HRESULT APIENTRY AdpCreateDevice(D3D12DDI_HADAPTER hAdp, CONST D3D12DDIARG_CREATEDEVICE_0003 *pArgs)
{
    if (!pArgs || !pArgs->hDrvDevice.pDrvPrivate) return E_INVALIDARG;
    auto *dev = static_cast<GpuUmdDevice *>(pArgs->hDrvDevice.pDrvPrivate);
    memset(dev, 0, sizeof(*dev));
    dev->Adapter = static_cast<GpuUmdAdapter *>(hAdp.pDrvPrivate);
    dev->hRTDevice = pArgs->hRTDevice;
    if (pArgs->pKTCallbacks) dev->KTCallbacks = *pArgs->pKTCallbacks;
    if (pArgs->p12UMCallbacks_0050) dev->UMCallbacks = *pArgs->p12UMCallbacks_0050;
    const auto &cb = dev->KTCallbacks;
    if (!cb.pfnCreatePagingQueueCb || !cb.pfnDestroyPagingQueueCb ||
        !cb.pfnMapGpuVirtualAddressCb || !cb.pfnFreeGpuVirtualAddressCb ||
        !dev->UMCallbacks.pfnAllocateCb || !dev->UMCallbacks.pfnDeallocateCb ||
        !cb.pfnLock2Cb || !cb.pfnUnlock2Cb ||
        !dev->UMCallbacks.pfnCreateContextVirtualCb || !dev->UMCallbacks.pfnDestroyContextCb ||
        !cb.pfnMakeResidentCb || !cb.pfnEvictCb || !cb.pfnSubmitCommandCb ||
        !cb.pfnCreateSynchronizationObject2Cb || !cb.pfnDestroySynchronizationObjectCb ||
        !cb.pfnWaitForSynchronizationObjectFromCpuCb || !cb.pfnSignalSynchronizationObjectFromGpuCb ||
        !dev->UMCallbacks.pfnSetErrorCb) {
        TraceFmt(L"sunxi_gpu_d3d12: AdpCreateDevice missing required callbacks");
        return DXGI_ERROR_UNSUPPORTED;
    }
    InitializeSRWLock(&dev->ResLock);
    InitializeSRWLock(&dev->HeapLock);
    InitializeCriticalSection(&dev->ExecLock);
    dev->Paging.Priority = D3DDDI_PAGINGQUEUE_PRIORITY_NORMAL;
    HRESULT hr = cb.pfnCreatePagingQueueCb(dev->hRTDevice.handle, &dev->Paging);
    if (SUCCEEDED(hr) && LoadPvrBridge(dev->PvrBridge)) {
        const int brc = dev->PvrBridge.CreateContext(&dev->PvrCtx);
        TraceFmt(L"sunxi_gpu_d3d12: PowerVR bridge CreateContext rc=%d ctx=%p", brc, dev->PvrCtx);
    }
    TraceFmt(L"sunxi_gpu_d3d12: AdpCreateDevice if=0x%x ver=0x%x flags=0x%x CreatePagingQueue hr=0x%08lx hPq=0x%x",
             pArgs->Interface, pArgs->Version, static_cast<UINT>(pArgs->Flags), hr, dev->Paging.hPagingQueue);
    if (FAILED(hr) || !dev->PvrCtx) {   // nothing would be drawn: let the application take another adapter
        DestroyDeviceParts(dev);
        return FAILED(hr) ? hr : DXGI_ERROR_UNSUPPORTED;
    }
    return hr;
}

static VOID APIENTRY AdpDestroyDevice(D3D12DDI_HDEVICE hDev)
{
    auto *dev = static_cast<GpuUmdDevice *>(hDev.pDrvPrivate);
    TraceFmt(L"sunxi_gpu_d3d12: AdpDestroyDevice dev=%p hPq=0x%x pvr=%p",
             dev, dev ? dev->Paging.hPagingQueue : 0u, dev ? dev->PvrCtx : nullptr);
    if (dev) DestroyDeviceParts(dev);
}

static HRESULT APIENTRY AdpCloseAdapter(D3D12DDI_HADAPTER hAdp)
{
    auto *adp = static_cast<GpuUmdAdapter *>(hAdp.pDrvPrivate);
    TraceFmt(L"sunxi_gpu_d3d12: AdpCloseAdapter adp=%p", adp);
    if (adp) free(adp);
    return S_OK;
}

static HRESULT APIENTRY AdpFillDdiTableImpl(
    D3D12DDI_HADAPTER adapter,
    D3D12DDI_TABLE_TYPE tableType,
    _Inout_ VOID *pTable,
    SIZE_T tableSize,
    UINT,
    D3D12DDI_HRTTABLE rtTable)
{
    if (!pTable) return E_INVALIDARG;

    switch (tableType) {
    case D3D12DDI_TABLE_TYPE_0096_EXTENDED_FEATURES:
    case D3D12DDI_TABLE_TYPE_0020_EXTENDED_FEATURES:
        return FillExtendedFeaturesDdiTable(tableType, pTable, tableSize);

    case D3D12DDI_TABLE_TYPE_DXGI:
        return FillDxgiDdiTable(pTable, tableSize);

    case D3D12DDI_TABLE_TYPE_DEVICE_CORE: {
        auto *adpCore = static_cast<GpuUmdAdapter *>(adapter.pDrvPrivate);
        if (adpCore && adpCore->IsDdi0101 && tableSize >= sizeof(D3D12DDI_DEVICE_FUNCS_CORE_0100)) {
            auto *t = static_cast<D3D12DDI_DEVICE_FUNCS_CORE_0100 *>(pTable);
            memset(t, 0, tableSize);
            t->pfnCheckFormatSupport = DdiCheckFormatSupport;
            t->pfnCheckMultisampleQualityLevels = DdiCheckMultisampleQualityLevels;
            t->pfnGetMipPacking = DdiGetMipPacking;
            t->pfnCalcPrivateElementLayoutSize = DdiCalcElemLayoutSize;
            t->pfnCreateElementLayout = DdiCreateElemLayout;
            t->pfnDestroyElementLayout = DdiDestroyElemLayout;
            t->pfnCalcPrivateBlendStateSize = DdiCalcBlendSize;
            t->pfnCreateBlendState = DdiCreateBlend;
            t->pfnDestroyBlendState = DdiDestroyBlend;
            t->pfnCalcPrivateDepthStencilStateSize = DdiCalcDsSize0095;
            t->pfnCreateDepthStencilState = DdiCreateDs0095;
            t->pfnDestroyDepthStencilState = DdiDestroyDs;
            t->pfnCalcPrivateRasterizerStateSize = DdiCalcRastSize0099;
            t->pfnCreateRasterizerState = DdiCreateRast0099;
            t->pfnDestroyRasterizerState = DdiDestroyRast;
            t->pfnCalcPrivateShaderSize = DdiCalcShaderSize;
            t->pfnCreateVertexShader = DdiCreateVertexShader;
            t->pfnCreatePixelShader = DdiCreatePixelShader;
            t->pfnCreateGeometryShader = DdiCreateGeometryShader;
            t->pfnCreateComputeShader = DdiCreateComputeShader;
            t->pfnCalcPrivateGeometryShaderWithStreamOutput = DdiCalcGsSoSize;
            t->pfnCreateGeometryShaderWithStreamOutput = DdiCreateGsSo;
            t->pfnCalcPrivateTessellationShaderSize = DdiCalcShaderSize;
            t->pfnCreateHullShader = DdiCreateHullShader;
            t->pfnCreateDomainShader = DdiCreateDomainShader;
            t->pfnDestroyShader = DdiDestroyShader;
            t->pfnCalcPrivateCommandQueueSize = DdiCalcCmdQueueSize;
            t->pfnCreateCommandQueue = DdiCreateCmdQueue;
            t->pfnDestroyCommandQueue = DdiDestroyCmdQueue;
            t->pfnCalcPrivateCommandPoolSize = DdiCalcCmdPoolSize;
            t->pfnCreateCommandPool = DdiCreateCmdPool;
            t->pfnDestroyCommandPool = DdiDestroyCmdPool;
            t->pfnResetCommandPool = DdiResetCmdPool;
            t->pfnCalcPrivatePipelineStateSize = DdiCalcPsoSize0099;
            t->pfnCreatePipelineState = DdiCreatePso0099;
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
            t->pfnCreateSampler = DdiCreateSampler0096;
            t->pfnCreateUnorderedAccessView = DdiCreateUav;
            t->pfnCreateRenderTargetView = DdiCreateRtv;
            t->pfnCreateDepthStencilView = DdiCreateDsv;
            t->pfnCalcPrivateRootSignatureSize = DdiCalcRootSigSize0100;
            t->pfnCreateRootSignature = DdiCreateRootSig0100;
            t->pfnDestroyRootSignature = DdiDestroyRootSig;
            t->pfnMapHeap = DdiMapHeap;
            t->pfnUnmapHeap = DdiUnmapHeap;
            t->pfnCalcPrivateHeapAndResourceSizes = DdiCalcHeapAndResSizes0088;
            t->pfnCreateHeapAndResource = DdiCreateHeapAndResource0088;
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
            t->pfnCheckResourceAllocationInfo = DdiCheckResAllocInfo0088;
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
            t->pfnEnumerateMetaCommands = DdiEnumerateMetaCommands;
            t->pfnEnumerateMetaCommandParameters = DdiEnumerateMetaCommandParameters;
            t->pfnCalcPrivateMetaCommandSize = DdiCalcMetaCommandSize;
            t->pfnCreateMetaCommand = DdiCreateMetaCommand;
            t->pfnDestroyMetaCommand = DdiDestroyMetaCommand;
            t->pfnGetMetaCommandRequiredParameterInfo = DdiGetMetaCommandReqInfo;
            t->pfnCalcPrivateStateObjectSize = DdiCalcStateObjectSize0054;
            t->pfnCreateStateObject = DdiCreateStateObject0054;
            t->pfnDestroyStateObject = DdiDestroyStateObject0054;
            t->pfnGetRaytracingAccelerationStructurePrebuildInfo = DdiGetRtPrebuildInfo0054;
            t->pfnCheckDriverMatchingIdentifier = DdiCheckDriverMatchingId0054;
            t->pfnGetShaderIdentifier = DdiGetShaderIdentifier0054;
            t->pfnGetShaderStackSize = DdiGetShaderStackSize0054;
            t->pfnGetPipelineStackSize = DdiGetPipelineStackSize0054;
            t->pfnSetPipelineStackSize = DdiSetPipelineStackSize0054;
            t->pfnSetBackgroundProcessingMode = DdiSetBackgroundProcessingMode0063;
            t->pfnCalcPrivateAddToStateObjectSize = DdiCalcAddToStateObjectSize0072;
            t->pfnAddToStateObject = DdiAddToStateObject0072;
            t->pfnCreateSamplerFeedbackUnorderedAccessView = DdiCreateSamplerFeedbackUav0075;
            t->pfnCreateAmplificationShader = DdiCreateStubShader;
            t->pfnCreateMeshShader = DdiCreateStubShader;
            t->pfnCalcPrivateMeshShaderSize = DdiCalcShaderSize;
            t->pfnImplicitShaderCacheControl = DdiImplicitShaderCacheControl0080;
            return S_OK;
        }
        if (tableSize >= sizeof(D3D12DDI_DEVICE_FUNCS_CORE_0080)) {
            auto *t = static_cast<D3D12DDI_DEVICE_FUNCS_CORE_0080 *>(pTable);
            memset(t, 0, tableSize);
            t->pfnCheckFormatSupport = DdiCheckFormatSupport;
            t->pfnCheckMultisampleQualityLevels = DdiCheckMultisampleQualityLevels;
            t->pfnGetMipPacking = DdiGetMipPacking;
            t->pfnCalcPrivateElementLayoutSize = DdiCalcElemLayoutSize;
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
            t->pfnCreateVertexShader = DdiCreateVertexShader;
            t->pfnCreatePixelShader = DdiCreatePixelShader;
            t->pfnCreateGeometryShader = DdiCreateGeometryShader;
            t->pfnCreateComputeShader = DdiCreateComputeShader;
            t->pfnCalcPrivateGeometryShaderWithStreamOutput = DdiCalcGsSoSize;
            t->pfnCreateGeometryShaderWithStreamOutput = DdiCreateGsSo;
            t->pfnCalcPrivateTessellationShaderSize = DdiCalcShaderSize;
            t->pfnCreateHullShader = DdiCreateHullShader;
            t->pfnCreateDomainShader = DdiCreateDomainShader;
            t->pfnDestroyShader = DdiDestroyShader;
            t->pfnCalcPrivateCommandQueueSize = DdiCalcCmdQueueSize;
            t->pfnCreateCommandQueue = DdiCreateCmdQueue;
            t->pfnDestroyCommandQueue = DdiDestroyCmdQueue;
            t->pfnCalcPrivateCommandPoolSize = DdiCalcCmdPoolSize;
            t->pfnCreateCommandPool = DdiCreateCmdPool;
            t->pfnDestroyCommandPool = DdiDestroyCmdPool;
            t->pfnResetCommandPool = DdiResetCmdPool;
            t->pfnCalcPrivatePipelineStateSize = DdiCalcPsoSize0075;
            t->pfnCreatePipelineState = DdiCreatePso0075;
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
            t->pfnCalcPrivateHeapAndResourceSizes = DdiCalcHeapAndResSizes0075;
            t->pfnCreateHeapAndResource = DdiCreateHeapAndResource0075;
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
            t->pfnCheckResourceAllocationInfo = DdiCheckResAllocInfo0075;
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
            t->pfnEnumerateMetaCommands = DdiEnumerateMetaCommands;
            t->pfnEnumerateMetaCommandParameters = DdiEnumerateMetaCommandParameters;
            t->pfnCalcPrivateMetaCommandSize = DdiCalcMetaCommandSize;
            t->pfnCreateMetaCommand = DdiCreateMetaCommand;
            t->pfnDestroyMetaCommand = DdiDestroyMetaCommand;
            t->pfnGetMetaCommandRequiredParameterInfo = DdiGetMetaCommandReqInfo;
            t->pfnCalcPrivateStateObjectSize = DdiCalcStateObjectSize0054;
            t->pfnCreateStateObject = DdiCreateStateObject0054;
            t->pfnDestroyStateObject = DdiDestroyStateObject0054;
            t->pfnGetRaytracingAccelerationStructurePrebuildInfo = DdiGetRtPrebuildInfo0054;
            t->pfnCheckDriverMatchingIdentifier = DdiCheckDriverMatchingId0054;
            t->pfnGetShaderIdentifier = DdiGetShaderIdentifier0054;
            t->pfnGetShaderStackSize = DdiGetShaderStackSize0054;
            t->pfnGetPipelineStackSize = DdiGetPipelineStackSize0054;
            t->pfnSetPipelineStackSize = DdiSetPipelineStackSize0054;
            t->pfnSetBackgroundProcessingMode = DdiSetBackgroundProcessingMode0063;
            t->pfnCalcPrivateAddToStateObjectSize = DdiCalcAddToStateObjectSize0072;
            t->pfnAddToStateObject = DdiAddToStateObject0072;
            t->pfnCreateSamplerFeedbackUnorderedAccessView = DdiCreateSamplerFeedbackUav0075;
            t->pfnCreateAmplificationShader = DdiCreateStubShader;
            t->pfnCreateMeshShader = DdiCreateStubShader;
            t->pfnCalcPrivateMeshShaderSize = DdiCalcShaderSize;
            t->pfnImplicitShaderCacheControl = DdiImplicitShaderCacheControl0080;
            return S_OK;
        }
        if (tableSize < sizeof(D3D12DDI_DEVICE_FUNCS_CORE_0052)) return E_INVALIDARG;
        auto *t = static_cast<D3D12DDI_DEVICE_FUNCS_CORE_0052 *>(pTable);
        memset(t, 0, sizeof(*t));
        t->pfnCheckFormatSupport = DdiCheckFormatSupport;
        t->pfnCheckMultisampleQualityLevels = DdiCheckMultisampleQualityLevels;
        t->pfnGetMipPacking = DdiGetMipPacking;
        t->pfnCalcPrivateElementLayoutSize = DdiCalcElemLayoutSize;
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
        t->pfnCreateVertexShader = DdiCreateVertexShader;
        t->pfnCreatePixelShader = DdiCreatePixelShader;
        t->pfnCreateGeometryShader = DdiCreateGeometryShader;
        t->pfnCreateComputeShader = DdiCreateComputeShader;
        t->pfnCalcPrivateGeometryShaderWithStreamOutput = DdiCalcGsSoSize;
        t->pfnCreateGeometryShaderWithStreamOutput = DdiCreateGsSo;
        t->pfnCalcPrivateTessellationShaderSize = DdiCalcShaderSize;
        t->pfnCreateHullShader = DdiCreateHullShader;
        t->pfnCreateDomainShader = DdiCreateDomainShader;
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
        t->pfnEnumerateMetaCommands = DdiEnumerateMetaCommands;
        t->pfnEnumerateMetaCommandParameters = DdiEnumerateMetaCommandParameters;
        t->pfnCalcPrivateMetaCommandSize = DdiCalcMetaCommandSize;
        t->pfnCreateMetaCommand = DdiCreateMetaCommand;
        t->pfnDestroyMetaCommand = DdiDestroyMetaCommand;
        t->pfnGetMetaCommandRequiredParameterInfo = DdiGetMetaCommandReqInfo;
        return S_OK;
    }

    case D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D: {
        if (tableSize >= sizeof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0099)) {
            auto *t = static_cast<D3D12DDI_COMMAND_LIST_FUNCS_3D_0099 *>(pTable);
            memset(t, 0, tableSize);
            t->pfnCloseCommandList = ClClose;
            t->pfnResetCommandList = ClReset;
            t->pfnDrawInstanced = ClDrawInstanced;
            t->pfnDrawIndexedInstanced = ClDrawIndexedInstanced;
            t->pfnDispatch = ClDispatch;
            t->pfnClearUnorderedAccessViewUint = ClClearUavUint;
            t->pfnClearUnorderedAccessViewFloat = ClClearUavFloat;
            t->pfnClearRenderTargetView = ClClearRtv;
            t->pfnClearDepthStencilView = ClClearDsv;
            t->pfnDiscardResource = ClDiscardRes;
            t->pfnCopyTextureRegion = ClCopyTexRegion;
            t->pfnResourceCopy = ClResourceCopy;
            t->pfnCopyTiles = ClCopyTiles;
            t->pfnCopyBufferRegion = ClCopyBufferRegion;
            t->pfnResourceResolveSubresource = ClResolveSubres;
            t->pfnExecuteBundle = ClExecuteBundle;
            t->pfnExecuteIndirect = ClExecuteIndirect;
            t->pfnResourceBarrier = ClResourceBarrier;
            t->pfnBlt = ClBlt;
            t->pfnPresent = ClPresent;
            t->pfnBeginQuery = ClBeginQuery;
            t->pfnEndQuery = ClEndQuery;
            t->pfnResolveQueryData = ClResolveQuery;
            t->pfnSetPredication = ClSetPredication;
            t->pfnIaSetTopology = ClIaSetTopology;
            t->pfnRsSetViewports = ClRsSetViewports;
            t->pfnRsSetScissorRects = ClRsSetScissor;
            t->pfnOmSetBlendFactor = ClOmSetBlendFactor;
            t->pfnOmSetStencilRef = ClOmSetStencilRef;
            t->pfnSetPipelineState = ClSetPso;
            t->pfnSetDescriptorHeaps = ClSetDescHeaps;
            t->pfnSetComputeRootSignature = ClSetComputeRootSig;
            t->pfnSetGraphicsRootSignature = ClSetGraphicsRootSig;
            t->pfnSetComputeRootDescriptorTable = ClSetComputeRootTable;
            t->pfnSetGraphicsRootDescriptorTable = ClSetGraphicsRootTable;
            t->pfnSetComputeRoot32BitConstant = ClSetComputeRootConst;
            t->pfnSetGraphicsRoot32BitConstant = ClSetGraphicsRootConst;
            t->pfnSetComputeRoot32BitConstants = ClSetComputeRootConsts;
            t->pfnSetGraphicsRoot32BitConstants = ClSetGraphicsRootConsts;
            t->pfnSetComputeRootConstantBufferView = ClSetComputeRootBufView;
            t->pfnSetGraphicsRootConstantBufferView = ClSetGraphicsRootBufView;
            t->pfnSetComputeRootShaderResourceView = ClSetComputeRootBufView;
            t->pfnSetGraphicsRootShaderResourceView = ClSetGraphicsRootBufView;
            t->pfnSetComputeRootUnorderedAccessView = ClSetComputeRootBufView;
            t->pfnSetGraphicsRootUnorderedAccessView = ClSetGraphicsRootBufView;
            t->pfnIASetIndexBuffer = ClIaSetIb;
            t->pfnIASetVertexBuffers = ClIaSetVb;
            t->pfnSOSetTargets = ClSoSetTargets;
            t->pfnOMSetRenderTargets = ClOmSetRenderTargets;
            t->pfnSetMarker = ClSetMarker;
            t->pfnClearRootArguments = ClClearRootArgs;
            t->pfnAtomicCopyBufferRegion = ClCopyBufferRegion;
            t->pfnOMSetDepthBounds = ClOmSetDepthBounds;
            t->pfnSetSamplePositions = ClSetSamplePos;
            t->pfnResourceResolveSubresourceRegion = ClResolveSubresRegion;
            t->pfnSetProtectedResourceSession = ClSetProtSession;
            t->pfnWriteBufferImmediate = ClWriteBufferImm;
            t->pfnSetViewInstanceMask = ClSetViewInstanceMask;
            t->pfnInitializeMetaCommand = ClInitializeMetaCommand;
            t->pfnExecuteMetaCommand = ClExecuteMetaCommand;
            t->pfnBuildRaytracingAccelerationStructure = ClBuildRtAs0054;
            t->pfnEmitRaytracingAccelerationStructurePostbuildInfo = ClEmitRtPostbuildInfo0054;
            t->pfnCopyRaytracingAccelerationStructure = ClCopyRtAs0054;
            t->pfnSetPipelineState1 = ClSetPipelineState1_0054;
            t->pfnDispatchRays = ClDispatchRays0054;
            t->pfnRSSetShadingRate = ClRsSetShadingRate0062;
            t->pfnRSSetShadingRateImage = ClRsSetShadingRateImage0062;
            t->pfnDispatchMesh = ClDispatchMesh0074;
            t->pfnBarrier = ClBarrier0094;
            t->pfnOmSetAlphaBlendFactor = ClOmSetAlphaBlendFactor0092;
            t->pfnOmSetFrontAndBackStencilRef = ClOmSetFrontAndBackStencilRef0095;
            t->pfnRSSetDepthBias = ClRsSetDepthBias0099;
            t->pfnIASetIndexBufferStripCutValue = ClIaSetIbStripCut0099;
            auto *adp = static_cast<GpuUmdAdapter *>(adapter.pDrvPrivate);
            if (!adp || !rtTable.handle) return E_INVALIDARG;
            adp->CommandListTable = rtTable;
            return S_OK;
        }
        if (tableSize >= sizeof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0074)) {
            auto *t = static_cast<D3D12DDI_COMMAND_LIST_FUNCS_3D_0074 *>(pTable);
            memset(t, 0, tableSize);
            t->pfnCloseCommandList = ClClose;
            t->pfnResetCommandList = ClReset;
            t->pfnDrawInstanced = ClDrawInstanced;
            t->pfnDrawIndexedInstanced = ClDrawIndexedInstanced;
            t->pfnDispatch = ClDispatch;
            t->pfnClearUnorderedAccessViewUint = ClClearUavUint;
            t->pfnClearUnorderedAccessViewFloat = ClClearUavFloat;
            t->pfnClearRenderTargetView = ClClearRtv;
            t->pfnClearDepthStencilView = ClClearDsv;
            t->pfnDiscardResource = ClDiscardRes;
            t->pfnCopyTextureRegion = ClCopyTexRegion;
            t->pfnResourceCopy = ClResourceCopy;
            t->pfnCopyTiles = ClCopyTiles;
            t->pfnCopyBufferRegion = ClCopyBufferRegion;
            t->pfnResourceResolveSubresource = ClResolveSubres;
            t->pfnExecuteBundle = ClExecuteBundle;
            t->pfnExecuteIndirect = ClExecuteIndirect;
            t->pfnResourceBarrier = ClResourceBarrier;
            t->pfnBlt = ClBlt;
            t->pfnPresent = ClPresent;
            t->pfnBeginQuery = ClBeginQuery;
            t->pfnEndQuery = ClEndQuery;
            t->pfnResolveQueryData = ClResolveQuery;
            t->pfnSetPredication = ClSetPredication;
            t->pfnIaSetTopology = ClIaSetTopology;
            t->pfnRsSetViewports = ClRsSetViewports;
            t->pfnRsSetScissorRects = ClRsSetScissor;
            t->pfnOmSetBlendFactor = ClOmSetBlendFactor;
            t->pfnOmSetStencilRef = ClOmSetStencilRef;
            t->pfnSetPipelineState = ClSetPso;
            t->pfnSetDescriptorHeaps = ClSetDescHeaps;
            t->pfnSetComputeRootSignature = ClSetComputeRootSig;
            t->pfnSetGraphicsRootSignature = ClSetGraphicsRootSig;
            t->pfnSetComputeRootDescriptorTable = ClSetComputeRootTable;
            t->pfnSetGraphicsRootDescriptorTable = ClSetGraphicsRootTable;
            t->pfnSetComputeRoot32BitConstant = ClSetComputeRootConst;
            t->pfnSetGraphicsRoot32BitConstant = ClSetGraphicsRootConst;
            t->pfnSetComputeRoot32BitConstants = ClSetComputeRootConsts;
            t->pfnSetGraphicsRoot32BitConstants = ClSetGraphicsRootConsts;
            t->pfnSetComputeRootConstantBufferView = ClSetComputeRootBufView;
            t->pfnSetGraphicsRootConstantBufferView = ClSetGraphicsRootBufView;
            t->pfnSetComputeRootShaderResourceView = ClSetComputeRootBufView;
            t->pfnSetGraphicsRootShaderResourceView = ClSetGraphicsRootBufView;
            t->pfnSetComputeRootUnorderedAccessView = ClSetComputeRootBufView;
            t->pfnSetGraphicsRootUnorderedAccessView = ClSetGraphicsRootBufView;
            t->pfnIASetIndexBuffer = ClIaSetIb;
            t->pfnIASetVertexBuffers = ClIaSetVb;
            t->pfnSOSetTargets = ClSoSetTargets;
            t->pfnOMSetRenderTargets = ClOmSetRenderTargets;
            t->pfnSetMarker = ClSetMarker;
            t->pfnClearRootArguments = ClClearRootArgs;
            t->pfnAtomicCopyBufferRegion = ClCopyBufferRegion;
            t->pfnOMSetDepthBounds = ClOmSetDepthBounds;
            t->pfnSetSamplePositions = ClSetSamplePos;
            t->pfnResourceResolveSubresourceRegion = ClResolveSubresRegion;
            t->pfnSetProtectedResourceSession = ClSetProtSession;
            t->pfnWriteBufferImmediate = ClWriteBufferImm;
            t->pfnSetViewInstanceMask = ClSetViewInstanceMask;
            t->pfnInitializeMetaCommand = ClInitializeMetaCommand;
            t->pfnExecuteMetaCommand = ClExecuteMetaCommand;
            t->pfnBuildRaytracingAccelerationStructure = ClBuildRtAs0054;
            t->pfnEmitRaytracingAccelerationStructurePostbuildInfo = ClEmitRtPostbuildInfo0054;
            t->pfnCopyRaytracingAccelerationStructure = ClCopyRtAs0054;
            t->pfnSetPipelineState1 = ClSetPipelineState1_0054;
            t->pfnDispatchRays = ClDispatchRays0054;
            t->pfnRSSetShadingRate = ClRsSetShadingRate0062;
            t->pfnRSSetShadingRateImage = ClRsSetShadingRateImage0062;
            t->pfnDispatchMesh = ClDispatchMesh0074;
            auto *adp = static_cast<GpuUmdAdapter *>(adapter.pDrvPrivate);
            if (!adp || !rtTable.handle) return E_INVALIDARG;
            adp->CommandListTable = rtTable;
            return S_OK;
        }
        if (tableSize < sizeof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0052)) return E_INVALIDARG;
        auto *t = static_cast<D3D12DDI_COMMAND_LIST_FUNCS_3D_0052 *>(pTable);
        memset(t, 0, sizeof(*t));
        t->pfnCloseCommandList = ClClose;
        t->pfnResetCommandList = ClReset;
        t->pfnDrawInstanced = ClDrawInstanced;
        t->pfnDrawIndexedInstanced = ClDrawIndexedInstanced;
        t->pfnDispatch = ClDispatch;
        t->pfnClearUnorderedAccessViewUint = ClClearUavUint;
        t->pfnClearUnorderedAccessViewFloat = ClClearUavFloat;
        t->pfnClearRenderTargetView = ClClearRtv;
        t->pfnClearDepthStencilView = ClClearDsv;
        t->pfnDiscardResource = ClDiscardRes;
        t->pfnCopyTextureRegion = ClCopyTexRegion;
        t->pfnResourceCopy = ClResourceCopy;
        t->pfnCopyTiles = ClCopyTiles;
        t->pfnCopyBufferRegion = ClCopyBufferRegion;
        t->pfnResourceResolveSubresource = ClResolveSubres;
        t->pfnExecuteBundle = ClExecuteBundle;
        t->pfnExecuteIndirect = ClExecuteIndirect;
        t->pfnResourceBarrier = ClResourceBarrier;
        t->pfnBlt = ClBlt;
        t->pfnPresent = ClPresent;
        t->pfnBeginQuery = ClBeginQuery;
        t->pfnEndQuery = ClEndQuery;
        t->pfnResolveQueryData = ClResolveQuery;
        t->pfnSetPredication = ClSetPredication;
        t->pfnIaSetTopology = ClIaSetTopology;
        t->pfnRsSetViewports = ClRsSetViewports;
        t->pfnRsSetScissorRects = ClRsSetScissor;
        t->pfnOmSetBlendFactor = ClOmSetBlendFactor;
        t->pfnOmSetStencilRef = ClOmSetStencilRef;
        t->pfnSetPipelineState = ClSetPso;
        t->pfnSetDescriptorHeaps = ClSetDescHeaps;
        t->pfnSetComputeRootSignature = ClSetComputeRootSig;
        t->pfnSetGraphicsRootSignature = ClSetGraphicsRootSig;
        t->pfnSetComputeRootDescriptorTable = ClSetComputeRootTable;
        t->pfnSetGraphicsRootDescriptorTable = ClSetGraphicsRootTable;
        t->pfnSetComputeRoot32BitConstant = ClSetComputeRootConst;
        t->pfnSetGraphicsRoot32BitConstant = ClSetGraphicsRootConst;
        t->pfnSetComputeRoot32BitConstants = ClSetComputeRootConsts;
        t->pfnSetGraphicsRoot32BitConstants = ClSetGraphicsRootConsts;
        t->pfnSetComputeRootConstantBufferView = ClSetComputeRootBufView;
        t->pfnSetGraphicsRootConstantBufferView = ClSetGraphicsRootBufView;
        t->pfnSetComputeRootShaderResourceView = ClSetComputeRootBufView;
        t->pfnSetGraphicsRootShaderResourceView = ClSetGraphicsRootBufView;
        t->pfnSetComputeRootUnorderedAccessView = ClSetComputeRootBufView;
        t->pfnSetGraphicsRootUnorderedAccessView = ClSetGraphicsRootBufView;
        t->pfnIASetIndexBuffer = ClIaSetIb;
        t->pfnIASetVertexBuffers = ClIaSetVb;
        t->pfnSOSetTargets = ClSoSetTargets;
        t->pfnOMSetRenderTargets = ClOmSetRenderTargets;
        t->pfnSetMarker = ClSetMarker;
        t->pfnClearRootArguments = ClClearRootArgs;
        t->pfnAtomicCopyBufferRegion = ClCopyBufferRegion;
        t->pfnOMSetDepthBounds = ClOmSetDepthBounds;
        t->pfnSetSamplePositions = ClSetSamplePos;
        t->pfnResourceResolveSubresourceRegion = ClResolveSubresRegion;
        t->pfnSetProtectedResourceSession = ClSetProtSession;
        t->pfnWriteBufferImmediate = ClWriteBufferImm;
        t->pfnSetViewInstanceMask = ClSetViewInstanceMask;
        t->pfnInitializeMetaCommand = ClInitializeMetaCommand;
        t->pfnExecuteMetaCommand = ClExecuteMetaCommand;
        auto *adp = static_cast<GpuUmdAdapter *>(adapter.pDrvPrivate);
        if (!adp || !rtTable.handle) return E_INVALIDARG;
        adp->CommandListTable = rtTable;
        return S_OK;
    }

    case D3D12DDI_TABLE_TYPE_0043_RENDER_PASS: {
        if (tableSize < sizeof(D3D12DDI_RENDER_PASS_FUNCS_0053)) return E_INVALIDARG;
        auto *t = static_cast<D3D12DDI_RENDER_PASS_FUNCS_0053 *>(pTable);
        memset(t, 0, tableSize);
        t->pfnBeginRenderPass = ClBeginRenderPass0053;
        t->pfnEndRenderPass = ClEndRenderPass0053;
        return S_OK;
    }

    case D3D12DDI_TABLE_TYPE_COMMAND_QUEUE_3D: {
        if (tableSize < sizeof(D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001)) return E_INVALIDARG;
        auto *t = static_cast<D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 *>(pTable);
        memset(t, 0, tableSize);
        t->pfnExecuteCommandLists = CqExecuteCommandLists;
        t->pfnUpdateTileMappings = CqUpdateTileMappings;
        t->pfnCopyTileMappings = CqCopyTileMappings;
        t->pfnSignalFence = CqSignalFence;
        t->pfnWaitForFence = CqWaitForFence;
        return S_OK;
    }

    case D3D12DDI_TABLE_TYPE_0022_COMMAND_QUEUE_VIDEO_DECODE:
    case D3D12DDI_TABLE_TYPE_0022_COMMAND_QUEUE_VIDEO_PROCESS:
    case D3D12DDI_TABLE_TYPE_0053_COMMAND_QUEUE_VIDEO_ENCODE:
    case D3D12DDI_TABLE_TYPE_0020_DEVICE_VIDEO:
    case D3D12DDI_TABLE_TYPE_0022_COMMAND_LIST_VIDEO_DECODE:
    case D3D12DDI_TABLE_TYPE_0022_COMMAND_LIST_VIDEO_PROCESS:
    case D3D12DDI_TABLE_TYPE_0053_COMMAND_LIST_VIDEO_ENCODE:
        return FillVideoDdiTable(adapter, tableType, pTable, tableSize, rtTable);

    default:
        return E_NOTIMPL;
    }
}

static HRESULT APIENTRY AdpFillDdiTable(
    D3D12DDI_HADAPTER adapter,
    D3D12DDI_TABLE_TYPE tableType,
    _Inout_ VOID *pTable,
    SIZE_T tableSize,
    UINT tableNum,
    D3D12DDI_HRTTABLE rtTable)
{
    HRESULT hr = AdpFillDdiTableImpl(adapter, tableType, pTable, tableSize, tableNum, rtTable);
    TraceFmt(L"sunxi_gpu_d3d12: FillDdiTable type=%u size=%llu num=%u hr=0x%08lx",
             static_cast<UINT>(tableType), static_cast<unsigned long long>(tableSize), tableNum, hr);
    return hr;
}

} // namespace sunxi_d3d12

extern "C" HRESULT APIENTRY OpenAdapter12(_Inout_ D3D12DDIARG_OPENADAPTER *pOpen)
{
    using namespace sunxi_d3d12;
    const LONG n = InterlockedIncrement(&g_OpenAdapter12Calls);
    if (!pOpen || !pOpen->pAdapterCallbacks || !pOpen->pAdapterFuncs) {
        return E_INVALIDARG;
    }

    auto *adp = static_cast<GpuUmdAdapter *>(calloc(1, sizeof(GpuUmdAdapter)));
    if (!adp) return E_OUTOFMEMORY;

    adp->hRTAdapter = pOpen->hRTAdapter;
    adp->Callbacks = *pOpen->pAdapterCallbacks;

    HRESULT status = DXGI_ERROR_UNSUPPORTED;
    if (adp->Callbacks.pfnQueryAdapterInfoCb) {
        D3DDDICB_QUERYADAPTERINFO q = {};
        q.pPrivateDriverData = &adp->DevInfo;
        q.PrivateDriverDataSize = sizeof(adp->DevInfo);
        status = adp->Callbacks.pfnQueryAdapterInfoCb(adp->hRTAdapter.handle, &q);
    }
    if (FAILED(status) || adp->DevInfo.hdr.magic != SUNXI_GPU_UAPI_MAGIC) {
        TraceFmt(L"sunxi_gpu_d3d12: OpenAdapter12 #%ld QAI failed hr=0x%08lx magic=0x%x",
                 n, status, adp->DevInfo.hdr.magic);
        free(adp);
        return FAILED(status) ? status : DXGI_ERROR_UNSUPPORTED;
    }

    TraceFmt(L"sunxi_gpu_d3d12: OpenAdapter12 #%ld OK bvnc=0x%llx va=%u-bit pid=%lu",
             n, adp->DevInfo.bvnc, adp->DevInfo.virt_bus_width, GetCurrentProcessId());

    pOpen->hAdapter.pDrvPrivate = adp;
    pOpen->pAdapterFuncs->pfnCalcPrivateDeviceSize = AdpCalcPrivateDeviceSize;
    pOpen->pAdapterFuncs->pfnCreateDevice = AdpCreateDevice;
    pOpen->pAdapterFuncs->pfnCloseAdapter = AdpCloseAdapter;
    pOpen->pAdapterFuncs->pfnGetSupportedVersions = AdpGetSupportedVersions;
    pOpen->pAdapterFuncs->pfnGetCaps = AdpGetCaps;
    pOpen->pAdapterFuncs->pfnGetOptionalDDITables = AdpGetOptionalDdiTables;
    pOpen->pAdapterFuncs->pfnFillDDITable = AdpFillDdiTable;
    pOpen->pAdapterFuncs->pfnDestroyDevice = AdpDestroyDevice;
    return S_OK;
}

extern "C" LONG APIENTRY SunxiD3D12ProbeState(void)
{
    return sunxi_d3d12::g_OpenAdapter12Calls;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID)
{
    using namespace sunxi_d3d12;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        wchar_t envBuf[16] = {};
        g_TraceStderr = (GetEnvironmentVariableW(L"SUNXI_D3D12_TRACE", envBuf, _countof(envBuf)) > 0 && envBuf[0] == L'1');
        if (EventRegister(&kProvider, nullptr, nullptr, &g_Etw) != ERROR_SUCCESS) {
            g_Etw = 0;
        }
        TraceFmt(L"sunxi_gpu_d3d12: loaded (DDI 0101/0080/0052)");
    } else if (reason == DLL_PROCESS_DETACH && g_Etw) {
        EventUnregister(g_Etw);
        g_Etw = 0;
    }
    return TRUE;
}
