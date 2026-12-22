// SPDX-License-Identifier: MIT
// g1-d3d12-stage6.cpp - Hardware verification for D3D12 Stage 6:
//   1. Placed Resources with non-zero HeapOffset + Heap Aliasing (Textures & Upload Buffers)
//   2. BC1 (2 mips), BC3, BC4, BC5, BC7 Block-Compressed Textures
//   3. Texture1D & Texture1DArray SRV sampling
//   4. RWTexture3D Compute UAV write + Texture3D readback/sampling
//   5. OutputMerger LogicOp (XOR + INVERT)
//   6. Dual-Source Blending (INV_SRC1_COLOR)
//   7. AlphaToCoverageEnable on 4x MSAA + ResolveSubresource

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <vector>

using Microsoft::WRL::ComPtr;

static int gPass = 0, gFail = 0;

static void Check(bool cond, const char *name, const char *detail = "")
{
    if (cond) {
        ++gPass;
        printf("  [PASS] %s %s\n", name, detail);
    } else {
        ++gFail;
        printf("  [FAIL] %s %s\n", name, detail);
    }
    fflush(stdout);
}

static bool Near(int a, int b, int tol = 4) { return std::abs(a - b) <= tol; }

static ComPtr<ID3DBlob> CompileHlsl(const char *src, const char *entry, const char *target)
{
    ComPtr<ID3DBlob> bc, err;
    HRESULT hr = D3DCompile(src, strlen(src), nullptr, nullptr, nullptr, entry, target, 0, 0, &bc, &err);
    if (FAILED(hr)) {
        printf("  D3DCompile(%s/%s) failed 0x%08lx: %s\n",
               entry, target, hr, err ? (const char *)err->GetBufferPointer() : "");
        return nullptr;
    }
    return bc;
}

struct D12Ctx {
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cl;
    ComPtr<ID3D12Fence> fence;
    HANDLE ev = nullptr;
    UINT64 fenceVal = 0;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    ComPtr<ID3D12DescriptorHeap> srvHeap;
    ComPtr<ID3D12DescriptorHeap> sampHeap;
    UINT rtvInc = 0, srvInc = 0, sampInc = 0;
    ComPtr<ID3D12RootSignature> emptyRs;
    ComPtr<ID3D12RootSignature> cbvRs;     // root0: CBV b0
    ComPtr<ID3D12RootSignature> texSampRs; // root0: 4 consts b0, root1: SRV t0, root2: Sampler s0
    ComPtr<ID3D12RootSignature> uavRs;     // root0: UAV u0

    bool Init()
    {
        ComPtr<IDXGIFactory4> fac;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) return false;
        ComPtr<IDXGIAdapter1> ad;
        for (UINT i = 0; fac->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; ++i) {
            DXGI_ADAPTER_DESC1 desc = {};
            ad->GetDesc1(&desc);
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) { ad.Reset(); continue; }
            if (SUCCEEDED(D3D12CreateDevice(ad.Get(), D3D_FEATURE_LEVEL_11_1, IID_PPV_ARGS(&dev)))) {
                printf("Adapter: %ls\n", desc.Description);
                break;
            }
            ad.Reset();
        }
        if (!dev) return false;

        D3D12_COMMAND_QUEUE_DESC qd = {};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) return false;
        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)))) return false;
        if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cl)))) return false;
        cl->Close();
        if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return false;
        ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
        if (!ev) return false;

        auto mkHeap = [&](D3D12_DESCRIPTOR_HEAP_TYPE t, UINT n, bool vis, ComPtr<ID3D12DescriptorHeap> &h, UINT &inc) {
            D3D12_DESCRIPTOR_HEAP_DESC hd = {};
            hd.Type = t;
            hd.NumDescriptors = n;
            hd.Flags = vis ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
            if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&h)))) return false;
            inc = dev->GetDescriptorHandleIncrementSize(t);
            return true;
        };
        if (!mkHeap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 16, false, rtvHeap, rtvInc)) return false;
        if (!mkHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 32, true, srvHeap, srvInc)) return false;
        if (!mkHeap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 8, true, sampHeap, sampInc)) return false;

        // Default point sampler at slot 0
        D3D12_SAMPLER_DESC sd = {};
        sd.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sd.MaxLOD = 10.f;
        dev->CreateSampler(&sd, SampCpu(0));

        // emptyRs
        {
            D3D12_ROOT_SIGNATURE_DESC rsd = {};
            rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
            ComPtr<ID3DBlob> blob, err;
            if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) return false;
            if (FAILED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&emptyRs)))) return false;
        }
        // cbvRs
        {
            D3D12_ROOT_PARAMETER rp = {};
            rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            rp.Descriptor.ShaderRegister = 0;
            rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            D3D12_ROOT_SIGNATURE_DESC rsd = {};
            rsd.NumParameters = 1;
            rsd.pParameters = &rp;
            rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
            ComPtr<ID3DBlob> blob, err;
            if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) return false;
            if (FAILED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&cbvRs)))) return false;
        }
        // texSampRs
        {
            D3D12_DESCRIPTOR_RANGE rSrv = {};
            rSrv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            rSrv.NumDescriptors = 1;
            rSrv.BaseShaderRegister = 0;

            D3D12_DESCRIPTOR_RANGE rSamp = {};
            rSamp.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
            rSamp.NumDescriptors = 1;
            rSamp.BaseShaderRegister = 0;

            D3D12_ROOT_PARAMETER rps[3] = {};
            rps[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            rps[0].Constants.ShaderRegister = 0;
            rps[0].Constants.Num32BitValues = 4;
            rps[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            rps[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            rps[1].DescriptorTable.NumDescriptorRanges = 1;
            rps[1].DescriptorTable.pDescriptorRanges = &rSrv;
            rps[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            rps[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            rps[2].DescriptorTable.NumDescriptorRanges = 1;
            rps[2].DescriptorTable.pDescriptorRanges = &rSamp;
            rps[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            D3D12_ROOT_SIGNATURE_DESC rsd = {};
            rsd.NumParameters = 3;
            rsd.pParameters = rps;
            rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
            ComPtr<ID3DBlob> blob, err;
            if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) return false;
            if (FAILED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&texSampRs)))) return false;
        }
        // uavRs
        {
            D3D12_DESCRIPTOR_RANGE rUav = {};
            rUav.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            rUav.NumDescriptors = 1;
            rUav.BaseShaderRegister = 0;

            D3D12_ROOT_PARAMETER rp = {};
            rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            rp.DescriptorTable.NumDescriptorRanges = 1;
            rp.DescriptorTable.pDescriptorRanges = &rUav;
            rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            D3D12_ROOT_SIGNATURE_DESC rsd = {};
            rsd.NumParameters = 1;
            rsd.pParameters = &rp;
            ComPtr<ID3DBlob> blob, err;
            if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) return false;
            if (FAILED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&uavRs)))) return false;
        }
        return true;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE RtvCpu(UINT i) { auto h = rtvHeap->GetCPUDescriptorHandleForHeapStart(); h.ptr += (SIZE_T)i * rtvInc; return h; }
    D3D12_CPU_DESCRIPTOR_HANDLE SrvCpu(UINT i) { auto h = srvHeap->GetCPUDescriptorHandleForHeapStart(); h.ptr += (SIZE_T)i * srvInc; return h; }
    D3D12_GPU_DESCRIPTOR_HANDLE SrvGpu(UINT i) { auto h = srvHeap->GetGPUDescriptorHandleForHeapStart(); h.ptr += (UINT64)i * srvInc; return h; }
    D3D12_CPU_DESCRIPTOR_HANDLE SampCpu(UINT i) { auto h = sampHeap->GetCPUDescriptorHandleForHeapStart(); h.ptr += (SIZE_T)i * sampInc; return h; }
    D3D12_GPU_DESCRIPTOR_HANDLE SampGpu(UINT i) { auto h = sampHeap->GetGPUDescriptorHandleForHeapStart(); h.ptr += (UINT64)i * sampInc; return h; }

    void WaitGpu()
    {
        ++fenceVal;
        q->Signal(fence.Get(), fenceVal);
        if (fence->GetCompletedValue() < fenceVal) {
            fence->SetEventOnCompletion(fenceVal, ev);
            WaitForSingleObject(ev, 10000);
        }
    }
    void ExecAndWait()
    {
        cl->Close();
        ID3D12CommandList *lists[] = { cl.Get() };
        q->ExecuteCommandLists(1, lists);
        WaitGpu();
    }
    void ResetCl(ID3D12PipelineState *pso = nullptr) { alloc->Reset(); cl->Reset(alloc.Get(), pso); }

    ComPtr<ID3D12Resource> CreateBuf(UINT64 sz, D3D12_HEAP_TYPE ht, D3D12_RESOURCE_STATES st)
    {
        D3D12_HEAP_PROPERTIES hp = {}; hp.Type = ht;
        D3D12_RESOURCE_DESC rd = {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = sz; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    }

    ComPtr<ID3D12Resource> CreateTex2D(UINT w, UINT h, UINT arr, UINT mips, DXGI_FORMAT fmt,
                                       D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES st, UINT samples = 1)
    {
        D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd = {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w; rd.Height = h; rd.DepthOrArraySize = (UINT16)arr; rd.MipLevels = (UINT16)mips;
        rd.Format = fmt; rd.SampleDesc.Count = samples; rd.Flags = flags;
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    }

    std::vector<uint8_t> ReadbackTex2D(ID3D12Resource *tex, UINT w, UINT h, UINT &outPitch, UINT subres = 0,
                                       DXGI_FORMAT fmt = DXGI_FORMAT_R8G8B8A8_UNORM)
    {
        outPitch = (w * 4u + 255u) & ~255u;
        auto rb = CreateBuf((UINT64)outPitch * h, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        ResetCl();
        D3D12_TEXTURE_COPY_LOCATION src = {}, dst = {};
        src.pResource = tex; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = subres;
        dst.pResource = rb.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Footprint = { fmt, w, h, 1, outPitch };
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        ExecAndWait();
        std::vector<uint8_t> data((size_t)outPitch * h);
        void *p = nullptr; D3D12_RANGE rng = { 0, data.size() };
        rb->Map(0, &rng, &p); memcpy(data.data(), p, data.size()); rb->Unmap(0, nullptr);
        return data;
    }

    void UploadRawSubres(ID3D12Resource *tex, UINT subres, DXGI_FORMAT fmt, UINT w, UINT h, UINT rowPitch,
                         const void *srcData, size_t srcBytes)
    {
        auto up = CreateBuf(srcBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        void *p = nullptr; up->Map(0, nullptr, &p); memcpy(p, srcData, srcBytes); up->Unmap(0, nullptr);
        ResetCl();
        D3D12_TEXTURE_COPY_LOCATION src = {}, dst = {};
        src.pResource = up.Get(); src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Footprint = { fmt, w, h, 1, rowPitch };
        dst.pResource = tex; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = subres;
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        ExecAndWait();
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC MakeBasePso(ID3D12RootSignature *rs, ID3DBlob *vs, ID3DBlob *ps,
                                                    UINT samples = 1)
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC p = {};
        p.pRootSignature = rs;
        p.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
        p.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
        p.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        p.SampleMask = UINT_MAX;
        p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        p.RasterizerState.DepthClipEnable = TRUE;
        p.RasterizerState.MultisampleEnable = (samples > 1) ? TRUE : FALSE;
        p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        p.NumRenderTargets = 1;
        p.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        p.SampleDesc.Count = samples;
        return p;
    }

    void BindFs(ID3D12PipelineState *pso, ID3D12RootSignature *rs, UINT w, UINT h, D3D12_CPU_DESCRIPTOR_HANDLE rtv)
    {
        cl->SetPipelineState(pso);
        cl->SetGraphicsRootSignature(rs);
        ID3D12DescriptorHeap *heaps[] = { srvHeap.Get(), sampHeap.Get() };
        cl->SetDescriptorHeaps(2, heaps);
        D3D12_VIEWPORT vp = { 0.f, 0.f, (float)w, (float)h, 0.f, 1.f };
        D3D12_RECT sc = { 0, 0, (LONG)w, (LONG)h };
        cl->RSSetViewports(1, &vp);
        cl->RSSetScissorRects(1, &sc);
        cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    }
};

static const char *kFsQuadVs = R"(
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut main(uint id : SV_VertexID) {
    float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? 3.0 : -1.0);
    VSOut o;
    o.pos = float4(p, 0.5, 1.0);
    o.uv = float2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);
    return o;
}
)";

// Test 1: Placed Resources with non-zero HeapOffset + Heap Aliasing
static void TestPlacedResources(D12Ctx &c)
{
    printf("\n=== Test 1: Placed Resources (HeapOffset + Aliasing) ===\n");
    const char *psTex = R"(
    Texture2D tex : register(t0);
    SamplerState samp : register(s0);
    float4 main() : SV_Target { return tex.SampleLevel(samp, float2(0.5, 0.5), 0); }
    )";
    const char *psCbv = R"(
    cbuffer CB : register(b0) { float4 col; };
    float4 main() : SV_Target { return col; }
    )";
    auto vs = CompileHlsl(kFsQuadVs, "main", "vs_5_0");
    auto psT = CompileHlsl(psTex, "main", "ps_5_0");
    auto psC = CompileHlsl(psCbv, "main", "ps_5_0");
    auto pdT = c.MakeBasePso(c.texSampRs.Get(), vs.Get(), psT.Get());
    auto pdC = c.MakeBasePso(c.cbvRs.Get(), vs.Get(), psC.Get());
    ComPtr<ID3D12PipelineState> psoT, psoC;
    c.dev->CreateGraphicsPipelineState(&pdT, IID_PPV_ARGS(&psoT));
    c.dev->CreateGraphicsPipelineState(&pdC, IID_PPV_ARGS(&psoC));

    // A) Default texture heap (256 KiB): texA at offset 0, texB at offset 64 KiB, texAlias at offset 64 KiB
    D3D12_HEAP_DESC hd = {};
    hd.SizeInBytes = 256 * 1024;
    hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    hd.Alignment = 65536;
    hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
    ComPtr<ID3D12Heap> texHeap;
    HRESULT hrH = c.dev->CreateHeap(&hd, IID_PPV_ARGS(&texHeap));
    Check(SUCCEEDED(hrH) && texHeap != nullptr, "CreateHeap(DEFAULT 256KiB)");
    if (!texHeap) return;

    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = 8; td.Height = 8; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    ComPtr<ID3D12Resource> texA, texB, texAlias;
    HRESULT hrA = c.dev->CreatePlacedResource(texHeap.Get(), 0, &td, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&texA));
    HRESULT hrB = c.dev->CreatePlacedResource(texHeap.Get(), 65536, &td, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&texB));
    HRESULT hrC = c.dev->CreatePlacedResource(texHeap.Get(), 65536, &td, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&texAlias));
    D3D12_RESOURCE_ALLOCATION_INFO ai = c.dev->GetResourceAllocationInfo(0, 1, &td);
    char pdet[160];
    snprintf(pdet, sizeof(pdet), "hrA=0x%08lx hrB=0x%08lx hrC=0x%08lx alloc=(sz=%llu align=%llu)",
             hrA, hrB, hrC, (unsigned long long)ai.SizeInBytes, (unsigned long long)ai.Alignment);
    Check(SUCCEEDED(hrA) && SUCCEEDED(hrB) && SUCCEEDED(hrC), "CreatePlacedResource(0, 64KiB, alias 64KiB)", pdet);
    if (!texA || !texB || !texAlias) return;

    std::vector<uint8_t> red(256 * 8, 0), blue(256 * 8, 0);
    for (UINT y = 0; y < 8; ++y) for (UINT x = 0; x < 8; ++x) {
        red[y * 256 + x * 4 + 0] = 255; red[y * 256 + x * 4 + 3] = 255;
        blue[y * 256 + x * 4 + 2] = 255; blue[y * 256 + x * 4 + 3] = 255;
    }
    c.UploadRawSubres(texA.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM, 8, 8, 256, red.data(), red.size());
    c.UploadRawSubres(texB.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM, 8, 8, 256, blue.data(), blue.size());

    c.dev->CreateShaderResourceView(texA.Get(), nullptr, c.SrvCpu(0));
    c.dev->CreateShaderResourceView(texB.Get(), nullptr, c.SrvCpu(1));
    c.dev->CreateShaderResourceView(texAlias.Get(), nullptr, c.SrvCpu(2));

    auto rt = c.CreateTex2D(8, 8, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    c.dev->CreateRenderTargetView(rt.Get(), nullptr, c.RtvCpu(0));
    auto rtv = c.RtvCpu(0);

    auto sampleSlot = [&](UINT srvSlot, uint8_t out[4]) {
        c.ResetCl();
        float blk[4] = { 0, 0, 0, 1 };
        c.cl->ClearRenderTargetView(rtv, blk, 0, nullptr);
        c.BindFs(psoT.Get(), c.texSampRs.Get(), 8, 8, rtv);
        c.cl->SetGraphicsRootDescriptorTable(1, c.SrvGpu(srvSlot));
        c.cl->SetGraphicsRootDescriptorTable(2, c.SampGpu(0));
        c.cl->DrawInstanced(3, 1, 0, 0);
        c.ExecAndWait();
        UINT p = 0; auto px = c.ReadbackTex2D(rt.Get(), 8, 8, p);
        memcpy(out, px.data() + 4 * p + 4 * 4, 4);
    };
    uint8_t cA[4], cB[4], cAl[4];
    sampleSlot(0, cA); sampleSlot(1, cB); sampleSlot(2, cAl);
    char det[192];
    snprintf(det, sizeof(det), "A@0=(%u,%u,%u) B@64K=(%u,%u,%u) Alias@64K=(%u,%u,%u)",
             cA[0], cA[1], cA[2], cB[0], cB[1], cB[2], cAl[0], cAl[1], cAl[2]);
    Check(Near(cA[0], 255) && Near(cA[2], 0) && Near(cB[0], 0) && Near(cB[2], 255) &&
          Near(cAl[0], 0) && Near(cAl[2], 255),
          "Placed Texture2D offset isolation & aliasing", det);

    // B) Upload buffer heap (128 KiB): buf0 at offset 0, buf1 at offset 64 KiB
    D3D12_HEAP_DESC uhd = {};
    uhd.SizeInBytes = 128 * 1024;
    uhd.Properties.Type = D3D12_HEAP_TYPE_UPLOAD;
    uhd.Alignment = 65536;
    uhd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    ComPtr<ID3D12Heap> upHeap;
    c.dev->CreateHeap(&uhd, IID_PPV_ARGS(&upHeap));
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 256; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> b0, b1;
    c.dev->CreatePlacedResource(upHeap.Get(), 0, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&b0));
    c.dev->CreatePlacedResource(upHeap.Get(), 65536, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&b1));
    void *p0 = nullptr, *p1 = nullptr;
    b0->Map(0, nullptr, &p0); float v0[4] = { 0.25f, 0.75f, 0.5f, 1.f }; memcpy(p0, v0, 16); b0->Unmap(0, nullptr);
    b1->Map(0, nullptr, &p1); float v1[4] = { 1.0f, 0.5f, 0.25f, 1.f }; memcpy(p1, v1, 16); b1->Unmap(0, nullptr);

    auto drawCbv = [&](D3D12_GPU_VIRTUAL_ADDRESS va, uint8_t out[4]) {
        c.ResetCl();
        float blk[4] = { 0, 0, 0, 1 };
        c.cl->ClearRenderTargetView(rtv, blk, 0, nullptr);
        c.BindFs(psoC.Get(), c.cbvRs.Get(), 8, 8, rtv);
        c.cl->SetGraphicsRootConstantBufferView(0, va);
        c.cl->DrawInstanced(3, 1, 0, 0);
        c.ExecAndWait();
        UINT p = 0; auto px = c.ReadbackTex2D(rt.Get(), 8, 8, p);
        memcpy(out, px.data() + 4 * p + 4 * 4, 4);
    };
    uint8_t r0[4], r1[4];
    drawCbv(b0->GetGPUVirtualAddress(), r0);
    drawCbv(b1->GetGPUVirtualAddress(), r1);
    snprintf(det, sizeof(det), "VA0=%llx->(%u,%u,%u) VA1=%llx->(%u,%u,%u)",
             (unsigned long long)b0->GetGPUVirtualAddress(), r0[0], r0[1], r0[2],
             (unsigned long long)b1->GetGPUVirtualAddress(), r1[0], r1[1], r1[2]);
    Check(b1->GetGPUVirtualAddress() == b0->GetGPUVirtualAddress() + 65536ULL &&
          Near(r0[0], 64) && Near(r0[1], 191) && Near(r0[2], 128) &&
          Near(r1[0], 255) && Near(r1[1], 128) && Near(r1[2], 64),
          "Placed Upload Buffers distinct GPUVA + CBV read", det);
}

// Helper: encode a solid-color BC7 mode 6 block (7.7.7.7 + p-bit per endpoint, index 0)
static void MakeBc7Mode6Solid(uint8_t out[16], uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    memset(out, 0, 16);
    auto setBits = [&](int &pos, uint32_t val, int n) {
        for (int i = 0; i < n; ++i) {
            if ((val >> i) & 1u) out[pos >> 3] |= (uint8_t)(1u << (pos & 7));
            ++pos;
        }
    };
    int pos = 0;
    setBits(pos, 1u << 6, 7); // mode 6: 0000001
    // r0, r1 (7 bits each), g0, g1, b0, b1, a0, a1
    uint32_t r7 = r >> 1, g7 = g >> 1, b7 = b >> 1, a7 = a >> 1;
    uint32_t pbit = (r & 1u);
    setBits(pos, r7, 7); setBits(pos, r7, 7);
    setBits(pos, g7, 7); setBits(pos, g7, 7);
    setBits(pos, b7, 7); setBits(pos, b7, 7);
    setBits(pos, a7, 7); setBits(pos, a7, 7);
    setBits(pos, pbit, 1); setBits(pos, pbit, 1);
    // Remaining 63 index bits are all 0 -> endpoint 0 everywhere!
}

// Test 2: BC1 (2 mips), BC3, BC4, BC5, BC7 Block-Compressed Textures
static void TestBcTextures(D12Ctx &c)
{
    printf("\n=== Test 2: BC1 (2 mips), BC3, BC4, BC5, BC7 Block-Compressed Textures ===\n");
    const char *psSrc = R"(
    cbuffer CB : register(b0) { float mip; float3 pad; };
    Texture2D tex : register(t0);
    SamplerState samp : register(s0);
    float4 main() : SV_Target { return tex.SampleLevel(samp, float2(0.5, 0.5), mip); }
    )";
    auto vs = CompileHlsl(kFsQuadVs, "main", "vs_5_0");
    auto ps = CompileHlsl(psSrc, "main", "ps_5_0");
    auto pd = c.MakeBasePso(c.texSampRs.Get(), vs.Get(), ps.Get());
    ComPtr<ID3D12PipelineState> pso;
    c.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));

    auto rt = c.CreateTex2D(8, 8, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    c.dev->CreateRenderTargetView(rt.Get(), nullptr, c.RtvCpu(0));
    auto rtv = c.RtvCpu(0);

    auto sampleTex = [&](ID3D12Resource *tex, DXGI_FORMAT fmt, UINT mips, UINT slot, float mip, uint8_t out[4]) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = fmt;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = mips;
        c.dev->CreateShaderResourceView(tex, &sd, c.SrvCpu(slot));
        c.ResetCl();
        float blk[4] = { 0, 0, 0, 1 };
        c.cl->ClearRenderTargetView(rtv, blk, 0, nullptr);
        c.BindFs(pso.Get(), c.texSampRs.Get(), 8, 8, rtv);
        float cb[4] = { mip, 0, 0, 0 };
        c.cl->SetGraphicsRoot32BitConstants(0, 4, cb, 0);
        c.cl->SetGraphicsRootDescriptorTable(1, c.SrvGpu(slot));
        c.cl->SetGraphicsRootDescriptorTable(2, c.SampGpu(0));
        c.cl->DrawInstanced(3, 1, 0, 0);
        c.ExecAndWait();
        UINT p = 0; auto px = c.ReadbackTex2D(rt.Get(), 8, 8, p);
        memcpy(out, px.data() + 4 * p + 4 * 4, 4);
    };

    // BC1_UNORM 8x8 with 2 mips: mip 0 = Red (0xF800), mip 1 = Green (0x07E0)
    {
        auto bc1 = c.CreateTex2D(8, 8, 1, 2, DXGI_FORMAT_BC1_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        uint8_t blkRed[8]   = { 0x00, 0xF8, 0x00, 0x00, 0, 0, 0, 0 };
        uint8_t blkGreen[8] = { 0xE0, 0x07, 0x00, 0x00, 0, 0, 0, 0 };
        std::vector<uint8_t> m0(256 * 2, 0);
        for (int by = 0; by < 2; ++by) for (int bx = 0; bx < 2; ++bx)
            memcpy(m0.data() + by * 256 + bx * 8, blkRed, 8);
        std::vector<uint8_t> m1(256, 0);
        memcpy(m1.data(), blkGreen, 8);
        c.UploadRawSubres(bc1.Get(), 0, DXGI_FORMAT_BC1_UNORM, 8, 8, 256, m0.data(), m0.size());
        c.UploadRawSubres(bc1.Get(), 1, DXGI_FORMAT_BC1_UNORM, 4, 4, 256, m1.data(), m1.size());

        uint8_t p0[4], p1[4];
        sampleTex(bc1.Get(), DXGI_FORMAT_BC1_UNORM, 2, 4, 0.f, p0);
        sampleTex(bc1.Get(), DXGI_FORMAT_BC1_UNORM, 2, 4, 1.f, p1);
        char det[128];
        snprintf(det, sizeof(det), "m0=(%u,%u,%u,%u) m1=(%u,%u,%u,%u)", p0[0], p0[1], p0[2], p0[3], p1[0], p1[1], p1[2], p1[3]);
        Check(Near(p0[0], 255) && Near(p0[1], 0) && Near(p0[2], 0) &&
              Near(p1[0], 0) && Near(p1[1], 255) && Near(p1[2], 0), "BC1_UNORM 2-mip decode", det);
    }
    // BC3_UNORM 4x4: Blue with alpha=128
    {
        auto bc3 = c.CreateTex2D(4, 4, 1, 1, DXGI_FORMAT_BC3_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        std::vector<uint8_t> m0(256, 0);
        uint8_t blk[16] = { 128, 128, 0,0,0,0,0,0, 0x1F, 0x00, 0x00, 0x00, 0,0,0,0 };
        memcpy(m0.data(), blk, 16);
        c.UploadRawSubres(bc3.Get(), 0, DXGI_FORMAT_BC3_UNORM, 4, 4, 256, m0.data(), m0.size());
        uint8_t p[4]; sampleTex(bc3.Get(), DXGI_FORMAT_BC3_UNORM, 1, 5, 0.f, p);
        char det[96]; snprintf(det, sizeof(det), "px=(%u,%u,%u,%u)", p[0], p[1], p[2], p[3]);
        Check(Near(p[0], 0) && Near(p[1], 0) && Near(p[2], 255) && Near(p[3], 128), "BC3_UNORM color+alpha", det);
    }
    // BC4_UNORM 4x4: R=200
    {
        auto bc4 = c.CreateTex2D(4, 4, 1, 1, DXGI_FORMAT_BC4_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        std::vector<uint8_t> m0(256, 0);
        uint8_t blk[8] = { 200, 100, 0,0,0,0,0,0 };
        memcpy(m0.data(), blk, 8);
        c.UploadRawSubres(bc4.Get(), 0, DXGI_FORMAT_BC4_UNORM, 4, 4, 256, m0.data(), m0.size());
        uint8_t p[4]; sampleTex(bc4.Get(), DXGI_FORMAT_BC4_UNORM, 1, 6, 0.f, p);
        char det[96]; snprintf(det, sizeof(det), "r=%u expect=200", p[0]);
        Check(Near(p[0], 200), "BC4_UNORM decode", det);
    }
    // BC5_UNORM 4x4: R=180, G=90
    {
        auto bc5 = c.CreateTex2D(4, 4, 1, 1, DXGI_FORMAT_BC5_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        std::vector<uint8_t> m0(256, 0);
        uint8_t blk[16] = { 180, 100, 0,0,0,0,0,0, 90, 50, 0,0,0,0,0,0 };
        memcpy(m0.data(), blk, 16);
        c.UploadRawSubres(bc5.Get(), 0, DXGI_FORMAT_BC5_UNORM, 4, 4, 256, m0.data(), m0.size());
        uint8_t p[4]; sampleTex(bc5.Get(), DXGI_FORMAT_BC5_UNORM, 1, 7, 0.f, p);
        char det[96]; snprintf(det, sizeof(det), "rg=(%u,%u) expect=(180,90)", p[0], p[1]);
        Check(Near(p[0], 180) && Near(p[1], 90), "BC5_UNORM decode", det);
    }
    // BC7_UNORM 4x4: mode 6 solid (64, 192, 128, 255)
    {
        auto bc7 = c.CreateTex2D(4, 4, 1, 1, DXGI_FORMAT_BC7_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        std::vector<uint8_t> m0(256, 0);
        MakeBc7Mode6Solid(m0.data(), 64, 192, 128, 254);
        c.UploadRawSubres(bc7.Get(), 0, DXGI_FORMAT_BC7_UNORM, 4, 4, 256, m0.data(), m0.size());
        uint8_t p[4]; sampleTex(bc7.Get(), DXGI_FORMAT_BC7_UNORM, 1, 8, 0.f, p);
        char det[96]; snprintf(det, sizeof(det), "px=(%u,%u,%u,%u) expect=(64,192,128,254)", p[0], p[1], p[2], p[3]);
        Check(Near(p[0], 64) && Near(p[1], 192) && Near(p[2], 128) && Near(p[3], 254), "BC7_UNORM mode 6 decode", det);
    }
}

// Test 3: Texture1D & Texture1DArray SRV
static void TestTex1D(D12Ctx &c)
{
    printf("\n=== Test 3: Texture1D & Texture1DArray SRV ===\n");
    const char *psSrc = R"(
    cbuffer CB : register(b0) { float u; float slice; float2 pad; };
    Texture1DArray tex : register(t0);
    SamplerState samp : register(s0);
    float4 main() : SV_Target { return tex.SampleLevel(samp, float2(u, slice), 0); }
    )";
    auto vs = CompileHlsl(kFsQuadVs, "main", "vs_5_0");
    auto ps = CompileHlsl(psSrc, "main", "ps_5_0");
    auto pd = c.MakeBasePso(c.texSampRs.Get(), vs.Get(), ps.Get());
    ComPtr<ID3D12PipelineState> pso;
    c.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));

    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
    rd.Width = 4; rd.Height = 1; rd.DepthOrArraySize = 2; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rd.SampleDesc.Count = 1;
    ComPtr<ID3D12Resource> t1d;
    c.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&t1d));

    std::vector<uint8_t> s0(256, 0), s1(256, 0);
    uint8_t row0[16] = { 255,0,0,255,  0,255,0,255,  0,0,255,255,  255,255,0,255 };
    uint8_t row1[16] = { 0,255,255,255, 255,0,255,255, 128,128,128,255, 255,255,255,255 };
    memcpy(s0.data(), row0, 16);
    memcpy(s1.data(), row1, 16);
    c.UploadRawSubres(t1d.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM, 4, 1, 256, s0.data(), s0.size());
    c.UploadRawSubres(t1d.Get(), 1, DXGI_FORMAT_R8G8B8A8_UNORM, 4, 1, 256, s1.data(), s1.size());

    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture1DArray.MipLevels = 1;
    sd.Texture1DArray.ArraySize = 2;
    c.dev->CreateShaderResourceView(t1d.Get(), &sd, c.SrvCpu(9));

    auto rt = c.CreateTex2D(8, 8, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    c.dev->CreateRenderTargetView(rt.Get(), nullptr, c.RtvCpu(0));
    auto rtv = c.RtvCpu(0);

    auto probe = [&](float u, float sl, uint8_t out[4]) {
        c.ResetCl();
        float blk[4] = { 0,0,0,1 };
        c.cl->ClearRenderTargetView(rtv, blk, 0, nullptr);
        c.BindFs(pso.Get(), c.texSampRs.Get(), 8, 8, rtv);
        float cb[4] = { u, sl, 0, 0 };
        c.cl->SetGraphicsRoot32BitConstants(0, 4, cb, 0);
        c.cl->SetGraphicsRootDescriptorTable(1, c.SrvGpu(9));
        c.cl->SetGraphicsRootDescriptorTable(2, c.SampGpu(0));
        c.cl->DrawInstanced(3, 1, 0, 0);
        c.ExecAndWait();
        UINT p = 0; auto px = c.ReadbackTex2D(rt.Get(), 8, 8, p);
        memcpy(out, px.data() + 4 * p + 4 * 4, 4);
    };
    uint8_t a[4], b[4], d[4];
    probe(0.125f, 0.f, a); // Red
    probe(0.625f, 0.f, b); // Blue
    probe(0.375f, 1.f, d); // Magenta
    char det[160];
    snprintf(det, sizeof(det), "s0[0]=(%u,%u,%u) s0[2]=(%u,%u,%u) s1[1]=(%u,%u,%u)",
             a[0],a[1],a[2], b[0],b[1],b[2], d[0],d[1],d[2]);
    Check(Near(a[0],255) && Near(a[1],0) && Near(a[2],0) &&
          Near(b[0],0) && Near(b[1],0) && Near(b[2],255) &&
          Near(d[0],255) && Near(d[1],0) && Near(d[2],255),
          "Texture1DArray sampling across u and slices", det);
}

// Test 4: RWTexture3D Compute UAV + Texture3D sampling
static void TestRwTex3D(D12Ctx &c)
{
    printf("\n=== Test 4: RWTexture3D Compute UAV ===\n");
    const char *csSrc = R"(
    RWTexture3D<float4> vol : register(u0);
    [numthreads(4, 4, 4)]
    void main(uint3 tid : SV_DispatchThreadID) {
        vol[tid] = float4((float)tid.x / 3.0, (float)tid.y / 3.0, (float)tid.z / 3.0, 1.0);
    }
    )";
    const char *psSrc = R"(
    cbuffer CB : register(b0) { float w; float3 pad; };
    Texture3D tex : register(t0);
    SamplerState samp : register(s0);
    float4 main() : SV_Target { return tex.SampleLevel(samp, float3(0.875, 0.375, w), 0); }
    )";
    auto cs = CompileHlsl(csSrc, "main", "cs_5_0");
    auto vs = CompileHlsl(kFsQuadVs, "main", "vs_5_0");
    auto ps = CompileHlsl(psSrc, "main", "ps_5_0");
    D3D12_COMPUTE_PIPELINE_STATE_DESC cpd = {};
    cpd.pRootSignature = c.uavRs.Get();
    cpd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
    ComPtr<ID3D12PipelineState> psoCs, psoG;
    c.dev->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&psoCs));
    auto gpd = c.MakeBasePso(c.texSampRs.Get(), vs.Get(), ps.Get());
    c.dev->CreateGraphicsPipelineState(&gpd, IID_PPV_ARGS(&psoG));

    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    rd.Width = 4; rd.Height = 4; rd.DepthOrArraySize = 4; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> vol;
    c.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&vol));

    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
    ud.Texture3D.MipSlice = 0; ud.Texture3D.FirstWSlice = 0; ud.Texture3D.WSize = 4;
    c.dev->CreateUnorderedAccessView(vol.Get(), nullptr, &ud, c.SrvCpu(10));

    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture3D.MipLevels = 1;
    c.dev->CreateShaderResourceView(vol.Get(), &sd, c.SrvCpu(11));

    // Dispatch CS to fill RWTexture3D
    c.ResetCl();
    c.cl->SetPipelineState(psoCs.Get());
    c.cl->SetComputeRootSignature(c.uavRs.Get());
    ID3D12DescriptorHeap *heaps[] = { c.srvHeap.Get(), c.sampHeap.Get() };
    c.cl->SetDescriptorHeaps(2, heaps);
    c.cl->SetComputeRootDescriptorTable(0, c.SrvGpu(10));
    c.cl->Dispatch(1, 1, 1);
    c.ExecAndWait();

    auto rt = c.CreateTex2D(8, 8, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    c.dev->CreateRenderTargetView(rt.Get(), nullptr, c.RtvCpu(0));
    auto rtv = c.RtvCpu(0);

    // Sample voxel (x=3 -> R=255, y=1 -> G=85, z=0..3 -> B=0,85,170,255)
    bool ok = true;
    char det[220] = {};
    for (UINT z = 0; z < 4; ++z) {
        c.ResetCl();
        float blk[4] = { 0,0,0,1 };
        c.cl->ClearRenderTargetView(rtv, blk, 0, nullptr);
        c.BindFs(psoG.Get(), c.texSampRs.Get(), 8, 8, rtv);
        float cb[4] = { (z + 0.5f) / 4.f, 0, 0, 0 };
        c.cl->SetGraphicsRoot32BitConstants(0, 4, cb, 0);
        c.cl->SetGraphicsRootDescriptorTable(1, c.SrvGpu(11));
        c.cl->SetGraphicsRootDescriptorTable(2, c.SampGpu(0));
        c.cl->DrawInstanced(3, 1, 0, 0);
        c.ExecAndWait();
        UINT p = 0; auto px = c.ReadbackTex2D(rt.Get(), 8, 8, p);
        const uint8_t *q = px.data() + 4 * p + 4 * 4;
        int expB = (int)lroundf(z * 255.0f / 3.0f);
        if (!Near(q[0], 255) || !Near(q[1], 85) || !Near(q[2], expB)) ok = false;
        char part[48]; snprintf(part, sizeof(part), "z%u=(%u,%u,%u) ", z, q[0], q[1], q[2]);
        strncat(det, part, sizeof(det) - strlen(det) - 1);
    }
    Check(ok, "RWTexture3D CS write -> Texture3D sample", det);
}

// Test 5: OutputMerger LogicOp (XOR + INVERT on R8G8B8A8_UINT per D3D12 spec)
static void TestLogicOp(D12Ctx &c)
{
    printf("\n=== Test 5: OutputMerger LogicOp (XOR + INVERT) ===\n");
    const char *psSrc = "uint4 main() : SV_Target { return uint4(0x05u, 0x0Au, 0xF0u, 0xFFu); }";
    auto vs = CompileHlsl(kFsQuadVs, "main", "vs_5_0");
    auto ps = CompileHlsl(psSrc, "main", "ps_5_0");

    auto makeOpPso = [&](D3D12_LOGIC_OP op) -> ComPtr<ID3D12PipelineState> {
        auto pd = c.MakeBasePso(c.emptyRs.Get(), vs.Get(), ps.Get());
        pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UINT;
        pd.BlendState.RenderTarget[0].BlendEnable = FALSE;
        pd.BlendState.RenderTarget[0].LogicOpEnable = TRUE;
        pd.BlendState.RenderTarget[0].LogicOp = op;
        ComPtr<ID3D12PipelineState> pso;
        HRESULT hr = c.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
        if (FAILED(hr)) printf("  [DBG] LogicOp=%u PSO hr=0x%08lx\n", (UINT)op, hr);
        return pso;
    };
    auto psoXor = makeOpPso(D3D12_LOGIC_OP_XOR);
    auto psoInv = makeOpPso(D3D12_LOGIC_OP_INVERT);
    if (!psoXor || !psoInv) { Check(false, "LogicOp PSOs"); return; }

    auto rt = c.CreateTex2D(16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UINT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    c.dev->CreateRenderTargetView(rt.Get(), nullptr, c.RtvCpu(0));
    auto rtv = c.RtvCpu(0);

    // Initialize RT to (0xA0, 0x50, 0x0F, 0xFF), XOR with (0x05, 0x0A, 0xF0, 0xFF) -> (0xA5, 0x5A, 0xFF, 0x00)
    std::vector<uint8_t> init(256 * 16, 0);
    for (UINT y = 0; y < 16; ++y) for (UINT x = 0; x < 16; ++x) {
        init[y * 256 + x * 4 + 0] = 0xA0;
        init[y * 256 + x * 4 + 1] = 0x50;
        init[y * 256 + x * 4 + 2] = 0x0F;
        init[y * 256 + x * 4 + 3] = 0xFF;
    }
    c.UploadRawSubres(rt.Get(), 0, DXGI_FORMAT_R8G8B8A8_UINT, 16, 16, 256, init.data(), init.size());

    c.ResetCl();
    c.BindFs(psoXor.Get(), c.emptyRs.Get(), 16, 16, rtv);
    c.cl->DrawInstanced(3, 1, 0, 0);
    c.ExecAndWait();

    UINT p = 0; auto px1 = c.ReadbackTex2D(rt.Get(), 16, 16, p, 0, DXGI_FORMAT_R8G8B8A8_UINT);
    const uint8_t *q1 = px1.data() + 8 * p + 8 * 4;
    char det[128];
    snprintf(det, sizeof(det), "XOR=(%02x,%02x,%02x,%02x) expect=(a5,5a,ff,00)", q1[0], q1[1], q1[2], q1[3]);
    Check(q1[0] == 0xA5 && q1[1] == 0x5A && q1[2] == 0xFF && q1[3] == 0x00, "OM LogicOp XOR", det);

    // INVERT -> (0x5A, 0xA5, 0x00, 0xFF)
    c.ResetCl();
    c.BindFs(psoInv.Get(), c.emptyRs.Get(), 16, 16, rtv);
    c.cl->DrawInstanced(3, 1, 0, 0);
    c.ExecAndWait();
    auto px2 = c.ReadbackTex2D(rt.Get(), 16, 16, p, 0, DXGI_FORMAT_R8G8B8A8_UINT);
    const uint8_t *q2 = px2.data() + 8 * p + 8 * 4;
    snprintf(det, sizeof(det), "INVERT=(%02x,%02x,%02x,%02x) expect=(5a,a5,00,ff)", q2[0], q2[1], q2[2], q2[3]);
    Check(q2[0] == 0x5A && q2[1] == 0xA5 && q2[2] == 0x00 && q2[3] == 0xFF, "OM LogicOp INVERT", det);
}

// Test 6: Dual-Source Blending (INV_SRC1_COLOR)
static void TestDualSrcBlend(D12Ctx &c)
{
    printf("\n=== Test 6: Dual-Source Blending (INV_SRC1_COLOR) ===\n");
    const char *psSrc = R"(
    struct PSOut { float4 c0 : SV_Target0; float4 c1 : SV_Target1; };
    PSOut main() {
        PSOut o;
        o.c0 = float4(0.25, 0.0, 0.0, 1.0);
        o.c1 = float4(0.5,  0.25, 0.75, 1.0);
        return o;
    }
    )";
    auto vs = CompileHlsl(kFsQuadVs, "main", "vs_5_0");
    auto ps = CompileHlsl(psSrc, "main", "ps_5_0");
    auto pd = c.MakeBasePso(c.emptyRs.Get(), vs.Get(), ps.Get());
    pd.BlendState.RenderTarget[0].BlendEnable = TRUE;
    pd.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
    pd.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC1_COLOR;
    pd.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
    pd.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
    pd.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
    pd.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
    ComPtr<ID3D12PipelineState> pso;
    c.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
    if (!pso) { Check(false, "DualSrc PSO"); return; }

    auto rt = c.CreateTex2D(16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    c.dev->CreateRenderTargetView(rt.Get(), nullptr, c.RtvCpu(0));
    auto rtv = c.RtvCpu(0);

    // dst = (0.5, 0.5, 0.5), out = src0 + dst * (1 - src1) = (0.25+0.25, 0.375, 0.125) = (128, 96, 32)
    c.ResetCl();
    float clr[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
    c.cl->ClearRenderTargetView(rtv, clr, 0, nullptr);
    c.BindFs(pso.Get(), c.emptyRs.Get(), 16, 16, rtv);
    c.cl->DrawInstanced(3, 1, 0, 0);
    c.ExecAndWait();

    UINT p = 0; auto px = c.ReadbackTex2D(rt.Get(), 16, 16, p);
    const uint8_t *q = px.data() + 8 * p + 8 * 4;
    char det[128];
    snprintf(det, sizeof(det), "px=(%u,%u,%u) expect=(128,96,32)", q[0], q[1], q[2]);
    Check(Near(q[0], 128) && Near(q[1], 96) && Near(q[2], 32), "Dual-Source Blend (ONE + INV_SRC1_COLOR)", det);
}

// Test 7: AlphaToCoverageEnable on 4x MSAA + ResolveSubresource
static void TestAlphaToCoverage(D12Ctx &c)
{
    printf("\n=== Test 7: AlphaToCoverageEnable (4x MSAA + Resolve) ===\n");
    const char *psSrc = "float4 main() : SV_Target { return float4(1.0, 1.0, 1.0, 0.5); }";
    auto vs = CompileHlsl(kFsQuadVs, "main", "vs_5_0");
    auto ps = CompileHlsl(psSrc, "main", "ps_5_0");
    auto pd = c.MakeBasePso(c.emptyRs.Get(), vs.Get(), ps.Get(), 4);
    pd.BlendState.AlphaToCoverageEnable = TRUE;
    ComPtr<ID3D12PipelineState> pso;
    c.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
    if (!pso) { Check(false, "AlphaToCoverage PSO"); return; }

    auto msRt = c.CreateTex2D(16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, 4);
    auto dstRt = c.CreateTex2D(16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_RESOLVE_DEST, 1);
    c.dev->CreateRenderTargetView(msRt.Get(), nullptr, c.RtvCpu(1));
    auto rtv = c.RtvCpu(1);

    c.ResetCl();
    float blk[4] = { 0, 0, 0, 1 };
    c.cl->ClearRenderTargetView(rtv, blk, 0, nullptr);
    c.BindFs(pso.Get(), c.emptyRs.Get(), 16, 16, rtv);
    c.cl->DrawInstanced(3, 1, 0, 0);
    c.cl->ResolveSubresource(dstRt.Get(), 0, msRt.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    c.ExecAndWait();

    UINT p = 0; auto px = c.ReadbackTex2D(dstRt.Get(), 16, 16, p);
    const uint8_t *q = px.data() + 8 * p + 8 * 4;
    char det[128];
    snprintf(det, sizeof(det), "resolved=(%u,%u,%u) expect ~128 (2 of 4 samples covered)", q[0], q[1], q[2]);
    Check(q[0] >= 60 && q[0] <= 196 && q[0] == q[1] && q[1] == q[2], "AlphaToCoverage 4x MSAA (alpha=0.5)", det);
}

int main()
{
    D12Ctx c;
    if (!c.Init()) { printf("D12Ctx::Init failed\n"); return 1; }
    TestPlacedResources(c);
    TestBcTextures(c);
    TestTex1D(c);
    TestRwTex3D(c);
    TestLogicOp(c);
    TestDualSrcBlend(c);
    TestAlphaToCoverage(c);
    printf("\n=== SUMMARY: %d PASS, %d FAIL ===\n", gPass, gFail);
    return gFail ? 1 : 0;
}
