/* SPDX-License-Identifier: GPL-2.0-or-later */
/* A733 D3D12 compute UMD. Admission requires a matching execution backend. */
#include "npu_umd12_internal.h"

namespace {

constexpr UINT64 kSupportedVersions[] = {
    D3D12DDI_SUPPORTED_0052
};

#include "submit_packet.inl"

static void ReportUnsupported(NpuUmdDevice *device)
{
    if (device && device->UMCallbacks.pfnSetErrorCb) {
        device->UMCallbacks.pfnSetErrorCb(device->hRTDevice, DXGI_ERROR_UNSUPPORTED);
    }
}

/* ---------- DirectML Metacommand DDI (0052) ---------- */

static const GUID ConvId = SUNXI_DML_MC_CONV_GUID_INIT;

static HRESULT APIENTRY DdiEnumerateMetaCommands(D3D12DDI_HDEVICE, UINT *count,
    D3D12DDIARG_META_COMMAND_DESC *commands)
{
    if (!count) return E_INVALIDARG;
    UINT capacity = *count;
    *count = 1;
    if (!commands) return S_OK;
    if (!capacity) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    commands[0] = {ConvId, L"Sunxi.VIP9000.QLinearConv3x3",
        D3D12DDI_GRAPHICS_STATE_NONE, D3D12DDI_GRAPHICS_STATE_NONE};
    return S_OK;
}

static HRESULT APIENTRY DdiEnumerateMetaCommandParameters(D3D12DDI_HDEVICE, GUID id,
    D3D12DDI_META_COMMAND_PARAMETER_STAGE stage, UINT *count, D3D12DDIARG_META_COMMAND_PARAMETER_DESC *out)
{
    if (!count || !IsEqualGUID(id, ConvId)) return E_INVALIDARG;
    static const LPCWSTR create[] = { L"Width", L"Height", L"ScaleBits", L"ZeroPoints" };
    static const LPCWSTR execute[] = { L"Input", L"Filter", L"Bias", L"Output" };
    UINT capacity = *count;
    if (stage == D3D12DDI_META_COMMAND_PARAMETER_STAGE_INITIALIZATION) {
        *count = 0;
        return S_OK;
    }
    bool exec = stage == D3D12DDI_META_COMMAND_PARAMETER_STAGE_EXECUTION;
    if (!exec && stage != D3D12DDI_META_COMMAND_PARAMETER_STAGE_CREATION) return E_INVALIDARG;
    *count = 4;
    if (!out) return S_OK;
    if (capacity < 4) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    for (unsigned i = 0; i < 4; ++i) {
        out[i].Name = exec ? execute[i] : create[i];
        out[i].Type = exec ? D3D12DDI_META_COMMAND_PARAMETER_TYPE_GPU_VIRTUAL_ADDRESS
                           : D3D12DDI_META_COMMAND_PARAMETER_TYPE_UINT64;
        out[i].Flags = exec && i == 3 ? D3D12DDI_META_COMMAND_PARAMETER_FLAG_OUTPUT
                                       : D3D12DDI_META_COMMAND_PARAMETER_FLAG_INPUT;
        out[i].RequiredResourceState = exec ? D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS
                                           : D3D12DDI_RESOURCE_STATE_COMMON;
    }
    return S_OK;
}

static SIZE_T APIENTRY DdiCalcMetaCommandSize(D3D12DDI_HDEVICE, GUID id, UINT, CONST void *, SIZE_T)
{
    return IsEqualGUID(id, ConvId) ? sizeof(SUNXI_QCONV_CREATE) : 0;
}

static HRESULT APIENTRY DdiCreateMetaCommand(D3D12DDI_HDEVICE hDevice, GUID id, UINT mask,
    CONST void *data, SIZE_T bytes, D3D12DDI_HMETACOMMAND_0052 handle, D3D12DDI_HRTMETACOMMAND_0052)
{
    if (!IsEqualGUID(id, ConvId) || mask > 1 || !handle.pDrvPrivate || !data ||
        bytes != sizeof(SUNXI_QCONV_CREATE)) return E_INVALIDARG;
    SUNXI_QCONV_CREATE op;
    memcpy(&op, data, sizeof(op));
    SUNXI_GPU_PLAN plan;
    if (!SunxiGpuPlan(&op, &plan)) return E_INVALIDARG;
    const auto *dev = static_cast<const NpuUmdDevice *>(hDevice.pDrvPrivate);
    if (SunxiGpuNeedsPitch(&plan) && (!dev || !dev->Adapter ||
        !(dev->Adapter->Info.Capabilities & SUNXI_NPU_CAP_GPUVA_TILES))) return DXGI_ERROR_UNSUPPORTED;
    memcpy(handle.pDrvPrivate, &op, sizeof(op));
    return S_OK;
}

static VOID APIENTRY DdiDestroyMetaCommand(D3D12DDI_HDEVICE, D3D12DDI_HMETACOMMAND_0052) {}

static VOID APIENTRY DdiGetMetaCommandReqInfo(D3D12DDI_HMETACOMMAND_0052 h,
    D3D12DDI_META_COMMAND_PARAMETER_STAGE stage, UINT index,
    D3D12DDIARG_META_COMMAND_REQUIRED_PARAMETER_INFO *out)
{
    if (!out) return;
    out->ResourceSize = 0;
    if (stage != D3D12DDI_META_COMMAND_PARAMETER_STAGE_EXECUTION || index >= 4 || !h.pDrvPrivate) return;
    const auto &op = *static_cast<const SUNXI_QCONV_CREATE *>(h.pDrvPrivate);
    SUNXI_GPU_PLAN plan;
    if (SunxiGpuPlan(&op, &plan)) out->ResourceSize = (plan.Bytes[index] + 3u) & ~3ULL;
}

/* ---------- Command List DDI (0052) ---------- */

static VOID APIENTRY ClClose(D3D12DDI_HCOMMANDLIST) {}

static VOID APIENTRY ClReset(D3D12DDI_HCOMMANDLIST hCl, CONST D3D12DDIARG_RESETCOMMANDLIST_0040 *)
{
    auto *cl = static_cast<NpuUmdCommandList *>(hCl.pDrvPrivate);
    if (cl) cl->OpCount = 0u;
}

static VOID APIENTRY ClDrawInstanced(D3D12DDI_HCOMMANDLIST, UINT, UINT, UINT, UINT) {}
static VOID APIENTRY ClDrawIndexedInstanced(D3D12DDI_HCOMMANDLIST, UINT, UINT, UINT, INT, UINT) {}

static VOID APIENTRY ClDispatch(D3D12DDI_HCOMMANDLIST hCl, UINT x, UINT y, UINT z)
{
    auto *cl = static_cast<NpuUmdCommandList *>(hCl.pDrvPrivate);
    if (cl) ReportUnsupported(cl->Device);
}

#include "clear_uav.inl"
static VOID APIENTRY ClClearRtv(D3D12DDI_HCOMMANDLIST, D3D12DDI_CPU_DESCRIPTOR_HANDLE, CONST FLOAT[4], UINT, CONST D3D12DDI_RECT *) {}
static VOID APIENTRY ClClearDsv(D3D12DDI_HCOMMANDLIST, D3D12DDI_CPU_DESCRIPTOR_HANDLE, UINT, FLOAT, UINT8, UINT, CONST D3D12DDI_RECT *) {}
static VOID APIENTRY ClDiscardRes(D3D12DDI_HCOMMANDLIST, D3D12DDI_HRESOURCE, CONST D3D12DDIARG_DISCARD_RESOURCE_0003 *) {}
static VOID APIENTRY ClCopyTexRegion(D3D12DDI_HCOMMANDLIST, CONST D3D12DDIARG_BUFFER_PLACEMENT *, D3D12DDIARG_PLACED_RESOURCE, UINT, UINT, UINT, CONST D3D12DDIARG_BUFFER_PLACEMENT *, D3D12DDIARG_PLACED_RESOURCE, CONST D3D12DDI_BOX *) {}

static void RecordCopy(NpuUmdCommandList *cl, NpuUmdHeapResource *dst, UINT64 dstOffset,
                       NpuUmdHeapResource *src, UINT64 srcOffset, UINT64 bytes)
{
    if (!cl) return;
    if (!dst || !src || !dst->CpuBase || !src->CpuBase ||
        dst->Device != cl->Device || src->Device != cl->Device ||
        !bytes || bytes > dst->SizeBytes || dstOffset > dst->SizeBytes - bytes ||
        bytes > src->SizeBytes || srcOffset > src->SizeBytes - bytes ||
        cl->OpCount >= kMaxCmdListOps) {
        ReportUnsupported(cl->Device);
        return;
    }
    NpuUmdRecordedOp &op = cl->Ops[cl->OpCount++];
    op = {};
    op.OpKind = NpuUmdRecordedOp::OpCopyBuffer;
    op.DstPtr = static_cast<BYTE *>(dst->CpuBase) + dstOffset;
    op.SrcPtr = static_cast<const BYTE *>(src->CpuBase) + srcOffset;
    op.SizeBytes = bytes;
    op.DstVa = dst->GpuVa + dstOffset;
    op.SrcVa = src->GpuVa + srcOffset;
}

static VOID APIENTRY ClResourceCopy(D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_HRESOURCE hDst, D3D12DDI_HRESOURCE hSrc)
{
    auto *cl = static_cast<NpuUmdCommandList *>(hCl.pDrvPrivate);
    auto *dst = static_cast<NpuUmdHeapResource *>(hDst.pDrvPrivate);
    auto *src = static_cast<NpuUmdHeapResource *>(hSrc.pDrvPrivate);
    RecordCopy(cl, dst, 0, src, 0, dst && src && dst->SizeBytes == src->SizeBytes ? src->SizeBytes : 0);
}

static VOID APIENTRY ClCopyTiles(D3D12DDI_HCOMMANDLIST, D3D12DDI_HRESOURCE, CONST D3D12DDI_TILED_RESOURCE_COORDINATE *, CONST D3D12DDI_TILE_REGION_SIZE *, D3D12DDI_HRESOURCE, UINT64, D3D12DDI_TILE_COPY_FLAGS) {}

static VOID APIENTRY ClCopyBufferRegion(
    D3D12DDI_HCOMMANDLIST hCl,
    D3D12DDIARG_BUFFER_PLACEMENT dstPlace,
    D3D12DDIARG_BUFFER_PLACEMENT srcPlace,
    UINT64 numBytes)
{
    auto *cl = static_cast<NpuUmdCommandList *>(hCl.pDrvPrivate);
    auto *dst = static_cast<NpuUmdHeapResource *>(dstPlace.BaseAddress.UMD.hResource.pDrvPrivate);
    auto *src = static_cast<NpuUmdHeapResource *>(srcPlace.BaseAddress.UMD.hResource.pDrvPrivate);
    RecordCopy(cl, dst, dstPlace.BaseAddress.UMD.Offset, src, srcPlace.BaseAddress.UMD.Offset, numBytes);
}

static VOID APIENTRY ClResolveSubres(D3D12DDI_HCOMMANDLIST, D3D12DDI_HRESOURCE, UINT, D3D12DDI_HRESOURCE, UINT, DXGI_FORMAT) {}
static VOID APIENTRY ClExecuteBundle(D3D12DDI_HCOMMANDLIST, D3D12DDI_HCOMMANDLIST) {}
static VOID APIENTRY ClExecuteIndirect(D3D12DDI_HCOMMANDLIST, D3D12DDI_HCOMMANDSIGNATURE, UINT, D3D12DDIARG_BUFFER_PLACEMENT, D3D12DDIARG_BUFFER_PLACEMENT) {}
static VOID APIENTRY ClResourceBarrier(D3D12DDI_HCOMMANDLIST, UINT, CONST D3D12DDIARG_RESOURCE_BARRIER_0022 *) {}
static VOID APIENTRY ClBlt(D3D12DDI_HCOMMANDLIST, CONST D3D12DDIARG_BLT *) {}
static VOID APIENTRY ClPresent(D3D12DDI_HCOMMANDLIST, D3D12DDI_HCOMMANDQUEUE, CONST D3D12DDIARG_PRESENT_0001 *, D3D12DDI_PRESENT_0051 *, D3D12DDI_PRESENT_CONTEXTS_0051 *, D3D12DDI_PRESENT_HWQUEUES_0051 *) {}
static VOID APIENTRY ClBeginEndQuery(D3D12DDI_HCOMMANDLIST, D3D12DDI_HQUERYHEAP, D3D12DDI_QUERY_TYPE, UINT) {}
static VOID APIENTRY ClResolveQuery(D3D12DDI_HCOMMANDLIST, D3D12DDI_HQUERYHEAP, D3D12DDI_QUERY_TYPE, UINT, UINT, D3D12DDI_HRESOURCE, UINT64) {}
static VOID APIENTRY ClSetPredication(D3D12DDI_HCOMMANDLIST, D3D12DDI_HRESOURCE, UINT64, D3D12DDI_PREDICATION_OP) {}
static VOID APIENTRY ClIaSetTopology(D3D12DDI_HCOMMANDLIST, D3D12DDI_PRIMITIVE_TOPOLOGY) {}
static VOID APIENTRY ClRsSetViewports(D3D12DDI_HCOMMANDLIST, UINT, CONST D3D12DDI_VIEWPORT *) {}
static VOID APIENTRY ClRsSetScissor(D3D12DDI_HCOMMANDLIST, UINT, CONST D3D12DDI_RECT *) {}
static VOID APIENTRY ClOmSetBlendFactor(D3D12DDI_HCOMMANDLIST, CONST FLOAT[4]) {}
static VOID APIENTRY ClOmSetStencilRef(D3D12DDI_HCOMMANDLIST, UINT) {}
static VOID APIENTRY ClSetPso(D3D12DDI_HCOMMANDLIST, D3D12DDI_HPIPELINESTATE) {}
static VOID APIENTRY ClSetDescHeaps(D3D12DDI_HCOMMANDLIST, UINT, D3D12DDI_HDESCRIPTORHEAP *) {}
static VOID APIENTRY ClSetRootSig(D3D12DDI_HCOMMANDLIST, D3D12DDI_HROOTSIGNATURE) {}
static VOID APIENTRY ClSetRootTable(D3D12DDI_HCOMMANDLIST, UINT, D3D12DDI_GPU_DESCRIPTOR_HANDLE) {}
static VOID APIENTRY ClSetRootConst(D3D12DDI_HCOMMANDLIST, UINT, UINT, UINT) {}
static VOID APIENTRY ClSetRootConsts(D3D12DDI_HCOMMANDLIST, UINT, UINT, CONST VOID *, UINT) {}
static VOID APIENTRY ClSetRootBufView(D3D12DDI_HCOMMANDLIST, UINT, D3D12DDI_GPU_VIRTUAL_ADDRESS) {}
static VOID APIENTRY ClIaSetIb(D3D12DDI_HCOMMANDLIST, CONST D3D12DDI_INDEX_BUFFER_VIEW *) {}
static VOID APIENTRY ClIaSetVb(D3D12DDI_HCOMMANDLIST, UINT, UINT, CONST D3D12DDI_VERTEX_BUFFER_VIEW *) {}
static VOID APIENTRY ClSoSetTargets(D3D12DDI_HCOMMANDLIST, UINT, UINT, CONST D3D12DDI_STREAM_OUTPUT_BUFFER_VIEW *) {}
static VOID APIENTRY ClOmSetRenderTargets(D3D12DDI_HCOMMANDLIST, UINT, CONST D3D12DDI_CPU_DESCRIPTOR_HANDLE *, BOOL, CONST D3D12DDI_CPU_DESCRIPTOR_HANDLE *) {}
static VOID APIENTRY ClSetMarker(D3D12DDI_HCOMMANDLIST, UINT64) {}
static VOID APIENTRY ClClearRootArgs(D3D12DDI_HCOMMANDLIST) {}
static VOID APIENTRY ClOmSetDepthBounds(D3D12DDI_HCOMMANDLIST, FLOAT, FLOAT) {}
static VOID APIENTRY ClSetSamplePos(D3D12DDI_HCOMMANDLIST, UINT, UINT, D3D12DDI_SAMPLE_POSITION *) {}
static VOID APIENTRY ClResolveSubresRegion(D3D12DDI_HCOMMANDLIST, D3D12DDI_HRESOURCE, UINT, UINT, UINT, D3D12DDI_HRESOURCE, UINT, D3D12DDI_RECT *, DXGI_FORMAT, D3D12DDI_RESOLVE_MODE) {}
static VOID APIENTRY ClSetProtSession(D3D12DDI_HCOMMANDLIST, D3D12DDI_HPROTECTEDRESOURCESESSION_0030) {}
static VOID APIENTRY ClWriteBufferImm(D3D12DDI_HCOMMANDLIST, UINT, CONST D3D12DDI_WRITEBUFFERIMMEDIATE_PARAMETER_0032 *, CONST D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_0032 *) {}
static VOID APIENTRY ClSetViewInstanceMask(D3D12DDI_HCOMMANDLIST, UINT) {}

static VOID APIENTRY ClInitializeMetaCommand(D3D12DDI_HCOMMANDLIST hCl,
    D3D12DDI_HMETACOMMAND_0052, CONST void *, SIZE_T bytes)
{
    auto *cl = static_cast<NpuUmdCommandList *>(hCl.pDrvPrivate);
    if (cl && bytes) ReportUnsupported(cl->Device);
}

static VOID APIENTRY ClExecuteMetaCommand(D3D12DDI_HCOMMANDLIST hCl,
    D3D12DDI_HMETACOMMAND_0052 hMc, CONST void *data, SIZE_T bytes)
{
    auto *cl = static_cast<NpuUmdCommandList *>(hCl.pDrvPrivate);
    if (!cl) return;
    if (!hMc.pDrvPrivate || !data || bytes != sizeof(SUNXI_QCONV_EXECUTE) ||
        cl->OpCount == kMaxCmdListOps) {
        ReportUnsupported(cl->Device);
        return;
    }
    const auto &create = *static_cast<const SUNXI_QCONV_CREATE *>(hMc.pDrvPrivate);
    SUNXI_QCONV_EXECUTE exec;
    memcpy(&exec, data, sizeof(exec));
    SUNXI_GPU_PLAN plan;
    if (!SunxiGpuPlan(&create, &plan) || !SunxiGpuBindings(&plan, &exec)) {
        ReportUnsupported(cl->Device);
        return;
    }
    // Retain one logical op. A large grid must not consume the entire
    // command list or silently drop its final copy to readback.
    auto &op = cl->Ops[cl->OpCount++];
    op = {};
    op.OpKind = NpuUmdRecordedOp::OpQConv3;
    op.Create = create;
    op.Bindings = exec;
}

#include "gpu_convolution.inl"

/* ---------- Command Queue DDI (0001) ---------- */

static VOID APIENTRY CqExecuteCommandLists(
    D3D12DDI_HCOMMANDQUEUE hQueue,
    UINT count,
    CONST D3D12DDI_HCOMMANDLIST *pCmdLists)
{
    auto *q = static_cast<NpuUmdCommandQueue *>(hQueue.pDrvPrivate);
    if (!q || !q->Device || !pCmdLists || q->Failed) return;

    for (UINT i = 0u; i < count; ++i) {
        auto *cl = static_cast<NpuUmdCommandList *>(pCmdLists[i].pDrvPrivate);
        if (!cl) continue;
        for (UINT k = 0u; k < cl->OpCount; ++k) {
            const NpuUmdRecordedOp &op = cl->Ops[k];
            auto submit = [q](const SUNXI_NPU_CMD_PACKET &packet) { return SubmitPacket(q, packet); };
            HRESULT hr = S_OK;
            if (op.OpKind == NpuUmdRecordedOp::OpCopyBuffer && op.SizeBytes) {
                if (q->Progress)
                    hr = RunGpuCopy(op.DstVa, op.SrcVa, op.SizeBytes, submit);
                else
                    memmove(op.DstPtr, op.SrcPtr, static_cast<SIZE_T>(op.SizeBytes));
            } else if (op.OpKind == NpuUmdRecordedOp::OpFillBuffer) {
                hr = RunGpuFill(op.DstVa, op.SizeBytes, op.Period, op.Pattern, submit);
            } else if (op.OpKind == NpuUmdRecordedOp::OpQConv3) {
                hr = RunGpuConvolution(op.Create, op.Bindings, submit);
            }
            if (FAILED(hr)) {
                q->Failed = true;
                q->Device->UMCallbacks.pfnSetErrorCb(q->Device->hRTDevice, hr);
                return;
            }
        }
    }
}

static VOID APIENTRY CqUpdateTileMappings(
    D3D12DDI_HCOMMANDQUEUE, D3D12DDI_HRESOURCE, UINT,
    const D3D12DDI_TILED_RESOURCE_COORDINATE *, const D3D12DDI_TILE_REGION_SIZE *,
    D3D12DDI_HHEAP, UINT, const D3D12DDI_TILE_RANGE_FLAGS *, const UINT *, const UINT *,
    D3D12DDI_TILE_MAPPING_FLAGS) {}

static VOID APIENTRY CqCopyTileMappings(
    D3D12DDI_HCOMMANDQUEUE,
    D3D12DDI_HRESOURCE, const D3D12DDI_TILED_RESOURCE_COORDINATE *,
    D3D12DDI_HRESOURCE, const D3D12DDI_TILED_RESOURCE_COORDINATE *,
    const D3D12DDI_TILE_REGION_SIZE *, D3D12DDI_TILE_MAPPING_FLAGS) {}

#include "queue_fence.inl"

/* ---------- Adapter DDIs ---------- */

static SIZE_T APIENTRY AdpCalcPrivateDeviceSize(D3D12DDI_HADAPTER, CONST D3D12DDIARG_CALCPRIVATEDEVICESIZE *)
{
    return sizeof(NpuUmdDevice);
}

static HRESULT APIENTRY AdpCreateDevice(D3D12DDI_HADAPTER hAdp, CONST D3D12DDIARG_CREATEDEVICE_0003 *pArgs)
{
    if (!pArgs || !pArgs->hDrvDevice.pDrvPrivate) return E_INVALIDARG;
    auto *dev = static_cast<NpuUmdDevice *>(pArgs->hDrvDevice.pDrvPrivate);
    memset(dev, 0, sizeof(*dev));
    dev->Adapter = static_cast<NpuUmdAdapter *>(hAdp.pDrvPrivate);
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
        !dev->UMCallbacks.pfnSetErrorCb) return DXGI_ERROR_UNSUPPORTED;
    dev->Paging.Priority = D3DDDI_PAGINGQUEUE_PRIORITY_NORMAL;
    return cb.pfnCreatePagingQueueCb(dev->hRTDevice.handle, &dev->Paging);
}

static VOID APIENTRY AdpDestroyDevice(D3D12DDI_HDEVICE hDev)
{
    auto *dev = static_cast<NpuUmdDevice *>(hDev.pDrvPrivate);
    if (dev && dev->Paging.hPagingQueue) {
        D3DDDI_DESTROYPAGINGQUEUE destroy = {};
        destroy.hPagingQueue = dev->Paging.hPagingQueue;
        dev->KTCallbacks.pfnDestroyPagingQueueCb(dev->hRTDevice.handle, &destroy);
    }
}

static HRESULT APIENTRY AdpCloseAdapter(D3D12DDI_HADAPTER hAdp)
{
    auto *adp = static_cast<NpuUmdAdapter *>(hAdp.pDrvPrivate);
    if (adp) free(adp);
    return S_OK;
}

static HRESULT APIENTRY AdpGetSupportedVersions(
    D3D12DDI_HADAPTER,
    _Inout_ UINT32 *puEntries,
    _Out_writes_opt_(*puEntries) UINT64 *pVersions)
{
    if (!puEntries) return E_INVALIDARG;
    const UINT32 total = static_cast<UINT32>(_countof(kSupportedVersions));
    if (!pVersions) {
        *puEntries = total;
        return S_OK;
    }
    UINT32 n = (*puEntries < total) ? *puEntries : total;
    memcpy(pVersions, kSupportedVersions, n * sizeof(UINT64));
    *puEntries = n;
    return S_OK;
}

static HRESULT APIENTRY AdpGetCaps(D3D12DDI_HADAPTER, CONST D3D12DDIARG_GETCAPS *pCaps)
{
    if (!pCaps || !pCaps->pData) return E_INVALIDARG;

    switch (pCaps->Type) {
    case D3D12DDICAPS_TYPE_0033_ADAPTER_COMPUTE_ONLY:
        if (pCaps->DataSize < sizeof(BOOL)) return E_INVALIDARG;
        *static_cast<BOOL *>(pCaps->pData) = TRUE;
        return S_OK;

    case D3D12DDICAPS_TYPE_0023_UMD_BASED_COMMAND_QUEUE_PRIORITY:
    case D3D12DDICAPS_TYPE_0050_HARDWARE_SCHEDULING_CAPS:
    case D3D12DDICAPS_TYPE_0022_CPU_PAGE_TABLE_FALSE_POSITIVES:
        // No global realtime queues, hardware scheduling groups or false positives.
        if (pCaps->DataSize != sizeof(UINT)) return E_INVALIDARG;
        memset(pCaps->pData, 0, sizeof(UINT));
        return S_OK;
    case D3D12DDICAPS_TYPE_D3D12_OPTIONS: {
        if (pCaps->DataSize < sizeof(D3D12DDI_D3D12_OPTIONS_DATA_0052)) return E_INVALIDARG;
        auto *opts = static_cast<D3D12DDI_D3D12_OPTIONS_DATA_0052 *>(pCaps->pData);
        *opts = {};
        opts->ResourceBindingTier = D3D12DDI_RESOURCE_BINDING_TIER_1;
        opts->ResourceHeapTier = D3D12DDI_RESOURCE_HEAP_TIER_1;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_ARCHITECTURE_INFO:
        if (pCaps->DataSize < sizeof(D3D12DDI_ARCHITECTURE_INFO_DATA)) return E_INVALIDARG;
        *static_cast<D3D12DDI_ARCHITECTURE_INFO_DATA *>(pCaps->pData) = {};
        return S_OK;
    case D3D12DDICAPS_TYPE_SHADER: {
        if (pCaps->DataSize < sizeof(D3D12DDI_SHADER_CAPS_0042)) return E_INVALIDARG;
        auto *shader = static_cast<D3D12DDI_SHADER_CAPS_0042 *>(pCaps->pData);
        *shader = {};
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_0011_SHADER_MODELS: {
        // The fixed-function accelerator executes metacommands only.
        if (pCaps->DataSize < sizeof(D3D12DDI_D3D12_SHADER_MODELS_DATA_0011)) return E_INVALIDARG;
        auto *models = static_cast<D3D12DDI_D3D12_SHADER_MODELS_DATA_0011 *>(pCaps->pData);
        if (!models->pNumShaderModelsSupported) return E_INVALIDARG;
        *models->pNumShaderModelsSupported = 0;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_GPUVA_CAPS: {
        if (pCaps->DataSize < sizeof(D3D12DDI_GPUVA_CAPS_0004)) return E_INVALIDARG;
        auto *va = static_cast<D3D12DDI_GPUVA_CAPS_0004 *>(pCaps->pData);
        *va = {};
        va->MaxGPUVirtualAddressBitsPerResource = 32;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_TEXTURE_LAYOUT_SETS: {
        if (pCaps->DataSize < sizeof(D3D12DDI_ROW_MAJOR_LAYOUT_CAPS)) return E_INVALIDARG;
        auto *layout = static_cast<D3D12DDI_ROW_MAJOR_LAYOUT_CAPS *>(pCaps->pData);
        *layout = {};
        // Buffer copies are byte-addressable. Use the standard row-major
        // placement and pitch alignments for both layout queries.
        for (auto &sub : layout->SubCaps) sub = {16, 512, 256, 256};
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_MEMORY_ARCHITECTURE: {
        if (pCaps->DataSize < sizeof(D3D12DDI_MEMORY_ARCHITECTURE_CAPS_0041)) return E_INVALIDARG;
        auto *arch = static_cast<D3D12DDI_MEMORY_ARCHITECTURE_CAPS_0041 *>(pCaps->pData);
        *arch = {};
        arch->UMA = TRUE;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_0081_3DPIPELINESUPPORT1: {
        if (pCaps->DataSize < sizeof(D3D12DDI_3DPIPELINESUPPORT1_DATA_0081)) return E_INVALIDARG;
        auto *levels = static_cast<D3D12DDI_3DPIPELINESUPPORT1_DATA_0081 *>(pCaps->pData);
        levels->MaximumDriverSupportedFeatureLevel = D3D12DDI_3DPIPELINELEVEL_1_0_GENERIC;
        return S_OK;
    }
    case D3D12DDICAPS_TYPE_3DPIPELINESUPPORT:
        if (pCaps->DataSize < sizeof(D3D12DDI_3DPIPELINELEVEL)) return E_INVALIDARG;
        *static_cast<D3D12DDI_3DPIPELINELEVEL *>(pCaps->pData) = D3D12DDI_3DPIPELINELEVEL_1_0_GENERIC;
        return S_OK;
    default:
        return E_NOTIMPL;
    }
}

static HRESULT APIENTRY AdpGetOptionalDdiTables(
    D3D12DDI_HADAPTER,
    _Inout_ UINT32 *puEntries,
    _Out_writes_opt_(*puEntries) D3D12DDI_TABLE_REQUEST *)
{
    if (puEntries) *puEntries = 0u;
    return S_OK;
}

// The QConv metacommand lives in the 0052 device table. No experimental
// or versioned extended features are needed to use it.
static HRESULT APIENTRY ExtendedFeatures(D3D12DDI_HDEVICE, UINT *count, D3D12DDI_FEATURE_0020 *)
{
    if (!count) return E_INVALIDARG;
    *count = 0;
    return S_OK;
}

static HRESULT APIENTRY FeatureVersions(D3D12DDI_HDEVICE, D3D12DDI_FEATURE_0020, UINT *count, UINT *)
{
    if (!count) return E_INVALIDARG;
    *count = 0;
    return S_OK;
}

static HRESULT APIENTRY EnableFeature(D3D12DDI_HDEVICE, D3D12DDI_FEATURE_0020, UINT)
{
    return DXGI_ERROR_UNSUPPORTED;
}

static HRESULT APIENTRY SetFeatureCallbacks(D3D12DDI_HDEVICE, D3D12DDI_TABLE_TYPE, const void *, SIZE_T)
{
    return DXGI_ERROR_UNSUPPORTED;
}

static HRESULT APIENTRY AdpFillDdiTable(
    D3D12DDI_HADAPTER adapter,
    D3D12DDI_TABLE_TYPE tableType,
    _Inout_ VOID *pTable,
    SIZE_T tableSize,
    UINT,
    D3D12DDI_HRTTABLE rtTable)
{
    if (!pTable) return E_INVALIDARG;

    switch (tableType) {
    case D3D12DDI_TABLE_TYPE_0020_EXTENDED_FEATURES: {
        if (tableSize < sizeof(D3D12DDI_EXTENDED_FEATURES_FUNCS_0021)) return E_INVALIDARG;
        auto *t = static_cast<D3D12DDI_EXTENDED_FEATURES_FUNCS_0021 *>(pTable);
        t->pfnGetSupportedExtendedFeatures = ExtendedFeatures;
        t->pfnGetSupportedExtendedFeatureVersions = FeatureVersions;
        t->pfnEnableExtendedFeature = EnableFeature;
        t->pfnSetExtendedFeatureCallbacks = SetFeatureCallbacks;
        return S_OK;
    }
    case D3D12DDI_TABLE_TYPE_DEVICE_CORE: {
        if (tableSize < sizeof(D3D12DDI_DEVICE_FUNCS_CORE_0052)) return E_INVALIDARG;
        auto *t = static_cast<D3D12DDI_DEVICE_FUNCS_CORE_0052 *>(pTable);
        memset(t, 0, sizeof(*t));
        FillDeviceCoreDdiTable(t);
        t->pfnEnumerateMetaCommands = DdiEnumerateMetaCommands;
        t->pfnEnumerateMetaCommandParameters = DdiEnumerateMetaCommandParameters;
        t->pfnCalcPrivateMetaCommandSize = DdiCalcMetaCommandSize;
        t->pfnCreateMetaCommand = DdiCreateMetaCommand;
        t->pfnDestroyMetaCommand = DdiDestroyMetaCommand;
        t->pfnGetMetaCommandRequiredParameterInfo = DdiGetMetaCommandReqInfo;
        return S_OK;
    }

    case D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D: {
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
        t->pfnBeginQuery = ClBeginEndQuery;
        t->pfnEndQuery = ClBeginEndQuery;
        t->pfnResolveQueryData = ClResolveQuery;
        t->pfnSetPredication = ClSetPredication;
        t->pfnIaSetTopology = ClIaSetTopology;
        t->pfnRsSetViewports = ClRsSetViewports;
        t->pfnRsSetScissorRects = ClRsSetScissor;
        t->pfnOmSetBlendFactor = ClOmSetBlendFactor;
        t->pfnOmSetStencilRef = ClOmSetStencilRef;
        t->pfnSetPipelineState = ClSetPso;
        t->pfnSetDescriptorHeaps = ClSetDescHeaps;
        t->pfnSetComputeRootSignature = ClSetRootSig;
        t->pfnSetGraphicsRootSignature = ClSetRootSig;
        t->pfnSetComputeRootDescriptorTable = ClSetRootTable;
        t->pfnSetGraphicsRootDescriptorTable = ClSetRootTable;
        t->pfnSetComputeRoot32BitConstant = ClSetRootConst;
        t->pfnSetGraphicsRoot32BitConstant = ClSetRootConst;
        t->pfnSetComputeRoot32BitConstants = ClSetRootConsts;
        t->pfnSetGraphicsRoot32BitConstants = ClSetRootConsts;
        t->pfnSetComputeRootConstantBufferView = ClSetRootBufView;
        t->pfnSetGraphicsRootConstantBufferView = ClSetRootBufView;
        t->pfnSetComputeRootShaderResourceView = ClSetRootBufView;
        t->pfnSetGraphicsRootShaderResourceView = ClSetRootBufView;
        t->pfnSetComputeRootUnorderedAccessView = ClSetRootBufView;
        t->pfnSetGraphicsRootUnorderedAccessView = ClSetRootBufView;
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
        auto *adp = static_cast<NpuUmdAdapter *>(adapter.pDrvPrivate);
        if (!adp || !rtTable.handle) return E_INVALIDARG;
        adp->CommandListTable = rtTable;
        return S_OK;
    }

    case D3D12DDI_TABLE_TYPE_COMMAND_QUEUE_3D: {
        if (tableSize < sizeof(D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001)) return E_INVALIDARG;
        auto *t = static_cast<D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 *>(pTable);
        memset(t, 0, sizeof(*t));
        t->pfnExecuteCommandLists = CqExecuteCommandLists;
        t->pfnUpdateTileMappings = CqUpdateTileMappings;
        t->pfnCopyTileMappings = CqCopyTileMappings;
        t->pfnSignalFence = CqSignalFence;
        t->pfnWaitForFence = CqWaitForFence;
        return S_OK;
    }

    default:
        return E_NOTIMPL;
    }
}

} // namespace

extern "C" HRESULT APIENTRY OpenAdapter12(_Inout_ D3D12DDIARG_OPENADAPTER *pOpen)
{
    if (!pOpen || !pOpen->pAdapterCallbacks || !pOpen->pAdapterFuncs) {
        return E_INVALIDARG;
    }

    auto *adp = static_cast<NpuUmdAdapter *>(calloc(1, sizeof(NpuUmdAdapter)));
    if (!adp) return E_OUTOFMEMORY;

    adp->hRTAdapter = pOpen->hRTAdapter;
    adp->Callbacks = *pOpen->pAdapterCallbacks;

    HRESULT status = DXGI_ERROR_UNSUPPORTED;
    if (adp->Callbacks.pfnQueryAdapterInfoCb) {
        D3DDDICB_QUERYADAPTERINFO q = {};
        q.pPrivateDriverData = &adp->Info;
        q.PrivateDriverDataSize = sizeof(adp->Info);
        status = adp->Callbacks.pfnQueryAdapterInfoCb(adp->hRTAdapter.handle, &q);
    }
    const UINT required = SUNXI_NPU_CAP_MCDM_GPUVA | SUNXI_NPU_CAP_DML_METACOMMAND;
    if (FAILED(status) || adp->Info.Magic != SUNXI_NPU_UAPI_MAGIC ||
        adp->Info.Version != SUNXI_NPU_UAPI_VERSION ||
        (adp->Info.Capabilities & required) != required) {
        free(adp);
        return FAILED(status) ? status : DXGI_ERROR_UNSUPPORTED;
    }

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

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID)
{
    return TRUE;
}
