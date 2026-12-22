/* SPDX-License-Identifier: GPL-2.0-or-later */
// Run with the x64 WDK. Simulate the D3D12 core layer and graphics kernel callbacks.
#include "sunxi_npu_umd12_device.cpp"
#include "sunxi_npu_umd12.cpp"
#include <assert.h>
#include <stdio.h>

static unsigned submits, signals, waits, failWait;
static bool tiledSubmission;
static SUNXI_NPU_CMD_PACKET submittedPacket;
static NpuUmdCommandQueue queue;
static HRESULT APIENTRY OnSubmit(HANDLE, const D3DDDICB_SUBMITCOMMAND *args)
{
    assert(args->Commands == queue.Command.memory.GpuVa && args->CommandLength == sizeof(submittedPacket));
    assert(args->BroadcastContextCount == 1 && args->BroadcastContext[0] == queue.KmtContext);
    assert(submittedPacket.Magic == SUNXI_NPU_CMD_MAGIC && submittedPacket.Op == SunxiNpuCmdDmlConv);
    assert(submits == signals && signals == waits);
    assert(submittedPacket.DimN == 1 && submittedPacket.DimC == 3);
    assert(submittedPacket.Param0 == 0x3f800000 && submittedPacket.Param1 == 0x00808080);
    if (tiledSubmission) {
        const unsigned plane = (submits - 2u) / 6u;
        assert(submittedPacket.Flags == ((35u << 16) | 65u));
        assert(submittedPacket.AuxGpuVa == 0x30000 + 4u * (plane % 4u));
        assert(submittedPacket.WeightGpuVa == 0x20000 + 27u * (plane % 4u));
        if ((submits - 2u) % 6u == 0) {
            assert(submittedPacket.InputGpuVa == 0x10000 + (plane / 2u) * 3u * 65u * 35u);
            assert(submittedPacket.OutputGpuVa == 0x40000 + plane * 63u * 33u);
        }
    } else {
        assert(submittedPacket.InputGpuVa == 0x10000 && submittedPacket.WeightGpuVa == 0x20000);
        assert(submittedPacket.AuxGpuVa == 0x30000 && submittedPacket.OutputGpuVa == 0x40000);
        assert(submittedPacket.DimW == 8 && submittedPacket.DimH == 7 && !submittedPacket.Flags);
    }
    ++submits;
    return S_OK;
}
static HRESULT APIENTRY OnSignal(HANDLE, const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU *args)
{
    assert(args->hContext == queue.KmtContext && args->ObjectCount == 1);
    assert(*args->ObjectHandleArray == queue.Fence && *args->MonitoredFenceValueArray == submits);
    ++signals;
    return S_OK;
}
static HRESULT APIENTRY OnWait(HANDLE, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU *args)
{
    assert(args->ObjectCount == 1 && *args->ObjectHandleArray == queue.Fence);
    assert(*args->FenceValueArray == signals);
    ++waits;
    return waits == failWait ? E_FAIL : S_OK;
}
static unsigned releases;
static HRESULT APIENTRY OnAllocate(D3D12DDI_HRTDEVICE h, D3D12DDICB_ALLOCATE_0022 *args)
{
    assert(h.handle && args->NumAllocations == 1 && args->pAllocationInfo);
    auto &info = *args->pAllocationInfo;
    assert(info.PrivateDriverDataSize == sizeof(SUNXI_NPU_ALLOC_PRIVATE_DATA));
    const auto *data = static_cast<SUNXI_NPU_ALLOC_PRIVATE_DATA *>(info.pPrivateDriverData);
    assert(data->SizeBytes == 8192 && data->Alignment == 4096);
    info.hAllocation = 123;
    return S_OK;
}

static HRESULT APIENTRY OnMapFailure(HANDLE h, D3DDDI_MAPGPUVIRTUALADDRESS *args)
{
    assert(h && args->hAllocation == 123 && args->SizeInPages == 2);
    return E_OUTOFMEMORY;
}

static HRESULT APIENTRY OnDeallocate(D3D12DDI_HRTDEVICE h, const D3D12DDICB_DEALLOCATE_0022 *args)
{
    assert(h.handle && args->NumAllocations == 1 && args->HandleList[0] == 123);
    ++releases;
    return S_OK;
}

static void TestCoreAllocation()
{
    NpuUmdAdapter adapter = {};
    adapter.Info.SharedSysMemBytes = 65536;
    NpuUmdDevice dev = {};
    dev.Adapter = &adapter;
    dev.hRTDevice.handle = &dev;
    // D3D12 on Windows ARM64 leaves the legacy allocation callbacks null.
    dev.UMCallbacks.pfnAllocateCb = OnAllocate;
    dev.UMCallbacks.pfnDeallocateCb = OnDeallocate;
    dev.KTCallbacks.pfnMapGpuVirtualAddressCb = OnMapFailure;
    NpuUmdHeapResource resource = {};
    assert(AllocateBuffer(&dev, 4097, &resource) == E_OUTOFMEMORY);
    ReleaseBuffer(&resource);
    assert(!resource.KmtAlloc && releases == 1);

    // An implicit heap gets UINT64_MAX as its byte size on ARM64.
    D3D12DDIARG_CREATEHEAP_0001 heap = {};
    heap.ByteSize = UINT64_MAX;
    D3D12DDIARG_CREATERESOURCE_0003 desc = {};
    desc.ResourceType = D3D12DDI_RT_BUFFER;
    desc.Width = 4097;
    NpuUmdHeapResource tensor = {};
    assert(DdiCreateHeapAndResource({&dev}, &heap, {&resource}, {}, &desc, nullptr,
                                    {}, {&tensor}) == E_OUTOFMEMORY);
    assert(!resource.KmtAlloc && !tensor.KmtAlloc && releases == 2);

    D3D12DDIARG_MAKERESIDENT_0001 empty = {};
    assert(DdiMakeResident({&dev}, &empty) == S_OK && !empty.WaitMask);
    resource.KmtAlloc = 81;
    SUNXI_QCONV_CREATE mc = {};
    NpuUmdDescriptorHeap descriptors = {};
    D3D12DDI_HANDLE_AND_TYPE objects[] = {
        {&descriptors, D3D12DDI_HT_DESCRIPTOR_HEAP},
        {&mc, D3D12DDI_HT_METACOMMAND}, {&resource, D3D12DDI_HT_HEAP}
    };
    D3DKMT_HANDLE handles[3] = {};
    UINT used = 0;
    assert(GetHandles(objects, 2, handles, used) == S_OK && !used);
    assert(GetHandles(objects, 3, handles, used) == S_OK && used == 1 && handles[0] == 81);
    assert(GetHandles(nullptr, 1, handles, used) == E_INVALIDARG);
    puts("D3D12 core allocation, implicit heap and residency PASS (mock callbacks)");
}

int main()
{
    TestCoreAllocation();
    NpuUmdDevice dev = {};
    dev.KTCallbacks.pfnSubmitCommandCb = OnSubmit;
    dev.KTCallbacks.pfnSignalSynchronizationObjectFromGpuCb = OnSignal;
    dev.KTCallbacks.pfnWaitForSynchronizationObjectFromCpuCb = OnWait;
    queue.Device = &dev;
    queue.Command.memory.CpuBase = &submittedPacket;
    queue.Command.memory.GpuVa = 0x50000;
    queue.KmtContext = &dev;
    queue.Fence = 99;
    UINT count = 0;
    D3D12DDIARG_META_COMMAND_DESC desc = {};
    assert(DdiEnumerateMetaCommands({}, &count, nullptr) == S_OK && count == 1);
    assert(DdiEnumerateMetaCommands({}, &count, &desc) == S_OK);
    SUNXI_QCONV_CREATE create = {8, 7, 0x3f800000, 0x02808080}, storage = {};
    D3D12DDI_HMETACOMMAND_0052 mc = {&storage};
    assert(DdiCreateMetaCommand({}, ConvId, 1, &create, sizeof(create)-1, mc, {}) == E_INVALIDARG);
    assert(DdiCreateMetaCommand({}, ConvId, 1, &create, sizeof(create), mc, {}) == S_OK);
    auto oversize = create;
    oversize.Width = oversize.Height = 32;
    assert(DdiCreateMetaCommand({}, ConvId, 1, &oversize, sizeof(oversize), mc, {}) == DXGI_ERROR_UNSUPPORTED);
    NpuUmdAdapter adapter = {};
    adapter.Info.Capabilities = SUNXI_NPU_CAP_GPUVA_TILES;
    dev.Adapter = &adapter;
    SUNXI_QCONV_CREATE extended = {};
    D3D12DDI_HMETACOMMAND_0052 tiled = {&extended};
    oversize.Width = 65;
    oversize.Height = 35;
    oversize.ZeroPoints |= (3ULL << 32) | (1ULL << 43) | (1ULL << 54);
    assert(DdiCreateMetaCommand({&dev}, ConvId, 1, &oversize, sizeof(oversize), tiled, {}) == S_OK);
    D3D12DDIARG_META_COMMAND_REQUIRED_PARAMETER_INFO size = {};
    DdiGetMetaCommandReqInfo(mc, D3D12DDI_META_COMMAND_PARAMETER_STAGE_EXECUTION, 0, &size);
    assert(size.ResourceSize == 8 * 7 * 3);
    DdiGetMetaCommandReqInfo(mc, D3D12DDI_META_COMMAND_PARAMETER_STAGE_EXECUTION, 1, &size);
    assert(size.ResourceSize == 28);
    DdiGetMetaCommandReqInfo(tiled, D3D12DDI_META_COMMAND_PARAMETER_STAGE_EXECUTION, 0, &size);
    assert(size.ResourceSize == 2 * 6 * 35 * 65);
    DdiGetMetaCommandReqInfo(tiled, D3D12DDI_META_COMMAND_PARAMETER_STAGE_EXECUTION, 3, &size);
    assert(size.ResourceSize == 2 * 4 * 33 * 63);
    NpuUmdCommandList list = {};
    list.Device = &dev;
    D3D12DDI_HCOMMANDLIST cl = {&list};
    SUNXI_QCONV_EXECUTE bindings = {0x10000, 0x20000, 0x30000, 0x40000};
    ClExecuteMetaCommand(cl, mc, &bindings, sizeof(bindings));
    assert(list.OpCount == 1);
    D3D12DDI_HCOMMANDQUEUE q = {&queue};
    CqExecuteCommandLists(q, 1, &cl);
    CqExecuteCommandLists(q, 1, &cl);
    assert(!queue.Failed && submits == 2 && signals == 2 && waits == 2);
    ClReset(cl, nullptr);
    ClExecuteMetaCommand(cl, tiled, &bindings, sizeof(bindings));
    assert(list.OpCount == 1);
    tiledSubmission = true;
    CqExecuteCommandLists(q, 1, &cl);
    assert(!queue.Failed && submits == 50 && signals == 50 && waits == 50);
    NpuUmdFence fence = {};
    fence.Device = &dev;
    D3D12DDIARG_FENCE_OPERATION operation = {};
    operation.Fence.pDrvPrivate = &fence;
    operation.Value = 7;
    CqSignalFence(q, &operation);
    assert(fence.Value == 7);
    CqWaitForFence(q, &operation);
    assert(!queue.Failed);
    failWait = 51;
    tiledSubmission = false;
    SUNXI_GPU_PLAN plan;
    SUNXI_NPU_CMD_PACKET previous;
    assert(SunxiGpuPlan(&create, &plan) && SunxiGpuPacket(&plan, &bindings, 0, &previous));
    assert(SubmitPacket(&queue, previous) == E_FAIL && queue.Failed);
    assert(SubmitPacket(&queue, previous) == DXGI_ERROR_DEVICE_REMOVED);
    operation.Value = 8;
    CqSignalFence(q, &operation);
    CqExecuteCommandLists(q, 1, &cl);
    assert(fence.Value == 7 && submits == 51 && signals == 51 && waits == 51);
    puts("UMD metacommand, GPUVA packet, ordered fences and failed wait PASS (mock KMT)");
    return 0;
}
