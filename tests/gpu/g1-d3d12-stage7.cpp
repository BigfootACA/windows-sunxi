/* SPDX-License-Identifier: MIT */
/*
 * g1-d3d12-stage7.cpp - D3D12 #58 Hardware Verification Suite:
 *   1. GPU-Resident Multi-Pass Pipeline (GPU-only Clear -> SRV, 5-pass RT->SRV->CopyTex chain,
 *      MSAA 4x Resolve -> SRV, 50x 3-pass 512x512 throughput benchmark)
 *   2. Zero-Copy SwapChain Present (800x600 FLIP_DISCARD 120 frames)
 *   3. OpenHeapAndResource (D3D12 DevA->DevB, True Cross-Process D3D12 Producer->Child Consumer,
 *      D3D12->D3D11 Interop, D3D11->D3D12 Interop)
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <d3d11_1.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <vector>
#include <string>

using Microsoft::WRL::ComPtr;

static int g_pass = 0, g_fail = 0;
static bool Near(int a, int b, int tol = 3) { return abs(a - b) <= tol; }
static void Check(bool ok, const char *name, const char *det = "")
{
    if (ok) { ++g_pass; printf("  [PASS] %s %s\n", name, det); }
    else    { ++g_fail; printf("  [FAIL] %s %s\n", name, det); }
    fflush(stdout);
}

static ComPtr<ID3DBlob> CompileHlsl(const char *src, const char *entry, const char *profile)
{
    ComPtr<ID3DBlob> code, err;
    HRESULT hr = D3DCompile(src, strlen(src), nullptr, nullptr, nullptr, entry, profile, 0, 0, &code, &err);
    if (FAILED(hr)) {
        printf("  HLSL err (%s): %s\n", profile, err ? (const char *)err->GetBufferPointer() : "unknown");
    }
    return code;
}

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

static const char *kSolidPs = R"(
cbuffer CB : register(b0) { float4 col; };
float4 main() : SV_Target { return col; }
)";

static const char *kSampleAddPs = R"(
cbuffer CB : register(b0) { float4 delta; };
Texture2D tex : register(t0);
SamplerState samp : register(s0);
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
float4 main(VSOut i) : SV_Target {
    return tex.SampleLevel(samp, float2(0.5, 0.5), 0) + delta;
}
)";

struct D12Ctx {
    ComPtr<IDXGIFactory4> fac;
    ComPtr<IDXGIAdapter1> adp;
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cl;
    ComPtr<ID3D12Fence> fence;
    UINT64 fenceVal = 0;
    HANDLE ev = nullptr;
    ComPtr<ID3D12DescriptorHeap> rtvHeap, srvHeap, sampHeap;
    UINT rtvInc = 0, srvInc = 0, sampInc = 0;
    ComPtr<ID3D12RootSignature> rs;
    ComPtr<ID3D12PipelineState> psoSolid, psoSample, psoSolidBgra, psoSampleBgra, psoSolidMs4;

    bool Init(bool quiet = false)
    {
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) return false;
        for (UINT i = 0; fac->EnumAdapters1(i, &adp) != DXGI_ERROR_NOT_FOUND; ++i) {
            DXGI_ADAPTER_DESC1 desc = {};
            adp->GetDesc1(&desc);
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) { adp.Reset(); continue; }
            if (SUCCEEDED(D3D12CreateDevice(adp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
                if (!quiet) printf("Adapter: %ls\n", desc.Description);
                break;
            }
            adp.Reset();
        }
        if (!dev) return false;
        D3D12_COMMAND_QUEUE_DESC qd = {}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) return false;
        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)))) return false;
        if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cl)))) return false;
        cl->Close();
        if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return false;
        ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        D3D12_DESCRIPTOR_HEAP_DESC rhd = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 32, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
        dev->CreateDescriptorHeap(&rhd, IID_PPV_ARGS(&rtvHeap));
        rtvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        D3D12_DESCRIPTOR_HEAP_DESC shd = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 32, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        dev->CreateDescriptorHeap(&shd, IID_PPV_ARGS(&srvHeap));
        srvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_DESCRIPTOR_HEAP_DESC smd = { D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 8, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        dev->CreateDescriptorHeap(&smd, IID_PPV_ARGS(&sampHeap));
        sampInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);

        D3D12_SAMPLER_DESC sd = {};
        sd.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sd.MaxLOD = D3D12_FLOAT32_MAX;
        dev->CreateSampler(&sd, SampCpu(0));

        D3D12_DESCRIPTOR_RANGE rSrv = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
        D3D12_DESCRIPTOR_RANGE rSamp = { D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 0, 0, 0 };
        D3D12_ROOT_PARAMETER rps[3] = {};
        rps[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rps[0].Constants = { 0, 0, 4 };
        rps[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        rps[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rps[1].DescriptorTable = { 1, &rSrv };
        rps[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        rps[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rps[2].DescriptorTable = { 1, &rSamp };
        rps[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rsd = { 3, rps, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
        ComPtr<ID3DBlob> blob, err;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) return false;
        if (FAILED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rs)))) return false;

        auto vs = CompileHlsl(kFsQuadVs, "main", "vs_5_0");
        auto psS = CompileHlsl(kSolidPs, "main", "ps_5_0");
        auto psT = CompileHlsl(kSampleAddPs, "main", "ps_5_0");
        if (!vs || !psS || !psT) return false;

        auto makePso = [&](ID3DBlob *ps, DXGI_FORMAT fmt, UINT samples, ComPtr<ID3D12PipelineState> &out) {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC p = {};
            p.pRootSignature = rs.Get();
            p.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
            p.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
            p.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            p.SampleMask = UINT_MAX;
            p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            p.RasterizerState.MultisampleEnable = (samples > 1) ? TRUE : FALSE;
            p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            p.NumRenderTargets = 1;
            p.RTVFormats[0] = fmt;
            p.SampleDesc.Count = samples;
            return SUCCEEDED(dev->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&out)));
        };
        if (!makePso(psS.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, 1, psoSolid)) return false;
        if (!makePso(psT.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, 1, psoSample)) return false;
        if (!makePso(psS.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, 1, psoSolidBgra)) return false;
        if (!makePso(psT.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, 1, psoSampleBgra)) return false;
        if (!makePso(psS.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, 4, psoSolidMs4)) return false;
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
        ID3D12CommandList *ls[] = { cl.Get() };
        q->ExecuteCommandLists(1, ls);
        WaitGpu();
    }
    void ResetCl() { alloc->Reset(); cl->Reset(alloc.Get(), nullptr); }

    ComPtr<ID3D12Resource> CreateTex2D(UINT w, UINT h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS rf,
                                       D3D12_RESOURCE_STATES st, UINT samples = 1,
                                       D3D12_HEAP_FLAGS hf = D3D12_HEAP_FLAG_NONE)
    {
        D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd = {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = fmt; rd.SampleDesc.Count = samples; rd.Flags = rf;
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&hp, hf, &rd, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    }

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

    void BindFs(ID3D12PipelineState *pso, UINT w, UINT h, D3D12_CPU_DESCRIPTOR_HANDLE rtv)
    {
        cl->SetPipelineState(pso);
        cl->SetGraphicsRootSignature(rs.Get());
        ID3D12DescriptorHeap *heaps[] = { srvHeap.Get(), sampHeap.Get() };
        cl->SetDescriptorHeaps(2, heaps);
        D3D12_VIEWPORT vp = { 0.f, 0.f, (float)w, (float)h, 0.f, 1.f };
        D3D12_RECT sc = { 0, 0, (LONG)w, (LONG)h };
        cl->RSSetViewports(1, &vp);
        cl->RSSetScissorRects(1, &sc);
        cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    }

    void ReadPixel(ID3D12Resource *tex, UINT w, UINT h, DXGI_FORMAT fmt, uint8_t out[4])
    {
        UINT pitch = (w * 4u + 255u) & ~255u;
        auto rb = CreateBuf((UINT64)pitch * h, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        ResetCl();
        D3D12_TEXTURE_COPY_LOCATION src = {}, dst = {};
        src.pResource = tex; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.pResource = rb.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Footprint = { fmt, w, h, 1, pitch };
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        ExecAndWait();
        void *p = nullptr; D3D12_RANGE rng = { 0, (SIZE_T)pitch * h };
        rb->Map(0, &rng, &p);
        memcpy(out, (const uint8_t *)p + (h / 2) * pitch + (w / 2) * 4, 4);
        rb->Unmap(0, nullptr);
    }
};

// Test 1: Multi-pass GPU-resident rendering + GPU-only Clear + MSAA Resolve->SRV + Benchmark
static void TestGpuResidentPipeline(D12Ctx &c)
{
    printf("\n=== Test 1: GPU-Resident Multi-Pass Pipeline ===\n");
    const UINT W = 256, H = 256;
    auto rt0 = c.CreateTex2D(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    auto rt1 = c.CreateTex2D(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    auto rt2 = c.CreateTex2D(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    auto rt3 = c.CreateTex2D(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    auto rtF = c.CreateTex2D(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    c.dev->CreateRenderTargetView(rt0.Get(), nullptr, c.RtvCpu(0));
    c.dev->CreateRenderTargetView(rt1.Get(), nullptr, c.RtvCpu(1));
    c.dev->CreateRenderTargetView(rt2.Get(), nullptr, c.RtvCpu(2));
    c.dev->CreateRenderTargetView(rt3.Get(), nullptr, c.RtvCpu(3));
    c.dev->CreateRenderTargetView(rtF.Get(), nullptr, c.RtvCpu(4));
    c.dev->CreateShaderResourceView(rt0.Get(), nullptr, c.SrvCpu(0));
    c.dev->CreateShaderResourceView(rt1.Get(), nullptr, c.SrvCpu(1));
    c.dev->CreateShaderResourceView(rt2.Get(), nullptr, c.SrvCpu(2));
    c.dev->CreateShaderResourceView(rt3.Get(), nullptr, c.SrvCpu(3));

    // 1a: Standalone GPU-only ClearRTV (CL1) -> SRV Sample (CL2)
    c.ResetCl();
    float clr[4] = { 0.25f, 0.75f, 0.50f, 1.0f };
    c.cl->ClearRenderTargetView(c.RtvCpu(0), clr, 0, nullptr);
    c.ExecAndWait();

    c.ResetCl();
    c.BindFs(c.psoSample.Get(), W, H, c.RtvCpu(4));
    float zero[4] = { 0, 0, 0, 0 };
    c.cl->SetGraphicsRoot32BitConstants(0, 4, zero, 0);
    c.cl->SetGraphicsRootDescriptorTable(1, c.SrvGpu(0));
    c.cl->SetGraphicsRootDescriptorTable(2, c.SampGpu(0));
    c.cl->DrawInstanced(3, 1, 0, 0);
    c.ExecAndWait();
    uint8_t px[4] = {};
    c.ReadPixel(rtF.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM, px);
    char det[192];
    snprintf(det, sizeof(det), "px=(%u,%u,%u,%u) expect=(64,191,128,255)", px[0], px[1], px[2], px[3]);
    Check(Near(px[0], 64) && Near(px[1], 191) && Near(px[2], 128), "Standalone GPU ClearRTV -> cross-CL SRV sample", det);

    // 1b: 5-Pass GPU-Resident Chain (Draw RT0 -> Sample+Add RT1 -> Sample+Add RT2 -> CopyTex RT3 -> Sample+Add rtF)
    c.ResetCl();
    float baseCol[4] = { 0.2f, 0.4f, 0.6f, 1.0f };
    float addCol[4] = { 0.1f, 0.1f, 0.1f, 0.0f };
    c.BindFs(c.psoSolid.Get(), W, H, c.RtvCpu(0));
    c.cl->SetGraphicsRoot32BitConstants(0, 4, baseCol, 0);
    c.cl->DrawInstanced(3, 1, 0, 0);

    c.BindFs(c.psoSample.Get(), W, H, c.RtvCpu(1));
    c.cl->SetGraphicsRoot32BitConstants(0, 4, addCol, 0);
    c.cl->SetGraphicsRootDescriptorTable(1, c.SrvGpu(0));
    c.cl->SetGraphicsRootDescriptorTable(2, c.SampGpu(0));
    c.cl->DrawInstanced(3, 1, 0, 0);

    c.BindFs(c.psoSample.Get(), W, H, c.RtvCpu(2));
    c.cl->SetGraphicsRoot32BitConstants(0, 4, addCol, 0);
    c.cl->SetGraphicsRootDescriptorTable(1, c.SrvGpu(1));
    c.cl->SetGraphicsRootDescriptorTable(2, c.SampGpu(0));
    c.cl->DrawInstanced(3, 1, 0, 0);

    D3D12_TEXTURE_COPY_LOCATION srcL = {}, dstL = {};
    srcL.pResource = rt2.Get(); srcL.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dstL.pResource = rt3.Get(); dstL.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    c.cl->CopyTextureRegion(&dstL, 0, 0, 0, &srcL, nullptr);

    c.BindFs(c.psoSample.Get(), W, H, c.RtvCpu(4));
    c.cl->SetGraphicsRoot32BitConstants(0, 4, addCol, 0);
    c.cl->SetGraphicsRootDescriptorTable(1, c.SrvGpu(3));
    c.cl->SetGraphicsRootDescriptorTable(2, c.SampGpu(0));
    c.cl->DrawInstanced(3, 1, 0, 0);
    c.ExecAndWait();

    c.ReadPixel(rtF.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM, px);
    snprintf(det, sizeof(det), "px=(%u,%u,%u) expect=(128,179,230)", px[0], px[1], px[2]);
    Check(Near(px[0], 128) && Near(px[1], 179) && Near(px[2], 230), "5-Pass GPU-Resident Chain (Draw->SRV->SRV->GPU CopyTex->SRV)", det);

    // 1c: MSAA 4x -> ResolveSubresource -> SRV Sample (zero CPU readback between Resolve and SRV)
    auto ms4 = c.CreateTex2D(64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, 4);
    auto resDst = c.CreateTex2D(64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_DEST, 1);
    auto out64 = c.CreateTex2D(64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, 1);
    c.dev->CreateRenderTargetView(ms4.Get(), nullptr, c.RtvCpu(5));
    c.dev->CreateRenderTargetView(out64.Get(), nullptr, c.RtvCpu(6));
    c.dev->CreateShaderResourceView(resDst.Get(), nullptr, c.SrvCpu(4));

    c.ResetCl();
    float msCol[4] = { 0.8f, 0.2f, 0.6f, 1.0f };
    c.BindFs(c.psoSolidMs4.Get(), 64, 64, c.RtvCpu(5));
    c.cl->SetGraphicsRoot32BitConstants(0, 4, msCol, 0);
    c.cl->DrawInstanced(3, 1, 0, 0);
    c.cl->ResolveSubresource(resDst.Get(), 0, ms4.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    c.BindFs(c.psoSample.Get(), 64, 64, c.RtvCpu(6));
    c.cl->SetGraphicsRoot32BitConstants(0, 4, zero, 0);
    c.cl->SetGraphicsRootDescriptorTable(1, c.SrvGpu(4));
    c.cl->SetGraphicsRootDescriptorTable(2, c.SampGpu(0));
    c.cl->DrawInstanced(3, 1, 0, 0);
    c.ExecAndWait();
    c.ReadPixel(out64.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, px);
    snprintf(det, sizeof(det), "px=(%u,%u,%u) expect=(204,51,153)", px[0], px[1], px[2]);
    Check(Near(px[0], 204) && Near(px[1], 51) && Near(px[2], 153), "MSAA 4x -> ResolveSubresource -> GPU-Resident SRV sample", det);

    // 1d: 50x 3-pass 512x512 GPU-resident benchmark
    const UINT BW = 512, BH = 512;
    auto b0 = c.CreateTex2D(BW, BH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    auto b1 = c.CreateTex2D(BW, BH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    auto b2 = c.CreateTex2D(BW, BH, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    c.dev->CreateRenderTargetView(b0.Get(), nullptr, c.RtvCpu(7));
    c.dev->CreateRenderTargetView(b1.Get(), nullptr, c.RtvCpu(8));
    c.dev->CreateRenderTargetView(b2.Get(), nullptr, c.RtvCpu(9));
    c.dev->CreateShaderResourceView(b0.Get(), nullptr, c.SrvCpu(5));
    c.dev->CreateShaderResourceView(b1.Get(), nullptr, c.SrvCpu(6));

    LARGE_INTEGER fq, t0, t1;
    QueryPerformanceFrequency(&fq);
    const int kIters = 50;
    QueryPerformanceCounter(&t0);
    for (int it = 0; it < kIters; ++it) {
        c.ResetCl();
        c.BindFs(c.psoSolid.Get(), BW, BH, c.RtvCpu(7));
        c.cl->SetGraphicsRoot32BitConstants(0, 4, baseCol, 0);
        c.cl->DrawInstanced(3, 1, 0, 0);
        c.BindFs(c.psoSample.Get(), BW, BH, c.RtvCpu(8));
        c.cl->SetGraphicsRoot32BitConstants(0, 4, addCol, 0);
        c.cl->SetGraphicsRootDescriptorTable(1, c.SrvGpu(5));
        c.cl->SetGraphicsRootDescriptorTable(2, c.SampGpu(0));
        c.cl->DrawInstanced(3, 1, 0, 0);
        c.BindFs(c.psoSample.Get(), BW, BH, c.RtvCpu(9));
        c.cl->SetGraphicsRoot32BitConstants(0, 4, addCol, 0);
        c.cl->SetGraphicsRootDescriptorTable(1, c.SrvGpu(6));
        c.cl->SetGraphicsRootDescriptorTable(2, c.SampGpu(0));
        c.cl->DrawInstanced(3, 1, 0, 0);
        c.ExecAndWait();
    }
    QueryPerformanceCounter(&t1);
    double totalMs = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)fq.QuadPart;
    c.ReadPixel(b2.Get(), BW, BH, DXGI_FORMAT_R8G8B8A8_UNORM, px);
    snprintf(det, sizeof(det), "50x 3-pass 512x512=%.2f ms (%.2f ms/frame, %.1f fps) px=(%u,%u,%u)",
             totalMs, totalMs / kIters, 1000.0 * kIters / totalMs, px[0], px[1], px[2]);
    Check(Near(px[0], 102) && Near(px[1], 153) && Near(px[2], 204), "50x 3-Pass 512x512 GPU-Resident Throughput", det);
}

// Test 2: Zero-Copy SwapChain Present (800x600 FLIP_DISCARD, 120 frames)
static void TestZeroCopySwapChain(D12Ctx &c)
{
    printf("\n=== Test 2: Zero-Copy SwapChain Present (800x600 FLIP_DISCARD) ===\n");
    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"SunxiD12Stage7Wnd";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"Sunxi D3D12 Stage7 Zero-Copy Present",
                                WS_OVERLAPPEDWINDOW | WS_VISIBLE, 80, 80, 800, 600,
                                nullptr, nullptr, wc.hInstance, nullptr);
    Check(hwnd != nullptr, "CreateWindow 800x600");
    if (!hwnd) return;

    DXGI_SWAP_CHAIN_DESC1 scd = {};
    scd.Width = 800; scd.Height = 600;
    scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 2;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<IDXGISwapChain1> sc1;
    ComPtr<IDXGISwapChain3> sc3;
    HRESULT hr = c.fac->CreateSwapChainForHwnd(c.q.Get(), hwnd, &scd, nullptr, nullptr, &sc1);
    if (SUCCEEDED(hr)) hr = sc1.As(&sc3);
    char det[192];
    snprintf(det, sizeof(det), "hr=0x%08lx", hr);
    Check(SUCCEEDED(hr) && sc3 != nullptr, "CreateSwapChainForHwnd(800x600 FLIP_DISCARD)", det);
    if (!sc3) { DestroyWindow(hwnd); return; }

    ComPtr<ID3D12Resource> bb[2];
    for (UINT i = 0; i < 2; ++i) {
        sc3->GetBuffer(i, IID_PPV_ARGS(&bb[i]));
        c.dev->CreateRenderTargetView(bb[i].Get(), nullptr, c.RtvCpu(10 + i));
    }

    LARGE_INTEGER fq, t0, t1;
    QueryPerformanceFrequency(&fq);
    const int kFrames = 120;
    int okFrames = 0;
    QueryPerformanceCounter(&t0);
    for (int f = 0; f < kFrames; ++f) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        UINT bi = sc3->GetCurrentBackBufferIndex();
        c.ResetCl();
        float bg[4] = { 0.05f, 0.1f, 0.2f, 1.0f };
        c.cl->ClearRenderTargetView(c.RtvCpu(10 + bi), bg, 0, nullptr);
        c.BindFs(c.psoSolidBgra.Get(), 800, 600, c.RtvCpu(10 + bi));
        float col[4] = { (float)(f % 60) / 60.0f, 0.6f, 0.9f, 1.0f };
        c.cl->SetGraphicsRoot32BitConstants(0, 4, col, 0);
        c.cl->DrawInstanced(3, 1, 0, 0);
        c.ExecAndWait();
        if (SUCCEEDED(sc3->Present(0, 0))) ++okFrames;
    }
    QueryPerformanceCounter(&t1);
    double ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)fq.QuadPart;
    snprintf(det, sizeof(det), "ok=%d/%d time=%.1f ms (%.1f fps, %.2f ms/frame)",
             okFrames, kFrames, ms, 1000.0 * okFrames / ms, ms / okFrames);
    Check(okFrames == kFrames, "Zero-Copy SwapChain Present x120 (800x600)", det);

    sc3.Reset(); sc1.Reset();
    bb[0].Reset(); bb[1].Reset();
    DestroyWindow(hwnd);
}

// Child process mode for true cross-process OpenSharedHandle verification
static int RunChildD12(const wchar_t *handleName)
{
    D12Ctx c;
    if (!c.Init(true)) { fprintf(stderr, "child D12 init failed\n"); return 10; }
    HANDLE hShared = nullptr;
    HRESULT hr = c.dev->OpenSharedHandleByName(handleName, GENERIC_ALL, &hShared);
    if (FAILED(hr) || !hShared) { fprintf(stderr, "child OpenSharedHandleByName failed hr=0x%08lx\n", hr); return 11; }
    ComPtr<ID3D12Resource> opened;
    hr = c.dev->OpenSharedHandle(hShared, IID_PPV_ARGS(&opened));
    CloseHandle(hShared);
    if (FAILED(hr) || !opened) { fprintf(stderr, "child OpenSharedHandle failed hr=0x%08lx\n", hr); return 12; }

    auto desc = opened->GetDesc();
    auto rt = c.CreateTex2D((UINT)desc.Width, desc.Height, DXGI_FORMAT_R8G8B8A8_UNORM,
                            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    c.dev->CreateRenderTargetView(rt.Get(), nullptr, c.RtvCpu(0));
    c.dev->CreateShaderResourceView(opened.Get(), nullptr, c.SrvCpu(0));

    c.ResetCl();
    c.BindFs(c.psoSample.Get(), (UINT)desc.Width, desc.Height, c.RtvCpu(0));
    float zero[4] = { 0, 0, 0, 0 };
    c.cl->SetGraphicsRoot32BitConstants(0, 4, zero, 0);
    c.cl->SetGraphicsRootDescriptorTable(1, c.SrvGpu(0));
    c.cl->SetGraphicsRootDescriptorTable(2, c.SampGpu(0));
    c.cl->DrawInstanced(3, 1, 0, 0);
    c.ExecAndWait();

    uint8_t px[4] = {};
    c.ReadPixel(rt.Get(), (UINT)desc.Width, desc.Height, DXGI_FORMAT_R8G8B8A8_UNORM, px);
    printf("CHILD_PX=(%u,%u,%u,%u)\n", px[0], px[1], px[2], px[3]);
    fflush(stdout);
    return (Near(px[0], 255) && Near(px[1], 128) && Near(px[2], 64)) ? 0 : 13;
}

// Test 3: OpenHeapAndResource (D3D12->D3D12, Cross-Process D3D12->D3D12, D3D12->D3D11, D3D11->D3D12)
static void TestSharedResources(D12Ctx &c, const wchar_t *selfExe)
{
    printf("\n=== Test 3: OpenHeapAndResource & D3D11<->D3D12 Interop ===\n");
    const UINT W = 256, H = 256;
    char det[192];

    // 3a: D3D12 Device A -> D3D12 Device B via NT Handle
    {
        auto shTex = c.CreateTex2D(W, H, DXGI_FORMAT_B8G8R8A8_UNORM,
                                   D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS,
                                   D3D12_RESOURCE_STATE_COMMON, 1, D3D12_HEAP_FLAG_SHARED);
        HANDLE hNt = nullptr;
        HRESULT hrSh = shTex ? c.dev->CreateSharedHandle(shTex.Get(), nullptr, GENERIC_ALL, nullptr, &hNt) : E_FAIL;
        snprintf(det, sizeof(det), "hr=0x%08lx handle=%p", hrSh, hNt);
        Check(SUCCEEDED(hrSh) && hNt != nullptr, "D3D12 CreateSharedHandle (BGRA 256x256)", det);

        if (SUCCEEDED(hrSh) && hNt) {
            c.dev->CreateRenderTargetView(shTex.Get(), nullptr, c.RtvCpu(15));
            c.ResetCl();
            c.BindFs(c.psoSolidBgra.Get(), W, H, c.RtvCpu(15));
            float colA[4] = { 0.25f, 0.75f, 1.0f, 1.0f };
            c.cl->SetGraphicsRoot32BitConstants(0, 4, colA, 0);
            c.cl->DrawInstanced(3, 1, 0, 0);
            c.ExecAndWait();

            D12Ctx cB;
            bool okB = cB.Init(true);
            ComPtr<ID3D12Resource> openedB;
            HRESULT hrOp = okB ? cB.dev->OpenSharedHandle(hNt, IID_PPV_ARGS(&openedB)) : E_FAIL;
            uint8_t px[4] = {};
            if (SUCCEEDED(hrOp) && openedB) {
                auto rtB = cB.CreateTex2D(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
                cB.dev->CreateRenderTargetView(rtB.Get(), nullptr, cB.RtvCpu(0));
                cB.dev->CreateShaderResourceView(openedB.Get(), nullptr, cB.SrvCpu(0));
                cB.ResetCl();
                cB.BindFs(cB.psoSample.Get(), W, H, cB.RtvCpu(0));
                float zero[4] = { 0, 0, 0, 0 };
                cB.cl->SetGraphicsRoot32BitConstants(0, 4, zero, 0);
                cB.cl->SetGraphicsRootDescriptorTable(1, cB.SrvGpu(0));
                cB.cl->SetGraphicsRootDescriptorTable(2, cB.SampGpu(0));
                cB.cl->DrawInstanced(3, 1, 0, 0);
                cB.ExecAndWait();
                cB.ReadPixel(rtB.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM, px);
            }
            snprintf(det, sizeof(det), "hrOp=0x%08lx px=(%u,%u,%u) expect=(64,191,255)", hrOp, px[0], px[1], px[2]);
            Check(SUCCEEDED(hrOp) && Near(px[0], 64) && Near(px[1], 191) && Near(px[2], 255),
                  "D3D12 DevA -> DevB OpenSharedHandle + SRV sample", det);
            CloseHandle(hNt);
        }
    }

    // 3b: True Cross-Process D3D12 Producer -> Child Process D3D12 Consumer
    {
        wchar_t name[128];
        swprintf(name, 128, L"Local\\SunxiD12Stage7_%lu", GetCurrentProcessId());
        auto shTex = c.CreateTex2D(W, H, DXGI_FORMAT_B8G8R8A8_UNORM,
                                   D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS,
                                   D3D12_RESOURCE_STATE_COMMON, 1, D3D12_HEAP_FLAG_SHARED);
        HANDLE hNt = nullptr;
        HRESULT hrSh = shTex ? c.dev->CreateSharedHandle(shTex.Get(), nullptr, GENERIC_ALL, name, &hNt) : E_FAIL;
        if (SUCCEEDED(hrSh) && hNt) {
            c.dev->CreateRenderTargetView(shTex.Get(), nullptr, c.RtvCpu(16));
            c.ResetCl();
            c.BindFs(c.psoSolidBgra.Get(), W, H, c.RtvCpu(16));
            float colP[4] = { 1.0f, 0.5f, 0.25f, 1.0f };
            c.cl->SetGraphicsRoot32BitConstants(0, 4, colP, 0);
            c.cl->DrawInstanced(3, 1, 0, 0);
            c.ExecAndWait();

            wchar_t cmd[512];
            swprintf(cmd, 512, L"\"%ls\" --child-d12 %ls", selfExe, name);
            STARTUPINFOW si = {}; si.cb = sizeof(si);
            PROCESS_INFORMATION pi = {};
            DWORD exitCode = 999;
            BOOL spawned = CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
            if (spawned) {
                WaitForSingleObject(pi.hProcess, 15000);
                GetExitCodeProcess(pi.hProcess, &exitCode);
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            }
            snprintf(det, sizeof(det), "spawned=%d exitCode=%lu", (int)spawned, exitCode);
            Check(spawned && exitCode == 0, "Cross-Process D3D12 Producer -> Child OpenSharedHandle", det);
            CloseHandle(hNt);
        } else {
            Check(false, "Cross-Process D3D12 Producer -> Child OpenSharedHandle", "CreateSharedHandle failed");
        }
    }

    // 3c & 3d: D3D12 <-> D3D11 Cross-API Interop
    ComPtr<ID3D11Device> d11;
    ComPtr<ID3D11Device1> d11_1;
    ComPtr<ID3D11DeviceContext> d11Ctx;
    D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
    D3D_FEATURE_LEVEL flOut = D3D_FEATURE_LEVEL_10_1;
    HRESULT hr11 = D3D11CreateDevice(c.adp.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                     fls, 2, D3D11_SDK_VERSION, &d11, &flOut, &d11Ctx);
    if (SUCCEEDED(hr11)) hr11 = d11.As(&d11_1);
    if (FAILED(hr11) || !d11_1) {
        snprintf(det, sizeof(det), "hr11=0x%08lx", hr11);
        Check(false, "D3D11 device for D3D11<->D3D12 interop", det);
        return;
    }

    // 3c: D3D12 -> D3D11
    {
        auto sh12 = c.CreateTex2D(W, H, DXGI_FORMAT_B8G8R8A8_UNORM,
                                  D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS,
                                  D3D12_RESOURCE_STATE_COMMON, 1, D3D12_HEAP_FLAG_SHARED);
        HANDLE hNt = nullptr;
        HRESULT hrSh = sh12 ? c.dev->CreateSharedHandle(sh12.Get(), nullptr, GENERIC_ALL, nullptr, &hNt) : E_FAIL;
        uint8_t px[4] = {};
        HRESULT hrOp = E_FAIL;
        if (SUCCEEDED(hrSh) && hNt) {
            c.dev->CreateRenderTargetView(sh12.Get(), nullptr, c.RtvCpu(17));
            c.ResetCl();
            c.BindFs(c.psoSolidBgra.Get(), W, H, c.RtvCpu(17));
            float col12[4] = { 0.2f, 0.8f, 0.4f, 1.0f };
            c.cl->SetGraphicsRoot32BitConstants(0, 4, col12, 0);
            c.cl->DrawInstanced(3, 1, 0, 0);
            c.ExecAndWait();

            ComPtr<ID3D11Texture2D> t11;
            hrOp = d11_1->OpenSharedResource1(hNt, IID_PPV_ARGS(&t11));
            if (SUCCEEDED(hrOp) && t11) {
                D3D11_TEXTURE2D_DESC sd = {};
                sd.Width = W; sd.Height = H; sd.MipLevels = 1; sd.ArraySize = 1;
                sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; sd.SampleDesc.Count = 1;
                sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                ComPtr<ID3D11Texture2D> stg;
                d11->CreateTexture2D(&sd, nullptr, &stg);
                d11Ctx->CopyResource(stg.Get(), t11.Get());
                D3D11_MAPPED_SUBRESOURCE m = {};
                if (SUCCEEDED(d11Ctx->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                    const uint8_t *p = (const uint8_t *)m.pData + (H / 2) * m.RowPitch + (W / 2) * 4;
                    // BGRA -> RGBA
                    px[0] = p[2]; px[1] = p[1]; px[2] = p[0]; px[3] = p[3];
                    d11Ctx->Unmap(stg.Get(), 0);
                }
            }
            CloseHandle(hNt);
        }
        snprintf(det, sizeof(det), "hrOp=0x%08lx rgb=(%u,%u,%u) expect=(51,204,102)", hrOp, px[0], px[1], px[2]);
        Check(SUCCEEDED(hrOp) && Near(px[0], 51) && Near(px[1], 204) && Near(px[2], 102),
              "D3D12 -> D3D11 OpenSharedResource1 Zero-Copy Interop", det);
    }

    // 3d: D3D11 -> D3D12
    {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
        ComPtr<ID3D11Texture2D> t11;
        HRESULT hrC = d11->CreateTexture2D(&td, nullptr, &t11);
        HANDLE hNt = nullptr;
        if (SUCCEEDED(hrC) && t11) {
            ComPtr<ID3D11RenderTargetView> rtv11;
            d11->CreateRenderTargetView(t11.Get(), nullptr, &rtv11);
            float col11[4] = { 0.9f, 0.3f, 0.7f, 1.0f };
            d11Ctx->ClearRenderTargetView(rtv11.Get(), col11);
            d11Ctx->Flush();
            ComPtr<IDXGIResource1> rx;
            if (SUCCEEDED(t11.As(&rx))) {
                rx->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &hNt);
            }
        }
        ComPtr<ID3D12Resource> opened12;
        HRESULT hrOp = hNt ? c.dev->OpenSharedHandle(hNt, IID_PPV_ARGS(&opened12)) : E_FAIL;
        uint8_t px[4] = {};
        if (SUCCEEDED(hrOp) && opened12) {
            auto rt12 = c.CreateTex2D(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
            c.dev->CreateRenderTargetView(rt12.Get(), nullptr, c.RtvCpu(18));
            c.dev->CreateShaderResourceView(opened12.Get(), nullptr, c.SrvCpu(10));
            c.ResetCl();
            c.BindFs(c.psoSample.Get(), W, H, c.RtvCpu(18));
            float zero[4] = { 0, 0, 0, 0 };
            c.cl->SetGraphicsRoot32BitConstants(0, 4, zero, 0);
            c.cl->SetGraphicsRootDescriptorTable(1, c.SrvGpu(10));
            c.cl->SetGraphicsRootDescriptorTable(2, c.SampGpu(0));
            c.cl->DrawInstanced(3, 1, 0, 0);
            c.ExecAndWait();
            c.ReadPixel(rt12.Get(), W, H, DXGI_FORMAT_R8G8B8A8_UNORM, px);
        }
        if (hNt) CloseHandle(hNt);
        snprintf(det, sizeof(det), "hrOp=0x%08lx rgb=(%u,%u,%u) expect=(230,77,179)", hrOp, px[0], px[1], px[2]);
        Check(SUCCEEDED(hrOp) && Near(px[0], 230) && Near(px[1], 77) && Near(px[2], 179),
              "D3D11 -> D3D12 OpenSharedHandle Zero-Copy Interop", det);
    }
}

int wmain(int argc, wchar_t **argv)
{
    if (argc >= 3 && wcscmp(argv[1], L"--child-d12") == 0) {
        return RunChildD12(argv[2]);
    }
    D12Ctx c;
    if (!c.Init(false)) {
        printf("FATAL: D12Ctx::Init failed\n");
        return 1;
    }
    TestGpuResidentPipeline(c);
    TestZeroCopySwapChain(c);
    TestSharedResources(c, argv[0]);
    printf("\n=== SUMMARY: %d PASS, %d FAIL ===\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
