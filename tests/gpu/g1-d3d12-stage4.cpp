// SPDX-License-Identifier: MIT
// g1-d3d12-stage4.cpp - Hardware verification for D3D12 Geometry Shader (GS),
// Hull/Domain Tessellation Shaders (HS+DS), 5-stage VS+HS+DS+GS+PS pipeline,
// 4x MSAA + ResolveSubresource, and 2x MSAA + ResolveSubresourceRegion.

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

static bool Near(int a, int b, int tol = 4)
{
    return std::abs(a - b) <= tol;
}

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
    ComPtr<ID3D12GraphicsCommandList1> cl;
    ComPtr<ID3D12Fence> fence;
    HANDLE ev = nullptr;
    UINT64 fenceVal = 0;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    UINT rtvInc = 0;
    ComPtr<ID3D12RootSignature> emptyRs;
    ComPtr<ID3D12RootSignature> cbvRs;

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
        ComPtr<ID3D12GraphicsCommandList> cl0;
        if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cl0)))) return false;
        cl0->Close();
        if (FAILED(cl0.As(&cl))) return false;
        if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return false;
        ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
        if (!ev) return false;

        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 8;
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap)))) return false;
        rtvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

        // Empty root signature
        {
            D3D12_ROOT_SIGNATURE_DESC rsd = {};
            rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
            ComPtr<ID3DBlob> blob, err;
            if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) return false;
            if (FAILED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&emptyRs)))) return false;
        }
        // Root signature with 1 root CBV at b0
        {
            D3D12_ROOT_PARAMETER rp = {};
            rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            rp.Descriptor.ShaderRegister = 0;
            rp.Descriptor.RegisterSpace = 0;
            rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            D3D12_ROOT_SIGNATURE_DESC rsd = {};
            rsd.NumParameters = 1;
            rsd.pParameters = &rp;
            rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
            ComPtr<ID3DBlob> blob, err;
            if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) return false;
            if (FAILED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&cbvRs)))) return false;
        }
        return true;
    }

    void Flush()
    {
        ++fenceVal;
        q->Signal(fence.Get(), fenceVal);
        if (fence->GetCompletedValue() < fenceVal) {
            fence->SetEventOnCompletion(fenceVal, ev);
            WaitForSingleObject(ev, 10000);
        }
    }

    void ResetCl()
    {
        alloc->Reset();
        cl->Reset(alloc.Get(), nullptr);
    }

    bool SubmitAndWait()
    {
        HRESULT hr = cl->Close();
        if (FAILED(hr)) {
            printf("  [ERR] cl->Close() failed 0x%08lx (devRemoved=0x%08lx)\n", hr, dev->GetDeviceRemovedReason());
            return false;
        }
        ID3D12CommandList *lists[] = { cl.Get() };
        q->ExecuteCommandLists(1, lists);
        Flush();
        return true;
    }

    ComPtr<ID3D12Resource> CreateTex2D(UINT w, UINT h, DXGI_FORMAT fmt, UINT samples, D3D12_RESOURCE_FLAGS flags)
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
        rd.SampleDesc.Count = samples;
        rd.SampleDesc.Quality = 0;
        rd.Flags = flags;
        ComPtr<ID3D12Resource> res;
        HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                  D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&res));
        if (FAILED(hr)) {
            printf("  CreateTex2D(%ux%u %ux) failed 0x%08lx\n", w, h, samples, hr);
            return nullptr;
        }
        return res;
    }

    ComPtr<ID3D12Resource> CreateBuf(UINT64 bytes, D3D12_HEAP_TYPE heapType, const void *initData = nullptr)
    {
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = heapType;
        D3D12_RESOURCE_DESC rd = {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = bytes;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_RESOURCE_STATES st = (heapType == D3D12_HEAP_TYPE_UPLOAD) ? D3D12_RESOURCE_STATE_GENERIC_READ
                                 : (heapType == D3D12_HEAP_TYPE_READBACK) ? D3D12_RESOURCE_STATE_COPY_DEST
                                 : D3D12_RESOURCE_STATE_COMMON;
        ComPtr<ID3D12Resource> res;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&res))))
            return nullptr;
        if (initData && heapType == D3D12_HEAP_TYPE_UPLOAD) {
            void *p = nullptr;
            if (SUCCEEDED(res->Map(0, nullptr, &p))) {
                memcpy(p, initData, (size_t)bytes);
                res->Unmap(0, nullptr);
            }
        }
        return res;
    }

    bool ReadbackTex2D(ID3D12Resource *tex, UINT w, UINT h, std::vector<uint8_t> &outRgba)
    {
        const UINT pitch = (w * 4u + 255u) & ~255u;
        auto rb = CreateBuf((UINT64)pitch * h, D3D12_HEAP_TYPE_READBACK);
        if (!rb) { printf("  [ERR] Readback CreateBuf failed (devRemoved=0x%08lx)\n", dev->GetDeviceRemovedReason()); return false; }
        ResetCl();
        D3D12_TEXTURE_COPY_LOCATION src = {}, dst = {};
        src.pResource = tex;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        dst.pResource = rb.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = 0;
        dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        dst.PlacedFootprint.Footprint.Width = w;
        dst.PlacedFootprint.Footprint.Height = h;
        dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch = pitch;
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        if (!SubmitAndWait()) return false;

        outRgba.resize((size_t)w * h * 4u);
        void *p = nullptr;
        HRESULT hr = rb->Map(0, nullptr, &p);
        if (FAILED(hr)) { printf("  [ERR] Readback Map failed 0x%08lx\n", hr); return false; }
        for (UINT y = 0; y < h; ++y) {
            memcpy(&outRgba[(size_t)y * w * 4u], (const uint8_t *)p + (size_t)y * pitch, (size_t)w * 4u);
        }
        rb->Unmap(0, nullptr);
        return true;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE RtvHandle(UINT idx)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE h = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += (SIZE_T)idx * rtvInc;
        return h;
    }
};

static D3D12_GRAPHICS_PIPELINE_STATE_DESC MakeBasePso(ID3D12RootSignature *rs, UINT samples = 1)
{
    D3D12_GRAPHICS_PIPELINE_STATE_DESC p = {};
    p.pRootSignature = rs;
    p.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    p.SampleMask = UINT_MAX;
    p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    p.RasterizerState.DepthClipEnable = TRUE;
    p.RasterizerState.MultisampleEnable = (samples > 1) ? TRUE : FALSE;
    p.NumRenderTargets = 1;
    p.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    p.SampleDesc.Count = samples;
    return p;
}

static void RunTest1_GeometryShader(D12Ctx &c)
{
    printf("\n[Test 1] D3D12 Geometry Shader (point -> fullscreen quad + GS CBV)\n");
    const char *hlsl = R"(
cbuffer Params : register(b0) { float4 uColor; };
struct VSOut { float4 pos : POSITION; };
struct GSOut { float4 pos : SV_POSITION; float4 col : COLOR0; };

VSOut VSMain(uint vid : SV_VertexID) {
    VSOut o;
    o.pos = float4(0.0, 0.0, 0.0, 1.0);
    return o;
}

[maxvertexcount(4)]
void GSMain(point VSOut inp[1], inout TriangleStream<GSOut> stream) {
    float2 pts[4] = { float2(-1, 1), float2(1, 1), float2(-1, -1), float2(1, -1) };
    for (int i = 0; i < 4; ++i) {
        GSOut o;
        o.pos = float4(pts[i], 0.0, 1.0);
        o.col = uColor;
        stream.Append(o);
    }
    stream.RestartStrip();
}

float4 PSMain(GSOut inp) : SV_TARGET { return inp.col; }
)";
    auto vs = CompileHlsl(hlsl, "VSMain", "vs_5_0");
    auto gs = CompileHlsl(hlsl, "GSMain", "gs_5_0");
    auto ps = CompileHlsl(hlsl, "PSMain", "ps_5_0");
    if (!vs || !gs || !ps) { Check(false, "GS compile"); return; }

    auto pd = MakeBasePso(c.cbvRs.Get(), 1);
    pd.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
    pd.GS = { gs->GetBufferPointer(), gs->GetBufferSize() };
    pd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
    ComPtr<ID3D12PipelineState> pso;
    HRESULT hr = c.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
    Check(SUCCEEDED(hr), "CreateGraphicsPipelineState(VS+GS+PS)");
    if (FAILED(hr)) return;

    const UINT W = 64, H = 64;
    auto rt = c.CreateTex2D(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    float colData[64] = { 0.25f, 0.75f, 0.50f, 1.0f };
    auto cbv = c.CreateBuf(256, D3D12_HEAP_TYPE_UPLOAD, colData);
    auto rtv = c.RtvHandle(0);
    c.dev->CreateRenderTargetView(rt.Get(), nullptr, rtv);

    c.ResetCl();
    float clearCol[4] = { 0, 0, 0, 1 };
    c.cl->ClearRenderTargetView(rtv, clearCol, 0, nullptr);
    c.cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp = { 0, 0, (float)W, (float)H, 0.0f, 1.0f };
    D3D12_RECT sc = { 0, 0, (LONG)W, (LONG)H };
    c.cl->RSSetViewports(1, &vp);
    c.cl->RSSetScissorRects(1, &sc);
    c.cl->SetGraphicsRootSignature(c.cbvRs.Get());
    c.cl->SetPipelineState(pso.Get());
    c.cl->SetGraphicsRootConstantBufferView(0, cbv->GetGPUVirtualAddress());
    c.cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
    c.cl->DrawInstanced(1, 1, 0, 0);
    c.SubmitAndWait();

    std::vector<uint8_t> px;
    if (!c.ReadbackTex2D(rt.Get(), W, H, px)) { Check(false, "GS readback"); return; }
    auto at = [&](UINT x, UINT y) { return &px[(y * W + x) * 4u]; };
    const uint8_t *p0 = at(4, 4), *pc = at(32, 32), *p1 = at(60, 60);
    char buf[160];
    snprintf(buf, sizeof buf, "tl=(%u,%u,%u,%u) mid=(%u,%u,%u,%u) br=(%u,%u,%u,%u)",
             p0[0], p0[1], p0[2], p0[3], pc[0], pc[1], pc[2], pc[3], p1[0], p1[1], p1[2], p1[3]);
    bool ok = Near(p0[0], 64) && Near(p0[1], 191) && Near(p0[2], 128) &&
              Near(pc[0], 64) && Near(pc[1], 191) && Near(pc[2], 128) &&
              Near(p1[0], 64) && Near(p1[1], 191) && Near(p1[2], 128);
    Check(ok, "GS point->quad output", buf);
}

static void RunTest2_Tessellation(D12Ctx &c)
{
    printf("\n[Test 2] D3D12 Tessellation (HS+DS quad patch + patch constants)\n");
    const char *hlsl = R"(
struct VSOut { float2 pos : POSITION; };
struct HSOut { float2 pos : POSITION; };
struct HSConst {
    float edges[4] : SV_TessFactor;
    float inside[2] : SV_InsideTessFactor;
    float4 patchCol : PATCHCOL;
};
struct DSOut { float4 pos : SV_POSITION; float4 col : COLOR0; };

VSOut VSMain(uint vid : SV_VertexID) {
    float2 pts[4] = { float2(-1, 1), float2(1, 1), float2(-1, -1), float2(1, -1) };
    VSOut o;
    o.pos = pts[vid & 3];
    return o;
}

HSConst HSPatchConst(InputPatch<VSOut, 4> p, uint pid : SV_PrimitiveID) {
    HSConst o;
    o.edges[0] = 4.0; o.edges[1] = 4.0; o.edges[2] = 4.0; o.edges[3] = 4.0;
    o.inside[0] = 4.0; o.inside[1] = 4.0;
    o.patchCol = float4(0.1, 0.2, 0.3, 1.0);
    return o;
}

[domain("quad")]
[partitioning("integer")]
[outputtopology("triangle_cw")]
[outputcontrolpoints(4)]
[patchconstantfunc("HSPatchConst")]
HSOut HSMain(InputPatch<VSOut, 4> p, uint cpId : SV_OutputControlPointID) {
    HSOut o;
    o.pos = p[cpId].pos;
    return o;
}

[domain("quad")]
DSOut DSMain(HSConst pc, float2 uv : SV_DomainLocation, const OutputPatch<HSOut, 4> patch) {
    float2 top = lerp(patch[0].pos, patch[1].pos, uv.x);
    float2 bot = lerp(patch[2].pos, patch[3].pos, uv.x);
    float2 pos = lerp(top, bot, uv.y);
    DSOut o;
    o.pos = float4(pos, 0.0, 1.0);
    o.col = float4(uv.x, uv.y, pc.patchCol.z * 2.0, 1.0);
    return o;
}

float4 PSMain(DSOut inp) : SV_TARGET { return inp.col; }
)";
    auto vs = CompileHlsl(hlsl, "VSMain", "vs_5_0");
    auto hs = CompileHlsl(hlsl, "HSMain", "hs_5_0");
    auto ds = CompileHlsl(hlsl, "DSMain", "ds_5_0");
    auto ps = CompileHlsl(hlsl, "PSMain", "ps_5_0");
    if (!vs || !hs || !ds || !ps) { Check(false, "Tess compile"); return; }

    auto pd = MakeBasePso(c.emptyRs.Get(), 1);
    pd.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
    pd.HS = { hs->GetBufferPointer(), hs->GetBufferSize() };
    pd.DS = { ds->GetBufferPointer(), ds->GetBufferSize() };
    pd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    ComPtr<ID3D12PipelineState> pso;
    HRESULT hr = c.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
    Check(SUCCEEDED(hr), "CreateGraphicsPipelineState(VS+HS+DS+PS)");
    if (FAILED(hr)) return;

    const UINT W = 64, H = 64;
    auto rt = c.CreateTex2D(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    auto rtv = c.RtvHandle(1);
    c.dev->CreateRenderTargetView(rt.Get(), nullptr, rtv);

    c.ResetCl();
    float clearCol[4] = { 0, 0, 0, 1 };
    c.cl->ClearRenderTargetView(rtv, clearCol, 0, nullptr);
    c.cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp = { 0, 0, (float)W, (float)H, 0.0f, 1.0f };
    D3D12_RECT sc = { 0, 0, (LONG)W, (LONG)H };
    c.cl->RSSetViewports(1, &vp);
    c.cl->RSSetScissorRects(1, &sc);
    c.cl->SetGraphicsRootSignature(c.emptyRs.Get());
    c.cl->SetPipelineState(pso.Get());
    c.cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST);
    c.cl->DrawInstanced(4, 1, 0, 0);
    c.SubmitAndWait();

    std::vector<uint8_t> px;
    if (!c.ReadbackTex2D(rt.Get(), W, H, px)) { Check(false, "Tess readback"); return; }
    auto at = [&](UINT x, UINT y) { return &px[(y * W + x) * 4u]; };
    const uint8_t *tl = at(2, 2), *tr = at(61, 2), *bl = at(2, 61), *mid = at(32, 32);
    char buf[180];
    snprintf(buf, sizeof buf, "tl=(%u,%u,%u) tr=(%u,%u,%u) bl=(%u,%u,%u) mid=(%u,%u,%u)",
             tl[0], tl[1], tl[2], tr[0], tr[1], tr[2], bl[0], bl[1], bl[2], mid[0], mid[1], mid[2]);
    bool ok = Near(tl[0], 10, 16) && Near(tl[1], 10, 16) && Near(tl[2], 153, 8) &&
              Near(tr[0], 245, 16) && Near(tr[1], 10, 16) && Near(tr[2], 153, 8) &&
              Near(bl[0], 10, 16) && Near(bl[1], 245, 16) && Near(bl[2], 153, 8) &&
              Near(mid[0], 128, 12) && Near(mid[1], 128, 12) && Near(mid[2], 153, 8);
    Check(ok, "Tessellation UV gradient + patch constant", buf);
}

static void RunTest3_FiveStagePipeline(D12Ctx &c)
{
    printf("\n[Test 3] D3D12 5-Stage Graphics Pipeline (VS + HS + DS + GS + PS)\n");
    const char *hlsl = R"(
struct VSOut { float2 pos : POSITION; };
struct HSOut { float2 pos : POSITION; };
struct HSConst { float edges[4] : SV_TessFactor; float inside[2] : SV_InsideTessFactor; };
struct DSOut { float4 pos : SV_POSITION; float4 col : COLOR0; };
struct GSOut { float4 pos : SV_POSITION; float4 col : COLOR0; };

VSOut VSMain(uint vid : SV_VertexID) {
    float2 pts[4] = { float2(-1, 1), float2(1, 1), float2(-1, -1), float2(1, -1) };
    VSOut o; o.pos = pts[vid & 3]; return o;
}
HSConst HSPatchConst(InputPatch<VSOut, 4> p) {
    HSConst o;
    o.edges[0] = 2.0; o.edges[1] = 2.0; o.edges[2] = 2.0; o.edges[3] = 2.0;
    o.inside[0] = 2.0; o.inside[1] = 2.0;
    return o;
}
[domain("quad")][partitioning("integer")][outputtopology("triangle_cw")]
[outputcontrolpoints(4)][patchconstantfunc("HSPatchConst")]
HSOut HSMain(InputPatch<VSOut, 4> p, uint cpId : SV_OutputControlPointID) {
    HSOut o; o.pos = p[cpId].pos; return o;
}
[domain("quad")]
DSOut DSMain(HSConst pc, float2 uv : SV_DomainLocation, const OutputPatch<HSOut, 4> patch) {
    float2 top = lerp(patch[0].pos, patch[1].pos, uv.x);
    float2 bot = lerp(patch[2].pos, patch[3].pos, uv.x);
    DSOut o;
    o.pos = float4(lerp(top, bot, uv.y), 0.0, 1.0);
    o.col = float4(uv.x, uv.y, 0.0, 1.0);
    return o;
}
[maxvertexcount(3)]
void GSMain(triangle DSOut inp[3], inout TriangleStream<GSOut> stream) {
    for (int i = 0; i < 3; ++i) {
        GSOut o;
        o.pos = inp[i].pos;
        // Swap R and G and set B = 0.9 to prove GS ran after DS!
        o.col = float4(inp[i].col.y, inp[i].col.x, 0.9, 1.0);
        stream.Append(o);
    }
    stream.RestartStrip();
}
float4 PSMain(GSOut inp) : SV_TARGET { return inp.col; }
)";
    auto vs = CompileHlsl(hlsl, "VSMain", "vs_5_0");
    auto hs = CompileHlsl(hlsl, "HSMain", "hs_5_0");
    auto ds = CompileHlsl(hlsl, "DSMain", "ds_5_0");
    auto gs = CompileHlsl(hlsl, "GSMain", "gs_5_0");
    auto ps = CompileHlsl(hlsl, "PSMain", "ps_5_0");
    if (!vs || !hs || !ds || !gs || !ps) { Check(false, "5-stage compile"); return; }

    auto pd = MakeBasePso(c.emptyRs.Get(), 1);
    pd.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
    pd.HS = { hs->GetBufferPointer(), hs->GetBufferSize() };
    pd.DS = { ds->GetBufferPointer(), ds->GetBufferSize() };
    pd.GS = { gs->GetBufferPointer(), gs->GetBufferSize() };
    pd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    ComPtr<ID3D12PipelineState> pso;
    HRESULT hr = c.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
    Check(SUCCEEDED(hr), "CreateGraphicsPipelineState(VS+HS+DS+GS+PS)");
    if (FAILED(hr)) return;

    const UINT W = 64, H = 64;
    auto rt = c.CreateTex2D(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    auto rtv = c.RtvHandle(2);
    c.dev->CreateRenderTargetView(rt.Get(), nullptr, rtv);

    c.ResetCl();
    float clearCol[4] = { 0, 0, 0, 1 };
    c.cl->ClearRenderTargetView(rtv, clearCol, 0, nullptr);
    c.cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp = { 0, 0, (float)W, (float)H, 0.0f, 1.0f };
    D3D12_RECT sc = { 0, 0, (LONG)W, (LONG)H };
    c.cl->RSSetViewports(1, &vp);
    c.cl->RSSetScissorRects(1, &sc);
    c.cl->SetGraphicsRootSignature(c.emptyRs.Get());
    c.cl->SetPipelineState(pso.Get());
    c.cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST);
    c.cl->DrawInstanced(4, 1, 0, 0);
    c.SubmitAndWait();

    std::vector<uint8_t> px;
    if (!c.ReadbackTex2D(rt.Get(), W, H, px)) { Check(false, "5-stage readback"); return; }
    // At (16, 48): uv=(0.25, 0.75) -> GS swaps R/G -> (0.75, 0.25, 0.9) = (191, 64, 230)
    const uint8_t *p = &px[(48 * W + 16) * 4u];
    char buf[96];
    snprintf(buf, sizeof buf, "px(16,48)=(%u,%u,%u,%u) expect~(191,64,230,255)", p[0], p[1], p[2], p[3]);
    Check(Near(p[0], 191, 14) && Near(p[1], 64, 14) && Near(p[2], 230, 8), "5-stage HS+DS+GS output", buf);
}

static void RunTest4_Msaa4xResolve(D12Ctx &c)
{
    printf("\n[Test 4] D3D12 4x MSAA Caps + RenderTarget + ResolveSubresource\n");
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = {};
    fs.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    HRESULT hrFs = c.dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof fs);
    const bool hasMsaaFlags = SUCCEEDED(hrFs) &&
        (fs.Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RENDERTARGET) &&
        (fs.Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE);
    char fbuf[96];
    snprintf(fbuf, sizeof fbuf, "Support1=0x%08x", (unsigned)fs.Support1);
    Check(hasMsaaFlags, "CheckFeatureSupport(FORMAT_SUPPORT MSAA)", fbuf);

    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS q2 = { DXGI_FORMAT_R8G8B8A8_UNORM, 2, D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE, 0 };
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS q4 = { DXGI_FORMAT_R8G8B8A8_UNORM, 4, D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE, 0 };
    c.dev->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &q2, sizeof q2);
    c.dev->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &q4, sizeof q4);
    char qbuf[64];
    snprintf(qbuf, sizeof qbuf, "2x=%u 4x=%u", q2.NumQualityLevels, q4.NumQualityLevels);
    Check(q2.NumQualityLevels >= 1 && q4.NumQualityLevels >= 1, "CheckFeatureSupport(MULTISAMPLE_QUALITY_LEVELS)", qbuf);

    const char *hlsl = R"(
float4 VSMain(uint vid : SV_VertexID) : SV_POSITION {
    // Diagonal triangle covering top-left half: x + y < W (with slight tilt for varied subpixel coverage)
    float2 pts[3] = { float2(-1.0, 1.0), float2(1.0, 1.0), float2(-1.0, -0.95) };
    return float4(pts[vid], 0.0, 1.0);
}
float4 PSMain() : SV_TARGET { return float4(1.0, 1.0, 1.0, 1.0); }
)";
    auto vs = CompileHlsl(hlsl, "VSMain", "vs_5_0");
    auto ps = CompileHlsl(hlsl, "PSMain", "ps_5_0");
    auto pd = MakeBasePso(c.emptyRs.Get(), 4);
    pd.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
    pd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    ComPtr<ID3D12PipelineState> pso;
    HRESULT hr = c.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
    Check(SUCCEEDED(hr), "CreateGraphicsPipelineState(4x MSAA)");
    if (FAILED(hr)) return;

    const UINT W = 64, H = 64;
    auto msaaRt = c.CreateTex2D(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 4, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    auto resolveDst = c.CreateTex2D(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    if (!msaaRt || !resolveDst) { Check(false, "Create 4x MSAA + resolve textures"); return; }

    D3D12_RENDER_TARGET_VIEW_DESC rtvd = {};
    rtvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rtvd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
    auto rtv = c.RtvHandle(3);
    c.dev->CreateRenderTargetView(msaaRt.Get(), &rtvd, rtv);

    c.ResetCl();
    float black[4] = { 0, 0, 0, 1 };
    c.cl->ClearRenderTargetView(rtv, black, 0, nullptr);
    c.cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp = { 0, 0, (float)W, (float)H, 0.0f, 1.0f };
    D3D12_RECT sc = { 0, 0, (LONG)W, (LONG)H };
    c.cl->RSSetViewports(1, &vp);
    c.cl->RSSetScissorRects(1, &sc);
    c.cl->SetGraphicsRootSignature(c.emptyRs.Get());
    c.cl->SetPipelineState(pso.Get());
    c.cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c.cl->DrawInstanced(3, 1, 0, 0);
    c.cl->ResolveSubresource(resolveDst.Get(), 0, msaaRt.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    c.SubmitAndWait();

    std::vector<uint8_t> px;
    if (!c.ReadbackTex2D(resolveDst.Get(), W, H, px)) { Check(false, "4x MSAA readback"); return; }
    const uint8_t *inPx = &px[(8 * W + 8) * 4u];
    const uint8_t *outPx = &px[(56 * W + 56) * 4u];
    int aaCount = 0, sampleVal = -1;
    for (UINT y = 0; y < H; ++y) {
        for (UINT x = 0; x < W; ++x) {
            int r = px[(y * W + x) * 4u];
            if (r > 15 && r < 240) {
                ++aaCount;
                if (sampleVal < 0) sampleVal = r;
            }
        }
    }
    char buf[140];
    snprintf(buf, sizeof buf, "in=(%u,%u,%u) out=(%u,%u,%u) aaEdgePixels=%d (firstGray=%d)",
             inPx[0], inPx[1], inPx[2], outPx[0], outPx[1], outPx[2], aaCount, sampleVal);
    bool ok = (inPx[0] == 255 && inPx[1] == 255 && inPx[2] == 255) &&
              (outPx[0] == 0 && outPx[1] == 0 && outPx[2] == 0) &&
              (aaCount >= 20);
    Check(ok, "4x MSAA ResolveSubresource antialiasing", buf);
}

static void RunTest5_Msaa2xResolve(D12Ctx &c)
{
    printf("\n[Test 5] D3D12 2x MSAA RenderTarget + ResolveSubresource (antialiasing)\n");
    const char *hlsl = R"(
float4 VSMain(uint vid : SV_VertexID) : SV_POSITION {
    float2 pts[3] = { float2(-1.0, 1.0), float2(1.0, 1.0), float2(-1.0, -0.95) };
    return float4(pts[vid], 0.0, 1.0);
}
float4 PSMain() : SV_TARGET { return float4(0.0, 1.0, 0.0, 1.0); }
)";
    auto vs = CompileHlsl(hlsl, "VSMain", "vs_5_0");
    auto ps = CompileHlsl(hlsl, "PSMain", "ps_5_0");
    auto pd = MakeBasePso(c.emptyRs.Get(), 2);
    pd.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
    pd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    ComPtr<ID3D12PipelineState> pso;
    HRESULT hr = c.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
    Check(SUCCEEDED(hr), "CreateGraphicsPipelineState(2x MSAA)");
    if (FAILED(hr)) return;

    const UINT W = 64, H = 64;
    auto msaa2x = c.CreateTex2D(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 2, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    auto dst = c.CreateTex2D(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    if (!msaa2x || !dst) { Check(false, "Create 2x MSAA + dst"); return; }

    D3D12_RENDER_TARGET_VIEW_DESC rtvd = {};
    rtvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rtvd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
    auto msRtv = c.RtvHandle(4);
    c.dev->CreateRenderTargetView(msaa2x.Get(), &rtvd, msRtv);

    c.ResetCl();
    float black[4] = { 0, 0, 0, 1 };
    c.cl->ClearRenderTargetView(msRtv, black, 0, nullptr);
    c.cl->OMSetRenderTargets(1, &msRtv, FALSE, nullptr);
    D3D12_VIEWPORT vp = { 0, 0, (float)W, (float)H, 0.0f, 1.0f };
    D3D12_RECT sc = { 0, 0, (LONG)W, (LONG)H };
    c.cl->RSSetViewports(1, &vp);
    c.cl->RSSetScissorRects(1, &sc);
    c.cl->SetGraphicsRootSignature(c.emptyRs.Get());
    c.cl->SetPipelineState(pso.Get());
    c.cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c.cl->DrawInstanced(3, 1, 0, 0);
    c.cl->ResolveSubresource(dst.Get(), 0, msaa2x.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    if (!c.SubmitAndWait()) { Check(false, "2x MSAA submit"); return; }

    std::vector<uint8_t> px;
    if (!c.ReadbackTex2D(dst.Get(), W, H, px)) { Check(false, "2x MSAA readback"); return; }
    const uint8_t *inPx = &px[(8 * W + 8) * 4u];
    const uint8_t *outPx = &px[(56 * W + 56) * 4u];
    int aaCount = 0, firstGray = -1;
    for (UINT y = 0; y < H; ++y) {
        for (UINT x = 0; x < W; ++x) {
            int g = px[(y * W + x) * 4u + 1];
            if (g > 15 && g < 240) {
                ++aaCount;
                if (firstGray < 0) firstGray = g;
            }
        }
    }
    char buf[140];
    snprintf(buf, sizeof buf, "in=(%u,%u,%u) out=(%u,%u,%u) aaEdgePixels=%d (firstGray=%d)",
             inPx[0], inPx[1], inPx[2], outPx[0], outPx[1], outPx[2], aaCount, firstGray);
    bool ok = (inPx[0] == 0 && inPx[1] == 255 && inPx[2] == 0) &&
              (outPx[0] == 0 && outPx[1] == 0 && outPx[2] == 0) &&
              (aaCount >= 20);
    Check(ok, "2x MSAA ResolveSubresource antialiasing", buf);
}

int main()
{
    printf("=== g1-d3d12-stage4: D3D12 GS + Tessellation (HS+DS) + MSAA 2x/4x Resolve ===\n");
    D12Ctx c;
    if (!c.Init()) {
        printf("FATAL: D3D12 init failed\n");
        return 1;
    }
    RunTest1_GeometryShader(c);
    RunTest2_Tessellation(c);
    RunTest3_FiveStagePipeline(c);
    RunTest4_Msaa4xResolve(c);
    RunTest5_Msaa2xResolve(c);
    printf("\nSUMMARY: %d PASS, %d FAIL\n", gPass, gFail);
    return gFail ? 1 : 0;
}
