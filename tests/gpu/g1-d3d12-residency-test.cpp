/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * g1-d3d12-residency-test.cpp — D3D12 Native GPU BO Residency & Zero-Readback GPU->GPU Copy Verification (#81)
 * Tests:
 *   1. 128 MB DEFAULT heap allocation working-set efficiency (no eager CPU shadow duplication)
 *   2. UPLOAD -> DEFAULT A -> Compute UAV transform -> DEFAULT B (GPU->GPU CopyBufferRegion) -> READBACK
 *   3. DEFAULT Texture2D RTV Clear -> CopyResource (GPU->GPU OpCopyTex2D) -> READBACK pixel verification
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

using Microsoft::WRL::ComPtr;

static SIZE_T GetWorkingSetMB() {
    PROCESS_MEMORY_COUNTERS pmc = {};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        return pmc.WorkingSetSize / (1024 * 1024);
    }
    return 0;
}

static ComPtr<ID3D12Resource> CreateBuf(ID3D12Device *dev, D3D12_HEAP_TYPE type, UINT64 size,
                                         D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES initState) {
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = type;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = size;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = flags;
    ComPtr<ID3D12Resource> res;
    HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, initState, nullptr, IID_PPV_ARGS(&res));
    if (FAILED(hr)) {
        printf("  CreateCommittedResource(type=%d, sz=%llu) failed hr=0x%08lx\n",
               (int)type, (unsigned long long)size, (unsigned long)hr);
    }
    return res;
}

static void WaitQueue(ID3D12CommandQueue *q, ID3D12Fence *f, UINT64 &val, HANDLE ev) {
    ++val;
    q->Signal(f, val);
    if (f->GetCompletedValue() < val) {
        f->SetEventOnCompletion(val, ev);
        WaitForSingleObject(ev, 10000);
    }
}

int main() {
    printf("=== g1-d3d12-residency-test (#81) [%s] ===\n", sizeof(void*) == 8 ? "ARM64" : "x86");
    int failures = 0;

    ComPtr<IDXGIFactory4> fac;
    ComPtr<IDXGIAdapter1> adp;
    ComPtr<ID3D12Device> dev;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) return 1;
    for (UINT i = 0; fac->EnumAdapters1(i, &adp) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 d = {};
        adp->GetDesc1(&d);
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) break;
        adp.Reset();
    }
    if (!adp || FAILED(D3D12CreateDevice(adp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
        printf("FAIL: D3D12CreateDevice\n");
        return 1;
    }

    D3D12_COMMAND_QUEUE_DESC qd = { D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0 };
    ComPtr<ID3D12CommandQueue> cq;
    ComPtr<ID3D12CommandAllocator> ca;
    ComPtr<ID3D12GraphicsCommandList> cl;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&cq))) ||
        FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca))) ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca.Get(), nullptr, IID_PPV_ARGS(&cl))) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        printf("FAIL: D3D12 core objects\n");
        return 1;
    }
    HANDLE ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    UINT64 fenceVal = 0;

    /* [1] 128 MB DEFAULT heap working set test */
    SIZE_T wsBefore = GetWorkingSetMB();
    std::vector<ComPtr<ID3D12Resource>> bigBufs;
    for (int i = 0; i < 8; ++i) {
        auto b = CreateBuf(dev.Get(), D3D12_HEAP_TYPE_DEFAULT, 16ULL * 1024 * 1024,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        if (!b) { ++failures; break; }
        bigBufs.push_back(b);
    }
    SIZE_T wsAfter = GetWorkingSetMB();
    SIZE_T wsDelta = (wsAfter > wsBefore) ? (wsAfter - wsBefore) : 0;
    printf("[1] 128 MB DEFAULT alloc: WS before=%zu MB after=%zu MB delta=%zu MB\n",
           wsBefore, wsAfter, wsDelta);
    if (wsDelta > 64) {
        printf("FAIL: excessive CPU shadow working-set bloat (%zu MB for 128 MB DEFAULT)\n", wsDelta);
        ++failures;
    }
    bigBufs.clear();

    /* [2] UPLOAD -> DEFAULT A -> Compute UAV -> DEFAULT B (GPU->GPU) -> READBACK */
    const UINT count = 1024 * 256; /* 1 MB = 262144 uint32 */
    const UINT bytes = count * sizeof(uint32_t);
    auto upBuf = CreateBuf(dev.Get(), D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto defA  = CreateBuf(dev.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
    auto defB  = CreateBuf(dev.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
    auto rbBuf = CreateBuf(dev.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!upBuf || !defA || !defB || !rbBuf) {
        printf("FAIL: buffer creation\n");
        return 1;
    }

    uint32_t *upPtr = nullptr;
    upBuf->Map(0, nullptr, (void**)&upPtr);
    for (UINT i = 0; i < count; ++i) upPtr[i] = 0xA0000000u ^ (i * 2654435761u);
    upBuf->Unmap(0, nullptr);

    const char *csSrc =
        "RWStructuredBuffer<uint> buf : register(u0);\n"
        "[numthreads(64, 1, 1)]\n"
        "void main(uint3 id : SV_DispatchThreadID) {\n"
        "    buf[id.x] = buf[id.x] + 0x11223344u;\n"
        "}\n";
    ComPtr<ID3DBlob> csBlob, errBlob;
    HRESULT hr = D3DCompile(csSrc, strlen(csSrc), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &csBlob, &errBlob);
    if (FAILED(hr)) {
        printf("FAIL: D3DCompile CS hr=0x%08lx %s\n", (unsigned long)hr, errBlob ? (char*)errBlob->GetBufferPointer() : "");
        return 1;
    }

    D3D12_DESCRIPTOR_RANGE range = {};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    range.NumDescriptors = 1;
    range.BaseShaderRegister = 0;
    D3D12_ROOT_PARAMETER rp = {};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp.DescriptorTable.NumDescriptorRanges = 1;
    rp.DescriptorTable.pDescriptorRanges = &range;
    D3D12_ROOT_SIGNATURE_DESC rsd = { 1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
    ComPtr<ID3DBlob> rsBlob;
    ComPtr<ID3D12RootSignature> rs;
    ComPtr<ID3D12PipelineState> pso;
    D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &errBlob);
    dev->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&rs));
    D3D12_COMPUTE_PIPELINE_STATE_DESC cpd = {};
    cpd.pRootSignature = rs.Get();
    cpd.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
    dev->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&pso));

    D3D12_DESCRIPTOR_HEAP_DESC dhd = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
    ComPtr<ID3D12DescriptorHeap> heap;
    dev->CreateDescriptorHeap(&dhd, IID_PPV_ARGS(&heap));
    D3D12_UNORDERED_ACCESS_VIEW_DESC uavd = {};
    uavd.Format = DXGI_FORMAT_UNKNOWN;
    uavd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uavd.Buffer.FirstElement = 0;
    uavd.Buffer.NumElements = count;
    uavd.Buffer.StructureByteStride = sizeof(uint32_t);
    dev->CreateUnorderedAccessView(defA.Get(), nullptr, &uavd, heap->GetCPUDescriptorHandleForHeapStart());

    LARGE_INTEGER freq, t0, t1;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    cl->CopyBufferRegion(defA.Get(), 0, upBuf.Get(), 0, bytes);
    D3D12_RESOURCE_BARRIER b1 = {};
    b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b1.Transition = { defA.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
    cl->ResourceBarrier(1, &b1);

    ID3D12DescriptorHeap *heaps[] = { heap.Get() };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(rs.Get());
    cl->SetPipelineState(pso.Get());
    cl->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
    cl->Dispatch(count / 64, 1, 1);

    D3D12_RESOURCE_BARRIER b2 = {};
    b2.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b2.UAV.pResource = defA.Get();
    cl->ResourceBarrier(1, &b2);

    b1.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    b1.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
    cl->ResourceBarrier(1, &b1);

    /* GPU -> GPU CopyBufferRegion (DEFAULT -> DEFAULT, zero CPU readback!) */
    cl->CopyBufferRegion(defB.Get(), 0, defA.Get(), 0, bytes);

    D3D12_RESOURCE_BARRIER b3 = {};
    b3.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b3.Transition = { defB.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE };
    cl->ResourceBarrier(1, &b3);

    cl->CopyBufferRegion(rbBuf.Get(), 0, defB.Get(), 0, bytes);
    cl->Close();
    ID3D12CommandList *lists[] = { cl.Get() };
    cq->ExecuteCommandLists(1, lists);
    WaitQueue(cq.Get(), fence.Get(), fenceVal, ev);
    QueryPerformanceCounter(&t1);

    uint32_t *rbPtr = nullptr;
    rbBuf->Map(0, nullptr, (void**)&rbPtr);
    UINT mismatches = 0;
    for (UINT i = 0; i < count; ++i) {
        uint32_t exp = (0xA0000000u ^ (i * 2654435761u)) + 0x11223344u;
        if (rbPtr[i] != exp) {
            if (mismatches < 5) printf("  MISMATCH[%u]: got=0x%08x exp=0x%08x\n", i, rbPtr[i], exp);
            ++mismatches;
        }
    }
    rbBuf->Unmap(0, nullptr);
    double ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart;
    printf("[2] UPLOAD->DEFAULT->CS->DEFAULT(GPU->GPU)->READBACK (1MB): mismatches=%u time=%.2f ms\n", mismatches, ms);
    if (mismatches != 0) ++failures;

    /* [3] DEFAULT Texture2D RTV Clear -> CopyResource (GPU->GPU) -> READBACK */
    const UINT W = 256, H = 256;
    D3D12_HEAP_PROPERTIES hpDef = {}; hpDef.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = W; td.Height = H; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ComPtr<ID3D12Resource> texSrc, texDst;
    dev->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&texSrc));
    td.Flags = D3D12_RESOURCE_FLAG_NONE;
    dev->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texDst));

    D3D12_DESCRIPTOR_HEAP_DESC rtvHd = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    dev->CreateDescriptorHeap(&rtvHd, IID_PPV_ARGS(&rtvHeap));
    dev->CreateRenderTargetView(texSrc.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
    UINT numRows = 0; UINT64 rowSz = 0, totalSz = 0;
    dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, &numRows, &rowSz, &totalSz);
    auto texRb = CreateBuf(dev.Get(), D3D12_HEAP_TYPE_READBACK, totalSz, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);

    ca->Reset();
    cl->Reset(ca.Get(), nullptr);
    const float clearCol[4] = { 64.0f/255.0f, 128.0f/255.0f, 192.0f/255.0f, 1.0f };
    cl->ClearRenderTargetView(rtvHeap->GetCPUDescriptorHandleForHeapStart(), clearCol, 0, nullptr);
    D3D12_RESOURCE_BARRIER tb1 = {};
    tb1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    tb1.Transition = { texSrc.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
    cl->ResourceBarrier(1, &tb1);

    /* GPU -> GPU CopyResource on Texture2D */
    cl->CopyResource(texDst.Get(), texSrc.Get());

    D3D12_RESOURCE_BARRIER tb2 = {};
    tb2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    tb2.Transition = { texDst.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE };
    cl->ResourceBarrier(1, &tb2);

    D3D12_TEXTURE_COPY_LOCATION dstLoc = { texRb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
    dstLoc.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION srcLoc = { texDst.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
    srcLoc.SubresourceIndex = 0;
    cl->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
    cl->Close();
    cq->ExecuteCommandLists(1, lists);
    WaitQueue(cq.Get(), fence.Get(), fenceVal, ev);

    uint8_t *tp = nullptr;
    texRb->Map(0, nullptr, (void**)&tp);
    UINT pxBad = 0;
    for (UINT y = 0; y < H; ++y) {
        const uint8_t *row = tp + y * fp.Footprint.RowPitch;
        for (UINT x = 0; x < W; ++x) {
            int dr = abs((int)row[x*4+0] - 64);
            int dg = abs((int)row[x*4+1] - 128);
            int db = abs((int)row[x*4+2] - 192);
            int da = abs((int)row[x*4+3] - 255);
            if (dr > 2 || dg > 2 || db > 2 || da > 2) ++pxBad;
        }
    }
    printf("[3] DEFAULT Tex2D RTV->CopyResource(GPU->GPU)->Readback: sample=(%u,%u,%u,%u) badPx=%u/%u\n",
           tp[0], tp[1], tp[2], tp[3], pxBad, W * H);
    texRb->Unmap(0, nullptr);
    if (pxBad != 0) ++failures;

    CloseHandle(ev);
    printf("=== RESULT: %s (failures=%d) ===\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
