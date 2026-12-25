// SPDX-License-Identifier: MIT
// g1-d3d12-mlbench.cpp — Benchmark chained D3D12 Compute & DirectML SM 6.0 / SM 5.x
// dispatches (64-step Compute chain + 16-layer DirectML ElementWiseAdd chain +
// 8-layer DirectML GEMM 64x64 chain) to measure GPU-resident UAV pipelining.
#define COBJMACROS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <DirectML.h>
#ifdef __MINGW32__ /* its __uuidof does not read the identifiers in DirectML.h */
__CRT_UUID_DECL(IDMLDevice, 0x6dbd6437, 0x96fd, 0x423f, 0xa9, 0x8c, 0xae, 0x5e, 0x7c, 0x2a, 0x57, 0x3f)
__CRT_UUID_DECL(IDMLOperator, 0x26caae7a, 0x3081, 0x4633, 0x95, 0x81, 0x22, 0x6f, 0xbe, 0x57, 0x69, 0x5d)
__CRT_UUID_DECL(IDMLCompiledOperator, 0x6b15e56a, 0xbf5c, 0x4902, 0x92, 0xd8, 0xda, 0x3a, 0x65, 0x0a, 0xfe, 0xa4)
__CRT_UUID_DECL(IDMLOperatorInitializer, 0x427c1113, 0x435c, 0x469c, 0x86, 0x76, 0x4d, 0x5d, 0xd0, 0x72, 0xf8, 0x13)
__CRT_UUID_DECL(IDMLBindingTable, 0x29c687dc, 0xde74, 0x4e3b, 0xab, 0x00, 0x11, 0x68, 0xf2, 0xfc, 0x3c, 0xfc)
__CRT_UUID_DECL(IDMLCommandRecorder, 0xe6857a76, 0x2e3e, 0x4fdd, 0xbf, 0xf4, 0x5d, 0x2b, 0xa1, 0x0f, 0xb4, 0x53)
#endif
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <vector>

/* GetBindingProperties returns a structure by value: MSVC passes its address as the second argument, mingw on ARM64 in x8. */
static DML_BINDING_PROPERTIES BindingProps(IDMLDispatchable *d)
{
#ifdef __MINGW32__
    DML_BINDING_PROPERTIES p = {};
    using Fn = void *(STDMETHODCALLTYPE *)(IDMLDispatchable *, DML_BINDING_PROPERTIES *);
    (*reinterpret_cast<Fn **>(d))[8](d, &p); /* after IUnknown 3, IDMLObject 4, IDMLDeviceChild 1 */
    return p;
#else
    return d->GetBindingProperties();
#endif
}

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

typedef HRESULT(WINAPI *PFN_DMLCreateDevice)(ID3D12Device *, DML_CREATE_DEVICE_FLAGS, REFIID, void **);

static double NowMs()
{
    static LARGE_INTEGER freq = {};
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER t = {};
    QueryPerformanceCounter(&t);
    return 1000.0 * (double)t.QuadPart / (double)freq.QuadPart;
}

static HRESULT CreateBuf(ID3D12Device *dev, D3D12_HEAP_TYPE ht, UINT64 bytes,
                         D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES st, ID3D12Resource **out)
{
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = ht;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = flags;
    return dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(out));
}

static void WaitQueue(ID3D12CommandQueue *q, ID3D12Fence *f, UINT64 &val, HANDLE ev)
{
    q->Signal(f, ++val);
    if (f->GetCompletedValue() < val) {
        f->SetEventOnCompletion(val, ev);
        WaitForSingleObject(ev, 30000);
    }
}

int main()
{
    IDXGIFactory4 *fac = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) {
        std::printf("FAIL: CreateDXGIFactory1\n");
        return 1;
    }
    IDXGIAdapter1 *adp = nullptr;
    for (UINT i = 0; fac->EnumAdapters1(i, &adp) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 d = {};
        adp->GetDesc1(&d);
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            std::wprintf(L"Adapter: %ls\n", d.Description);
            break;
        }
        adp->Release();
        adp = nullptr;
    }
    if (!adp) { std::printf("FAIL: no HW adapter\n"); return 1; }

    ID3D12Device *dev = nullptr;
    if (FAILED(D3D12CreateDevice(adp, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
        std::printf("FAIL: D3D12CreateDevice\n");
        return 1;
    }

    D3D12_FEATURE_DATA_SHADER_MODEL sm = { D3D_SHADER_MODEL_6_0 };
    if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm)))) {
        std::printf("HighestShaderModel: 0x%x\n", (unsigned)sm.HighestShaderModel);
    }

    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue *q = nullptr;
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
    ID3D12CommandAllocator *alloc = nullptr;
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
    ID3D12GraphicsCommandList *cl = nullptr;
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&cl));
    cl->Close();
    ID3D12Fence *fence = nullptr;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT64 fval = 0;

    // -------------------------------------------------------------------------
    // Bench 1: 64-step chained Compute Shader (ping-pong UAV/SRV, 16384 floats)
    // -------------------------------------------------------------------------
    {
        const char *hlsl = R"(
            StructuredBuffer<float> InBuf : register(t0);
            RWStructuredBuffer<float> OutBuf : register(u0);
            [numthreads(64, 1, 1)]
            void main(uint3 tid : SV_DispatchThreadID) {
                uint i = tid.x;
                OutBuf[i] = InBuf[i] + 1.0f;
            }
        )";
        ID3DBlob *cs = nullptr, *err = nullptr;
        D3DCompile(hlsl, std::strlen(hlsl), "chain.hlsl", nullptr, nullptr, "main", "cs_5_0", 0, 0, &cs, &err);
        D3D12_ROOT_PARAMETER params[2] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[0].Descriptor.ShaderRegister = 0;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[1].Descriptor.ShaderRegister = 0;
        D3D12_ROOT_SIGNATURE_DESC rsd = { 2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
        ID3DBlob *rsb = nullptr;
        D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsb, &err);
        ID3D12RootSignature *rs = nullptr;
        dev->CreateRootSignature(0, rsb->GetBufferPointer(), rsb->GetBufferSize(), IID_PPV_ARGS(&rs));
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
        pd.pRootSignature = rs;
        pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
        ID3D12PipelineState *pso = nullptr;
        dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso));

        const UINT N = 16384;
        const UINT64 bytes = N * sizeof(float);
        ID3D12Resource *up = nullptr, *bufA = nullptr, *bufB = nullptr, *rb = nullptr;
        CreateBuf(dev, D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &up);
        CreateBuf(dev, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &bufA);
        CreateBuf(dev, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &bufB);
        CreateBuf(dev, D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &rb);

        float *p = nullptr;
        up->Map(0, nullptr, (void **)&p);
        for (UINT i = 0; i < N; ++i) p[i] = (float)(i & 255);
        up->Unmap(0, nullptr);

        auto runChain = [&](UINT steps) -> double {
            alloc->Reset();
            cl->Reset(alloc, pso);
            cl->CopyBufferRegion(bufA, 0, up, 0, bytes);
            cl->SetComputeRootSignature(rs);
            cl->SetPipelineState(pso);
            D3D12_RESOURCE_BARRIER uavBar = {};
            uavBar.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            for (UINT s = 0; s < steps; ++s) {
                ID3D12Resource *src = (s & 1) ? bufB : bufA;
                ID3D12Resource *dst = (s & 1) ? bufA : bufB;
                cl->SetComputeRootShaderResourceView(0, src->GetGPUVirtualAddress());
                cl->SetComputeRootUnorderedAccessView(1, dst->GetGPUVirtualAddress());
                cl->Dispatch(N / 64, 1, 1);
                cl->ResourceBarrier(1, &uavBar);
            }
            ID3D12Resource *finalBuf = (steps & 1) ? bufB : bufA;
            cl->CopyBufferRegion(rb, 0, finalBuf, 0, bytes);
            cl->Close();

            double t0 = NowMs();
            ID3D12CommandList *lists[] = { cl };
            q->ExecuteCommandLists(1, lists);
            WaitQueue(q, fence, fval, ev);
            return NowMs() - t0;
        };

        // Warmup + 3 timed runs of 64 chained dispatches
        runChain(64);
        double bestMs = 1e9, sumMs = 0.0;
        for (int r = 0; r < 3; ++r) {
            double ms = runChain(64);
            if (ms < bestMs) bestMs = ms;
            sumMs += ms;
        }
        float *out = nullptr;
        rb->Map(0, nullptr, (void **)&out);
        UINT bad = 0;
        for (UINT i = 0; i < N; ++i) {
            float exp = (float)(i & 255) + 64.0f;
            if (std::fabs(out[i] - exp) > 1e-4f) ++bad;
        }
        rb->Unmap(0, nullptr);
        std::printf("[BENCH1] 64x Chained CS (16K f32): mean=%.2f ms (%.3f ms/dispatch) best=%.2f ms bad=%u/%u\n",
                    sumMs / 3.0, (sumMs / 3.0) / 64.0, bestMs, bad, N);

        rb->Release(); bufB->Release(); bufA->Release(); up->Release();
        pso->Release(); rs->Release(); rsb->Release(); cs->Release();
    }

    // -------------------------------------------------------------------------
    // Bench 2: 24-layer Chained DirectML SM 6.0 ElementWiseAdd (16384 floats)
    // -------------------------------------------------------------------------
    HMODULE hDml = LoadLibraryW(L"DirectML.dll");
    auto pDmlCreate = hDml ? (PFN_DMLCreateDevice)GetProcAddress(hDml, "DMLCreateDevice") : nullptr;
    IDMLDevice *dml = nullptr;
    if (pDmlCreate && SUCCEEDED(pDmlCreate(dev, DML_CREATE_DEVICE_FLAG_NONE, IID_PPV_ARGS(&dml)))) {
        const UINT N = 16384;
        const UINT64 bytes = N * sizeof(float);
        UINT sizes[4] = { 1, 1, 1, N };
        DML_BUFFER_TENSOR_DESC btd = {};
        btd.DataType = DML_TENSOR_DATA_TYPE_FLOAT32;
        btd.DimensionCount = 4;
        btd.Sizes = sizes;
        btd.TotalTensorSizeInBytes = bytes;
        DML_TENSOR_DESC td = { DML_TENSOR_TYPE_BUFFER, &btd };
        DML_ELEMENT_WISE_ADD_OPERATOR_DESC addDesc = { &td, &td, &td };
        DML_OPERATOR_DESC opDesc = { DML_OPERATOR_ELEMENT_WISE_ADD, &addDesc };

        IDMLOperator *op = nullptr;
        IDMLCompiledOperator *comp = nullptr;
        IDMLOperatorInitializer *init = nullptr;
        IDMLCommandRecorder *rec = nullptr;
        dml->CreateOperator(&opDesc, IID_PPV_ARGS(&op));
        dml->CompileOperator(op, DML_EXECUTION_FLAG_NONE, IID_PPV_ARGS(&comp));
        dml->CreateOperatorInitializer(1, &comp, IID_PPV_ARGS(&init));
        dml->CreateCommandRecorder(IID_PPV_ARGS(&rec));

        DML_BINDING_PROPERTIES initProps = BindingProps(init);
        DML_BINDING_PROPERTIES execProps = BindingProps(comp);
        UINT descCount = std::max(initProps.RequiredDescriptorCount, execProps.RequiredDescriptorCount);
        if (descCount < 16) descCount = 16;

        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = descCount * 2;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        ID3D12DescriptorHeap *heap = nullptr;
        dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
        UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        ID3D12Resource *upA = nullptr, *upBias = nullptr, *bufA = nullptr, *bufB = nullptr, *bufBias = nullptr, *rb = nullptr;
        CreateBuf(dev, D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &upA);
        CreateBuf(dev, D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &upBias);
        CreateBuf(dev, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &bufA);
        CreateBuf(dev, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &bufB);
        CreateBuf(dev, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &bufBias);
        CreateBuf(dev, D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &rb);

        float *p = nullptr;
        upA->Map(0, nullptr, (void **)&p);
        for (UINT i = 0; i < N; ++i) p[i] = (float)(i & 63);
        upA->Unmap(0, nullptr);
        upBias->Map(0, nullptr, (void **)&p);
        for (UINT i = 0; i < N; ++i) p[i] = 0.5f;
        upBias->Unmap(0, nullptr);

        // Two binding tables for ping-pong (A+bias->B and B+bias->A)
        IDMLBindingTable *bt0 = nullptr, *bt1 = nullptr, *btInit = nullptr;
        DML_BINDING_TABLE_DESC btd0 = {};
        btd0.Dispatchable = init;
        btd0.CPUDescriptorHandle = heap->GetCPUDescriptorHandleForHeapStart();
        btd0.GPUDescriptorHandle = heap->GetGPUDescriptorHandleForHeapStart();
        btd0.SizeInDescriptors = descCount;
        dml->CreateBindingTable(&btd0, IID_PPV_ARGS(&btInit));

        alloc->Reset();
        cl->Reset(alloc, nullptr);
        cl->SetDescriptorHeaps(1, &heap);
        rec->RecordDispatch(cl, init, btInit);
        cl->CopyBufferRegion(bufBias, 0, upBias, 0, bytes);
        cl->Close();
        ID3D12CommandList *initLists[] = { cl };
        q->ExecuteCommandLists(1, initLists);
        WaitQueue(q, fence, fval, ev);

        btd0.Dispatchable = comp;
        dml->CreateBindingTable(&btd0, IID_PPV_ARGS(&bt0));
        DML_BINDING_TABLE_DESC btd1 = btd0;
        btd1.CPUDescriptorHandle.ptr += (SIZE_T)descCount * inc;
        btd1.GPUDescriptorHandle.ptr += (UINT64)descCount * inc;
        dml->CreateBindingTable(&btd1, IID_PPV_ARGS(&bt1));

        DML_BUFFER_BINDING bbA = { bufA, 0, bytes }, bbB = { bufB, 0, bytes }, bbBias = { bufBias, 0, bytes };
        DML_BINDING_DESC in0[2] = { { DML_BINDING_TYPE_BUFFER, &bbA }, { DML_BINDING_TYPE_BUFFER, &bbBias } };
        DML_BINDING_DESC out0 = { DML_BINDING_TYPE_BUFFER, &bbB };
        bt0->BindInputs(2, in0); bt0->BindOutputs(1, &out0);

        DML_BINDING_DESC in1[2] = { { DML_BINDING_TYPE_BUFFER, &bbB }, { DML_BINDING_TYPE_BUFFER, &bbBias } };
        DML_BINDING_DESC out1 = { DML_BINDING_TYPE_BUFFER, &bbA };
        bt1->BindInputs(2, in1); bt1->BindOutputs(1, &out1);

        auto runDml = [&](UINT layers) -> double {
            alloc->Reset();
            cl->Reset(alloc, nullptr);
            cl->CopyBufferRegion(bufA, 0, upA, 0, bytes);
            cl->SetDescriptorHeaps(1, &heap);
            D3D12_RESOURCE_BARRIER uavBar = {};
            uavBar.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            for (UINT s = 0; s < layers; ++s) {
                rec->RecordDispatch(cl, comp, (s & 1) ? bt1 : bt0);
                cl->ResourceBarrier(1, &uavBar);
            }
            cl->CopyBufferRegion(rb, 0, (layers & 1) ? bufB : bufA, 0, bytes);
            cl->Close();

            double t0 = NowMs();
            ID3D12CommandList *lists[] = { cl };
            q->ExecuteCommandLists(1, lists);
            WaitQueue(q, fence, fval, ev);
            return NowMs() - t0;
        };

        runDml(24);
        double bestMs = 1e9, sumMs = 0.0;
        for (int r = 0; r < 3; ++r) {
            double ms = runDml(24);
            if (ms < bestMs) bestMs = ms;
            sumMs += ms;
        }
        float *out = nullptr;
        rb->Map(0, nullptr, (void **)&out);
        UINT bad = 0;
        for (UINT i = 0; i < N; ++i) {
            float exp = (float)(i & 63) + 12.0f;
            if (std::fabs(out[i] - exp) > 1e-4f) ++bad;
        }
        rb->Unmap(0, nullptr);
        std::printf("[BENCH2] 24x Chained DirectML SM6 ElementWiseAdd (16K f32): mean=%.2f ms (%.3f ms/op) best=%.2f ms bad=%u/%u\n",
                    sumMs / 3.0, (sumMs / 3.0) / 24.0, bestMs, bad, N);

        bt1->Release(); bt0->Release(); btInit->Release();
        rb->Release(); bufBias->Release(); bufB->Release(); bufA->Release(); upBias->Release(); upA->Release();
        heap->Release(); rec->Release(); init->Release(); comp->Release(); op->Release(); dml->Release();
    }

    CloseHandle(ev);
    fence->Release(); cl->Release(); alloc->Release(); q->Release();
    dev->Release(); adp->Release(); fac->Release();
    return 0;
}
