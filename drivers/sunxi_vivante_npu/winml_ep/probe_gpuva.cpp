/* SPDX-License-Identifier: GPL-2.0-or-later */
// Exercise the public D3D12 path on the exact adapter opened by the KMT EP.
// There is no software adapter, alternate device, or CPU dispatch fallback.
#include "sunxi_directml.h"
#include "gpuva_sample.h"
#include <dxcore.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;

#define TRY_HR(expr) do { HRESULT result_ = (expr); if (FAILED(result_)) { \
    std::printf("VIP9000 D3D12 %s failed, HRESULT 0x%08lx\n", #expr, result_); return 8; } } while (0)

static HRESULT MakeBuffer(ID3D12Device *device, D3D12_HEAP_TYPE type,
                          D3D12_RESOURCE_STATES state, ID3D12Resource **resource,
                          UINT64 bytes = gpuva_sample::Storage)
{
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = type;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (type == D3D12_HEAP_TYPE_DEFAULT) desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                           IID_PPV_ARGS(resource));
}

static void Transition(ID3D12GraphicsCommandList *list, ID3D12Resource *r,
                       D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    list->ResourceBarrier(1, &barrier);
}

#define SUNXI_DML_DEVICE_TEST
#include "dml_validation.inl"
#undef SUNXI_DML_DEVICE_TEST
#include "probe_directml.inl"

// Queue the consumer's work before signaling from another queue. A
// deadline releases the dependency even if the submit call blocks on CPU.
struct QueueGate {
    HANDLE release;
    ID3D12CommandQueue *producer;
    ID3D12Fence *fence;
    HRESULT result;
    bool timedOut;
};

static void CALLBACK ReleaseGate(PTP_CALLBACK_INSTANCE, PVOID context, PTP_WORK)
{
    auto *gate = static_cast<QueueGate *>(context);
    gate->timedOut = WaitForSingleObjectEx(gate->release, 2500, FALSE) != WAIT_OBJECT_0;
    if (gate->timedOut) {
        gate->result = gate->fence->Signal(1);
        return;
    }
    gate->result = gate->producer->Signal(gate->fence, 1);
    if (FAILED(gate->result)) (void)gate->fence->Signal(1);
}

static int SubmitLists(ID3D12Device *device, ID3D12CommandQueue *queue, ID3D12Fence *fence,
                       UINT64 signal, ID3D12CommandList *list, ID3D12CommandList *uploadList)
{
    D3D12_COMMAND_QUEUE_DESC q = {};
    q.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    ID3D12CommandList *submitted[] = {list};
    bool ordered = true;
    ComPtr<ID3D12Fence> gate;
    ComPtr<ID3D12CommandQueue> producer;
    if (uploadList) {
        TRY_HR(device->CreateCommandQueue(&q, IID_PPV_ARGS(&producer)));
        TRY_HR(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)));
        QueueGate check = {CreateEventExW(nullptr, nullptr, 0, SYNCHRONIZE | EVENT_MODIFY_STATE),
                           producer.Get(), gate.Get(), E_FAIL, false};
        if (!check.release) return 8;
        PTP_WORK work = CreateThreadpoolWork(ReleaseGate, &check, nullptr);
        if (!work) {
            CloseHandle(check.release);
            return 8;
        }
        SubmitThreadpoolWork(work);
        HRESULT submittedHr = queue->Wait(gate.Get(), 1);
        if (SUCCEEDED(submittedHr)) {
            queue->ExecuteCommandLists(1, submitted);
            submittedHr = queue->Signal(fence, signal);
            Sleep(30);
            ordered = fence->GetCompletedValue() == signal - 1 && gate->GetCompletedValue() == 0;
            ID3D12CommandList *uploads[] = {uploadList};
            producer->ExecuteCommandLists(1, uploads);
        }
        SetEvent(check.release);
        WaitForThreadpoolWorkCallbacks(work, FALSE);
        CloseThreadpoolWork(work);
        CloseHandle(check.release);
        TRY_HR(submittedHr);
        TRY_HR(check.result);
        ordered = ordered && !check.timedOut;
    } else {
        queue->ExecuteCommandLists(1, submitted);
        TRY_HR(queue->Signal(fence, signal));
    }
    const ULONGLONG start = GetTickCount64();
    while (fence->GetCompletedValue() < signal && GetTickCount64() - start < 5000) Sleep(1);
    TRY_HR(device->GetDeviceRemovedReason());
    if (fence->GetCompletedValue() != signal) {
        std::puts("GPUVA: command fence timed out or was lost");
        return 9;
    }
    if (!ordered || (gate.Get() && gate->GetCompletedValue() != 1)) {
        std::puts("GPUVA cross-queue wait blocked the caller or released work too early");
        return 9;
    }
    if (gate.Get()) std::puts("GPUVA two-queue wait before signal passed");
    return 0;
}

// Public buffer copies use the same virtual contexts and monitored
// fences as a VIP command. This test requires no private metacommand.
static int CheckQueueCopies(ID3D12Device *device)
{
    D3D12_COMMAND_QUEUE_DESC q = {};
    q.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    TRY_HR(device->CreateCommandQueue(&q, IID_PPV_ARGS(&queue)));
    TRY_HR(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    const UINT size = 65536;
    ComPtr<ID3D12Resource> upload, data, readback;
    TRY_HR(MakeBuffer(device,D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ,&upload,size));
    TRY_HR(MakeBuffer(device,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_COPY_DEST,&data,size));
    TRY_HR(MakeBuffer(device,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST,&readback,size));
    const D3D12_RANGE empty = {0,0}, all = {0,size};
    for (UINT pass = 1; pass <= 4; ++pass) {
        ComPtr<ID3D12CommandAllocator> alloc, firstAlloc;
        ComPtr<ID3D12GraphicsCommandList> list, first;
        TRY_HR(device->CreateCommandAllocator(q.Type,IID_PPV_ARGS(&alloc)));
        TRY_HR(device->CreateCommandList(0,q.Type,alloc.Get(),nullptr,IID_PPV_ARGS(&list)));
        if (pass > 1) {
            TRY_HR(device->CreateCommandAllocator(q.Type,IID_PPV_ARGS(&firstAlloc)));
            TRY_HR(device->CreateCommandList(0,q.Type,firstAlloc.Get(),nullptr,IID_PPV_ARGS(&first)));
        }
        void *ptr = nullptr;
        auto pattern = [pass](UINT i) { return static_cast<BYTE>((i*37u) ^ (i>>8) ^ (pass*79u)); };
        TRY_HR(upload->Map(0,&empty,&ptr));
        for (UINT i = 0; i < size; ++i) static_cast<BYTE *>(ptr)[i] = pattern(i);
        upload->Unmap(0,&all);
        auto *src = first.Get() ? first.Get() : list.Get();
        src->CopyBufferRegion(data.Get(),0,upload.Get(),0,size);
        if (first.Get()) TRY_HR(first->Close());
        else Transition(list.Get(),data.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COPY_SOURCE);
        // Buffers decay to COMMON across ExecuteCommandLists boundaries.
        list->CopyBufferRegion(readback.Get(),0,data.Get(),0,size);
        TRY_HR(list->Close());
        int rc = SubmitLists(device,queue.Get(),fence.Get(),pass,list.Get(),first.Get());
        if (rc) return rc;
        TRY_HR(readback->Map(0,&all,&ptr));
        UINT bad = 0;
        for (UINT i = 0; i < size; ++i)
            if (static_cast<const BYTE *>(ptr)[i] != pattern(i)) ++bad;
        readback->Unmap(0,&empty);
        std::printf("GPUVA copy fence=%u bytes=%u mismatches=%u\n",pass,size,bad);
        if (bad) return 10;
    }
    return 0;
}

#include "probe_clear.inl"

extern "C" int CheckGpuVa(SUNXI_NPU_EP_HANDLE handle, int queuesOnly)
{
    SUNXI_NPU_EP_DEVICE_INFO before = {}, after = {};
    if (SunxiNpuEpQueryDeviceInfo(handle, &before) ||
        !(before.Capabilities & (queuesOnly ? SUNXI_NPU_CAP_ORDERED_COPY : SUNXI_NPU_CAP_DML_METACOMMAND))) return 8;
    LUID id = {before.AdapterLuidLow, before.AdapterLuidHigh};
    ComPtr<IDXCoreAdapterFactory> factory;
    ComPtr<IDXCoreAdapter> adapter;
    ComPtr<ID3D12Device5> device;
    TRY_HR(DXCoreCreateAdapterFactory(IID_PPV_ARGS(&factory)));
    TRY_HR(factory->GetAdapterByLuid(id, IID_PPV_ARGS(&adapter)));
    TRY_HR(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_1_0_GENERIC, IID_PPV_ARGS(&device)));

    if (queuesOnly) {
        int rc = CheckQueueCopies(device.Get());
        if (!rc && (before.Capabilities & SUNXI_NPU_CAP_ORDERED_FILL))
            rc = CheckQueueClears(device.Get(),queuesOnly == 2);
        else if (!rc && queuesOnly == 2) return 8;
        if (rc) return rc;
        if (SunxiNpuEpQueryDeviceInfo(handle,&after) || before.FaultCount != after.FaultCount ||
            before.AdapterLuidLow != after.AdapterLuidLow || before.AdapterLuidHigh != after.AdapterLuidHigh) return 10;
        std::puts("PASS GPUVA copies, monitored fences and three cross-queue waits");
        return 0;
    }
    UINT count = 0;
    TRY_HR(device->EnumerateMetaCommands(&count, nullptr));
    if (!count) {
        std::puts("GPUVA: no metacommands exposed. The private VIP9000 command requires "
                  "Windows Developer Mode on build 26100.");
        return 8;
    }

    D3D12_COMMAND_QUEUE_DESC q = {};
    q.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    TRY_HR(device->CreateCommandQueue(&q, IID_PPV_ARGS(&queue)));
    TRY_HR(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));

    auto run = [&](const gpuva_sample::Case &sample, UINT64 signal, UINT64 packets) -> int {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList4> list;
        TRY_HR(device->CreateCommandAllocator(q.Type, IID_PPV_ARGS(&allocator)));
        TRY_HR(device->CreateCommandList(0, q.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
        ComPtr<ID3D12Resource> upload, data, readback;
        TRY_HR(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, &upload));
        TRY_HR(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST, &data));
        TRY_HR(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, &readback));
        void *ptr = nullptr;
        D3D12_RANGE none = {};
        TRY_HR(upload->Map(0, &none, &ptr));
        auto *raw = static_cast<BYTE *>(ptr);
        sample.init(raw);
        DML_BUFFER_TENSOR_DESC buffers[10] = {};
        DML_TENSOR_DESC tensors[10] = {};
        DML_BUFFER_BINDING views[10] = {};
        DML_BINDING_DESC bindings[10] = {};
        UINT sizes[10][4] = {};
        for (UINT i = 0; i < 10; ++i) {
            bool scale = i == 1 || i == 4 || i == 7;
            bool gpu = i == 0 || i == 3 || i == 6 || i == 9;
            sizes[i][0] = i == 3 ? sample.filters : (i == 0 || i == 9) ? sample.images : 1u;
            sizes[i][1] = i == 0 ? 3*sample.groups : i == 3 ? 3u : (i == 6 || i == 9) ? sample.filters : 1u;
            sizes[i][2] = i == 0 ? sample.h : i == 3 ? 3u : i == 9 ? sample.h-2 : 1u;
            sizes[i][3] = i == 0 ? sample.w : i == 3 ? 3u : i == 9 ? sample.w-2 : 1u;
            buffers[i].DataType = scale ? DML_TENSOR_DATA_TYPE_FLOAT32 :
                (i == 6 ? DML_TENSOR_DATA_TYPE_INT32 : DML_TENSOR_DATA_TYPE_UINT8);
            buffers[i].DimensionCount = 4;
            buffers[i].Sizes = sizes[i];
            const UINT bytes = sizes[i][0] * sizes[i][1] * sizes[i][2] * sizes[i][3] *
                               ((scale || i == 6) ? 4u : 1u);
            buffers[i].TotalTensorSizeInBytes = (bytes + 3u) & ~3u;
            tensors[i] = {DML_TENSOR_TYPE_BUFFER, &buffers[i]};
            // Exercise both split reads and split writes on the real queue.
            views[i] = {gpu ? data.Get() : upload.Get(), sample.offset(i), buffers[i].TotalTensorSizeInBytes};
            bindings[i] = {DML_BINDING_TYPE_BUFFER, &views[i]};
        }
        upload->Unmap(0, nullptr);

        UINT unit[] = {1, 1}, zero[] = {0, 0};
        DML_QUANTIZED_LINEAR_CONVOLUTION_OPERATOR_DESC conv = {
            &tensors[0], &tensors[1], &tensors[2], &tensors[3], &tensors[4],
            &tensors[5], &tensors[6], &tensors[7], &tensors[8], &tensors[9],
            2, unit, unit, zero, zero, sample.groups};
        DML_OPERATOR_DESC desc = {DML_OPERATOR_QUANTIZED_LINEAR_CONVOLUTION, &conv};
        ComPtr<ID3D12MetaCommand> command;
        const bool gated = signal == 2 && (before.Capabilities & SUNXI_NPU_CAP_ORDERED_COPY);
        // For the cross-queue case the consumer cannot obtain valid input
        // until the producer executes its separate upload list.
        ComPtr<ID3D12CommandAllocator> uploadAllocator;
        ComPtr<ID3D12GraphicsCommandList4> uploadList;
        if (gated) {
            TRY_HR(device->CreateCommandAllocator(q.Type, IID_PPV_ARGS(&uploadAllocator)));
            TRY_HR(device->CreateCommandList(0, q.Type, uploadAllocator.Get(), nullptr, IID_PPV_ARGS(&uploadList)));
        }
        auto *copyList = gated ? uploadList.Get() : list.Get();
        copyList->CopyBufferRegion(data.Get(), 0, upload.Get(), 0, gpuva_sample::Storage);
        Transition(copyList, data.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (gated) TRY_HR(uploadList->Close());
        TRY_HR(SunxiNpuRecordDirectML(device.Get(), list.Get(), &desc, 9, bindings, &bindings[9], &command));
        Transition(list.Get(), data.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyBufferRegion(readback.Get(), 0, data.Get(), views[9].Offset, sample.outputs());
        TRY_HR(list->Close());
        const int submit = SubmitLists(device.Get(), queue.Get(), fence.Get(), signal,
                                       list.Get(), uploadList.Get());
        if (submit) return submit;
        D3D12_RANGE written = {0, sample.outputs()};
        TRY_HR(readback->Map(0, &written, &ptr));
        unsigned bad = 0;
        for (unsigned i = 0; i < sample.outputs(); ++i)
            if (static_cast<BYTE *>(ptr)[i] != sample.expected(i)) ++bad;
        readback->Unmap(0, &none);
        if (SunxiNpuEpQueryDeviceInfo(handle, &after) || after.FaultCount != before.FaultCount ||
            before.AdapterLuidHigh != after.AdapterLuidHigh || before.AdapterLuidLow != after.AdapterLuidLow ||
            after.JobsSubmitted < before.JobsSubmitted + 2*packets ||
            after.JobsCompleted < before.JobsCompleted + 2*packets || bad) {
            std::printf("GPUVA: invalid device counters or %u incorrect outputs\n", bad);
            return 10;
        }
        before = after;
        std::printf("VIP9000 GPUVA QLinearConv %u outputs passed, fence %llu\n",
                    sample.outputs(), static_cast<unsigned long long>(signal));
        return 0;
    };
    int rc = run(gpuva_sample::Rgb, 1, 1);
    if (rc || !(before.Capabilities & SUNXI_NPU_CAP_GPUVA_TILES)) return rc;
    TRY_HR(queue->Wait(fence.Get(), 1));
    // A 63x33 output rectangle needs six tiles per filter, eight planes.
    return run(gpuva_sample::Tiled, 2, 48);
}
