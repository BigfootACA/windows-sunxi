/* SPDX-License-Identifier: GPL-2.0-or-later */
// Included by probe_gpuva.cpp so all probes use the same DXCore LUID,
// D3D12 feature level and resource creation path.
#include "dml_probe_case.h"
#include <climits>

namespace {
struct DmlRuntime {
    HMODULE module = nullptr;
    ~DmlRuntime() { if (module) FreeLibrary(module); }

    HRESULT open(ID3D12Device *device, IDMLDevice **out) {
        module = LoadLibraryExW(L"DirectML.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) return HRESULT_FROM_WIN32(GetLastError());
        const auto entry = GetProcAddress(module,"DMLCreateDevice");
        if (!entry) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
        decltype(&DMLCreateDevice) create;
        static_assert(sizeof(create) == sizeof(entry), "DML entrypoint size");
        std::memcpy(&create,&entry,sizeof(create));
        return create(device,DML_CREATE_DEVICE_FLAG_NONE,IID_PPV_ARGS(out));
    }
};

struct DispatchTable {
    ComPtr<IDMLBindingTable> table;
    ComPtr<ID3D12Resource> temporary;
    HRESULT init(ID3D12Device *device, IDMLDevice *dml, IDMLDispatchable *op,
                 ID3D12DescriptorHeap *heap, UINT first, UINT count) {
        const UINT increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        DML_BINDING_TABLE_DESC desc = {};
        desc.Dispatchable = op;
        desc.CPUDescriptorHandle = heap->GetCPUDescriptorHandleForHeapStart();
        desc.GPUDescriptorHandle = heap->GetGPUDescriptorHandleForHeapStart();
        desc.CPUDescriptorHandle.ptr += SIZE_T(first)*increment;
        desc.GPUDescriptorHandle.ptr += UINT64(first)*increment;
        desc.SizeInDescriptors = count;
        HRESULT hr = dml->CreateBindingTable(&desc, IID_PPV_ARGS(&table));
        if (FAILED(hr)) return hr;
        const UINT64 size = op->GetBindingProperties().TemporaryResourceSize;
        if (size) {
            hr = MakeBuffer(device,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,&temporary,size);
            if (FAILED(hr)) return hr;
            const DML_BUFFER_BINDING mem = {temporary.Get(),0,size};
            const DML_BINDING_DESC binding = {DML_BINDING_TYPE_BUFFER,&mem};
            table->BindTemporaryResource(&binding);
        }
        return S_OK;
    }
};

// Fail at the exact DirectML stage the adapter does not support. Never
// redirect the standard path to the private metacommand or mapped API.
static int StandardGemm(ID3D12Device *device, DmlGemmSample &sample,
                        ID3D12Resource *upload, ID3D12Resource *readback)
{
    DmlRuntime library;
    ComPtr<IDMLDevice> dml;
    TRY_HR(library.open(device, &dml));
    ComPtr<IDMLOperator> op;
    TRY_HR(dml->CreateOperator(&sample.op, IID_PPV_ARGS(&op)));
    ComPtr<IDMLCompiledOperator> compiled;
    const HRESULT compiledHr = dml->CompileOperator(op.Get(), DML_EXECUTION_FLAG_NONE,
                                                   IID_PPV_ARGS(&compiled));
    if (FAILED(compiledHr)) {
        // Query the system capabilities on the same adapter. Keep the
        // original failure even if a diagnostic compilation succeeds.
        D3D12_FEATURE_DATA_SHADER_MODEL shader = {D3D_SHADER_MODEL_6_0};
        const HRESULT shaderHr = device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL,
                                                              &shader,sizeof(shader));
        std::printf("Shader model query HRESULT=0x%08lx highest=0x%x\n",shaderHr,
                    SUCCEEDED(shaderHr) ? unsigned(shader.HighestShaderModel) : 0u);
        ComPtr<ID3D12Device5> dev5;
        UINT count = 0;
        HRESULT metaHr = device->QueryInterface(IID_PPV_ARGS(&dev5));
        if (SUCCEEDED(metaHr)) metaHr = dev5->EnumerateMetaCommands(&count,nullptr);
        std::printf("EnumerateMetaCommands HRESULT=0x%08lx count=%u\n",metaHr,count);
        const DML_TENSOR_DATA_TYPE types[] = {DML_TENSOR_DATA_TYPE_FLOAT32,
            DML_TENSOR_DATA_TYPE_FLOAT16,DML_TENSOR_DATA_TYPE_UINT8,DML_TENSOR_DATA_TYPE_INT8};
        for (auto type : types) {
            const DML_FEATURE_QUERY_TENSOR_DATA_TYPE_SUPPORT query = {type};
            DML_FEATURE_DATA_TENSOR_DATA_TYPE_SUPPORT result = {};
            const HRESULT hr = dml->CheckFeatureSupport(DML_FEATURE_TENSOR_DATA_TYPE_SUPPORT,
                sizeof(query),&query,sizeof(result),&result);
            std::printf("DirectML tensor type=%u HRESULT=0x%08lx supported=%u\n",
                        unsigned(type),hr,unsigned(result.IsSupported));
        }
        ComPtr<IDMLCompiledOperator> shaderOnly;
        const HRESULT fallback = dml->CompileOperator(op.Get(),DML_EXECUTION_FLAG_DISABLE_META_COMMANDS,
                                                        IID_PPV_ARGS(&shaderOnly));
        std::printf("DirectML GEMM CompileOperator default=0x%08lx disableMetaCommands=0x%08lx\n",
                    compiledHr,fallback);
        return 8;
    }
    ComPtr<IDMLOperatorInitializer> initializer;
    IDMLCompiledOperator *ops[] = {compiled.Get()};
    TRY_HR(dml->CreateOperatorInitializer(1, ops, IID_PPV_ARGS(&initializer)));
    ComPtr<IDMLCommandRecorder> recorder;
    TRY_HR(dml->CreateCommandRecorder(IID_PPV_ARGS(&recorder)));
    const auto start = initializer->GetBindingProperties();
    const auto run = compiled->GetBindingProperties();
    const UINT a = start.RequiredDescriptorCount ? start.RequiredDescriptorCount : 1u;
    const UINT b = run.RequiredDescriptorCount ? run.RequiredDescriptorCount : 1u;
    if (a > UINT_MAX - b) return 8;
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    heapDesc.NumDescriptors = a+b;
    ComPtr<ID3D12DescriptorHeap> heap;
    TRY_HR(device->CreateDescriptorHeap(&heapDesc,IID_PPV_ARGS(&heap)));
    DispatchTable initTable, execTable;
    TRY_HR(initTable.init(device,dml.Get(),initializer.Get(),heap.Get(),0,a));
    TRY_HR(execTable.init(device,dml.Get(),compiled.Get(),heap.Get(),a,b));
    ComPtr<ID3D12Resource> persistent;
    if (run.PersistentResourceSize) {
        TRY_HR(MakeBuffer(device,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                          &persistent,run.PersistentResourceSize));
        const DML_BUFFER_BINDING mem = {persistent.Get(),0,run.PersistentResourceSize};
        const DML_BINDING_DESC binding = {DML_BINDING_TYPE_BUFFER,&mem};
        initTable.table->BindOutputs(1,&binding);
        execTable.table->BindPersistentResource(&binding);
    }
    ComPtr<ID3D12Resource> lhs, rhs, output;
    TRY_HR(MakeBuffer(device,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_COPY_DEST,&lhs,sample.BytesA));
    TRY_HR(MakeBuffer(device,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_COPY_DEST,&rhs,sample.BytesB));
    TRY_HR(MakeBuffer(device,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,&output,sample.BytesY));
    DML_BUFFER_BINDING x = {lhs.Get(),0,sample.BytesA}, w = {rhs.Get(),0,sample.BytesB};
    DML_BUFFER_BINDING y = {output.Get(),0,sample.BytesY};
    const DML_BINDING_DESC inputs[] = {
        {DML_BINDING_TYPE_BUFFER,&x},{DML_BINDING_TYPE_BUFFER,&w},{DML_BINDING_TYPE_NONE,nullptr}};
    const DML_BINDING_DESC result = {DML_BINDING_TYPE_BUFFER,&y};
    execTable.table->BindInputs(3,inputs);
    execTable.table->BindOutputs(1,&result);
    D3D12_COMMAND_QUEUE_DESC desc = {};
    desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    TRY_HR(device->CreateCommandQueue(&desc,IID_PPV_ARGS(&queue)));
    TRY_HR(device->CreateCommandAllocator(desc.Type,IID_PPV_ARGS(&allocator)));
    TRY_HR(device->CreateCommandList(0,desc.Type,allocator.Get(),nullptr,IID_PPV_ARGS(&list)));
    TRY_HR(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)));
    list->CopyBufferRegion(lhs.Get(),0,upload,sample.A,sample.BytesA);
    list->CopyBufferRegion(rhs.Get(),0,upload,sample.B,sample.BytesB);
    Transition(list.Get(),lhs.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Transition(list.Get(),rhs.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap *heaps[] = {heap.Get()};
    list->SetDescriptorHeaps(1,heaps);
    recorder->RecordDispatch(list.Get(),initializer.Get(),initTable.table.Get());
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    list->ResourceBarrier(1,&barrier);
    recorder->RecordDispatch(list.Get(),compiled.Get(),execTable.table.Get());
    Transition(list.Get(),output.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(readback,0,output.Get(),0,sample.BytesY);
    TRY_HR(list->Close());
    ID3D12CommandList *lists[] = {list.Get()};
    queue->ExecuteCommandLists(1,lists);
    TRY_HR(queue->Signal(fence.Get(),1));
    const ULONGLONG begin = GetTickCount64();
    while (!fence->GetCompletedValue() && GetTickCount64()-begin < 5000) Sleep(1);
    TRY_HR(device->GetDeviceRemovedReason());
    if (fence->GetCompletedValue() != 1) {
        std::puts("DirectML command fence timed out");
        return 9;
    }
    return 0;
}
} // namespace

extern "C" int CheckDml(SUNXI_NPU_EP_HANDLE handle, int standard)
{
    DmlGemmSample sample;
    SUNXI_NPU_EP_DEVICE_INFO before = {}, after = {};
    if (SunxiNpuEpQueryDeviceInfo(handle,&before)) return 8;
    LUID id = {before.AdapterLuidLow,before.AdapterLuidHigh};
    ComPtr<IDXCoreAdapterFactory> factory;
    ComPtr<IDXCoreAdapter> adapter;
    ComPtr<ID3D12Device> device;
    TRY_HR(DXCoreCreateAdapterFactory(IID_PPV_ARGS(&factory)));
    TRY_HR(factory->GetAdapterByLuid(id,IID_PPV_ARGS(&adapter)));
    TRY_HR(D3D12CreateDevice(adapter.Get(),D3D_FEATURE_LEVEL_1_0_GENERIC,IID_PPV_ARGS(&device)));
    const auto actual = device->GetAdapterLuid();
    if (actual.LowPart != id.LowPart || actual.HighPart != id.HighPart) return 8;
    ComPtr<ID3D12Resource> upload, readback;
    TRY_HR(MakeBuffer(device.Get(),D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ,
                      &upload,sample.Total));
    void *ptr = nullptr;
    D3D12_RANGE none = {};
    TRY_HR(upload->Map(0,&none,&ptr));
    sample.fill(ptr);
    upload->Unmap(0,nullptr);
    uint32_t sequence = 0;
    if (standard) {
        TRY_HR(MakeBuffer(device.Get(),D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST,
                          &readback,sample.BytesY));
        int rc = StandardGemm(device.Get(),sample,upload.Get(),readback.Get());
        if (rc) return rc;
    } else {
        TRY_HR(sample.mapped(handle,upload.Get(),&sequence));
        if (!sequence) return 10;
    }
    auto *resource = standard ? readback.Get() : upload.Get();
    const SIZE_T offset = standard ? 0u : sample.Y;
    D3D12_RANGE written = {offset,offset+sample.BytesY};
    TRY_HR(resource->Map(0,&written,&ptr));
    const bool valid = sample.check(static_cast<const BYTE *>(ptr)+offset);
    resource->Unmap(0,&none);
    if (!valid || SunxiNpuEpQueryDeviceInfo(handle,&after) ||
        before.AdapterLuidHigh != after.AdapterLuidHigh || before.AdapterLuidLow != after.AdapterLuidLow ||
        before.FaultCount != after.FaultCount || after.JobsCompleted < before.JobsCompleted+2 ||
        after.JobsSubmitted < before.JobsSubmitted+2) {
        std::puts("DirectML output, accelerator identity or NPU counters did not match");
        return 10;
    }
    std::printf("PASS %s GEMM 4/4 values, %llu VIP completions\n",
                standard ? "system DirectML" : "mapped descriptor",
                static_cast<unsigned long long>(after.JobsCompleted-before.JobsCompleted));
    if (!standard) {
        mapped::device = device.Get();
        mapped::session = handle;
        try {
            mapped::Test();
        } catch (int line) {
            std::printf("Mapped operator failed at dml_validation.inl line %d, cases=%u values=%zu\n",
                        line,mapped::cases,mapped::valuesChecked);
            return 10;
        }
        if (SunxiNpuEpQueryDeviceInfo(handle,&after) || after.FaultCount != before.FaultCount ||
            after.AdapterLuidLow != before.AdapterLuidLow || after.AdapterLuidHigh != before.AdapterLuidHigh ||
            after.JobsCompleted-before.JobsCompleted != after.JobsSubmitted-before.JobsSubmitted) return 10;
        std::printf("PASS mapped hardware completions=%llu faults=0\n",
                    static_cast<unsigned long long>(after.JobsCompleted-before.JobsCompleted));
    }
    return 0;
}
