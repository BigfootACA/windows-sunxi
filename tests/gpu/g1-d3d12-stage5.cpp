// SPDX-License-Identifier: MIT
// g1-d3d12-stage5.cpp - Hardware verification for D3D12 Stage 5:
//   1. Mipmapped Texture2D (4 mips) + SampleLevel + MipLODBias
//   2. Texture2DArray (4 slices) + Subresource RTV rendering to slice 2
//   3. TextureCube (6 faces) sampled along +/-X, +/-Y, +/-Z
//   4. Texture3D (8x8x4 volume) uploaded via 3D CopyTextureRegion
//   5. Front/Back Stencil Test & Ops + ReadMask (D24_UNORM_S8_UINT)
//   6. Shadow Comparison Sampler (SampleCmpLevelZero) + Rasterizer DepthBias
//   7. Independent MRT Blend States (RT0 additive + RT1 overwrite)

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
    ComPtr<ID3D12DescriptorHeap> dsvHeap;
    ComPtr<ID3D12DescriptorHeap> srvHeap;
    ComPtr<ID3D12DescriptorHeap> sampHeap;
    UINT rtvInc = 0, dsvInc = 0, srvInc = 0, sampInc = 0;
    ComPtr<ID3D12RootSignature> emptyRs;
    ComPtr<ID3D12RootSignature> texSampRs; // root0: 4 consts b0, root1: SRV table t0, root2: Sampler table s0

    bool Init()
    {
        ComPtr<IDXGIFactory4> fac;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) return false;
        ComPtr<IDXGIAdapter1> ad;
        for (UINT i = 0; fac->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; ++i) {
            DXGI_ADAPTER_DESC1 desc = {};
            ad->GetDesc1(&desc);
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) { ad.Reset(); continue; }
            if (SUCCEEDED(D3D12CreateDevice(ad.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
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
        if (!mkHeap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 8, false, dsvHeap, dsvInc)) return false;
        if (!mkHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, true, srvHeap, srvInc)) return false;
        if (!mkHeap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 16, true, sampHeap, sampInc)) return false;

        {
            D3D12_ROOT_SIGNATURE_DESC rsd = {};
            rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
            ComPtr<ID3DBlob> blob, err;
            if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) return false;
            if (FAILED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&emptyRs)))) return false;
        }
        {
            D3D12_DESCRIPTOR_RANGE rSrv = {};
            rSrv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            rSrv.NumDescriptors = 1;
            rSrv.BaseShaderRegister = 0;
            rSrv.OffsetInDescriptorsFromTableStart = 0;

            D3D12_DESCRIPTOR_RANGE rSamp = {};
            rSamp.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
            rSamp.NumDescriptors = 1;
            rSamp.BaseShaderRegister = 0;
            rSamp.OffsetInDescriptorsFromTableStart = 0;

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
        return true;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE RtvCpu(UINT idx) {
        auto h = rtvHeap->GetCPUDescriptorHandleForHeapStart(); h.ptr += (SIZE_T)idx * rtvInc; return h;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE DsvCpu(UINT idx) {
        auto h = dsvHeap->GetCPUDescriptorHandleForHeapStart(); h.ptr += (SIZE_T)idx * dsvInc; return h;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE SrvCpu(UINT idx) {
        auto h = srvHeap->GetCPUDescriptorHandleForHeapStart(); h.ptr += (SIZE_T)idx * srvInc; return h;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE SrvGpu(UINT idx) {
        auto h = srvHeap->GetGPUDescriptorHandleForHeapStart(); h.ptr += (UINT64)idx * srvInc; return h;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE SampCpu(UINT idx) {
        auto h = sampHeap->GetCPUDescriptorHandleForHeapStart(); h.ptr += (SIZE_T)idx * sampInc; return h;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE SampGpu(UINT idx) {
        auto h = sampHeap->GetGPUDescriptorHandleForHeapStart(); h.ptr += (UINT64)idx * sampInc; return h;
    }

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

    void ResetCl(ID3D12PipelineState *pso = nullptr)
    {
        alloc->Reset();
        cl->Reset(alloc.Get(), pso);
    }

    ComPtr<ID3D12Resource> CreateBuf(UINT64 sz, D3D12_HEAP_TYPE ht, D3D12_RESOURCE_STATES st)
    {
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = ht;
        D3D12_RESOURCE_DESC rd = {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = sz;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    }

    ComPtr<ID3D12Resource> CreateTex2D(UINT w, UINT h, UINT arr, UINT mips, DXGI_FORMAT fmt,
                                       D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES st)
    {
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd = {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w;
        rd.Height = h;
        rd.DepthOrArraySize = (UINT16)arr;
        rd.MipLevels = (UINT16)mips;
        rd.Format = fmt;
        rd.SampleDesc.Count = 1;
        rd.Flags = flags;
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    }

    ComPtr<ID3D12Resource> CreateTex3D(UINT w, UINT h, UINT d, UINT mips, DXGI_FORMAT fmt,
                                       D3D12_RESOURCE_STATES st)
    {
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd = {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        rd.Width = w;
        rd.Height = h;
        rd.DepthOrArraySize = (UINT16)d;
        rd.MipLevels = (UINT16)mips;
        rd.Format = fmt;
        rd.SampleDesc.Count = 1;
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    }

    std::vector<uint8_t> ReadbackTex2D(ID3D12Resource *tex, UINT w, UINT h, UINT &outPitch, UINT subres = 0)
    {
        outPitch = (w * 4u + 255u) & ~255u;
        auto rb = CreateBuf((UINT64)outPitch * h, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        ResetCl();
        D3D12_TEXTURE_COPY_LOCATION src = {};
        src.pResource = tex;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = subres;
        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = rb.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = 0;
        dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        dst.PlacedFootprint.Footprint.Width = w;
        dst.PlacedFootprint.Footprint.Height = h;
        dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch = outPitch;
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        ExecAndWait();
        std::vector<uint8_t> data((size_t)outPitch * h);
        void *p = nullptr;
        D3D12_RANGE rng = { 0, data.size() };
        rb->Map(0, &rng, &p);
        memcpy(data.data(), p, data.size());
        rb->Unmap(0, nullptr);
        return data;
    }

    void FillSolidRGBA(std::vector<uint8_t> &buf, UINT w, UINT h, UINT pitch, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        buf.assign((size_t)pitch * h, 0);
        for (UINT y = 0; y < h; ++y) {
            uint8_t *row = buf.data() + (size_t)y * pitch;
            for (UINT x = 0; x < w; ++x) {
                row[x * 4 + 0] = r;
                row[x * 4 + 1] = g;
                row[x * 4 + 2] = b;
                row[x * 4 + 3] = a;
            }
        }
    }

    void UploadSubres2D(ID3D12Resource *tex, UINT subres, UINT w, UINT h, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        UINT pitch = (w * 4u + 255u) & ~255u;
        std::vector<uint8_t> tmp;
        FillSolidRGBA(tmp, w, h, pitch, r, g, b, a);
        auto up = CreateBuf(tmp.size(), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        void *p = nullptr;
        up->Map(0, nullptr, &p);
        memcpy(p, tmp.data(), tmp.size());
        up->Unmap(0, nullptr);
        ResetCl();
        D3D12_TEXTURE_COPY_LOCATION src = {};
        src.pResource = up.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Offset = 0;
        src.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        src.PlacedFootprint.Footprint.Width = w;
        src.PlacedFootprint.Footprint.Height = h;
        src.PlacedFootprint.Footprint.Depth = 1;
        src.PlacedFootprint.Footprint.RowPitch = pitch;
        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = tex;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = subres;
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        ExecAndWait();
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC MakeBasePso(ID3D12RootSignature *rs, ID3DBlob *vs, ID3DBlob *ps,
                                                    UINT numRts = 1, DXGI_FORMAT rtFmt = DXGI_FORMAT_R8G8B8A8_UNORM,
                                                    DXGI_FORMAT dsvFmt = DXGI_FORMAT_UNKNOWN)
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC p = {};
        p.pRootSignature = rs;
        p.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
        p.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
        p.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        for (UINT i = 1; i < 8; ++i) p.BlendState.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        p.SampleMask = UINT_MAX;
        p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        p.RasterizerState.DepthClipEnable = TRUE;
        p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        p.NumRenderTargets = numRts;
        for (UINT i = 0; i < numRts; ++i) p.RTVFormats[i] = rtFmt;
        p.DSVFormat = dsvFmt;
        p.SampleDesc.Count = 1;
        return p;
    }

    void BindFsState(ID3D12PipelineState *pso, ID3D12RootSignature *rs, UINT w, UINT h,
                     const D3D12_CPU_DESCRIPTOR_HANDLE *rtvs, UINT numRtvs,
                     const D3D12_CPU_DESCRIPTOR_HANDLE *dsv = nullptr)
    {
        cl->SetPipelineState(pso);
        cl->SetGraphicsRootSignature(rs);
        ID3D12DescriptorHeap *heaps[] = { srvHeap.Get(), sampHeap.Get() };
        cl->SetDescriptorHeaps(2, heaps);
        D3D12_VIEWPORT vp = { 0.f, 0.f, (float)w, (float)h, 0.f, 1.f };
        D3D12_RECT sc = { 0, 0, (LONG)w, (LONG)h };
        cl->RSSetViewports(1, &vp);
        cl->RSSetScissorRects(1, &sc);
        cl->OMSetRenderTargets(numRtvs, rtvs, FALSE, dsv);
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

// Test 1: Mipmapped Texture2D (16x16, 4 mips) + SampleLevel + MipLODBias
static void TestMipmappedTex2D(D12Ctx &c)
{
    printf("\n=== Test 1: Mipmapped Texture2D (4 mips) + SampleLevel + MipLODBias ===\n");
    const char *psSrc = R"(
    cbuffer CB : register(b0) { float mip; float mode; float2 pad; };
    Texture2D tex : register(t0);
    SamplerState samp : register(s0);
    float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
        if (mode > 0.5) return tex.SampleBias(samp, uv, 0.0);
        return tex.SampleLevel(samp, float2(0.5, 0.5), mip);
    }
    )";
    auto vs = CompileHlsl(kFsQuadVs, "main", "vs_5_0");
    auto ps = CompileHlsl(psSrc, "main", "ps_5_0");
    if (!vs || !ps) { Check(false, "Mip2D shaders"); return; }

    auto pd = c.MakeBasePso(c.texSampRs.Get(), vs.Get(), ps.Get());
    ComPtr<ID3D12PipelineState> pso;
    Check(SUCCEEDED(c.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso))), "Mip2D PSO");
    if (!pso) return;

    auto tex = c.CreateTex2D(16, 16, 1, 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    const uint8_t cols[4][4] = {
        { 255, 0,   0,   255 }, // mip 0 (16x16): Red
        { 0,   255, 0,   255 }, // mip 1 (8x8):   Green
        { 0,   0,   255, 255 }, // mip 2 (4x4):   Blue
        { 255, 255, 0,   255 }, // mip 3 (2x2):   Yellow
    };
    for (UINT m = 0; m < 4; ++m) {
        c.UploadSubres2D(tex.Get(), m, 16u >> m, 16u >> m, cols[m][0], cols[m][1], cols[m][2], cols[m][3]);
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC srvd = {};
    srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MostDetailedMip = 0;
    srvd.Texture2D.MipLevels = 4;
    c.dev->CreateShaderResourceView(tex.Get(), &srvd, c.SrvCpu(0));

    // Sampler 0: point mip, MinLOD=0 MaxLOD=10
    D3D12_SAMPLER_DESC sd = {};
    sd.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sd.MinLOD = 0.f;
    sd.MaxLOD = 10.f;
    c.dev->CreateSampler(&sd, c.SampCpu(0));

    // Sampler 1: MipLODBias = +2.0 (shifts mip 0 -> mip 2 Blue!)
    sd.MipLODBias = 2.0f;
    c.dev->CreateSampler(&sd, c.SampCpu(1));

    auto rt = c.CreateTex2D(16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    c.dev->CreateRenderTargetView(rt.Get(), nullptr, c.RtvCpu(0));
    auto rtv = c.RtvCpu(0);

    bool allMipsOk = true;
    char detail[256] = {};
    for (UINT m = 0; m < 4; ++m) {
        c.ResetCl();
        float clr[4] = { 0, 0, 0, 1 };
        c.cl->ClearRenderTargetView(rtv, clr, 0, nullptr);
        c.BindFsState(pso.Get(), c.texSampRs.Get(), 16, 16, &rtv, 1);
        float cb[4] = { (float)m, 0.f, 0.f, 0.f };
        c.cl->SetGraphicsRoot32BitConstants(0, 4, cb, 0);
        c.cl->SetGraphicsRootDescriptorTable(1, c.SrvGpu(0));
        c.cl->SetGraphicsRootDescriptorTable(2, c.SampGpu(0));
        c.cl->DrawInstanced(3, 1, 0, 0);
        c.ExecAndWait();

        UINT pitch = 0;
        auto px = c.ReadbackTex2D(rt.Get(), 16, 16, pitch);
        const uint8_t *p = px.data() + 8 * pitch + 8 * 4;
        bool ok = Near(p[0], cols[m][0]) && Near(p[1], cols[m][1]) && Near(p[2], cols[m][2]);
        if (!ok) allMipsOk = false;
        char part[48];
        snprintf(part, sizeof(part), "m%u=(%u,%u,%u) ", m, p[0], p[1], p[2]);
        strncat(detail, part, sizeof(detail) - strlen(detail) - 1);
    }
    Check(allMipsOk, "Mip2D SampleLevel mip 0..3", detail);

    // MipLODBias = +2.0 test (with SampleBias at constant uv, base LOD=0 -> +2.0 -> mip 2 Blue)
    c.ResetCl();
    float clr[4] = { 0, 0, 0, 1 };
    c.cl->ClearRenderTargetView(rtv, clr, 0, nullptr);
    c.BindFsState(pso.Get(), c.texSampRs.Get(), 16, 16, &rtv, 1);
    float cb[4] = { 0.f, 1.f, 0.f, 0.f };
    c.cl->SetGraphicsRoot32BitConstants(0, 4, cb, 0);
    c.cl->SetGraphicsRootDescriptorTable(1, c.SrvGpu(0));
    c.cl->SetGraphicsRootDescriptorTable(2, c.SampGpu(1));
    c.cl->DrawInstanced(3, 1, 0, 0);
    c.ExecAndWait();
    UINT pitch = 0;
    auto px = c.ReadbackTex2D(rt.Get(), 16, 16, pitch);
    const uint8_t *p = px.data() + 8 * pitch + 8 * 4;
    snprintf(detail, sizeof(detail), "px=(%u,%u,%u) expect=(0,0,255)", p[0], p[1], p[2]);
    Check(Near(p[0], 0) && Near(p[1], 0) && Near(p[2], 255), "Mip2D MipLODBias=+2.0", detail);
}

// Test 2: Texture2DArray (4 slices) + Subresource RTV rendering into slice 2
static void TestTex2DArray(D12Ctx &c)
{
    printf("\n=== Test 2: Texture2DArray (4 slices) + Subresource RTV Render ===\n");
    const char *psSolid = R"(
    float4 main() : SV_Target { return float4(0.0, 1.0, 1.0, 1.0); }
    )";
    const char *psSample = R"(
    cbuffer CB : register(b0) { float slice; float3 pad; };
    Texture2DArray tex : register(t0);
    SamplerState samp : register(s0);
    float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
        return tex.SampleLevel(samp, float3(0.5, 0.5, slice), 0);
    }
    )";
    auto vs = CompileHlsl(kFsQuadVs, "main", "vs_5_0");
    auto psW = CompileHlsl(psSolid, "main", "ps_5_0");
    auto psR = CompileHlsl(psSample, "main", "ps_5_0");
    if (!vs || !psW || !psR) { Check(false, "Tex2DArray shaders"); return; }

    auto pdW = c.MakeBasePso(c.emptyRs.Get(), vs.Get(), psW.Get());
    auto pdR = c.MakeBasePso(c.texSampRs.Get(), vs.Get(), psR.Get());
    ComPtr<ID3D12PipelineState> psoW, psoR;
    c.dev->CreateGraphicsPipelineState(&pdW, IID_PPV_ARGS(&psoW));
    c.dev->CreateGraphicsPipelineState(&pdR, IID_PPV_ARGS(&psoR));
    if (!psoW || !psoR) { Check(false, "Tex2DArray PSOs"); return; }

    auto arr = c.CreateTex2D(8, 8, 4, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const uint8_t expect[4][4] = {
        { 255, 0,   0,   255 }, // slice 0: uploaded Red
        { 0,   255, 0,   255 }, // slice 1: uploaded Green
        { 0,   255, 255, 255 }, // slice 2: GPU-rendered Cyan via RTV!
        { 255, 0,   255, 255 }, // slice 3: uploaded Magenta
    };
    c.UploadSubres2D(arr.Get(), 0, 8, 8, 255, 0, 0, 255);
    c.UploadSubres2D(arr.Get(), 1, 8, 8, 0, 255, 0, 255);
    c.UploadSubres2D(arr.Get(), 3, 8, 8, 255, 0, 255, 255);

    // Render Cyan into slice 2 using a subresource RTV
    D3D12_RENDER_TARGET_VIEW_DESC rtvd = {};
    rtvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rtvd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
    rtvd.Texture2DArray.MipSlice = 0;
    rtvd.Texture2DArray.FirstArraySlice = 2;
    rtvd.Texture2DArray.ArraySize = 1;
    c.dev->CreateRenderTargetView(arr.Get(), &rtvd, c.RtvCpu(1));
    auto slice2Rtv = c.RtvCpu(1);

    c.ResetCl();
    float black[4] = { 0, 0, 0, 1 };
    c.cl->ClearRenderTargetView(slice2Rtv, black, 0, nullptr);
    c.BindFsState(psoW.Get(), c.emptyRs.Get(), 8, 8, &slice2Rtv, 1);
    c.cl->DrawInstanced(3, 1, 0, 0);
    c.ExecAndWait();

    // Sample all 4 slices into output RT
    D3D12_SHADER_RESOURCE_VIEW_DESC srvd = {};
    srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2DArray.MostDetailedMip = 0;
    srvd.Texture2DArray.MipLevels = 1;
    srvd.Texture2DArray.FirstArraySlice = 0;
    srvd.Texture2DArray.ArraySize = 4;
    c.dev->CreateShaderResourceView(arr.Get(), &srvd, c.SrvCpu(1));

    auto outRt = c.CreateTex2D(8, 8, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    c.dev->CreateRenderTargetView(outRt.Get(), nullptr, c.RtvCpu(0));
    auto outRtv = c.RtvCpu(0);

    bool allOk = true;
    char detail[256] = {};
    for (UINT s = 0; s < 4; ++s) {
        c.ResetCl();
        c.cl->ClearRenderTargetView(outRtv, black, 0, nullptr);
        c.BindFsState(psoR.Get(), c.texSampRs.Get(), 8, 8, &outRtv, 1);
        float cb[4] = { (float)s, 0.f, 0.f, 0.f };
        c.cl->SetGraphicsRoot32BitConstants(0, 4, cb, 0);
        c.cl->SetGraphicsRootDescriptorTable(1, c.SrvGpu(1));
        c.cl->SetGraphicsRootDescriptorTable(2, c.SampGpu(0));
        c.cl->DrawInstanced(3, 1, 0, 0);
        c.ExecAndWait();

        UINT pitch = 0;
        auto px = c.ReadbackTex2D(outRt.Get(), 8, 8, pitch);
        const uint8_t *p = px.data() + 4 * pitch + 4 * 4;
        bool ok = Near(p[0], expect[s][0]) && Near(p[1], expect[s][1]) && Near(p[2], expect[s][2]);
        if (!ok) allOk = false;
        char part[48];
        snprintf(part, sizeof(part), "s%u=(%u,%u,%u) ", s, p[0], p[1], p[2]);
        strncat(detail, part, sizeof(detail) - strlen(detail) - 1);
    }
    Check(allOk, "Tex2DArray 4 slices (incl. GPU RTV slice 2)", detail);
}

// Test 3: TextureCube (6 faces) sampled along +/-X, +/-Y, +/-Z
static void TestTexCube(D12Ctx &c)
{
    printf("\n=== Test 3: TextureCube (6 faces) ===\n");
    const char *psSrc = R"(
    cbuffer CB : register(b0) { float3 dir; float pad; };
    TextureCube tex : register(t0);
    SamplerState samp : register(s0);
    float4 main() : SV_Target {
        return tex.SampleLevel(samp, dir, 0);
    }
    )";
    auto vs = CompileHlsl(kFsQuadVs, "main", "vs_5_0");
    auto ps = CompileHlsl(psSrc, "main", "ps_5_0");
    if (!vs || !ps) { Check(false, "TexCube shaders"); return; }

    auto pd = c.MakeBasePso(c.texSampRs.Get(), vs.Get(), ps.Get());
    ComPtr<ID3D12PipelineState> pso;
    c.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
    if (!pso) { Check(false, "TexCube PSO"); return; }

    auto cube = c.CreateTex2D(8, 8, 6, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    const uint8_t faceCols[6][4] = {
        { 255, 0,   0,   255 }, // 0: +X Red
        { 0,   255, 0,   255 }, // 1: -X Green
        { 0,   0,   255, 255 }, // 2: +Y Blue
        { 255, 255, 0,   255 }, // 3: -Y Yellow
        { 0,   255, 255, 255 }, // 4: +Z Cyan
        { 255, 0,   255, 255 }, // 5: -Z Magenta
    };
    const float dirs[6][3] = {
        {  1.f,  0.f,  0.f },
        { -1.f,  0.f,  0.f },
        {  0.f,  1.f,  0.f },
        {  0.f, -1.f,  0.f },
        {  0.f,  0.f,  1.f },
        {  0.f,  0.f, -1.f },
    };
    for (UINT f = 0; f < 6; ++f) {
        c.UploadSubres2D(cube.Get(), f, 8, 8, faceCols[f][0], faceCols[f][1], faceCols[f][2], faceCols[f][3]);
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC srvd = {};
    srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.TextureCube.MostDetailedMip = 0;
    srvd.TextureCube.MipLevels = 1;
    c.dev->CreateShaderResourceView(cube.Get(), &srvd, c.SrvCpu(2));

    auto rt = c.CreateTex2D(8, 8, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    c.dev->CreateRenderTargetView(rt.Get(), nullptr, c.RtvCpu(0));
    auto rtv = c.RtvCpu(0);

    bool allOk = true;
    char detail[320] = {};
    for (UINT f = 0; f < 6; ++f) {
        c.ResetCl();
        float black[4] = { 0, 0, 0, 1 };
        c.cl->ClearRenderTargetView(rtv, black, 0, nullptr);
        c.BindFsState(pso.Get(), c.texSampRs.Get(), 8, 8, &rtv, 1);
        float cb[4] = { dirs[f][0], dirs[f][1], dirs[f][2], 0.f };
        c.cl->SetGraphicsRoot32BitConstants(0, 4, cb, 0);
        c.cl->SetGraphicsRootDescriptorTable(1, c.SrvGpu(2));
        c.cl->SetGraphicsRootDescriptorTable(2, c.SampGpu(0));
        c.cl->DrawInstanced(3, 1, 0, 0);
        c.ExecAndWait();

        UINT pitch = 0;
        auto px = c.ReadbackTex2D(rt.Get(), 8, 8, pitch);
        const uint8_t *p = px.data() + 4 * pitch + 4 * 4;
        bool ok = Near(p[0], faceCols[f][0]) && Near(p[1], faceCols[f][1]) && Near(p[2], faceCols[f][2]);
        if (!ok) allOk = false;
        char part[48];
        snprintf(part, sizeof(part), "f%u=(%u,%u,%u) ", f, p[0], p[1], p[2]);
        strncat(detail, part, sizeof(detail) - strlen(detail) - 1);
    }
    Check(allOk, "TextureCube all 6 faces", detail);
}

// Test 4: Texture3D (8x8x4 volume) uploaded via CopyTextureRegion
static void TestTex3D(D12Ctx &c)
{
    printf("\n=== Test 4: Texture3D (8x8x4 volume) ===\n");
    const char *psSrc = R"(
    cbuffer CB : register(b0) { float wCoord; float3 pad; };
    Texture3D tex : register(t0);
    SamplerState samp : register(s0);
    float4 main() : SV_Target {
        return tex.SampleLevel(samp, float3(0.5, 0.5, wCoord), 0);
    }
    )";
    auto vs = CompileHlsl(kFsQuadVs, "main", "vs_5_0");
    auto ps = CompileHlsl(psSrc, "main", "ps_5_0");
    if (!vs || !ps) { Check(false, "Tex3D shaders"); return; }

    auto pd = c.MakeBasePso(c.texSampRs.Get(), vs.Get(), ps.Get());
    ComPtr<ID3D12PipelineState> pso;
    c.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
    if (!pso) { Check(false, "Tex3D PSO"); return; }

    auto vol = c.CreateTex3D(8, 8, 4, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    const uint8_t zCols[4][4] = {
        { 255, 64,  0,   255 }, // z=0 Orange
        { 0,   255, 64,  255 }, // z=1 SpringGreen
        { 64,  0,   255, 255 }, // z=2 Purple
        { 255, 255, 255, 255 }, // z=3 White
    };
    const UINT pitch = 256u;
    const UINT sliceBytes = pitch * 8u;
    std::vector<uint8_t> volData((size_t)sliceBytes * 4u, 0);
    for (UINT z = 0; z < 4; ++z) {
        for (UINT y = 0; y < 8; ++y) {
            uint8_t *row = volData.data() + (size_t)z * sliceBytes + (size_t)y * pitch;
            for (UINT x = 0; x < 8; ++x) {
                row[x * 4 + 0] = zCols[z][0];
                row[x * 4 + 1] = zCols[z][1];
                row[x * 4 + 2] = zCols[z][2];
                row[x * 4 + 3] = zCols[z][3];
            }
        }
    }
    auto up = c.CreateBuf(volData.size(), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    void *p = nullptr;
    up->Map(0, nullptr, &p);
    memcpy(p, volData.data(), volData.size());
    up->Unmap(0, nullptr);

    c.ResetCl();
    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = up.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Offset = 0;
    src.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    src.PlacedFootprint.Footprint.Width = 8;
    src.PlacedFootprint.Footprint.Height = 8;
    src.PlacedFootprint.Footprint.Depth = 4;
    src.PlacedFootprint.Footprint.RowPitch = pitch;
    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = vol.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = 0;
    c.cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    c.ExecAndWait();

    D3D12_SHADER_RESOURCE_VIEW_DESC srvd = {};
    srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture3D.MostDetailedMip = 0;
    srvd.Texture3D.MipLevels = 1;
    c.dev->CreateShaderResourceView(vol.Get(), &srvd, c.SrvCpu(3));

    auto rt = c.CreateTex2D(8, 8, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    c.dev->CreateRenderTargetView(rt.Get(), nullptr, c.RtvCpu(0));
    auto rtv = c.RtvCpu(0);

    bool allOk = true;
    char detail[256] = {};
    for (UINT z = 0; z < 4; ++z) {
        c.ResetCl();
        float black[4] = { 0, 0, 0, 1 };
        c.cl->ClearRenderTargetView(rtv, black, 0, nullptr);
        c.BindFsState(pso.Get(), c.texSampRs.Get(), 8, 8, &rtv, 1);
        float cb[4] = { (z + 0.5f) / 4.0f, 0.f, 0.f, 0.f };
        c.cl->SetGraphicsRoot32BitConstants(0, 4, cb, 0);
        c.cl->SetGraphicsRootDescriptorTable(1, c.SrvGpu(3));
        c.cl->SetGraphicsRootDescriptorTable(2, c.SampGpu(0));
        c.cl->DrawInstanced(3, 1, 0, 0);
        c.ExecAndWait();

        UINT rbPitch = 0;
        auto px = c.ReadbackTex2D(rt.Get(), 8, 8, rbPitch);
        const uint8_t *q = px.data() + 4 * rbPitch + 4 * 4;
        bool ok = Near(q[0], zCols[z][0]) && Near(q[1], zCols[z][1]) && Near(q[2], zCols[z][2]);
        if (!ok) allOk = false;
        char part[48];
        snprintf(part, sizeof(part), "z%u=(%u,%u,%u) ", z, q[0], q[1], q[2]);
        strncat(detail, part, sizeof(detail) - strlen(detail) - 1);
    }
    Check(allOk, "Texture3D 4 depth slices", detail);
}

// Test 5: Front/Back Stencil Test & Ops + ReadMask (D24_UNORM_S8_UINT)
static void TestStencilOps(D12Ctx &c)
{
    printf("\n=== Test 5: Stencil Test, REPLACE Op & ReadMask (D24_UNORM_S8_UINT) ===\n");
    const char *vsLeft = R"(
    float4 main(uint id : SV_VertexID) : SV_Position {
        float2 p[6] = {
            float2(-1,-1), float2(-1, 1), float2(0, 1),
            float2(-1,-1), float2( 0, 1), float2(0,-1)
        };
        return float4(p[id], 0.5, 1.0);
    }
    )";
    const char *psBlue  = "float4 main() : SV_Target { return float4(0,0,1,1); }";
    const char *psGreen = "float4 main() : SV_Target { return float4(0,1,0,1); }";
    const char *psRed   = "float4 main() : SV_Target { return float4(1,0,0,1); }";

    auto vsL = CompileHlsl(vsLeft, "main", "vs_5_0");
    auto vsF = CompileHlsl(kFsQuadVs, "main", "vs_5_0");
    auto psB = CompileHlsl(psBlue, "main", "ps_5_0");
    auto psG = CompileHlsl(psGreen, "main", "ps_5_0");
    auto psR = CompileHlsl(psRed, "main", "ps_5_0");
    if (!vsL || !vsF || !psB || !psG || !psR) { Check(false, "Stencil shaders"); return; }

    auto makeStencilPso = [&](ID3DBlob *vs, ID3DBlob *ps, D3D12_COMPARISON_FUNC fn,
                              D3D12_STENCIL_OP passOp, UINT8 rMask, UINT8 wMask) -> ComPtr<ID3D12PipelineState> {
        auto pd = c.MakeBasePso(c.emptyRs.Get(), vs, ps, 1, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_D24_UNORM_S8_UINT);
        pd.DepthStencilState.DepthEnable = FALSE;
        pd.DepthStencilState.StencilEnable = TRUE;
        pd.DepthStencilState.StencilReadMask = rMask;
        pd.DepthStencilState.StencilWriteMask = wMask;
        pd.DepthStencilState.FrontFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
        pd.DepthStencilState.FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
        pd.DepthStencilState.FrontFace.StencilPassOp = passOp;
        pd.DepthStencilState.FrontFace.StencilFunc = fn;
        pd.DepthStencilState.BackFace = pd.DepthStencilState.FrontFace;
        ComPtr<ID3D12PipelineState> pso;
        c.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
        return pso;
    };

    auto psoWrite = makeStencilPso(vsL.Get(), psB.Get(), D3D12_COMPARISON_FUNC_ALWAYS, D3D12_STENCIL_OP_REPLACE, 0xFF, 0xFF);
    auto psoEqual = makeStencilPso(vsF.Get(), psG.Get(), D3D12_COMPARISON_FUNC_EQUAL, D3D12_STENCIL_OP_KEEP, 0xFF, 0x00);
    auto psoNeqMask = makeStencilPso(vsF.Get(), psR.Get(), D3D12_COMPARISON_FUNC_NOT_EQUAL, D3D12_STENCIL_OP_KEEP, 0x0F, 0x00);
    if (!psoWrite || !psoEqual || !psoNeqMask) { Check(false, "Stencil PSOs"); return; }

    auto rt = c.CreateTex2D(32, 32, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    auto ds = c.CreateTex2D(32, 32, 1, 1, DXGI_FORMAT_D24_UNORM_S8_UINT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    c.dev->CreateRenderTargetView(rt.Get(), nullptr, c.RtvCpu(0));
    c.dev->CreateDepthStencilView(ds.Get(), nullptr, c.DsvCpu(0));
    auto rtv = c.RtvCpu(0);
    auto dsv = c.DsvCpu(0);

    // Pass 1 + Pass 2: Write stencil=0x55 on left half, then draw green where stencil==0x55
    c.ResetCl();
    float black[4] = { 0, 0, 0, 1 };
    c.cl->ClearRenderTargetView(rtv, black, 0, nullptr);
    c.cl->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, nullptr);

    c.BindFsState(psoWrite.Get(), c.emptyRs.Get(), 32, 32, &rtv, 1, &dsv);
    c.cl->OMSetStencilRef(0x55);
    c.cl->DrawInstanced(6, 1, 0, 0);

    c.BindFsState(psoEqual.Get(), c.emptyRs.Get(), 32, 32, &rtv, 1, &dsv);
    c.cl->OMSetStencilRef(0x55);
    c.cl->DrawInstanced(3, 1, 0, 0);
    c.ExecAndWait();

    UINT pitch = 0;
    auto px1 = c.ReadbackTex2D(rt.Get(), 32, 32, pitch);
    const uint8_t *l1 = px1.data() + 16 * pitch + 8 * 4;
    const uint8_t *r1 = px1.data() + 16 * pitch + 24 * 4;
    char detail[160];
    snprintf(detail, sizeof(detail), "left=(%u,%u,%u) right=(%u,%u,%u)", l1[0], l1[1], l1[2], r1[0], r1[1], r1[2]);
    Check(Near(l1[0], 0) && Near(l1[1], 255) && Near(l1[2], 0) &&
          Near(r1[0], 0) && Near(r1[1], 0) && Near(r1[2], 0),
          "Stencil REPLACE(0x55) + EQUAL", detail);

    // Pass 3 (in a separate command list to verify GPU DSV preservation + StencilReadMask=0x0F!):
    // Left has 0x55 & 0x0F == 0x05 -> NOT_EQUAL fails -> stays green.
    // Right has 0x00 & 0x0F == 0x00 != 0x05 -> passes -> turns red!
    c.ResetCl();
    c.BindFsState(psoNeqMask.Get(), c.emptyRs.Get(), 32, 32, &rtv, 1, &dsv);
    c.cl->OMSetStencilRef(0x05);
    c.cl->DrawInstanced(3, 1, 0, 0);
    c.ExecAndWait();

    auto px2 = c.ReadbackTex2D(rt.Get(), 32, 32, pitch);
    const uint8_t *l2 = px2.data() + 16 * pitch + 8 * 4;
    const uint8_t *r2 = px2.data() + 16 * pitch + 24 * 4;
    snprintf(detail, sizeof(detail), "left=(%u,%u,%u) right=(%u,%u,%u)", l2[0], l2[1], l2[2], r2[0], r2[1], r2[2]);
    Check(Near(l2[0], 0) && Near(l2[1], 255) && Near(l2[2], 0) &&
          Near(r2[0], 255) && Near(r2[1], 0) && Near(r2[2], 0),
          "Stencil ReadMask(0x0F) + NOT_EQUAL (cross-CL)", detail);
}

// Test 6: Shadow Comparison Sampler (SampleCmpLevelZero) + Rasterizer DepthBias
static void TestShadowCmpAndDepthBias(D12Ctx &c)
{
    printf("\n=== Test 6: Shadow Comparison Sampler (SampleCmpLevelZero) + DepthBias ===\n");
    const char *vsDepth = R"(
    float4 main(uint id : SV_VertexID) : SV_Position {
        float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? 3.0 : -1.0);
        return float4(p, 0.5, 1.0);
    }
    )";
    const char *psDepthDummy = "float4 main() : SV_Target { return float4(1,1,1,1); }";
    const char *psShadow = R"(
    cbuffer CB : register(b0) { float zLeft; float zRight; float rawMode; float pad; };
    Texture2D shadowMap : register(t0);
    SamplerComparisonState shadowSamp : register(s0);
    float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
        if (rawMode > 0.5) {
            float d = shadowMap.Load(int3(16, 16, 0)).r;
            return float4(d, d, d, 1.0);
        }
        float zCmp = (uv.x < 0.5) ? zLeft : zRight;
        float lit = shadowMap.SampleCmpLevelZero(shadowSamp, float2(0.5, 0.5), zCmp);
        return float4(lit, lit, lit, 1.0);
    }
    )";
    auto vsD = CompileHlsl(vsDepth, "main", "vs_5_0");
    auto psD = CompileHlsl(psDepthDummy, "main", "ps_5_0");
    auto vsF = CompileHlsl(kFsQuadVs, "main", "vs_5_0");
    auto psS = CompileHlsl(psShadow, "main", "ps_5_0");
    if (!vsD || !psD || !vsF || !psS) { Check(false, "Shadow shaders"); return; }

    auto makeDepthPso = [&](INT depthBias) -> ComPtr<ID3D12PipelineState> {
        auto pd = c.MakeBasePso(c.emptyRs.Get(), vsD.Get(), psD.Get(), 0, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_D32_FLOAT);
        pd.DepthStencilState.DepthEnable = TRUE;
        pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        pd.RasterizerState.DepthBias = depthBias;
        ComPtr<ID3D12PipelineState> pso;
        c.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
        return pso;
    };
    auto psoDepthNoBias = makeDepthPso(0);
    auto psoDepthBiased = makeDepthPso(1000000); // ~+0.06 in float32 around z=0.5

    auto pdS = c.MakeBasePso(c.texSampRs.Get(), vsF.Get(), psS.Get());
    ComPtr<ID3D12PipelineState> psoShadow;
    c.dev->CreateGraphicsPipelineState(&pdS, IID_PPV_ARGS(&psoShadow));
    if (!psoDepthNoBias || !psoDepthBiased || !psoShadow) { Check(false, "Shadow PSOs"); return; }

    auto sm = c.CreateTex2D(32, 32, 1, 1, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    D3D12_DEPTH_STENCIL_VIEW_DESC dsvd = {};
    dsvd.Format = DXGI_FORMAT_D32_FLOAT;
    dsvd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    c.dev->CreateDepthStencilView(sm.Get(), &dsvd, c.DsvCpu(1));

    D3D12_SHADER_RESOURCE_VIEW_DESC srvd = {};
    srvd.Format = DXGI_FORMAT_R32_FLOAT;
    srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvd.Texture2D.MipLevels = 1;
    c.dev->CreateShaderResourceView(sm.Get(), &srvd, c.SrvCpu(4));

    D3D12_SAMPLER_DESC sd = {};
    sd.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sd.ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    sd.MinLOD = 0.f;
    sd.MaxLOD = 10.f;
    c.dev->CreateSampler(&sd, c.SampCpu(2));

    auto rt = c.CreateTex2D(32, 32, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    c.dev->CreateRenderTargetView(rt.Get(), nullptr, c.RtvCpu(0));
    auto rtv = c.RtvCpu(0);
    auto dsv = c.DsvCpu(1);

    // Subtest A: No bias (depth=0.5), compare zLeft=0.25 (lit) vs zRight=0.75 (shadowed)
    c.ResetCl();
    c.cl->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    c.BindFsState(psoDepthNoBias.Get(), c.emptyRs.Get(), 32, 32, nullptr, 0, &dsv);
    c.cl->DrawInstanced(3, 1, 0, 0);
    c.ExecAndWait();

    // Diagnostic: read raw depth from shadowMap via Load
    c.ResetCl();
    float black[4] = { 0, 0, 0, 1 };
    c.cl->ClearRenderTargetView(rtv, black, 0, nullptr);
    c.BindFsState(psoShadow.Get(), c.texSampRs.Get(), 32, 32, &rtv, 1);
    float cbRaw[4] = { 0.f, 0.f, 1.f, 0.f };
    c.cl->SetGraphicsRoot32BitConstants(0, 4, cbRaw, 0);
    c.cl->SetGraphicsRootDescriptorTable(1, c.SrvGpu(4));
    c.cl->SetGraphicsRootDescriptorTable(2, c.SampGpu(2));
    c.cl->DrawInstanced(3, 1, 0, 0);
    c.ExecAndWait();
    UINT pitch = 0;
    auto pxRaw = c.ReadbackTex2D(rt.Get(), 32, 32, pitch);
    uint8_t rawD = pxRaw[16 * pitch + 16 * 4];
    char rawDet[96];
    snprintf(rawDet, sizeof(rawDet), "Load(16,16).r=%u expect=128", rawD);
    Check(Near(rawD, 128), "Shadow map raw depth Load (D32_FLOAT->R32_FLOAT)", rawDet);

    c.ResetCl();
    c.cl->ClearRenderTargetView(rtv, black, 0, nullptr);
    c.BindFsState(psoShadow.Get(), c.texSampRs.Get(), 32, 32, &rtv, 1);
    float cbA[4] = { 0.25f, 0.75f, 0.f, 0.f };
    c.cl->SetGraphicsRoot32BitConstants(0, 4, cbA, 0);
    c.cl->SetGraphicsRootDescriptorTable(1, c.SrvGpu(4));
    c.cl->SetGraphicsRootDescriptorTable(2, c.SampGpu(2));
    c.cl->DrawInstanced(3, 1, 0, 0);
    c.ExecAndWait();

    auto pxA = c.ReadbackTex2D(rt.Get(), 32, 32, pitch);
    const uint8_t *lA = pxA.data() + 16 * pitch + 8 * 4;
    const uint8_t *rA = pxA.data() + 16 * pitch + 24 * 4;
    char detail[160];
    snprintf(detail, sizeof(detail), "lit(z=0.25)=%u shadow(z=0.75)=%u", lA[0], rA[0]);
    Check(Near(lA[0], 255) && Near(rA[0], 0), "Shadow SampleCmpLevelZero (LESS_EQUAL)", detail);

    // Subtest B: DepthBias=+1000000 shifts stored depth above 0.52!
    // First check z=0.52 against unbiased map -> 0 (shadowed)
    c.ResetCl();
    c.cl->ClearRenderTargetView(rtv, black, 0, nullptr);
    c.BindFsState(psoShadow.Get(), c.texSampRs.Get(), 32, 32, &rtv, 1);
    float cbB[4] = { 0.52f, 0.90f, 0.f, 0.f };
    c.cl->SetGraphicsRoot32BitConstants(0, 4, cbB, 0);
    c.cl->SetGraphicsRootDescriptorTable(1, c.SrvGpu(4));
    c.cl->SetGraphicsRootDescriptorTable(2, c.SampGpu(2));
    c.cl->DrawInstanced(3, 1, 0, 0);
    c.ExecAndWait();
    auto pxB0 = c.ReadbackTex2D(rt.Get(), 32, 32, pitch);
    uint8_t unb = pxB0[16 * pitch + 8 * 4];

    // Now render shadow map WITH DepthBias=+1000000 and re-test z=0.52 -> 255 (lit)!
    c.ResetCl();
    c.cl->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    c.BindFsState(psoDepthBiased.Get(), c.emptyRs.Get(), 32, 32, nullptr, 0, &dsv);
    c.cl->DrawInstanced(3, 1, 0, 0);
    c.ExecAndWait();

    c.ResetCl();
    c.cl->ClearRenderTargetView(rtv, black, 0, nullptr);
    c.BindFsState(psoShadow.Get(), c.texSampRs.Get(), 32, 32, &rtv, 1);
    c.cl->SetGraphicsRoot32BitConstants(0, 4, cbB, 0);
    c.cl->SetGraphicsRootDescriptorTable(1, c.SrvGpu(4));
    c.cl->SetGraphicsRootDescriptorTable(2, c.SampGpu(2));
    c.cl->DrawInstanced(3, 1, 0, 0);
    c.ExecAndWait();
    auto pxB1 = c.ReadbackTex2D(rt.Get(), 32, 32, pitch);
    uint8_t bia = pxB1[16 * pitch + 8 * 4];
    uint8_t farP = pxB1[16 * pitch + 24 * 4];
    snprintf(detail, sizeof(detail), "unbiased(0.52)=%u biased(0.52)=%u far(0.90)=%u", unb, bia, farP);
    Check(Near(unb, 0) && Near(bia, 255) && Near(farP, 0), "Rasterizer DepthBias shifts shadow depth", detail);
}

// Test 7: Independent MRT Blend States (RT0 additive + RT1 overwrite in 1 draw)
static void TestIndependentMrtBlend(D12Ctx &c)
{
    printf("\n=== Test 7: Independent MRT Blend States (RT0 additive, RT1 overwrite) ===\n");
    const char *psSrc = R"(
    struct PSOut { float4 c0 : SV_Target0; float4 c1 : SV_Target1; };
    PSOut main() {
        PSOut o;
        o.c0 = float4(0.4, 0.5, 0.0, 1.0);
        o.c1 = float4(0.4, 0.5, 0.0, 1.0);
        return o;
    }
    )";
    auto vs = CompileHlsl(kFsQuadVs, "main", "vs_5_0");
    auto ps = CompileHlsl(psSrc, "main", "ps_5_0");
    if (!vs || !ps) { Check(false, "MRT Blend shaders"); return; }

    auto pd = c.MakeBasePso(c.emptyRs.Get(), vs.Get(), ps.Get(), 2, DXGI_FORMAT_R8G8B8A8_UNORM);
    pd.BlendState.IndependentBlendEnable = TRUE;
    // RT0: additive blend (src*1 + dst*1)
    pd.BlendState.RenderTarget[0].BlendEnable = TRUE;
    pd.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
    pd.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_ONE;
    pd.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
    pd.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
    pd.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
    pd.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    // RT1: blend disabled (overwrite)
    pd.BlendState.RenderTarget[1].BlendEnable = FALSE;
    pd.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    ComPtr<ID3D12PipelineState> pso;
    c.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
    if (!pso) { Check(false, "MRT Blend PSO"); return; }

    auto rt0 = c.CreateTex2D(16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    auto rt1 = c.CreateTex2D(16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    c.dev->CreateRenderTargetView(rt0.Get(), nullptr, c.RtvCpu(2));
    c.dev->CreateRenderTargetView(rt1.Get(), nullptr, c.RtvCpu(3));
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[2] = { c.RtvCpu(2), c.RtvCpu(3) };

    c.ResetCl();
    float base[4] = { 0.2f, 0.0f, 0.0f, 1.0f };
    c.cl->ClearRenderTargetView(rtvs[0], base, 0, nullptr);
    c.cl->ClearRenderTargetView(rtvs[1], base, 0, nullptr);
    c.BindFsState(pso.Get(), c.emptyRs.Get(), 16, 16, rtvs, 2);
    c.cl->DrawInstanced(3, 1, 0, 0);
    c.ExecAndWait();

    UINT p0 = 0, p1 = 0;
    auto px0 = c.ReadbackTex2D(rt0.Get(), 16, 16, p0);
    auto px1 = c.ReadbackTex2D(rt1.Get(), 16, 16, p1);
    const uint8_t *a0 = px0.data() + 8 * p0 + 8 * 4;
    const uint8_t *a1 = px1.data() + 8 * p1 + 8 * 4;
    char detail[160];
    snprintf(detail, sizeof(detail), "RT0=(%u,%u,%u) expect(153,128,0) | RT1=(%u,%u,%u) expect(102,128,0)",
             a0[0], a0[1], a0[2], a1[0], a1[1], a1[2]);
    Check(Near(a0[0], 153) && Near(a0[1], 128) && Near(a0[2], 0) &&
          Near(a1[0], 102) && Near(a1[1], 128) && Near(a1[2], 0),
          "Independent MRT Blend (RT0 additive, RT1 overwrite)", detail);
}

int main()
{
    D12Ctx c;
    if (!c.Init()) {
        printf("D12Ctx::Init failed\n");
        return 1;
    }
    TestMipmappedTex2D(c);
    TestTex2DArray(c);
    TestTexCube(c);
    TestTex3D(c);
    TestStencilOps(c);
    TestShadowCmpAndDepthBias(c);
    TestIndependentMrtBlend(c);

    printf("\n=== SUMMARY: %d PASS, %d FAIL ===\n", gPass, gFail);
    return gFail ? 1 : 0;
}
