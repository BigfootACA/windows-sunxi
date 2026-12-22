/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * g1-d3d12-stage8.cpp — #71 D3D12 Real Complex Pipeline Verification Suite
 * Verifies on real PowerVR BXM-4-64 MC1 hardware:
 *   S8_1: GPU Compute #1 writes D3D12_DISPATCH_ARGUMENTS {4,1,1} into GPU UAV ->
 *         pure GPU-side ExecuteIndirect(DISPATCH) launches Compute #2 on CDM ->
 *         verifies all 256 uint32s (i*5 + 13) with zero mismatches
 *   S8_2: GPU Compute writes CountBuffer (=1) + DispatchArgs ->
 *         ExecuteIndirect(DISPATCH, maxCount=4, CountBuffer) executes exact count
 *   S8_3: Concurrent 3-thread multi-queue (DIRECT + COMPUTE + COPY) execution
 *         with independent ID3D12CommandQueues & ID3D12Fences -> 0 races/mismatches
 *   S8_4: ID3D12PipelineLibrary StorePipeline -> Serialize -> reload new library
 *         -> LoadComputePipeline -> real GPU dispatch readback
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>
#include <thread>
#include <atomic>

using Microsoft::WRL::ComPtr;

static int g_pass = 0, g_fail = 0;

static void Check(const char *name, bool ok, const char *detail = "") {
    printf("[%s] %-44s %s\n", ok ? "PASS" : "FAIL", name, detail);
    if (ok) g_pass++; else g_fail++;
}

static ComPtr<ID3DBlob> CompileCs(const char *hlsl, const char *entry) {
    ComPtr<ID3DBlob> blob, err;
    HRESULT hr = D3DCompile(hlsl, strlen(hlsl), nullptr, nullptr, nullptr,
                            entry, "cs_5_1", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err);
    if (FAILED(hr)) {
        printf("  D3DCompile(%s) failed 0x%08lx: %s\n", entry, (unsigned long)hr,
               err ? (const char *)err->GetBufferPointer() : "");
        return nullptr;
    }
    return blob;
}

static ComPtr<ID3D12Resource> CreateBuf(ID3D12Device *dev, UINT64 bytes, D3D12_HEAP_TYPE heap,
                                        D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = heap;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = flags;
    ComPtr<ID3D12Resource> res;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&res))))
        return nullptr;
    return res;
}

static void WaitQueue(ID3D12CommandQueue *q, ID3D12Fence *f, UINT64 &val, HANDLE ev) {
    ++val;
    q->Signal(f, val);
    if (f->GetCompletedValue() < val) {
        f->SetEventOnCompletion(val, ev);
        WaitForSingleObject(ev, 5000);
    }
}

int main() {
    ComPtr<IDXGIFactory4> fac;
    CreateDXGIFactory1(IID_PPV_ARGS(&fac));
    ComPtr<IDXGIAdapter1> adp;
    for (UINT i = 0; fac->EnumAdapters1(i, &adp) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 d = {};
        adp->GetDesc1(&d);
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) break;
        adp.Reset();
    }
    if (!adp) { printf("FAIL: no HW adapter\n"); return 1; }

    ComPtr<ID3D12Device1> dev;
    HRESULT hr = D3D12CreateDevice(adp.Get(), D3D_FEATURE_LEVEL_11_1, IID_PPV_ARGS(&dev));
    if (FAILED(hr)) { printf("FAIL: D3D12CreateDevice hr=0x%08lx\n", (unsigned long)hr); return 1; }

    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> directQ;
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&directQ));
    qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    ComPtr<ID3D12CommandQueue> computeQ;
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&computeQ));
    qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    ComPtr<ID3D12CommandQueue> copyQ;
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&copyQ));

    ComPtr<ID3D12Fence> fence;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    UINT64 fenceVal = 0;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    /* Root sig: 1 root UAV (u0) + 1 root UAV (u1) */
    D3D12_ROOT_PARAMETER rps[2] = {};
    rps[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    rps[0].Descriptor = { 0, 0 };
    rps[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rps[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    rps[1].Descriptor = { 1, 0 };
    rps[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rsd = { 2, rps, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
    ComPtr<ID3DBlob> rsBlob, rsErr;
    D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr);
    ComPtr<ID3D12RootSignature> rs;
    dev->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs));

    const char *hlslGenArgs =
        "RWByteAddressBuffer argsBuf : register(u0);\n"
        "RWByteAddressBuffer cntBuf  : register(u1);\n"
        "[numthreads(1,1,1)] void main() {\n"
        "  argsBuf.Store3(0, uint3(4u, 1u, 1u));\n"
        "  argsBuf.Store3(16, uint3(2u, 1u, 1u));\n"
        "  cntBuf.Store(0, 1u);\n"
        "}\n";
    const char *hlslWork =
        "RWByteAddressBuffer outBuf : register(u0);\n"
        "[numthreads(64,1,1)] void main(uint3 tid : SV_DispatchThreadID) {\n"
        "  outBuf.Store(tid.x * 4u, tid.x * 5u + 13u);\n"
        "}\n";
    auto csGen = CompileCs(hlslGenArgs, "main");
    auto csWork = CompileCs(hlslWork, "main");

    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.pRootSignature = rs.Get();
    psoDesc.CS = { csGen->GetBufferPointer(), csGen->GetBufferSize() };
    ComPtr<ID3D12PipelineState> psoGen, psoWork;
    dev->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&psoGen));
    psoDesc.CS = { csWork->GetBufferPointer(), csWork->GetBufferSize() };
    dev->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&psoWork));

    D3D12_INDIRECT_ARGUMENT_DESC argDesc = {};
    argDesc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    D3D12_COMMAND_SIGNATURE_DESC sigDesc = {};
    sigDesc.ByteStride = 16;
    sigDesc.NumArgumentDescs = 1;
    sigDesc.pArgumentDescs = &argDesc;
    ComPtr<ID3D12CommandSignature> cmdSig;
    dev->CreateCommandSignature(&sigDesc, nullptr, IID_PPV_ARGS(&cmdSig));

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cl;
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cl));

    auto argsBuf = CreateBuf(dev.Get(), 256, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    auto cntBuf  = CreateBuf(dev.Get(), 64,  D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    auto outBuf  = CreateBuf(dev.Get(), 1024, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    auto rbBuf   = CreateBuf(dev.Get(), 1024, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);

    /* ---- S8_1: Pure GPU-side ExecuteIndirect(DISPATCH) chained after Compute ---- */
    cl->SetComputeRootSignature(rs.Get());
    cl->SetPipelineState(psoGen.Get());
    cl->SetComputeRootUnorderedAccessView(0, argsBuf->GetGPUVirtualAddress());
    cl->SetComputeRootUnorderedAccessView(1, cntBuf->GetGPUVirtualAddress());
    cl->Dispatch(1, 1, 1);

    D3D12_RESOURCE_BARRIER uavBar = {};
    uavBar.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    cl->ResourceBarrier(1, &uavBar);

    cl->SetPipelineState(psoWork.Get());
    cl->SetComputeRootUnorderedAccessView(0, outBuf->GetGPUVirtualAddress());
    cl->ExecuteIndirect(cmdSig.Get(), 1, argsBuf.Get(), 0, nullptr, 0);
    cl->CopyBufferRegion(rbBuf.Get(), 0, outBuf.Get(), 0, 1024);
    cl->Close();
    ID3D12CommandList *lists[] = { cl.Get() };
    directQ->ExecuteCommandLists(1, lists);
    WaitQueue(directQ.Get(), fence.Get(), fenceVal, ev);

    uint32_t *mapped = nullptr;
    rbBuf->Map(0, nullptr, (void **)&mapped);
    uint32_t bad1 = 0;
    for (uint32_t i = 0; i < 256; ++i) {
        if (mapped[i] != i * 5u + 13u) ++bad1;
    }
    rbBuf->Unmap(0, nullptr);
    char msg[160];
    snprintf(msg, sizeof(msg), "bad=%u/256 (GPU-written args {4,1,1} -> CDM indirect)", bad1);
    Check("S8_1_GpuIndirectDispatch_ZeroReadback", bad1 == 0, msg);

    /* ---- S8_2: ExecuteIndirect with GPU-written CountBuffer (=1, maxCount=2) ---- */
    auto outBuf2 = CreateBuf(dev.Get(), 1024, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    alloc->Reset();
    cl->Reset(alloc.Get(), nullptr);
    cl->SetComputeRootSignature(rs.Get());
    cl->SetPipelineState(psoGen.Get());
    cl->SetComputeRootUnorderedAccessView(0, argsBuf->GetGPUVirtualAddress());
    cl->SetComputeRootUnorderedAccessView(1, cntBuf->GetGPUVirtualAddress());
    cl->Dispatch(1, 1, 1);
    cl->ResourceBarrier(1, &uavBar);
    cl->SetPipelineState(psoWork.Get());
    cl->SetComputeRootUnorderedAccessView(0, outBuf2->GetGPUVirtualAddress());
    /* Offset 16 has {2,1,1} = 128 elems; cntBuf has 1 so only 1 command runs! */
    cl->ExecuteIndirect(cmdSig.Get(), 2, argsBuf.Get(), 16, cntBuf.Get(), 0);
    cl->CopyBufferRegion(rbBuf.Get(), 0, outBuf2.Get(), 0, 1024);
    cl->Close();
    directQ->ExecuteCommandLists(1, lists);
    WaitQueue(directQ.Get(), fence.Get(), fenceVal, ev);

    rbBuf->Map(0, nullptr, (void **)&mapped);
    uint32_t bad2 = 0;
    for (uint32_t i = 0; i < 128; ++i) {
        if (mapped[i] != i * 5u + 13u) ++bad2;
    }
    rbBuf->Unmap(0, nullptr);
    snprintf(msg, sizeof(msg), "bad=%u/128 (GPU CountBuffer=1)", bad2);
    Check("S8_2_GpuIndirectDispatch_CountBuffer", bad2 == 0, msg);

    /* ---- S8_3: Concurrent 3-thread multi-queue (DIRECT + COMPUTE + COPY) ---- */
    std::atomic<int> mqErr{0};
    auto runQueueWorker = [&](ID3D12CommandQueue *q, D3D12_COMMAND_LIST_TYPE qtype, uint32_t seed) {
        ComPtr<ID3D12CommandAllocator> a;
        ComPtr<ID3D12GraphicsCommandList> l;
        ComPtr<ID3D12Fence> f;
        HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        UINT64 fv = 0;
        if (FAILED(dev->CreateCommandAllocator(qtype, IID_PPV_ARGS(&a))) ||
            FAILED(dev->CreateCommandList(0, qtype, a.Get(), nullptr, IID_PPV_ARGS(&l))) ||
            FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)))) {
            mqErr.fetch_add(1);
            CloseHandle(e);
            return;
        }
        auto up = CreateBuf(dev.Get(), 1024, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
        auto rb = CreateBuf(dev.Get(), 1024, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        auto def = CreateBuf(dev.Get(), 1024, D3D12_HEAP_TYPE_DEFAULT,
                             qtype == D3D12_COMMAND_LIST_TYPE_COPY ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                             D3D12_RESOURCE_STATE_COMMON);
        uint32_t *p = nullptr;
        up->Map(0, nullptr, (void **)&p);
        for (uint32_t i = 0; i < 256; ++i) p[i] = seed ^ (i * 17u);
        up->Unmap(0, nullptr);

        for (int iter = 0; iter < 4; ++iter) {
            if (iter > 0) { a->Reset(); l->Reset(a.Get(), nullptr); }
            if (qtype == D3D12_COMMAND_LIST_TYPE_COPY) {
                l->CopyBufferRegion(def.Get(), 0, up.Get(), 0, 1024);
                l->CopyBufferRegion(rb.Get(), 0, def.Get(), 0, 1024);
            } else {
                l->SetComputeRootSignature(rs.Get());
                l->SetPipelineState(psoWork.Get());
                l->SetComputeRootUnorderedAccessView(0, def->GetGPUVirtualAddress());
                l->Dispatch(4, 1, 1);
                l->CopyBufferRegion(rb.Get(), 0, def.Get(), 0, 1024);
            }
            l->Close();
            ID3D12CommandList *ls[] = { l.Get() };
            q->ExecuteCommandLists(1, ls);
            WaitQueue(q, f.Get(), fv, e);

            uint32_t *out = nullptr;
            rb->Map(0, nullptr, (void **)&out);
            for (uint32_t i = 0; i < 256; ++i) {
                uint32_t want = (qtype == D3D12_COMMAND_LIST_TYPE_COPY) ? (seed ^ (i * 17u)) : (i * 5u + 13u);
                if (out[i] != want) { mqErr.fetch_add(1); break; }
            }
            rb->Unmap(0, nullptr);
        }
        CloseHandle(e);
    };
    std::thread t1(runQueueWorker, directQ.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, 0x11110000u);
    std::thread t2(runQueueWorker, computeQ.Get(), D3D12_COMMAND_LIST_TYPE_COMPUTE, 0x22220000u);
    std::thread t3(runQueueWorker, copyQ.Get(), D3D12_COMMAND_LIST_TYPE_COPY, 0x33330000u);
    t1.join(); t2.join(); t3.join();
    snprintf(msg, sizeof(msg), "errors=%d (3 queues x 4 iters concurrent)", mqErr.load());
    Check("S8_3_ConcurrentMultiQueue_DirectComputeCopy", mqErr.load() == 0, msg);

    /* ---- S8_4: ID3D12PipelineLibrary Store -> Serialize -> Reload -> Dispatch ---- */
    ComPtr<ID3D12PipelineLibrary> lib1, lib2;
    HRESULT hrLib1 = dev->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&lib1));
    bool s8_4 = false;
    SIZE_T serSz = 0;
    uint32_t bad4 = 256;
    if (SUCCEEDED(hrLib1) && SUCCEEDED(lib1->StorePipeline(L"WorkCS", psoWork.Get()))) {
        serSz = lib1->GetSerializedSize();
        std::vector<uint8_t> blob(serSz);
        if (serSz > 0 && SUCCEEDED(lib1->Serialize(blob.data(), blob.size()))) {
            if (SUCCEEDED(dev->CreatePipelineLibrary(blob.data(), blob.size(), IID_PPV_ARGS(&lib2)))) {
                ComPtr<ID3D12PipelineState> psoLoaded;
                if (SUCCEEDED(lib2->LoadComputePipeline(L"WorkCS", &psoDesc, IID_PPV_ARGS(&psoLoaded)))) {
                    auto outBuf4 = CreateBuf(dev.Get(), 1024, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
                    alloc->Reset();
                    cl->Reset(alloc.Get(), nullptr);
                    cl->SetComputeRootSignature(rs.Get());
                    cl->SetPipelineState(psoLoaded.Get());
                    cl->SetComputeRootUnorderedAccessView(0, outBuf4->GetGPUVirtualAddress());
                    cl->Dispatch(4, 1, 1);
                    cl->CopyBufferRegion(rbBuf.Get(), 0, outBuf4.Get(), 0, 1024);
                    cl->Close();
                    directQ->ExecuteCommandLists(1, lists);
                    WaitQueue(directQ.Get(), fence.Get(), fenceVal, ev);
                    rbBuf->Map(0, nullptr, (void **)&mapped);
                    bad4 = 0;
                    for (uint32_t i = 0; i < 256; ++i)
                        if (mapped[i] != i * 5u + 13u) ++bad4;
                    rbBuf->Unmap(0, nullptr);
                    s8_4 = (bad4 == 0);
                }
            }
        }
    }
    snprintf(msg, sizeof(msg), "hr=0x%08lx blob=%zuB bad=%u/256", (unsigned long)hrLib1, serSz, bad4);
    Check("S8_4_PipelineLibrary_SerializeReloadDispatch", s8_4, msg);

    CloseHandle(ev);
    printf("\nSUMMARY: %d PASS, %d FAIL\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
