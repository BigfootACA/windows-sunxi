/* SPDX-License-Identifier: GPL-2.0-or-later */
// D3D12 Stage 3 hardware verification for sunxi_gpu (PowerVR BXM-4-64 MC1):
//   1. D3D_FEATURE_LEVEL_11_1 device creation + D3D12_OPTIONS (LogicOp, CopyTimestamp, WriteBufferImmediate)
//   2. GPU-driven ExecuteIndirect(Dispatch) with Compute-written ArgBuffer + CountBuffer
//   3. ExecuteIndirect(RootConstant + Draw) multi-draw (left red, right green)
//   4. Timestamp QueryHeap + ResolveQueryData (monotonic t1 >= t0 > 0)
//   5. PipelineStatistics + BinaryOcclusion QueryHeap + ResolveQueryData
//   6. WriteBufferImmediate + Dynamic SetPredication (EQUAL_ZERO skip vs execute)
//   7. Command Bundle (D3D12_COMMAND_LIST_TYPE_BUNDLE) + ExecuteBundle
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <vector>

static int g_pass = 0, g_fail = 0;
static void report(bool ok, const char *name, const char *detail) {
    printf("[%s] %-46s %s\n", ok ? "PASS" : "FAIL", name, detail ? detail : "");
    fflush(stdout);
    if (ok) ++g_pass; else ++g_fail;
}

static ID3DBlob *compileHlsl(const char *src, const char *entry, const char *target) {
    ID3DBlob *bc = nullptr, *err = nullptr;
    HRESULT hr = D3DCompile(src, strlen(src), nullptr, nullptr, nullptr, entry, target, 0, 0, &bc, &err);
    if (FAILED(hr)) {
        printf("  HLSL %s/%s failed 0x%08lx: %s\n", entry, target, (unsigned long)hr,
               err ? (const char *)err->GetBufferPointer() : "");
        if (err) err->Release();
        return nullptr;
    }
    if (err) err->Release();
    return bc;
}

static ID3D12Resource *createBuf(ID3D12Device *dev, UINT64 sz, D3D12_HEAP_TYPE ht,
                                 D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES st) {
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = ht;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = sz; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; rd.Flags = flags;
    ID3D12Resource *r = nullptr;
    dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, __uuidof(ID3D12Resource), (void **)&r);
    return r;
}

static ID3D12Resource *createTex2D(ID3D12Device *dev, UINT w, UINT h, DXGI_FORMAT fmt,
                                   D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES st) {
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = fmt; rd.SampleDesc.Count = 1; rd.Flags = flags;
    ID3D12Resource *r = nullptr;
    dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, __uuidof(ID3D12Resource), (void **)&r);
    return r;
}

static void barrier(ID3D12GraphicsCommandList *cl, ID3D12Resource *r,
                    D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    if (a == b) return;
    D3D12_RESOURCE_BARRIER bar = {};
    bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bar.Transition.pResource = r;
    bar.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    bar.Transition.StateBefore = a;
    bar.Transition.StateAfter = b;
    cl->ResourceBarrier(1, &bar);
}

struct Ctx {
    ID3D12Device *dev = nullptr;
    ID3D12CommandQueue *q = nullptr;
    ID3D12CommandAllocator *ca = nullptr;
    ID3D12GraphicsCommandList2 *cl = nullptr;
    ID3D12Fence *fence = nullptr;
    HANDLE ev = nullptr;
    UINT64 fv = 0;

    void submitAndWait() {
        cl->Close();
        ID3D12CommandList *lists[] = { cl };
        q->ExecuteCommandLists(1, lists);
        q->Signal(fence, ++fv);
        if (fence->GetCompletedValue() < fv) {
            fence->SetEventOnCompletion(fv, ev);
            WaitForSingleObject(ev, 10000);
        }
        ca->Reset();
        cl->Reset(ca, nullptr);
    }
};

static void readTexPixels(Ctx &ctx, ID3D12Resource *tex, UINT w, UINT h, std::vector<UINT32> &out) {
    UINT pitch = (w * 4 + 255) & ~255u;
    ID3D12Resource *rb = createBuf(ctx.dev, (UINT64)pitch * h, D3D12_HEAP_TYPE_READBACK,
                                   D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    barrier(ctx.cl, tex, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION src = {}, dst = {};
    src.pResource = tex; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.pResource = rb; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    dst.PlacedFootprint.Footprint.Width = w; dst.PlacedFootprint.Footprint.Height = h;
    dst.PlacedFootprint.Footprint.Depth = 1; dst.PlacedFootprint.Footprint.RowPitch = pitch;
    ctx.cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    barrier(ctx.cl, tex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ctx.submitAndWait();
    out.resize((size_t)w * h);
    BYTE *p = nullptr;
    rb->Map(0, nullptr, (void **)&p);
    for (UINT y = 0; y < h; ++y) memcpy(&out[(size_t)y * w], p + (size_t)y * pitch, w * 4);
    rb->Unmap(0, nullptr);
    rb->Release();
}

int main(int argc, char **argv) {
    bool wantWarp = (argc > 1 && strcmp(argv[1], "warp") == 0);
    IDXGIFactory4 *fac = nullptr;
    CreateDXGIFactory1(__uuidof(IDXGIFactory4), (void **)&fac);
    IDXGIAdapter1 *adp = nullptr;
    if (wantWarp) {
        fac->EnumWarpAdapter(__uuidof(IDXGIAdapter1), (void **)&adp);
    } else {
        for (UINT i = 0; fac->EnumAdapters1(i, &adp) != DXGI_ERROR_NOT_FOUND; ++i) {
            DXGI_ADAPTER_DESC1 d = {}; adp->GetDesc1(&d);
            if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) break;
            adp->Release(); adp = nullptr;
        }
    }
    if (!adp) { printf("No adapter\n"); return 1; }
    DXGI_ADAPTER_DESC1 ad = {}; adp->GetDesc1(&ad);
    printf("Adapter: %ls\n", ad.Description);

    Ctx ctx;
    HRESULT hr = D3D12CreateDevice(adp, D3D_FEATURE_LEVEL_11_1, __uuidof(ID3D12Device), (void **)&ctx.dev);
    char msg[200];
    snprintf(msg, sizeof(msg), "hr=0x%08lx", (unsigned long)hr);
    report(SUCCEEDED(hr) && ctx.dev, "D3D12CreateDevice(D3D_FEATURE_LEVEL_11_1)", msg);
    if (FAILED(hr) || !ctx.dev) return 1;

    // 1. Check D3D12_OPTIONS & D3D12_OPTIONS3
    {
        D3D12_FEATURE_DATA_D3D12_OPTIONS o = {};
        D3D12_FEATURE_DATA_D3D12_OPTIONS3 o3 = {};
        ctx.dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o));
        ctx.dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &o3, sizeof(o3));
        snprintf(msg, sizeof(msg), "bindTier=%d logicOp=%d copyTS=%d writeImm=0x%x",
                 (int)o.ResourceBindingTier, (int)o.OutputMergerLogicOp,
                 (int)o3.CopyQueueTimestampQueriesSupported, (unsigned)o3.WriteBufferImmediateSupportFlags);
        report(o.OutputMergerLogicOp && o3.CopyQueueTimestampQueriesSupported &&
               (o3.WriteBufferImmediateSupportFlags & D3D12_COMMAND_LIST_SUPPORT_FLAG_DIRECT),
               "D3D12 FL11_1 Options (LogicOp/CopyTS/WriteImm)", msg);
    }

    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ctx.dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void **)&ctx.q);
    ctx.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&ctx.ca);
    ctx.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ctx.ca, nullptr,
                               __uuidof(ID3D12GraphicsCommandList2), (void **)&ctx.cl);
    ctx.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&ctx.fence);
    ctx.ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);

    // 2. GPU-driven ExecuteIndirect(Dispatch) with GPU-written ArgBuffer + CountBuffer
    {
        const char *csPrep = R"(
            RWByteAddressBuffer argsBuf : register(u0);
            RWByteAddressBuffer cntBuf  : register(u1);
            [numthreads(1,1,1)] void main() {
                argsBuf.Store3(0, uint3(4, 1, 1));
                cntBuf.Store(0, 1);
            }
        )";
        const char *csFill = R"(
            RWStructuredBuffer<uint> outBuf : register(u0);
            [numthreads(64,1,1)] void main(uint3 tid : SV_DispatchThreadID) {
                outBuf[tid.x] = tid.x * 7u + 13u;
            }
        )";
        ID3DBlob *bPrep = compileHlsl(csPrep, "main", "cs_5_1");
        ID3DBlob *bFill = compileHlsl(csFill, "main", "cs_5_1");

        D3D12_ROOT_PARAMETER rpPrep[2] = {};
        rpPrep[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; rpPrep[0].Descriptor.ShaderRegister = 0;
        rpPrep[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; rpPrep[1].Descriptor.ShaderRegister = 1;
        D3D12_ROOT_SIGNATURE_DESC rsdPrep = { 2, rpPrep, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
        ID3DBlob *sPrep = nullptr;
        D3D12SerializeRootSignature(&rsdPrep, D3D_ROOT_SIGNATURE_VERSION_1, &sPrep, nullptr);
        ID3D12RootSignature *rsPrep = nullptr;
        ctx.dev->CreateRootSignature(0, sPrep->GetBufferPointer(), sPrep->GetBufferSize(),
                                     __uuidof(ID3D12RootSignature), (void **)&rsPrep);
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
        pd.pRootSignature = rsPrep;
        pd.CS = { bPrep->GetBufferPointer(), bPrep->GetBufferSize() };
        ID3D12PipelineState *psoPrep = nullptr;
        ctx.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&psoPrep);

        D3D12_ROOT_PARAMETER rpFill = {};
        rpFill.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; rpFill.Descriptor.ShaderRegister = 0;
        D3D12_ROOT_SIGNATURE_DESC rsdFill = { 1, &rpFill, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
        ID3DBlob *sFill = nullptr;
        D3D12SerializeRootSignature(&rsdFill, D3D_ROOT_SIGNATURE_VERSION_1, &sFill, nullptr);
        ID3D12RootSignature *rsFill = nullptr;
        ctx.dev->CreateRootSignature(0, sFill->GetBufferPointer(), sFill->GetBufferSize(),
                                     __uuidof(ID3D12RootSignature), (void **)&rsFill);
        pd.pRootSignature = rsFill;
        pd.CS = { bFill->GetBufferPointer(), bFill->GetBufferSize() };
        ID3D12PipelineState *psoFill = nullptr;
        ctx.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&psoFill);

        D3D12_INDIRECT_ARGUMENT_DESC iad = {};
        iad.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        D3D12_COMMAND_SIGNATURE_DESC csd = {};
        csd.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS);
        csd.NumArgumentDescs = 1;
        csd.pArgumentDescs = &iad;
        ID3D12CommandSignature *sig = nullptr;
        ctx.dev->CreateCommandSignature(&csd, nullptr, __uuidof(ID3D12CommandSignature), (void **)&sig);

        ID3D12Resource *argBuf = createBuf(ctx.dev, 64, D3D12_HEAP_TYPE_DEFAULT,
                                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ID3D12Resource *cntBuf = createBuf(ctx.dev, 64, D3D12_HEAP_TYPE_DEFAULT,
                                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ID3D12Resource *outBuf = createBuf(ctx.dev, 256 * 4, D3D12_HEAP_TYPE_DEFAULT,
                                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ID3D12Resource *rb = createBuf(ctx.dev, 256 * 4, D3D12_HEAP_TYPE_READBACK,
                                       D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);

        ctx.cl->SetComputeRootSignature(rsPrep);
        ctx.cl->SetPipelineState(psoPrep);
        ctx.cl->SetComputeRootUnorderedAccessView(0, argBuf->GetGPUVirtualAddress());
        ctx.cl->SetComputeRootUnorderedAccessView(1, cntBuf->GetGPUVirtualAddress());
        ctx.cl->Dispatch(1, 1, 1);

        barrier(ctx.cl, argBuf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        barrier(ctx.cl, cntBuf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);

        ctx.cl->SetComputeRootSignature(rsFill);
        ctx.cl->SetPipelineState(psoFill);
        ctx.cl->SetComputeRootUnorderedAccessView(0, outBuf->GetGPUVirtualAddress());
        ctx.cl->ExecuteIndirect(sig, 4, argBuf, 0, cntBuf, 0);

        barrier(ctx.cl, outBuf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        ctx.cl->CopyBufferRegion(rb, 0, outBuf, 0, 256 * 4);
        ctx.submitAndWait();

        UINT32 *p = nullptr;
        rb->Map(0, nullptr, (void **)&p);
        UINT bad = 0;
        for (UINT i = 0; i < 256; ++i) if (p[i] != i * 7u + 13u) ++bad;
        snprintf(msg, sizeof(msg), "bad=%u/256 out[0]=%u out[255]=%u", bad, p[0], p[255]);
        rb->Unmap(0, nullptr);
        report(bad == 0, "GPU-Driven ExecuteIndirect(Dispatch+CountBuf)", msg);

        argBuf->Release(); cntBuf->Release(); outBuf->Release(); rb->Release();
        sig->Release(); psoPrep->Release(); psoFill->Release(); rsPrep->Release(); rsFill->Release();
        bPrep->Release(); bFill->Release(); sPrep->Release(); sFill->Release();
    }

    // Shared simple graphics pipeline for tests 3, 4, 5, 6, 7:
    // Root constant b0: float4 color + float4 rect (x0, y0, x1, y1 in NDC)
    const char *vsSrc = R"(
        cbuffer C : register(b0) { float4 col; float4 rect; };
        struct Out { float4 pos : SV_Position; float4 c : COLOR; };
        Out main(uint vid : SV_VertexID) {
            float2 p[6] = {
                float2(rect.x, rect.y), float2(rect.z, rect.y), float2(rect.x, rect.w),
                float2(rect.z, rect.y), float2(rect.z, rect.w), float2(rect.x, rect.w)
            };
            Out o; o.pos = float4(p[vid % 6], 0, 1); o.c = col; return o;
        }
    )";
    const char *psSrc = R"(
        struct In { float4 pos : SV_Position; float4 c : COLOR; };
        float4 main(In i) : SV_Target { return i.c; }
    )";
    ID3DBlob *bVs = compileHlsl(vsSrc, "main", "vs_5_1");
    ID3DBlob *bPs = compileHlsl(psSrc, "main", "ps_5_1");
    D3D12_ROOT_PARAMETER rpGfx = {};
    rpGfx.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rpGfx.Constants.ShaderRegister = 0;
    rpGfx.Constants.Num32BitValues = 8;
    D3D12_ROOT_SIGNATURE_DESC rsdGfx = { 1, &rpGfx, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
    ID3DBlob *sGfx = nullptr;
    D3D12SerializeRootSignature(&rsdGfx, D3D_ROOT_SIGNATURE_VERSION_1, &sGfx, nullptr);
    ID3D12RootSignature *rsGfx = nullptr;
    ctx.dev->CreateRootSignature(0, sGfx->GetBufferPointer(), sGfx->GetBufferSize(),
                                 __uuidof(ID3D12RootSignature), (void **)&rsGfx);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC gpsd = {};
    gpsd.pRootSignature = rsGfx;
    gpsd.VS = { bVs->GetBufferPointer(), bVs->GetBufferSize() };
    gpsd.PS = { bPs->GetBufferPointer(), bPs->GetBufferSize() };
    gpsd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    gpsd.SampleMask = 0xFFFFFFFFu;
    gpsd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    gpsd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    gpsd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    gpsd.NumRenderTargets = 1;
    gpsd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    gpsd.SampleDesc.Count = 1;
    ID3D12PipelineState *psoGfx = nullptr;
    ctx.dev->CreateGraphicsPipelineState(&gpsd, __uuidof(ID3D12PipelineState), (void **)&psoGfx);

    const UINT W = 64, H = 64;
    ID3D12Resource *rtvTex = createTex2D(ctx.dev, W, H, DXGI_FORMAT_R8G8B8A8_UNORM,
                                         D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_DESCRIPTOR_HEAP_DESC rhd = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
    ID3D12DescriptorHeap *rtvHeap = nullptr;
    ctx.dev->CreateDescriptorHeap(&rhd, __uuidof(ID3D12DescriptorHeap), (void **)&rtvHeap);
    D3D12_CPU_DESCRIPTOR_HANDLE rtvH = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    ctx.dev->CreateRenderTargetView(rtvTex, nullptr, rtvH);
    D3D12_VIEWPORT vp = { 0, 0, (float)W, (float)H, 0, 1 };
    D3D12_RECT sc = { 0, 0, (LONG)W, (LONG)H };

    // 3. ExecuteIndirect(RootConstant + Draw) multi-draw (left red, right green)
    {
        struct IndirectRec { float col[4]; float rect[4]; D3D12_DRAW_ARGUMENTS draw; };
        D3D12_INDIRECT_ARGUMENT_DESC args[2] = {};
        args[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
        args[0].Constant.RootParameterIndex = 0;
        args[0].Constant.DestOffsetIn32BitValues = 0;
        args[0].Constant.Num32BitValuesToSet = 8;
        args[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
        D3D12_COMMAND_SIGNATURE_DESC csd = {};
        csd.ByteStride = sizeof(IndirectRec);
        csd.NumArgumentDescs = 2;
        csd.pArgumentDescs = args;
        ID3D12CommandSignature *sig = nullptr;
        ctx.dev->CreateCommandSignature(&csd, rsGfx, __uuidof(ID3D12CommandSignature), (void **)&sig);

        ID3D12Resource *ab = createBuf(ctx.dev, sizeof(IndirectRec) * 2, D3D12_HEAP_TYPE_UPLOAD,
                                       D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
        IndirectRec *rec = nullptr;
        ab->Map(0, nullptr, (void **)&rec);
        rec[0] = { {1,0,0,1}, {-1,-1, 0, 1}, {6, 1, 0, 0} }; // left red
        rec[1] = { {0,1,0,1}, { 0,-1, 1, 1}, {6, 1, 0, 0} }; // right green
        ab->Unmap(0, nullptr);

        FLOAT clr[4] = { 0, 0, 0, 1 };
        ctx.cl->ClearRenderTargetView(rtvH, clr, 0, nullptr);
        ctx.cl->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
        ctx.cl->RSSetViewports(1, &vp);
        ctx.cl->RSSetScissorRects(1, &sc);
        ctx.cl->SetGraphicsRootSignature(rsGfx);
        ctx.cl->SetPipelineState(psoGfx);
        ctx.cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx.cl->ExecuteIndirect(sig, 2, ab, 0, nullptr, 0);

        std::vector<UINT32> px;
        readTexPixels(ctx, rtvTex, W, H, px);
        UINT32 left = px[32 * W + 16], right = px[32 * W + 48];
        snprintf(msg, sizeof(msg), "left=0x%08x right=0x%08x", left, right);
        report(left == 0xFF0000FFu && right == 0xFF00FF00u, "ExecuteIndirect(RootConst+Draw) Multi-Draw", msg);
        ab->Release(); sig->Release();
    }

    // 4 & 5. Timestamp + PipelineStatistics + BinaryOcclusion QueryHeaps
    {
        D3D12_QUERY_HEAP_DESC qhd = {};
        qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; qhd.Count = 2;
        ID3D12QueryHeap *tsHeap = nullptr;
        ctx.dev->CreateQueryHeap(&qhd, __uuidof(ID3D12QueryHeap), (void **)&tsHeap);

        qhd.Type = D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS; qhd.Count = 1;
        ID3D12QueryHeap *psHeap = nullptr;
        ctx.dev->CreateQueryHeap(&qhd, __uuidof(ID3D12QueryHeap), (void **)&psHeap);

        qhd.Type = D3D12_QUERY_HEAP_TYPE_OCCLUSION; qhd.Count = 1;
        ID3D12QueryHeap *occHeap = nullptr;
        ctx.dev->CreateQueryHeap(&qhd, __uuidof(ID3D12QueryHeap), (void **)&occHeap);

        ID3D12Resource *qRb = createBuf(ctx.dev, 256, D3D12_HEAP_TYPE_READBACK,
                                        D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);

        FLOAT c[8] = { 0, 0, 1, 1, -1, -1, 1, 1 };
        ctx.cl->EndQuery(tsHeap, D3D12_QUERY_TYPE_TIMESTAMP, 0);
        ctx.cl->BeginQuery(psHeap, D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
        ctx.cl->BeginQuery(occHeap, D3D12_QUERY_TYPE_BINARY_OCCLUSION, 0);
        ctx.cl->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
        ctx.cl->RSSetViewports(1, &vp);
        ctx.cl->RSSetScissorRects(1, &sc);
        ctx.cl->SetGraphicsRootSignature(rsGfx);
        ctx.cl->SetPipelineState(psoGfx);
        ctx.cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx.cl->SetGraphicsRoot32BitConstants(0, 8, c, 0);
        ctx.cl->DrawInstanced(6, 2, 0, 0);
        ctx.cl->EndQuery(occHeap, D3D12_QUERY_TYPE_BINARY_OCCLUSION, 0);
        ctx.cl->EndQuery(psHeap, D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
        ctx.cl->EndQuery(tsHeap, D3D12_QUERY_TYPE_TIMESTAMP, 1);

        ctx.cl->ResolveQueryData(tsHeap, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, qRb, 0);
        ctx.cl->ResolveQueryData(occHeap, D3D12_QUERY_TYPE_BINARY_OCCLUSION, 0, 1, qRb, 32);
        ctx.cl->ResolveQueryData(psHeap, D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, 1, qRb, 64);
        ctx.submitAndWait();

        UINT64 freq = 0;
        ctx.q->GetTimestampFrequency(&freq);
        BYTE *qp = nullptr;
        qRb->Map(0, nullptr, (void **)&qp);
        UINT64 t0 = ((UINT64 *)qp)[0], t1 = ((UINT64 *)qp)[1];
        UINT64 binOcc = *(UINT64 *)(qp + 32);
        D3D12_QUERY_DATA_PIPELINE_STATISTICS pst = *(D3D12_QUERY_DATA_PIPELINE_STATISTICS *)(qp + 64);
        qRb->Unmap(0, nullptr);

        snprintf(msg, sizeof(msg), "t0=%llu t1=%llu dt=%llu freq=%llu",
                 (unsigned long long)t0, (unsigned long long)t1, (unsigned long long)(t1 - t0), (unsigned long long)freq);
        report(t0 > 0 && t1 >= t0 && freq > 0, "Timestamp QueryHeap + ResolveQueryData", msg);

        snprintf(msg, sizeof(msg), "binOcc=%llu IAVerts=%llu IAPrims=%llu",
                 (unsigned long long)binOcc, (unsigned long long)pst.IAVertices, (unsigned long long)pst.IAPrimitives);
        report(binOcc == 1 && pst.IAVertices == 12 && pst.IAPrimitives == 4,
               "PipelineStats + BinaryOcclusion QueryHeap", msg);

        tsHeap->Release(); psHeap->Release(); occHeap->Release(); qRb->Release();
    }

    // 6. WriteBufferImmediate + Dynamic SetPredication (EQUAL_ZERO skip -> execute)
    {
        ID3D12Resource *predBuf = createBuf(ctx.dev, 64, D3D12_HEAP_TYPE_DEFAULT,
                                            D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_WRITEBUFFERIMMEDIATE_PARAMETER wp0[2] = {
            { predBuf->GetGPUVirtualAddress(), 0u },
            { predBuf->GetGPUVirtualAddress() + 4, 0u }
        };
        ctx.cl->WriteBufferImmediate(2, wp0, nullptr);
        barrier(ctx.cl, predBuf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PREDICATION);

        FLOAT clr[4] = { 0, 0, 1, 1 }; // blue clear
        FLOAT redC[8] = { 1, 0, 0, 1, -1, -1, 1, 1 };
        ctx.cl->ClearRenderTargetView(rtvH, clr, 0, nullptr);
        ctx.cl->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
        ctx.cl->RSSetViewports(1, &vp);
        ctx.cl->RSSetScissorRects(1, &sc);
        ctx.cl->SetGraphicsRootSignature(rsGfx);
        ctx.cl->SetPipelineState(psoGfx);
        ctx.cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx.cl->SetGraphicsRoot32BitConstants(0, 8, redC, 0);
        // predBuf == 0 -> EQUAL_ZERO skips draw, screen stays blue!
        ctx.cl->SetPredication(predBuf, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
        ctx.cl->DrawInstanced(6, 1, 0, 0);
        ctx.cl->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);

        std::vector<UINT32> pxSkip;
        readTexPixels(ctx, rtvTex, W, H, pxSkip);
        UINT32 skippedColor = pxSkip[32 * W + 32];

        // Now WriteBufferImmediate sets predBuf = 1 -> EQUAL_ZERO executes draw (turns red!)
        barrier(ctx.cl, predBuf, D3D12_RESOURCE_STATE_PREDICATION, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_WRITEBUFFERIMMEDIATE_PARAMETER wp1 = { predBuf->GetGPUVirtualAddress(), 1u };
        ctx.cl->WriteBufferImmediate(1, &wp1, nullptr);
        barrier(ctx.cl, predBuf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PREDICATION);

        ctx.cl->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
        ctx.cl->RSSetViewports(1, &vp);
        ctx.cl->RSSetScissorRects(1, &sc);
        ctx.cl->SetGraphicsRootSignature(rsGfx);
        ctx.cl->SetPipelineState(psoGfx);
        ctx.cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx.cl->SetGraphicsRoot32BitConstants(0, 8, redC, 0);
        ctx.cl->SetPredication(predBuf, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
        ctx.cl->DrawInstanced(6, 1, 0, 0);
        ctx.cl->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);

        std::vector<UINT32> pxRun;
        readTexPixels(ctx, rtvTex, W, H, pxRun);
        UINT32 ranColor = pxRun[32 * W + 32];

        snprintf(msg, sizeof(msg), "skip=0x%08x(want blue) run=0x%08x(want red)", skippedColor, ranColor);
        report(skippedColor == 0xFFFF0000u && ranColor == 0xFF0000FFu,
               "WriteBufferImmediate + Dynamic SetPredication", msg);
        predBuf->Release();
    }

    // 7. Command Bundle + ExecuteBundle
    {
        ID3D12CommandAllocator *ba = nullptr;
        ID3D12GraphicsCommandList *bundle = nullptr;
        ctx.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE, __uuidof(ID3D12CommandAllocator), (void **)&ba);
        ctx.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_BUNDLE, ba, psoGfx,
                                   __uuidof(ID3D12GraphicsCommandList), (void **)&bundle);
        FLOAT yellowC[8] = { 1, 1, 0, 1, -1, -1, 1, 1 };
        bundle->SetGraphicsRootSignature(rsGfx);
        bundle->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        bundle->SetGraphicsRoot32BitConstants(0, 8, yellowC, 0);
        bundle->DrawInstanced(6, 1, 0, 0);
        bundle->Close();

        FLOAT clr[4] = { 0, 0, 0, 1 };
        ctx.cl->ClearRenderTargetView(rtvH, clr, 0, nullptr);
        ctx.cl->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);
        ctx.cl->RSSetViewports(1, &vp);
        ctx.cl->RSSetScissorRects(1, &sc);
        ctx.cl->ExecuteBundle(bundle);

        std::vector<UINT32> px;
        readTexPixels(ctx, rtvTex, W, H, px);
        UINT32 center = px[32 * W + 32];
        snprintf(msg, sizeof(msg), "center=0x%08x (want 0xFF00FFFF yellow)", center);
        report(center == 0xFF00FFFFu, "Command Bundle + ExecuteBundle", msg);
        bundle->Release(); ba->Release();
    }

    printf("SUMMARY: %d PASS, %d FAIL\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
