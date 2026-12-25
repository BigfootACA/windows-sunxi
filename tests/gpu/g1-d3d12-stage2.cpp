/* SPDX-License-Identifier: GPL-2.0-or-later */
// D3D12 Stage 2 + DirectML hardware verification for sunxi_gpu (PowerVR BXM-4-64 MC1).
// Tests:
//   1. ClearUnorderedAccessViewUint (Buffer) + ClearUnorderedAccessViewFloat (Texture2D + sub-rect)
//   2. Compute Shader RWTexture2D<float4> UAV + Texture2D<float4> SRV + Static Sampler
//   3. Root Signature 1.1 (unbounded descriptor table + DESCRIPTORS_VOLATILE) + Typed Buffer<float> SRV/UAV
//   4. Pixel Shader RWTexture2D<uint> + RWStructuredBuffer<uint> UAV writes alongside RTV0
//   5. Microsoft DirectML (DirectML.dll) ElementWiseAdd & 16x16 GEMM on PowerVR D3D12
//
// usage: g1-d3d12-stage2.exe [hw|warp]
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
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
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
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

static int g_pass = 0, g_fail = 0;

static void report(bool ok, const char *name, const char *detail = "")
{
    if (ok) ++g_pass; else ++g_fail;
    std::printf("[%s] %-50s %s\n", ok ? "PASS" : "FAIL", name, detail);
    std::fflush(stdout);
}

static ID3DBlob *compileHlsl(const char *src, const char *entry, const char *target)
{
    ID3DBlob *blob = nullptr, *err = nullptr;
    HRESULT hr = D3DCompile(src, std::strlen(src), nullptr, nullptr, nullptr, entry, target, 0, 0, &blob, &err);
    if (FAILED(hr)) {
        if (err) {
            std::printf("  HLSL %s/%s error: %.*s\n", entry, target,
                        (int)err->GetBufferSize(), (const char *)err->GetBufferPointer());
            err->Release();
        }
        return nullptr;
    }
    if (err) err->Release();
    return blob;
}

static IDXGIAdapter1 *findAdapter(bool warp)
{
    IDXGIFactory4 *f = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory4), (void **)&f))) return nullptr;
    IDXGIAdapter1 *adp = nullptr, *found = nullptr;
    if (warp) {
        f->EnumWarpAdapter(__uuidof(IDXGIAdapter1), (void **)&found);
    } else {
        for (UINT i = 0; f->EnumAdapters1(i, &adp) == S_OK; ++i) {
            DXGI_ADAPTER_DESC1 d = {};
            adp->GetDesc1(&d);
            if (!found && (wcsstr(d.Description, L"PowerVR") || wcsstr(d.Description, L"Allwinner"))) found = adp;
            else adp->Release();
        }
    }
    f->Release();
    return found;
}

static HRESULT createBuf(ID3D12Device *dev, D3D12_HEAP_TYPE heap, UINT64 bytes,
                         D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                         ID3D12Resource **out)
{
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
    return dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr,
                                        __uuidof(ID3D12Resource), (void **)out);
}

static HRESULT createTex2D(ID3D12Device *dev, UINT w, UINT h, DXGI_FORMAT fmt,
                           D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                           ID3D12Resource **out)
{
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = fmt;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = flags;
    return dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr,
                                        __uuidof(ID3D12Resource), (void **)out);
}

static void barrierTransition(ID3D12GraphicsCommandList *cl, ID3D12Resource *res,
                              D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    cl->ResourceBarrier(1, &b);
}

static void barrierUav(ID3D12GraphicsCommandList *cl, ID3D12Resource *res)
{
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = res;
    cl->ResourceBarrier(1, &b);
}

struct ExecCtx {
    ID3D12Device *dev;
    ID3D12CommandQueue *q;
    ID3D12CommandAllocator *alloc;
    ID3D12GraphicsCommandList *cl;
    ID3D12Fence *fence;
    HANDLE ev;
    UINT64 fv;

    void reset()
    {
        alloc->Reset();
        cl->Reset(alloc, nullptr);
    }
    void submitAndWait()
    {
        cl->Close();
        ID3D12CommandList *lists[] = { cl };
        q->ExecuteCommandLists(1, lists);
        ++fv;
        q->Signal(fence, fv);
        if (fence->GetCompletedValue() < fv) {
            fence->SetEventOnCompletion(fv, ev);
            WaitForSingleObject(ev, 10000);
        }
    }
};

static void testClearUav(ExecCtx &ctx)
{
    const UINT kBufCount = 256;
    ID3D12Resource *bufDef = nullptr, *bufRb = nullptr;
    ID3D12Resource *texDef = nullptr, *texRb = nullptr;
    ID3D12DescriptorHeap *gpuHeap = nullptr, *cpuHeap = nullptr;

    D3D12_DESCRIPTOR_HEAP_DESC ghd = {};
    ghd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    ghd.NumDescriptors = 4;
    ghd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ctx.dev->CreateDescriptorHeap(&ghd, __uuidof(ID3D12DescriptorHeap), (void **)&gpuHeap);
    ghd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    ctx.dev->CreateDescriptorHeap(&ghd, __uuidof(ID3D12DescriptorHeap), (void **)&cpuHeap);
    const UINT inc = ctx.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    // 1a. Buffer ClearUnorderedAccessViewUint
    createBuf(ctx.dev, D3D12_HEAP_TYPE_DEFAULT, kBufCount * 4,
              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &bufDef);
    createBuf(ctx.dev, D3D12_HEAP_TYPE_READBACK, kBufCount * 4,
              D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &bufRb);

    D3D12_UNORDERED_ACCESS_VIEW_DESC uavBuf = {};
    uavBuf.Format = DXGI_FORMAT_R32_UINT;
    uavBuf.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uavBuf.Buffer.FirstElement = 0;
    uavBuf.Buffer.NumElements = kBufCount;
    ctx.dev->CreateUnorderedAccessView(bufDef, nullptr, &uavBuf, cpuHeap->GetCPUDescriptorHandleForHeapStart());
    ctx.dev->CreateUnorderedAccessView(bufDef, nullptr, &uavBuf, gpuHeap->GetCPUDescriptorHandleForHeapStart());

    // 1b. Texture2D ClearUnorderedAccessViewFloat (full clear + sub-rect clear)
    const UINT W = 32, H = 32;
    createTex2D(ctx.dev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM,
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &texDef);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
    UINT numRows = 0; UINT64 rowSize = 0, totalBytes = 0;
    D3D12_RESOURCE_DESC td = texDef->GetDesc();
    ctx.dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, &numRows, &rowSize, &totalBytes);
    createBuf(ctx.dev, D3D12_HEAP_TYPE_READBACK, totalBytes,
              D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &texRb);

    D3D12_UNORDERED_ACCESS_VIEW_DESC uavTex = {};
    uavTex.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    uavTex.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    D3D12_CPU_DESCRIPTOR_HANDLE cpuTex = { cpuHeap->GetCPUDescriptorHandleForHeapStart().ptr + inc };
    D3D12_CPU_DESCRIPTOR_HANDLE gpuCpuTex = { gpuHeap->GetCPUDescriptorHandleForHeapStart().ptr + inc };
    D3D12_GPU_DESCRIPTOR_HANDLE gpuTex = { gpuHeap->GetGPUDescriptorHandleForHeapStart().ptr + inc };
    ctx.dev->CreateUnorderedAccessView(texDef, nullptr, &uavTex, cpuTex);
    ctx.dev->CreateUnorderedAccessView(texDef, nullptr, &uavTex, gpuCpuTex);

    ctx.reset();
    ID3D12DescriptorHeap *heaps[] = { gpuHeap };
    ctx.cl->SetDescriptorHeaps(1, heaps);
    const UINT clearU[4] = { 0xCAFEBABEu, 0u, 0u, 0u };
    ctx.cl->ClearUnorderedAccessViewUint(gpuHeap->GetGPUDescriptorHandleForHeapStart(),
                                         cpuHeap->GetCPUDescriptorHandleForHeapStart(),
                                         bufDef, clearU, 0, nullptr);
    const FLOAT clearBg[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
    ctx.cl->ClearUnorderedAccessViewFloat(gpuTex, cpuTex, texDef, clearBg, 0, nullptr);
    const FLOAT clearSub[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
    D3D12_RECT rect = { 8, 8, 24, 24 };
    ctx.cl->ClearUnorderedAccessViewFloat(gpuTex, cpuTex, texDef, clearSub, 1, &rect);

    ctx.cl->CopyBufferRegion(bufRb, 0, bufDef, 0, kBufCount * 4);
    D3D12_TEXTURE_COPY_LOCATION dstLoc = {}, srcLoc = {};
    dstLoc.pResource = texRb;
    dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dstLoc.PlacedFootprint = fp;
    srcLoc.pResource = texDef;
    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    ctx.cl->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
    ctx.submitAndWait();

    UINT *bp = nullptr;
    bufRb->Map(0, nullptr, (void **)&bp);
    int bufBad = 0;
    for (UINT i = 0; i < kBufCount; ++i) if (bp[i] != 0xCAFEBABEu) ++bufBad;
    bufRb->Unmap(0, nullptr);
    char msg[128];
    std::snprintf(msg, sizeof(msg), "bad=%d/%u val0=0x%08x", bufBad, kBufCount, bp ? 0u : 0u);
    report(bufBad == 0, "ClearUnorderedAccessViewUint (Buffer R32_UINT)", bufBad == 0 ? "256/256 exact" : msg);

    BYTE *tp = nullptr;
    texRb->Map(0, nullptr, (void **)&tp);
    int texBad = 0;
    for (UINT y = 0; y < H; ++y) {
        const UINT32 *row = (const UINT32 *)(tp + (size_t)y * fp.Footprint.RowPitch);
        for (UINT x = 0; x < W; ++x) {
            const bool inside = (x >= 8 && x < 24 && y >= 8 && y < 24);
            const UINT32 want = inside ? 0xFF0000FFu : 0xFF00FF00u;
            if (row[x] != want) ++texBad;
        }
    }
    texRb->Unmap(0, nullptr);
    std::snprintf(msg, sizeof(msg), "bad=%d/%u", texBad, W * H);
    report(texBad == 0, "ClearUnorderedAccessViewFloat (Tex2D + SubRect)", texBad == 0 ? "1024/1024 exact" : msg);

    bufDef->Release(); bufRb->Release(); texDef->Release(); texRb->Release();
    gpuHeap->Release(); cpuHeap->Release();
}

static void testComputeTexSrvUav(ExecCtx &ctx)
{
    const UINT W = 64, H = 64;
    const char *csSrc = R"(
        Texture2D<float4> srcTex : register(t0);
        RWTexture2D<float4> dstTex : register(u0);
        SamplerState samp0 : register(s0);
        [numthreads(8, 8, 1)]
        void main(uint3 tid : SV_DispatchThreadID) {
            float2 uv = (float2(tid.xy) + 0.5) / float2(64.0, 64.0);
            float4 c = srcTex.SampleLevel(samp0, uv, 0.0);
            dstTex[tid.xy] = float4(1.0 - c.r, c.b, c.g, 1.0);
        }
    )";
    ID3DBlob *csBlob = compileHlsl(csSrc, "main", "cs_5_0");
    if (!csBlob) { report(false, "CS RWTexture2D + Texture2D SRV", "HLSL compile failed"); return; }

    D3D12_DESCRIPTOR_RANGE1 ranges[2] = {};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 1;
    ranges[0].BaseShaderRegister = 0;
    ranges[0].Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1;
    ranges[1].BaseShaderRegister = 0;
    ranges[1].OffsetInDescriptorsFromTableStart = 1;
    ranges[1].Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;

    D3D12_ROOT_PARAMETER1 rp = {};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp.DescriptorTable.NumDescriptorRanges = 2;
    rp.DescriptorTable.pDescriptorRanges = ranges;

    D3D12_STATIC_SAMPLER_DESC ss = {};
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss.ShaderRegister = 0;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vrs = {};
    vrs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vrs.Desc_1_1.NumParameters = 1;
    vrs.Desc_1_1.pParameters = &rp;
    vrs.Desc_1_1.NumStaticSamplers = 1;
    vrs.Desc_1_1.pStaticSamplers = &ss;

    ID3DBlob *rsBlob = nullptr, *rsErr = nullptr;
    HRESULT hr = D3D12SerializeVersionedRootSignature(&vrs, &rsBlob, &rsErr);
    ID3D12RootSignature *rs = nullptr;
    if (SUCCEEDED(hr)) hr = ctx.dev->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
                                                         __uuidof(ID3D12RootSignature), (void **)&rs);
    if (rsErr) rsErr->Release();
    if (rsBlob) rsBlob->Release();

    ID3D12PipelineState *pso = nullptr;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = rs;
    pd.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
    if (SUCCEEDED(hr)) hr = ctx.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pso);
    csBlob->Release();
    if (FAILED(hr) || !pso) {
        char m[64]; std::snprintf(m, sizeof(m), "PSO hr=0x%08lx", (unsigned long)hr);
        report(false, "CS RWTexture2D + Texture2D SRV", m);
        if (rs) rs->Release();
        return;
    }

    ID3D12Resource *srcTex = nullptr, *dstTex = nullptr, *upBuf = nullptr, *rbBuf = nullptr;
    createTex2D(ctx.dev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &srcTex);
    createTex2D(ctx.dev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &dstTex);

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
    UINT numRows = 0; UINT64 rowSize = 0, totalBytes = 0;
    D3D12_RESOURCE_DESC td = srcTex->GetDesc();
    ctx.dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, &numRows, &rowSize, &totalBytes);
    createBuf(ctx.dev, D3D12_HEAP_TYPE_UPLOAD, totalBytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &upBuf);
    createBuf(ctx.dev, D3D12_HEAP_TYPE_READBACK, totalBytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &rbBuf);

    BYTE *up = nullptr;
    upBuf->Map(0, nullptr, (void **)&up);
    for (UINT y = 0; y < H; ++y) {
        UINT32 *row = (UINT32 *)(up + (size_t)y * fp.Footprint.RowPitch);
        for (UINT x = 0; x < W; ++x) {
            UINT8 r = (UINT8)((x * 4) & 0xFF);
            UINT8 g = (UINT8)((y * 4) & 0xFF);
            UINT8 b = (UINT8)(((x + y) * 2) & 0xFF);
            row[x] = (UINT32)r | ((UINT32)g << 8) | ((UINT32)b << 16) | 0xFF000000u;
        }
    }
    upBuf->Unmap(0, nullptr);

    ID3D12DescriptorHeap *heap = nullptr;
    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 2;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ctx.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&heap);
    const UINT inc = ctx.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_SHADER_RESOURCE_VIEW_DESC srvd = {};
    srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = 1;
    ctx.dev->CreateShaderResourceView(srcTex, &srvd, heap->GetCPUDescriptorHandleForHeapStart());

    D3D12_UNORDERED_ACCESS_VIEW_DESC uavd = {};
    uavd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    uavd.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    D3D12_CPU_DESCRIPTOR_HANDLE uavCpu = { heap->GetCPUDescriptorHandleForHeapStart().ptr + inc };
    ctx.dev->CreateUnorderedAccessView(dstTex, nullptr, &uavd, uavCpu);

    ctx.reset();
    D3D12_TEXTURE_COPY_LOCATION locA = {}, locB = {};
    locA.pResource = srcTex; locA.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    locB.pResource = upBuf;  locB.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; locB.PlacedFootprint = fp;
    ctx.cl->CopyTextureRegion(&locA, 0, 0, 0, &locB, nullptr);
    barrierTransition(ctx.cl, srcTex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    ID3D12DescriptorHeap *heaps[] = { heap };
    ctx.cl->SetDescriptorHeaps(1, heaps);
    ctx.cl->SetComputeRootSignature(rs);
    ctx.cl->SetPipelineState(pso);
    ctx.cl->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
    ctx.cl->Dispatch(W / 8, H / 8, 1);

    barrierTransition(ctx.cl, dstTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    locA.pResource = rbBuf;  locA.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; locA.PlacedFootprint = fp;
    locB.pResource = dstTex; locB.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    ctx.cl->CopyTextureRegion(&locA, 0, 0, 0, &locB, nullptr);
    ctx.submitAndWait();

    BYTE *rb = nullptr;
    rbBuf->Map(0, nullptr, (void **)&rb);
    int bad = 0;
    UINT32 sampleGot = 0, sampleWant = 0;
    for (UINT y = 0; y < H; ++y) {
        const UINT32 *row = (const UINT32 *)(rb + (size_t)y * fp.Footprint.RowPitch);
        for (UINT x = 0; x < W; ++x) {
            UINT8 r = (UINT8)((x * 4) & 0xFF);
            UINT8 g = (UINT8)((y * 4) & 0xFF);
            UINT8 b = (UINT8)(((x + y) * 2) & 0xFF);
            UINT32 want = (UINT32)(255 - r) | ((UINT32)b << 8) | ((UINT32)g << 16) | 0xFF000000u;
            if (row[x] != want) {
                if (!bad) { sampleGot = row[x]; sampleWant = want; }
                ++bad;
            }
        }
    }
    rbBuf->Unmap(0, nullptr);
    char msg[128];
    std::snprintf(msg, sizeof(msg), "bad=%d/%u got=0x%08x want=0x%08x", bad, W * H, sampleGot, sampleWant);
    report(bad == 0, "CS RWTexture2D + Texture2D SRV + StaticSampler", bad == 0 ? "4096/4096 exact" : msg);

    heap->Release(); srcTex->Release(); dstTex->Release(); upBuf->Release(); rbBuf->Release();
    pso->Release(); rs->Release();
}

static void testRootSig11UnboundedTypedBuf(ExecCtx &ctx)
{
    const UINT N = 256;
    const char *csSrc = R"(
        Buffer<float> inA : register(t0);
        Buffer<float> inB : register(t1);
        RWBuffer<float> outC : register(u0);
        [numthreads(64, 1, 1)]
        void main(uint3 tid : SV_DispatchThreadID) {
            outC[tid.x] = inA[tid.x] * 2.0 + inB[tid.x];
        }
    )";
    ID3DBlob *csBlob = compileHlsl(csSrc, "main", "cs_5_1");
    if (!csBlob) { report(false, "RS 1.1 Unbounded + Typed Buffer<float> SRV/UAV", "HLSL compile failed"); return; }

    // Unbounded SRV table (UINT_MAX) + UAV table in Root Signature 1.1!
    D3D12_DESCRIPTOR_RANGE1 rSrv = {};
    rSrv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    rSrv.NumDescriptors = UINT_MAX;
    rSrv.BaseShaderRegister = 0;
    rSrv.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;

    D3D12_DESCRIPTOR_RANGE1 rUav = {};
    rUav.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    rUav.NumDescriptors = UINT_MAX;
    rUav.BaseShaderRegister = 0;
    rUav.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;

    D3D12_ROOT_PARAMETER1 rps[2] = {};
    rps[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rps[0].DescriptorTable = { 1, &rSrv };
    rps[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rps[1].DescriptorTable = { 1, &rUav };

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vrs = {};
    vrs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vrs.Desc_1_1.NumParameters = 2;
    vrs.Desc_1_1.pParameters = rps;

    ID3DBlob *rsBlob = nullptr, *rsErr = nullptr;
    HRESULT hr = D3D12SerializeVersionedRootSignature(&vrs, &rsBlob, &rsErr);
    ID3D12RootSignature *rs = nullptr;
    if (SUCCEEDED(hr)) hr = ctx.dev->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
                                                         __uuidof(ID3D12RootSignature), (void **)&rs);
    if (rsErr) rsErr->Release();
    if (rsBlob) rsBlob->Release();

    ID3D12PipelineState *pso = nullptr;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = rs;
    pd.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
    if (SUCCEEDED(hr)) hr = ctx.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pso);
    csBlob->Release();
    if (FAILED(hr) || !pso) {
        char m[64]; std::snprintf(m, sizeof(m), "PSO hr=0x%08lx", (unsigned long)hr);
        report(false, "RS 1.1 Unbounded + Typed Buffer<float> SRV/UAV", m);
        if (rs) rs->Release();
        return;
    }

    ID3D12Resource *bufA = nullptr, *bufB = nullptr, *bufC = nullptr, *rb = nullptr;
    createBuf(ctx.dev, D3D12_HEAP_TYPE_UPLOAD, N * 4, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &bufA);
    createBuf(ctx.dev, D3D12_HEAP_TYPE_UPLOAD, N * 4, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &bufB);
    createBuf(ctx.dev, D3D12_HEAP_TYPE_DEFAULT, N * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &bufC);
    createBuf(ctx.dev, D3D12_HEAP_TYPE_READBACK, N * 4, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &rb);

    float *pa = nullptr, *pb = nullptr;
    bufA->Map(0, nullptr, (void **)&pa);
    bufB->Map(0, nullptr, (void **)&pb);
    for (UINT i = 0; i < N; ++i) { pa[i] = (float)i * 0.5f; pb[i] = 10.0f + (float)i; }
    bufA->Unmap(0, nullptr); bufB->Unmap(0, nullptr);

    ID3D12DescriptorHeap *heap = nullptr;
    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 3;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ctx.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&heap);
    const UINT inc = ctx.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R32_FLOAT;
    sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Buffer.NumElements = N;
    D3D12_CPU_DESCRIPTOR_HANDLE h0 = heap->GetCPUDescriptorHandleForHeapStart();
    ctx.dev->CreateShaderResourceView(bufA, &sd, h0);
    ctx.dev->CreateShaderResourceView(bufB, &sd, { h0.ptr + inc });

    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_R32_FLOAT;
    ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = N;
    ctx.dev->CreateUnorderedAccessView(bufC, nullptr, &ud, { h0.ptr + 2 * inc });

    ctx.reset();
    ID3D12DescriptorHeap *heaps[] = { heap };
    ctx.cl->SetDescriptorHeaps(1, heaps);
    ctx.cl->SetComputeRootSignature(rs);
    ctx.cl->SetPipelineState(pso);
    D3D12_GPU_DESCRIPTOR_HANDLE g0 = heap->GetGPUDescriptorHandleForHeapStart();
    ctx.cl->SetComputeRootDescriptorTable(0, g0);
    ctx.cl->SetComputeRootDescriptorTable(1, { g0.ptr + 2 * inc });
    ctx.cl->Dispatch(N / 64, 1, 1);
    barrierTransition(ctx.cl, bufC, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    ctx.cl->CopyBufferRegion(rb, 0, bufC, 0, N * 4);
    ctx.submitAndWait();

    float *pc = nullptr;
    rb->Map(0, nullptr, (void **)&pc);
    float maxErr = 0.0f;
    for (UINT i = 0; i < N; ++i) {
        float want = ((float)i * 0.5f) * 2.0f + (10.0f + (float)i);
        float err = std::fabs(pc[i] - want);
        if (err > maxErr) maxErr = err;
    }
    char msg[128];
    std::snprintf(msg, sizeof(msg), "maxErr=%.6f out[0]=%.2f out[255]=%.2f", maxErr, pc[0], pc[255]);
    rb->Unmap(0, nullptr);
    report(maxErr < 1e-4f, "RS 1.1 Unbounded + Typed Buffer<float> SRV/UAV", msg);

    heap->Release(); bufA->Release(); bufB->Release(); bufC->Release(); rb->Release();
    pso->Release(); rs->Release();
}

static void testPsUavWrite(ExecCtx &ctx)
{
    const UINT W = 32, H = 32;
    const char *vsSrc = R"(
        float4 main(uint id : SV_VertexID) : SV_Position {
            float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0);
            return float4(p, 0.0, 1.0);
        }
    )";
    const char *psSrc = R"(
        RWTexture2D<uint> outImg : register(u1);
        RWStructuredBuffer<uint> outCnt : register(u2);
        float4 main(float4 pos : SV_Position) : SV_Target0 {
            uint2 xy = uint2(pos.xy);
            outImg[xy] = (xy.y << 16) | xy.x;
            InterlockedAdd(outCnt[0], 1);
            return float4(0.25, 0.5, 0.75, 1.0);
        }
    )";
    ID3DBlob *vsBlob = compileHlsl(vsSrc, "main", "vs_5_0");
    ID3DBlob *psBlob = compileHlsl(psSrc, "main", "ps_5_0");
    if (!vsBlob || !psBlob) {
        report(false, "PS RWTexture2D + RWStructuredBuffer UAV Write", "HLSL compile failed");
        if (vsBlob) vsBlob->Release();
        if (psBlob) psBlob->Release();
        return;
    }

    D3D12_DESCRIPTOR_RANGE1 rng = {};
    rng.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    rng.NumDescriptors = 2;
    rng.BaseShaderRegister = 1;
    rng.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
    D3D12_ROOT_PARAMETER1 rp = {};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp.DescriptorTable = { 1, &rng };
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vrs = {};
    vrs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vrs.Desc_1_1.NumParameters = 1;
    vrs.Desc_1_1.pParameters = &rp;

    ID3DBlob *rsBlob = nullptr, *rsErr = nullptr;
    HRESULT hr = D3D12SerializeVersionedRootSignature(&vrs, &rsBlob, &rsErr);
    ID3D12RootSignature *rs = nullptr;
    if (SUCCEEDED(hr)) hr = ctx.dev->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
                                                         __uuidof(ID3D12RootSignature), (void **)&rs);
    if (rsErr) rsErr->Release();
    if (rsBlob) rsBlob->Release();

    D3D12_GRAPHICS_PIPELINE_STATE_DESC gpso = {};
    gpso.pRootSignature = rs;
    gpso.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
    gpso.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
    gpso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    gpso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    gpso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    gpso.SampleMask = UINT_MAX;
    gpso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    gpso.NumRenderTargets = 1;
    gpso.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    gpso.SampleDesc.Count = 1;
    ID3D12PipelineState *pso = nullptr;
    if (SUCCEEDED(hr)) hr = ctx.dev->CreateGraphicsPipelineState(&gpso, __uuidof(ID3D12PipelineState), (void **)&pso);
    vsBlob->Release(); psBlob->Release();
    if (FAILED(hr) || !pso) {
        char m[64]; std::snprintf(m, sizeof(m), "PSO hr=0x%08lx", (unsigned long)hr);
        report(false, "PS RWTexture2D + RWStructuredBuffer UAV Write", m);
        if (rs) rs->Release();
        return;
    }

    ID3D12Resource *rtv = nullptr, *uavTex = nullptr, *uavBuf = nullptr, *texRb = nullptr, *bufRb = nullptr;
    createTex2D(ctx.dev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &rtv);
    createTex2D(ctx.dev, W, H, DXGI_FORMAT_R32_UINT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &uavTex);
    createBuf(ctx.dev, D3D12_HEAP_TYPE_DEFAULT, 64, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &uavBuf);
    createBuf(ctx.dev, D3D12_HEAP_TYPE_READBACK, 64, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &bufRb);

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
    UINT numRows = 0; UINT64 rowSize = 0, totalBytes = 0;
    D3D12_RESOURCE_DESC td = uavTex->GetDesc();
    ctx.dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, &numRows, &rowSize, &totalBytes);
    createBuf(ctx.dev, D3D12_HEAP_TYPE_READBACK, totalBytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &texRb);

    ID3D12DescriptorHeap *rtvHeap = nullptr, *uavHeap = nullptr, *cpuHeap = nullptr;
    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
    ctx.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&rtvHeap);
    ctx.dev->CreateRenderTargetView(rtv, nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());

    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 2; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ctx.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&uavHeap);
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    ctx.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&cpuHeap);
    const UINT inc = ctx.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_UNORDERED_ACCESS_VIEW_DESC uTexD = {};
    uTexD.Format = DXGI_FORMAT_R32_UINT; uTexD.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    ctx.dev->CreateUnorderedAccessView(uavTex, nullptr, &uTexD, uavHeap->GetCPUDescriptorHandleForHeapStart());
    ctx.dev->CreateUnorderedAccessView(uavTex, nullptr, &uTexD, cpuHeap->GetCPUDescriptorHandleForHeapStart());

    D3D12_UNORDERED_ACCESS_VIEW_DESC uBufD = {};
    uBufD.Format = DXGI_FORMAT_UNKNOWN; uBufD.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uBufD.Buffer.NumElements = 16; uBufD.Buffer.StructureByteStride = 4;
    ctx.dev->CreateUnorderedAccessView(uavBuf, nullptr, &uBufD, { uavHeap->GetCPUDescriptorHandleForHeapStart().ptr + inc });
    ctx.dev->CreateUnorderedAccessView(uavBuf, nullptr, &uBufD, { cpuHeap->GetCPUDescriptorHandleForHeapStart().ptr + inc });

    ctx.reset();
    ID3D12DescriptorHeap *heaps[] = { uavHeap };
    ctx.cl->SetDescriptorHeaps(1, heaps);
    const UINT zero4[4] = { 0, 0, 0, 0 };
    ctx.cl->ClearUnorderedAccessViewUint({ uavHeap->GetGPUDescriptorHandleForHeapStart().ptr + inc },
                                         { cpuHeap->GetCPUDescriptorHandleForHeapStart().ptr + inc },
                                         uavBuf, zero4, 0, nullptr);
    D3D12_CPU_DESCRIPTOR_HANDLE rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    ctx.cl->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
    D3D12_VIEWPORT vp = { 0, 0, (float)W, (float)H, 0.0f, 1.0f };
    D3D12_RECT sc = { 0, 0, (LONG)W, (LONG)H };
    ctx.cl->RSSetViewports(1, &vp);
    ctx.cl->RSSetScissorRects(1, &sc);
    ctx.cl->SetGraphicsRootSignature(rs);
    ctx.cl->SetPipelineState(pso);
    ctx.cl->SetGraphicsRootDescriptorTable(0, uavHeap->GetGPUDescriptorHandleForHeapStart());
    ctx.cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx.cl->DrawInstanced(3, 1, 0, 0);

    D3D12_TEXTURE_COPY_LOCATION locD = {}, locS = {};
    locD.pResource = texRb; locD.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; locD.PlacedFootprint = fp;
    locS.pResource = uavTex; locS.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    ctx.cl->CopyTextureRegion(&locD, 0, 0, 0, &locS, nullptr);
    ctx.cl->CopyBufferRegion(bufRb, 0, uavBuf, 0, 64);
    ctx.submitAndWait();

    BYTE *tp = nullptr; UINT *bp = nullptr;
    texRb->Map(0, nullptr, (void **)&tp);
    bufRb->Map(0, nullptr, (void **)&bp);
    int bad = 0;
    for (UINT y = 0; y < H; ++y) {
        const UINT32 *row = (const UINT32 *)(tp + (size_t)y * fp.Footprint.RowPitch);
        for (UINT x = 0; x < W; ++x) {
            if (row[x] != ((y << 16) | x)) ++bad;
        }
    }
    const UINT cnt = bp[0];
    texRb->Unmap(0, nullptr); bufRb->Unmap(0, nullptr);
    char msg[128];
    std::snprintf(msg, sizeof(msg), "imgBad=%d/%u atomicCount=%u (want %u)", bad, W * H, cnt, W * H);
    report(bad == 0 && cnt == W * H, "PS RWTexture2D + RWStructuredBuffer UAV Write", msg);

    rtvHeap->Release(); uavHeap->Release(); cpuHeap->Release();
    rtv->Release(); uavTex->Release(); uavBuf->Release(); texRb->Release(); bufRb->Release();
    pso->Release(); rs->Release();
}

static void testDirectMl(ExecCtx &ctx)
{
    HMODULE dmlMod = LoadLibraryW(L"DirectML.dll");
    if (!dmlMod) {
        report(false, "DirectML LoadLibrary(DirectML.dll)", "not found");
        return;
    }
    using PFN_DMLCreateDevice = HRESULT (WINAPI *)(ID3D12Device *, DML_CREATE_DEVICE_FLAGS, REFIID, void **);
    auto pfnCreate = (PFN_DMLCreateDevice)GetProcAddress(dmlMod, "DMLCreateDevice");
    if (!pfnCreate) {
        report(false, "DirectML GetProcAddress(DMLCreateDevice)", "missing export");
        FreeLibrary(dmlMod);
        return;
    }

    IDMLDevice *dml = nullptr;
    HRESULT hr = pfnCreate(ctx.dev, DML_CREATE_DEVICE_FLAG_NONE, __uuidof(IDMLDevice), (void **)&dml);
    char msg[160];
    std::snprintf(msg, sizeof(msg), "hr=0x%08lx", (unsigned long)hr);
    report(SUCCEEDED(hr) && dml, "DirectML DMLCreateDevice on PowerVR D3D12", msg);
    if (FAILED(hr) || !dml) { FreeLibrary(dmlMod); return; }

    // 5a. DirectML ElementWiseAdd (256 float32s)
    {
        const UINT N = 256;
        const UINT sizes[4] = { 1, 1, 1, N };
        const UINT strides[4] = { N, N, N, 1 };
        DML_BUFFER_TENSOR_DESC btd = {};
        btd.DataType = DML_TENSOR_DATA_TYPE_FLOAT32;
        btd.DimensionCount = 4;
        btd.Sizes = sizes;
        btd.Strides = strides;
        btd.TotalTensorSizeInBytes = N * 4;
        DML_TENSOR_DESC td = { DML_TENSOR_TYPE_BUFFER, &btd };

        DML_ELEMENT_WISE_ADD_OPERATOR_DESC addDesc = {};
        addDesc.ATensor = &td;
        addDesc.BTensor = &td;
        addDesc.OutputTensor = &td;
        DML_OPERATOR_DESC opDesc = { DML_OPERATOR_ELEMENT_WISE_ADD, &addDesc };

        IDMLOperator *op = nullptr;
        IDMLCompiledOperator *cop = nullptr;
        IDMLOperatorInitializer *init = nullptr;
        IDMLCommandRecorder *rec = nullptr;
        IDMLBindingTable *bt = nullptr;

        hr = dml->CreateOperator(&opDesc, __uuidof(IDMLOperator), (void **)&op);
        if (SUCCEEDED(hr)) hr = dml->CompileOperator(op, DML_EXECUTION_FLAG_NONE, __uuidof(IDMLCompiledOperator), (void **)&cop);
        if (SUCCEEDED(hr)) {
            IDMLCompiledOperator *ops[] = { cop };
            hr = dml->CreateOperatorInitializer(1, ops, __uuidof(IDMLOperatorInitializer), (void **)&init);
        }
        if (SUCCEEDED(hr)) hr = dml->CreateCommandRecorder(__uuidof(IDMLCommandRecorder), (void **)&rec);

        if (FAILED(hr)) {
            std::snprintf(msg, sizeof(msg), "compile hr=0x%08lx", (unsigned long)hr);
            report(false, "DirectML ElementWiseAdd (256 f32)", msg);
        } else {
            DML_BINDING_PROPERTIES initProps = BindingProps(init);
            DML_BINDING_PROPERTIES execProps = BindingProps(cop);
            const UINT descCount = (initProps.RequiredDescriptorCount > execProps.RequiredDescriptorCount)
                                       ? initProps.RequiredDescriptorCount : execProps.RequiredDescriptorCount;
            const UINT64 tempSz = (initProps.TemporaryResourceSize > execProps.TemporaryResourceSize)
                                      ? initProps.TemporaryResourceSize : execProps.TemporaryResourceSize;
            const UINT64 persSz = execProps.PersistentResourceSize;

            ID3D12DescriptorHeap *heap = nullptr;
            D3D12_DESCRIPTOR_HEAP_DESC hd = {};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd.NumDescriptors = descCount ? descCount : 4;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            ctx.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&heap);

            DML_BINDING_TABLE_DESC btdesc = {};
            btdesc.Dispatchable = init;
            btdesc.CPUDescriptorHandle = heap->GetCPUDescriptorHandleForHeapStart();
            btdesc.GPUDescriptorHandle = heap->GetGPUDescriptorHandleForHeapStart();
            btdesc.SizeInDescriptors = hd.NumDescriptors;
            dml->CreateBindingTable(&btdesc, __uuidof(IDMLBindingTable), (void **)&bt);

            ID3D12Resource *bufA = nullptr, *bufB = nullptr, *bufOut = nullptr, *upA = nullptr, *upB = nullptr, *rb = nullptr;
            ID3D12Resource *tempBuf = nullptr, *persBuf = nullptr;
            createBuf(ctx.dev, D3D12_HEAP_TYPE_UPLOAD, N * 4, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &upA);
            createBuf(ctx.dev, D3D12_HEAP_TYPE_UPLOAD, N * 4, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &upB);
            createBuf(ctx.dev, D3D12_HEAP_TYPE_DEFAULT, N * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST, &bufA);
            createBuf(ctx.dev, D3D12_HEAP_TYPE_DEFAULT, N * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST, &bufB);
            createBuf(ctx.dev, D3D12_HEAP_TYPE_DEFAULT, N * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &bufOut);
            createBuf(ctx.dev, D3D12_HEAP_TYPE_READBACK, N * 4, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &rb);
            if (tempSz) createBuf(ctx.dev, D3D12_HEAP_TYPE_DEFAULT, tempSz, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &tempBuf);
            if (persSz) createBuf(ctx.dev, D3D12_HEAP_TYPE_DEFAULT, persSz, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &persBuf);

            float *pa = nullptr, *pb = nullptr;
            upA->Map(0, nullptr, (void **)&pa); upB->Map(0, nullptr, (void **)&pb);
            for (UINT i = 0; i < N; ++i) { pa[i] = (float)i * 1.25f; pb[i] = -3.5f + (float)i * 0.5f; }
            upA->Unmap(0, nullptr); upB->Unmap(0, nullptr);

            // Initialize operator
            if (tempBuf) {
                DML_BUFFER_BINDING tb = { tempBuf, 0, tempSz };
                DML_BINDING_DESC bd = { DML_BINDING_TYPE_BUFFER, &tb };
                bt->BindTemporaryResource(&bd);
            }
            if (persBuf) {
                DML_BUFFER_BINDING pbnd = { persBuf, 0, persSz };
                DML_BINDING_DESC bd = { DML_BINDING_TYPE_BUFFER, &pbnd };
                bt->BindOutputs(1, &bd);
            }
            ctx.reset();
            ID3D12DescriptorHeap *heaps[] = { heap };
            ctx.cl->SetDescriptorHeaps(1, heaps);
            rec->RecordDispatch(ctx.cl, init, bt);
            ctx.submitAndWait();

            // Execute operator
            btdesc.Dispatchable = cop;
            bt->Reset(&btdesc);
            DML_BUFFER_BINDING inB[2] = { { bufA, 0, N * 4 }, { bufB, 0, N * 4 } };
            DML_BINDING_DESC inD[2] = { { DML_BINDING_TYPE_BUFFER, &inB[0] }, { DML_BINDING_TYPE_BUFFER, &inB[1] } };
            DML_BUFFER_BINDING outB = { bufOut, 0, N * 4 };
            DML_BINDING_DESC outD = { DML_BINDING_TYPE_BUFFER, &outB };
            bt->BindInputs(2, inD);
            bt->BindOutputs(1, &outD);
            if (tempBuf) {
                DML_BUFFER_BINDING tb = { tempBuf, 0, tempSz };
                DML_BINDING_DESC bd = { DML_BINDING_TYPE_BUFFER, &tb };
                bt->BindTemporaryResource(&bd);
            }
            if (persBuf) {
                DML_BUFFER_BINDING pbnd = { persBuf, 0, persSz };
                DML_BINDING_DESC bd = { DML_BINDING_TYPE_BUFFER, &pbnd };
                bt->BindPersistentResource(&bd);
            }

            ctx.reset();
            ctx.cl->CopyBufferRegion(bufA, 0, upA, 0, N * 4);
            ctx.cl->CopyBufferRegion(bufB, 0, upB, 0, N * 4);
            barrierTransition(ctx.cl, bufA, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            barrierTransition(ctx.cl, bufB, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ctx.cl->SetDescriptorHeaps(1, heaps);
            rec->RecordDispatch(ctx.cl, cop, bt);
            barrierTransition(ctx.cl, bufOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            ctx.cl->CopyBufferRegion(rb, 0, bufOut, 0, N * 4);
            ctx.submitAndWait();

            float *po = nullptr;
            rb->Map(0, nullptr, (void **)&po);
            float maxErr = 0.0f;
            for (UINT i = 0; i < N; ++i) {
                float want = (float)i * 1.25f + (-3.5f + (float)i * 0.5f);
                float err = std::fabs(po[i] - want);
                if (err > maxErr) maxErr = err;
            }
            std::snprintf(msg, sizeof(msg), "maxErr=%.6f out[0]=%.2f out[255]=%.2f desc=%u",
                          maxErr, po[0], po[255], descCount);
            rb->Unmap(0, nullptr);
            report(maxErr < 1e-4f, "DirectML ElementWiseAdd (256 f32)", msg);

            if (tempBuf) tempBuf->Release();
            if (persBuf) persBuf->Release();
            bufA->Release(); bufB->Release(); bufOut->Release(); upA->Release(); upB->Release(); rb->Release();
            heap->Release();
        }
        if (bt) bt->Release();
        if (rec) rec->Release();
        if (init) init->Release();
        if (cop) cop->Release();
        if (op) op->Release();
    }

    // 5b. DirectML GEMM (16x16 * 16x16 float32)
    {
        const UINT M = 16, K = 16, N = 16;
        const UINT sizes[4] = { 1, 1, M, N };
        const UINT strides[4] = { M * N, M * N, N, 1 };
        DML_BUFFER_TENSOR_DESC btd = {};
        btd.DataType = DML_TENSOR_DATA_TYPE_FLOAT32;
        btd.DimensionCount = 4;
        btd.Sizes = sizes;
        btd.Strides = strides;
        btd.TotalTensorSizeInBytes = M * N * 4;
        DML_TENSOR_DESC td = { DML_TENSOR_TYPE_BUFFER, &btd };

        DML_GEMM_OPERATOR_DESC gemmDesc = {};
        gemmDesc.ATensor = &td;
        gemmDesc.BTensor = &td;
        gemmDesc.CTensor = nullptr;
        gemmDesc.OutputTensor = &td;
        gemmDesc.TransA = DML_MATRIX_TRANSFORM_NONE;
        gemmDesc.TransB = DML_MATRIX_TRANSFORM_NONE;
        gemmDesc.Alpha = 1.0f;
        gemmDesc.Beta = 0.0f;
        DML_OPERATOR_DESC opDesc = { DML_OPERATOR_GEMM, &gemmDesc };

        IDMLOperator *op = nullptr;
        IDMLCompiledOperator *cop = nullptr;
        IDMLOperatorInitializer *init = nullptr;
        IDMLCommandRecorder *rec = nullptr;
        IDMLBindingTable *bt = nullptr;

        hr = dml->CreateOperator(&opDesc, __uuidof(IDMLOperator), (void **)&op);
        if (SUCCEEDED(hr)) hr = dml->CompileOperator(op, DML_EXECUTION_FLAG_NONE, __uuidof(IDMLCompiledOperator), (void **)&cop);
        if (SUCCEEDED(hr)) {
            IDMLCompiledOperator *ops[] = { cop };
            hr = dml->CreateOperatorInitializer(1, ops, __uuidof(IDMLOperatorInitializer), (void **)&init);
        }
        if (SUCCEEDED(hr)) hr = dml->CreateCommandRecorder(__uuidof(IDMLCommandRecorder), (void **)&rec);

        if (FAILED(hr)) {
            std::snprintf(msg, sizeof(msg), "compile hr=0x%08lx", (unsigned long)hr);
            report(false, "DirectML GEMM (16x16 f32)", msg);
        } else {
            DML_BINDING_PROPERTIES initProps = BindingProps(init);
            DML_BINDING_PROPERTIES execProps = BindingProps(cop);
            const UINT descCount = (initProps.RequiredDescriptorCount > execProps.RequiredDescriptorCount)
                                       ? initProps.RequiredDescriptorCount : execProps.RequiredDescriptorCount;
            const UINT64 tempSz = (initProps.TemporaryResourceSize > execProps.TemporaryResourceSize)
                                      ? initProps.TemporaryResourceSize : execProps.TemporaryResourceSize;
            const UINT64 persSz = execProps.PersistentResourceSize;

            ID3D12DescriptorHeap *heap = nullptr;
            D3D12_DESCRIPTOR_HEAP_DESC hd = {};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd.NumDescriptors = descCount ? descCount : 4;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            ctx.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&heap);

            DML_BINDING_TABLE_DESC btdesc = {};
            btdesc.Dispatchable = init;
            btdesc.CPUDescriptorHandle = heap->GetCPUDescriptorHandleForHeapStart();
            btdesc.GPUDescriptorHandle = heap->GetGPUDescriptorHandleForHeapStart();
            btdesc.SizeInDescriptors = hd.NumDescriptors;
            dml->CreateBindingTable(&btdesc, __uuidof(IDMLBindingTable), (void **)&bt);

            const UINT64 bytes = M * N * 4;
            ID3D12Resource *bufA = nullptr, *bufB = nullptr, *bufOut = nullptr, *upA = nullptr, *upB = nullptr, *rb = nullptr;
            ID3D12Resource *tempBuf = nullptr, *persBuf = nullptr;
            createBuf(ctx.dev, D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &upA);
            createBuf(ctx.dev, D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &upB);
            createBuf(ctx.dev, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST, &bufA);
            createBuf(ctx.dev, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST, &bufB);
            createBuf(ctx.dev, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &bufOut);
            createBuf(ctx.dev, D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &rb);
            if (tempSz) createBuf(ctx.dev, D3D12_HEAP_TYPE_DEFAULT, tempSz, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &tempBuf);
            if (persSz) createBuf(ctx.dev, D3D12_HEAP_TYPE_DEFAULT, persSz, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &persBuf);

            std::vector<float> hA(M * K), hB(K * N);
            for (UINT r = 0; r < M; ++r)
                for (UINT c = 0; c < K; ++c) hA[r * K + c] = (float)((r + 1) * 0.25f - (c * 0.125f));
            for (UINT r = 0; r < K; ++r)
                for (UINT c = 0; c < N; ++c) hB[r * N + c] = (float)((c + 1) * 0.5f + (r * 0.1f));
            void *mp = nullptr;
            upA->Map(0, nullptr, &mp); std::memcpy(mp, hA.data(), bytes); upA->Unmap(0, nullptr);
            upB->Map(0, nullptr, &mp); std::memcpy(mp, hB.data(), bytes); upB->Unmap(0, nullptr);

            if (tempBuf) {
                DML_BUFFER_BINDING tb = { tempBuf, 0, tempSz };
                DML_BINDING_DESC bd = { DML_BINDING_TYPE_BUFFER, &tb };
                bt->BindTemporaryResource(&bd);
            }
            if (persBuf) {
                DML_BUFFER_BINDING pbnd = { persBuf, 0, persSz };
                DML_BINDING_DESC bd = { DML_BINDING_TYPE_BUFFER, &pbnd };
                bt->BindOutputs(1, &bd);
            }
            ctx.reset();
            ID3D12DescriptorHeap *heaps[] = { heap };
            ctx.cl->SetDescriptorHeaps(1, heaps);
            rec->RecordDispatch(ctx.cl, init, bt);
            ctx.submitAndWait();

            btdesc.Dispatchable = cop;
            bt->Reset(&btdesc);
            DML_BUFFER_BINDING inB[2] = { { bufA, 0, bytes }, { bufB, 0, bytes } };
            DML_BINDING_DESC inD[3] = {
                { DML_BINDING_TYPE_BUFFER, &inB[0] },
                { DML_BINDING_TYPE_BUFFER, &inB[1] },
                { DML_BINDING_TYPE_NONE, nullptr }
            };
            DML_BUFFER_BINDING outB = { bufOut, 0, bytes };
            DML_BINDING_DESC outD = { DML_BINDING_TYPE_BUFFER, &outB };
            bt->BindInputs(3, inD);
            bt->BindOutputs(1, &outD);
            if (tempBuf) {
                DML_BUFFER_BINDING tb = { tempBuf, 0, tempSz };
                DML_BINDING_DESC bd = { DML_BINDING_TYPE_BUFFER, &tb };
                bt->BindTemporaryResource(&bd);
            }
            if (persBuf) {
                DML_BUFFER_BINDING pbnd = { persBuf, 0, persSz };
                DML_BINDING_DESC bd = { DML_BINDING_TYPE_BUFFER, &pbnd };
                bt->BindPersistentResource(&bd);
            }

            ctx.reset();
            ctx.cl->CopyBufferRegion(bufA, 0, upA, 0, bytes);
            ctx.cl->CopyBufferRegion(bufB, 0, upB, 0, bytes);
            barrierTransition(ctx.cl, bufA, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            barrierTransition(ctx.cl, bufB, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ctx.cl->SetDescriptorHeaps(1, heaps);
            rec->RecordDispatch(ctx.cl, cop, bt);
            barrierTransition(ctx.cl, bufOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            ctx.cl->CopyBufferRegion(rb, 0, bufOut, 0, bytes);
            ctx.submitAndWait();

            float *po = nullptr;
            rb->Map(0, nullptr, (void **)&po);
            float maxErr = 0.0f;
            int printed = 0;
            for (UINT r = 0; r < M; ++r) {
                for (UINT c = 0; c < N; ++c) {
                    float ref = 0.0f;
                    for (UINT k = 0; k < K; ++k) ref += hA[r * K + k] * hB[k * N + c];
                    float err = std::fabs(po[r * N + c] - ref);
                    if (err > 1e-3f && printed < 8) {
                        std::printf("    GEMM mismatch (%u,%u): got=%.4f ref=%.4f diff=%.4f\n",
                                    r, c, po[r * N + c], ref, po[r * N + c] - ref);
                        ++printed;
                    }
                    if (err > maxErr) maxErr = err;
                }
            }
            std::snprintf(msg, sizeof(msg), "maxErr=%.6f out[0]=%.3f out[255]=%.3f",
                          maxErr, po[0], po[M * N - 1]);
            rb->Unmap(0, nullptr);
            report(maxErr < 1e-3f, "DirectML GEMM (16x16 f32)", msg);

            if (tempBuf) tempBuf->Release();
            if (persBuf) persBuf->Release();
            bufA->Release(); bufB->Release(); bufOut->Release(); upA->Release(); upB->Release(); rb->Release();
            heap->Release();
        }
        if (bt) bt->Release();
        if (rec) rec->Release();
        if (init) init->Release();
        if (cop) cop->Release();
        if (op) op->Release();
    }

    // 5c. DirectML 2D Convolution (1x1x8x8 input * 1x1x3x3 kernel -> 1x1x6x6 output)
    {
        const UINT inSizes[4] = { 1, 1, 8, 8 }, inStrides[4] = { 64, 64, 8, 1 };
        const UINT wSizes[4]  = { 1, 1, 3, 3 }, wStrides[4]  = { 9, 9, 3, 1 };
        const UINT outSizes[4]= { 1, 1, 6, 6 }, outStrides[4]= { 36, 36, 6, 1 };
        DML_BUFFER_TENSOR_DESC inBtd = {}, wBtd = {}, outBtd = {};
        inBtd.DataType = wBtd.DataType = outBtd.DataType = DML_TENSOR_DATA_TYPE_FLOAT32;
        inBtd.DimensionCount = wBtd.DimensionCount = outBtd.DimensionCount = 4;
        inBtd.Sizes = inSizes; inBtd.Strides = inStrides; inBtd.TotalTensorSizeInBytes = 64 * 4;
        wBtd.Sizes = wSizes;   wBtd.Strides = wStrides;   wBtd.TotalTensorSizeInBytes = 9 * 4;
        outBtd.Sizes = outSizes; outBtd.Strides = outStrides; outBtd.TotalTensorSizeInBytes = 36 * 4;
        DML_TENSOR_DESC inTd = { DML_TENSOR_TYPE_BUFFER, &inBtd };
        DML_TENSOR_DESC wTd  = { DML_TENSOR_TYPE_BUFFER, &wBtd };
        DML_TENSOR_DESC outTd= { DML_TENSOR_TYPE_BUFFER, &outBtd };

        const UINT strides2d[2] = { 1, 1 }, dilations2d[2] = { 1, 1 }, pad2d[2] = { 0, 0 };
        DML_CONVOLUTION_OPERATOR_DESC convDesc = {};
        convDesc.InputTensor = &inTd;
        convDesc.FilterTensor = &wTd;
        convDesc.BiasTensor = nullptr;
        convDesc.OutputTensor = &outTd;
        convDesc.Mode = DML_CONVOLUTION_MODE_CROSS_CORRELATION;
        convDesc.Direction = DML_CONVOLUTION_DIRECTION_FORWARD;
        convDesc.DimensionCount = 2;
        convDesc.Strides = strides2d;
        convDesc.Dilations = dilations2d;
        convDesc.StartPadding = pad2d;
        convDesc.EndPadding = pad2d;
        convDesc.OutputPadding = pad2d;
        convDesc.GroupCount = 1;
        DML_OPERATOR_DESC opDesc = { DML_OPERATOR_CONVOLUTION, &convDesc };

        IDMLOperator *op = nullptr;
        IDMLCompiledOperator *cop = nullptr;
        IDMLOperatorInitializer *init = nullptr;
        IDMLCommandRecorder *rec = nullptr;
        IDMLBindingTable *bt = nullptr;

        hr = dml->CreateOperator(&opDesc, __uuidof(IDMLOperator), (void **)&op);
        if (SUCCEEDED(hr)) hr = dml->CompileOperator(op, DML_EXECUTION_FLAG_NONE, __uuidof(IDMLCompiledOperator), (void **)&cop);
        if (SUCCEEDED(hr)) {
            IDMLCompiledOperator *ops[] = { cop };
            hr = dml->CreateOperatorInitializer(1, ops, __uuidof(IDMLOperatorInitializer), (void **)&init);
        }
        if (SUCCEEDED(hr)) hr = dml->CreateCommandRecorder(__uuidof(IDMLCommandRecorder), (void **)&rec);
        if (FAILED(hr)) {
            std::snprintf(msg, sizeof(msg), "compile hr=0x%08lx", (unsigned long)hr);
            report(false, "DirectML Conv2D (8x8 * 3x3 -> 6x6 f32)", msg);
        } else {
            DML_BINDING_PROPERTIES ip = BindingProps(init);
            DML_BINDING_PROPERTIES ep = BindingProps(cop);
            const UINT dc = (ip.RequiredDescriptorCount > ep.RequiredDescriptorCount) ? ip.RequiredDescriptorCount : ep.RequiredDescriptorCount;
            const UINT64 tsz = (ip.TemporaryResourceSize > ep.TemporaryResourceSize) ? ip.TemporaryResourceSize : ep.TemporaryResourceSize;
            const UINT64 psz = ep.PersistentResourceSize;
            ID3D12DescriptorHeap *heap = nullptr;
            D3D12_DESCRIPTOR_HEAP_DESC hd = {};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd.NumDescriptors = dc ? dc : 4;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            ctx.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&heap);
            DML_BINDING_TABLE_DESC btdesc = { init, heap->GetCPUDescriptorHandleForHeapStart(), heap->GetGPUDescriptorHandleForHeapStart(), hd.NumDescriptors };
            dml->CreateBindingTable(&btdesc, __uuidof(IDMLBindingTable), (void **)&bt);

            ID3D12Resource *bIn = nullptr, *bW = nullptr, *bOut = nullptr, *uIn = nullptr, *uW = nullptr, *rb = nullptr;
            ID3D12Resource *tBuf = nullptr, *pBuf = nullptr;
            createBuf(ctx.dev, D3D12_HEAP_TYPE_UPLOAD, 64 * 4, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &uIn);
            createBuf(ctx.dev, D3D12_HEAP_TYPE_UPLOAD, 9 * 4, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &uW);
            createBuf(ctx.dev, D3D12_HEAP_TYPE_DEFAULT, 64 * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST, &bIn);
            createBuf(ctx.dev, D3D12_HEAP_TYPE_DEFAULT, 9 * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST, &bW);
            createBuf(ctx.dev, D3D12_HEAP_TYPE_DEFAULT, 36 * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &bOut);
            createBuf(ctx.dev, D3D12_HEAP_TYPE_READBACK, 36 * 4, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &rb);
            if (tsz) createBuf(ctx.dev, D3D12_HEAP_TYPE_DEFAULT, tsz, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &tBuf);
            if (psz) createBuf(ctx.dev, D3D12_HEAP_TYPE_DEFAULT, psz, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &pBuf);

            float hIn[64], hW[9] = { 1, 0, -1, 2, 0, -2, 1, 0, -1 };
            for (int i = 0; i < 64; ++i) hIn[i] = (float)(i % 8) * 0.5f + (float)(i / 8) * 0.25f;
            void *mp = nullptr;
            uIn->Map(0, nullptr, &mp); std::memcpy(mp, hIn, sizeof(hIn)); uIn->Unmap(0, nullptr);
            uW->Map(0, nullptr, &mp);  std::memcpy(mp, hW, sizeof(hW));   uW->Unmap(0, nullptr);

            if (tBuf) { DML_BUFFER_BINDING tb = { tBuf, 0, tsz }; DML_BINDING_DESC bd = { DML_BINDING_TYPE_BUFFER, &tb }; bt->BindTemporaryResource(&bd); }
            if (pBuf) { DML_BUFFER_BINDING pb = { pBuf, 0, psz }; DML_BINDING_DESC bd = { DML_BINDING_TYPE_BUFFER, &pb }; bt->BindOutputs(1, &bd); }
            ctx.reset();
            ID3D12DescriptorHeap *heaps[] = { heap };
            ctx.cl->SetDescriptorHeaps(1, heaps);
            rec->RecordDispatch(ctx.cl, init, bt);
            ctx.submitAndWait();

            btdesc.Dispatchable = cop; bt->Reset(&btdesc);
            DML_BUFFER_BINDING inB[2] = { { bIn, 0, 64 * 4 }, { bW, 0, 9 * 4 } };
            DML_BINDING_DESC inD[3] = { { DML_BINDING_TYPE_BUFFER, &inB[0] }, { DML_BINDING_TYPE_BUFFER, &inB[1] }, { DML_BINDING_TYPE_NONE, nullptr } };
            DML_BUFFER_BINDING outB = { bOut, 0, 36 * 4 };
            DML_BINDING_DESC outD = { DML_BINDING_TYPE_BUFFER, &outB };
            bt->BindInputs(3, inD); bt->BindOutputs(1, &outD);
            if (tBuf) { DML_BUFFER_BINDING tb = { tBuf, 0, tsz }; DML_BINDING_DESC bd = { DML_BINDING_TYPE_BUFFER, &tb }; bt->BindTemporaryResource(&bd); }
            if (pBuf) { DML_BUFFER_BINDING pb = { pBuf, 0, psz }; DML_BINDING_DESC bd = { DML_BINDING_TYPE_BUFFER, &pb }; bt->BindPersistentResource(&bd); }

            ctx.reset();
            ctx.cl->CopyBufferRegion(bIn, 0, uIn, 0, 64 * 4);
            ctx.cl->CopyBufferRegion(bW, 0, uW, 0, 9 * 4);
            barrierTransition(ctx.cl, bIn, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            barrierTransition(ctx.cl, bW, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ctx.cl->SetDescriptorHeaps(1, heaps);
            rec->RecordDispatch(ctx.cl, cop, bt);
            barrierTransition(ctx.cl, bOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            ctx.cl->CopyBufferRegion(rb, 0, bOut, 0, 36 * 4);
            ctx.submitAndWait();

            float *po = nullptr; rb->Map(0, nullptr, (void **)&po);
            float maxErr = 0.0f;
            for (int y = 0; y < 6; ++y) {
                for (int x = 0; x < 6; ++x) {
                    float ref = 0.0f;
                    for (int ky = 0; ky < 3; ++ky)
                        for (int kx = 0; kx < 3; ++kx)
                            ref += hIn[(y + ky) * 8 + (x + kx)] * hW[ky * 3 + kx];
                    float err = std::fabs(po[y * 6 + x] - ref);
                    if (err > maxErr) maxErr = err;
                }
            }
            std::snprintf(msg, sizeof(msg), "maxErr=%.6f out[0]=%.2f out[35]=%.2f", maxErr, po[0], po[35]);
            rb->Unmap(0, nullptr);
            report(maxErr < 1e-3f, "DirectML Conv2D (8x8 * 3x3 -> 6x6 f32)", msg);

            if (tBuf) tBuf->Release(); if (pBuf) pBuf->Release();
            bIn->Release(); bW->Release(); bOut->Release(); uIn->Release(); uW->Release(); rb->Release();
            heap->Release();
        }
        if (bt) bt->Release(); if (rec) rec->Release(); if (init) init->Release();
        if (cop) cop->Release(); if (op) op->Release();
    }

    dml->Release();
    FreeLibrary(dmlMod);
}

int main(int argc, char **argv)
{
    const bool warp = (argc > 1 && std::strcmp(argv[1], "warp") == 0);
    IDXGIAdapter1 *adp = findAdapter(warp);
    if (!adp) {
        std::printf("Adapter not found (warp=%d)\n", warp ? 1 : 0);
        return 1;
    }
    DXGI_ADAPTER_DESC1 desc = {};
    adp->GetDesc1(&desc);
    std::printf("Adapter: %ls\n", desc.Description);

    ExecCtx ctx = {};
    HRESULT hr = D3D12CreateDevice(adp, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void **)&ctx.dev);
    adp->Release();
    if (FAILED(hr) || !ctx.dev) {
        std::printf("D3D12CreateDevice failed hr=0x%08lx\n", (unsigned long)hr);
        return 2;
    }

    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ctx.dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void **)&ctx.q);
    ctx.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&ctx.alloc);
    ctx.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ctx.alloc, nullptr, __uuidof(ID3D12GraphicsCommandList), (void **)&ctx.cl);
    ctx.cl->Close();
    ctx.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&ctx.fence);
    ctx.ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    testClearUav(ctx);
    testComputeTexSrvUav(ctx);
    testRootSig11UnboundedTypedBuf(ctx);
    testPsUavWrite(ctx);
    testDirectMl(ctx);

    CloseHandle(ctx.ev);
    ctx.fence->Release();
    ctx.cl->Release();
    ctx.alloc->Release();
    ctx.q->Release();
    ctx.dev->Release();

    std::printf("\nSUMMARY: %d PASS, %d FAIL\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
