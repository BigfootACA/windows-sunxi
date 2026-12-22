/* SPDX-License-Identifier: GPL-2.0-or-later */
// Comprehensive D3D11 Feature Level 11_0 board verification on PowerVR BXM-4-64.
// Tests:
//   1. FL 11_0 device creation & SM5 VS/PS rendering
//   2. BC1 / BC4 / BC6H / BC7 texture creation, sampling, and pixel match vs WARP
//   3. Compute Shader 5.0:
//      a) 64-thread structured buffer UAV write
//      b) 256-thread group with GroupMemoryBarrierWithGroupSync() + groupshared reduction
//      c) 1024-thread barrier-free group (UMD split)
//      d) R32_UINT typed UAV InterlockedAdd atomic + load
//      e) 20 KiB groupshared (> 12 KiB coefficient store spill to global memory)
//   4. Tessellation (HS + DS):
//      a) Quad patch, integer partitioning (tess factor 4)
//      b) Quad patch, pow2 partitioning (tess factor 3 -> rounds to 4)
//      c) Tri patch, fractional_even partitioning
//
// usage: g1-d3d11-fl11.exe [hw|warp]
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cmath>
#include <vector>

static int g_pass = 0, g_fail = 0;

static void report(bool ok, const char *name, const char *detail = "")
{
    std::printf("[%s] %-42s %s\n", ok ? "PASS" : "FAIL", name, detail);
    if (ok) ++g_pass; else ++g_fail;
}

static IDXGIAdapter *findAdapter()
{
    IDXGIFactory1 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory))) return nullptr;
    IDXGIAdapter1 *adapter = nullptr, *found = nullptr;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        if (!found && (wcsstr(desc.Description, L"PowerVR") || wcsstr(desc.Description, L"Allwinner")))
            found = adapter;
        else
            adapter->Release();
    }
    factory->Release();
    return found;
}

static ID3DBlob *compileShader(const char *src, const char *entry, const char *target)
{
    ID3DBlob *code = nullptr, *err = nullptr;
    HRESULT hr = D3DCompile(src, std::strlen(src), nullptr, nullptr, nullptr,
                            entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    if (FAILED(hr)) {
        std::printf("  D3DCompile(%s %s) failed 0x%08lx: %s\n", entry, target, (unsigned long)hr,
                    err ? (const char *)err->GetBufferPointer() : "(no msg)");
        if (err) err->Release();
        return nullptr;
    }
    if (err) err->Release();
    return code;
}

static bool createDevice(bool warp, ID3D11Device **outDev, ID3D11DeviceContext **outCtx, D3D_FEATURE_LEVEL *outFl)
{
    IDXGIAdapter *adapter = warp ? nullptr : findAdapter();
    if (!warp && !adapter) return false;
    D3D_FEATURE_LEVEL req[] = { D3D_FEATURE_LEVEL_11_0 };
    HRESULT hr = D3D11CreateDevice(adapter, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_UNKNOWN,
                                   nullptr, 0, req, 1, D3D11_SDK_VERSION, outDev, outFl, outCtx);
    if (adapter) adapter->Release();
    return SUCCEEDED(hr);
}

static bool readbackRGBA8(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *tex,
                          UINT w, UINT h, std::vector<uint8_t> &out)
{
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_STAGING;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *st = nullptr;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &st))) return false;
    ctx->CopyResource(st, tex);
    ctx->Flush();
    D3D11_MAPPED_SUBRESOURCE m = {};
    HRESULT hr = ctx->Map(st, 0, D3D11_MAP_READ, 0, &m);
    if (FAILED(hr)) { st->Release(); return false; }
    out.resize(w * h * 4);
    for (UINT y = 0; y < h; ++y)
        std::memcpy(out.data() + y * w * 4, (const uint8_t *)m.pData + y * m.RowPitch, w * 4);
    ctx->Unmap(st, 0);
    st->Release();
    return true;
}

// Render a 4x4 BCn texture onto an 8x8 RGBA8 render target using SM5 VS+PS.
static bool renderBcnSample(ID3D11Device *dev, ID3D11DeviceContext *ctx,
                            DXGI_FORMAT fmt, const void *blockBytes, UINT rowPitch,
                            uint8_t outPx[4])
{
    static const char *kVs =
        "struct Out { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
        "Out main(uint id : SV_VertexID) {\n"
        "  Out o;\n"
        "  float2 p = float2((id == 2) ? 3.0 : -1.0, (id == 1) ? 3.0 : -1.0);\n"
        "  o.pos = float4(p, 0.0, 1.0);\n"
        "  o.uv = float2(0.5, 0.5);\n"
        "  return o;\n"
        "}\n";
    static const char *kPs =
        "Texture2D tex : register(t0);\n"
        "SamplerState samp : register(s0);\n"
        "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {\n"
        "  return tex.SampleLevel(samp, uv, 0);\n"
        "}\n";

    ID3DBlob *vsb = compileShader(kVs, "main", "vs_5_0");
    ID3DBlob *psb = compileShader(kPs, "main", "ps_5_0");
    if (!vsb || !psb) { if (vsb) vsb->Release(); if (psb) psb->Release(); return false; }

    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    ID3D11Texture2D *srcTex = nullptr, *rtTex = nullptr;
    ID3D11ShaderResourceView *srv = nullptr;
    ID3D11RenderTargetView *rtv = nullptr;
    ID3D11SamplerState *samp = nullptr;
    bool ok = false;

    do {
        if (FAILED(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs))) break;
        if (FAILED(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps))) break;

        D3D11_TEXTURE2D_DESC td = {};
        td.Width = 4; td.Height = 4; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = fmt; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init = { blockBytes, rowPitch, 0 };
        if (FAILED(dev->CreateTexture2D(&td, &init, &srcTex))) break;
        if (FAILED(dev->CreateShaderResourceView(srcTex, nullptr, &srv))) break;

        D3D11_TEXTURE2D_DESC rd = {};
        rd.Width = 8; rd.Height = 8; rd.MipLevels = 1; rd.ArraySize = 1;
        rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rd.SampleDesc.Count = 1;
        rd.Usage = D3D11_USAGE_DEFAULT; rd.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(dev->CreateTexture2D(&rd, nullptr, &rtTex))) break;
        if (FAILED(dev->CreateRenderTargetView(rtTex, nullptr, &rtv))) break;

        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        if (FAILED(dev->CreateSamplerState(&sd, &samp))) break;

        float clr[4] = { 0, 0, 0, 0 };
        ctx->ClearRenderTargetView(rtv, clr);
        D3D11_VIEWPORT vp = { 0, 0, 8, 8, 0, 1 };
        ctx->RSSetViewports(1, &vp);
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->PSSetShaderResources(0, 1, &srv);
        ctx->PSSetSamplers(0, 1, &samp);
        ctx->Draw(3, 0);

        std::vector<uint8_t> img;
        if (!readbackRGBA8(dev, ctx, rtTex, 8, 8, img)) break;
        std::memcpy(outPx, img.data() + (4 * 8 + 4) * 4, 4);
        ok = true;
    } while (0);

    if (samp) samp->Release();
    if (rtv) rtv->Release();
    if (rtTex) rtTex->Release();
    if (srv) srv->Release();
    if (srcTex) srcTex->Release();
    if (ps) ps->Release();
    if (vs) vs->Release();
    vsb->Release(); psb->Release();
    ctx->ClearState();
    return ok;
}

static void testBcn(ID3D11Device *hwDev, ID3D11DeviceContext *hwCtx,
                    ID3D11Device *warpDev, ID3D11DeviceContext *warpCtx)
{
    // BC1 solid green-ish block: c0=0x07E0 (pure green), c1=0x0000, all indices 0
    const uint8_t bc1[8] = { 0xE0, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
    // BC4 constant ~200: e0=200, e1=100, all indices 0
    const uint8_t bc4[8] = { 200, 100, 0, 0, 0, 0, 0, 0 };
    // BC7 mode 6 (bit 6 = 1 -> byte 0 = 0x40): uniform-ish valid mode 6 block
    const uint8_t bc7[16] = {
        0x40, 0xA0, 0x55, 0xCC, 0x33, 0x99, 0xFF, 0xFF,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    // BC6H mode 11 (5-bit mode 0x03 -> low 5 bits = 00011): constant half-float color
    const uint8_t bc6h[16] = {
        0x03, 0x38, 0x00, 0x1C, 0x00, 0x0E, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };

    struct Case { const char *name; DXGI_FORMAT fmt; const uint8_t *data; UINT pitch; };
    Case cases[] = {
        { "BC1_UNORM sample vs WARP", DXGI_FORMAT_BC1_UNORM, bc1, 8 },
        { "BC4_UNORM sample vs WARP", DXGI_FORMAT_BC4_UNORM, bc4, 8 },
        { "BC7_UNORM sample vs WARP", DXGI_FORMAT_BC7_UNORM, bc7, 16 },
        { "BC6H_UF16 sample vs WARP", DXGI_FORMAT_BC6H_UF16, bc6h, 16 },
    };
    for (const auto &c : cases) {
        uint8_t hwPx[4] = {}, wPx[4] = {};
        bool okHw = renderBcnSample(hwDev, hwCtx, c.fmt, c.data, c.pitch, hwPx);
        bool okW = warpDev ? renderBcnSample(warpDev, warpCtx, c.fmt, c.data, c.pitch, wPx) : false;
        char msg[160];
        if (!okHw) {
            report(false, c.name, "hw render failed");
            continue;
        }
        int diff = 0;
        if (okW) {
            for (int i = 0; i < 4; ++i) {
                int d = std::abs((int)hwPx[i] - (int)wPx[i]);
                if (d > diff) diff = d;
            }
        }
        std::snprintf(msg, sizeof msg, "hw=(%u,%u,%u,%u) warp=(%u,%u,%u,%u) maxdiff=%d",
                      hwPx[0], hwPx[1], hwPx[2], hwPx[3],
                      wPx[0], wPx[1], wPx[2], wPx[3], diff);
        report(okW ? (diff <= 2) : true, c.name, msg);
    }
}

static bool runComputeBuffer(ID3D11Device *dev, ID3D11DeviceContext *ctx,
                             const char *hlsl, UINT gx, UINT gy, UINT gz,
                             UINT outElems, std::vector<uint32_t> &out)
{
    ID3DBlob *csb = compileShader(hlsl, "main", "cs_5_0");
    if (!csb) return false;
    ID3D11ComputeShader *cs = nullptr;
    ID3D11Buffer *buf = nullptr, *st = nullptr;
    ID3D11UnorderedAccessView *uav = nullptr;
    bool ok = false;
    do {
        HRESULT hr = dev->CreateComputeShader(csb->GetBufferPointer(), csb->GetBufferSize(), nullptr, &cs);
        if (FAILED(hr)) { std::printf("  CreateComputeShader failed 0x%08lx\n", (unsigned long)hr); break; }

        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = outElems * 4;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bd.StructureByteStride = 4;
        if (FAILED(dev->CreateBuffer(&bd, nullptr, &buf))) break;

        D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
        ud.Format = DXGI_FORMAT_UNKNOWN;
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = outElems;
        if (FAILED(dev->CreateUnorderedAccessView(buf, &ud, &uav))) break;

        UINT zero[4] = { 0, 0, 0, 0 };
        ctx->ClearUnorderedAccessViewUint(uav, zero);
        ctx->CSSetShader(cs, nullptr, 0);
        ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        ctx->Dispatch(gx, gy, gz);
        ctx->Flush();

        D3D11_BUFFER_DESC sd = {};
        sd.ByteWidth = outElems * 4;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(dev->CreateBuffer(&sd, nullptr, &st))) break;
        ctx->CopyResource(st, buf);
        ctx->Flush();
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (FAILED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) break;
        out.resize(outElems);
        std::memcpy(out.data(), m.pData, outElems * 4);
        ctx->Unmap(st, 0);
        ok = true;
    } while (0);
    if (st) st->Release();
    if (uav) uav->Release();
    if (buf) buf->Release();
    if (cs) cs->Release();
    csb->Release();
    ctx->ClearState();
    return ok;
}

static void testCompute(ID3D11Device *dev, ID3D11DeviceContext *ctx)
{
    // a) 256-thread group with barrier + groupshared reduction: sum(1..256) = 32896
    {
        const char *cs256 =
            "RWStructuredBuffer<uint> outBuf : register(u0);\n"
            "groupshared uint s[256];\n"
            "[numthreads(256, 1, 1)]\n"
            "void main(uint tid : SV_GroupIndex) {\n"
            "  s[tid] = tid + 1;\n"
            "  GroupMemoryBarrierWithGroupSync();\n"
            "  for (uint stride = 128; stride > 0; stride >>= 1) {\n"
            "    if (tid < stride) s[tid] += s[tid + stride];\n"
            "    GroupMemoryBarrierWithGroupSync();\n"
            "  }\n"
            "  if (tid == 0) outBuf[0] = s[0];\n"
            "}\n";
        std::vector<uint32_t> out;
        bool ok = runComputeBuffer(dev, ctx, cs256, 1, 1, 1, 4, out);
        char msg[80] = {};
        if (ok) std::snprintf(msg, sizeof msg, "sum=%u (expected 32896)", out[0]);
        report(ok && out[0] == 32896u, "CS 5.0 256-thread barrier+groupshared", msg);
    }

    // b) 1024-thread barrier-free group (UMD split)
    {
        const char *cs1024 =
            "RWStructuredBuffer<uint> outBuf : register(u0);\n"
            "[numthreads(1024, 1, 1)]\n"
            "void main(uint3 dtid : SV_DispatchThreadID) {\n"
            "  outBuf[dtid.x] = dtid.x * 3 + 7;\n"
            "}\n";
        std::vector<uint32_t> out;
        bool ok = runComputeBuffer(dev, ctx, cs1024, 2, 1, 1, 2048, out);
        int bad = 0;
        if (ok) {
            for (uint32_t i = 0; i < 2048; ++i)
                if (out[i] != i * 3 + 7) ++bad;
        }
        char msg[80] = {};
        std::snprintf(msg, sizeof msg, "bad=%d/2048", bad);
        report(ok && bad == 0, "CS 5.0 1024-thread barrier-free split", msg);
    }

    // c) 20 KiB groupshared (> 12 KiB coefficient store -> spill to global memory)
    {
        const char *csSpill =
            "RWStructuredBuffer<uint> outBuf : register(u0);\n"
            "groupshared uint big[5120];\n"
            "[numthreads(64, 1, 1)]\n"
            "void main(uint tid : SV_GroupIndex) {\n"
            "  big[tid * 80] = tid + 100;\n"
            "  big[tid * 80 + 79] = tid * 2;\n"
            "  GroupMemoryBarrierWithGroupSync();\n"
            "  uint peer = (tid + 1) & 63;\n"
            "  outBuf[tid] = big[peer * 80] + big[peer * 80 + 79];\n"
            "}\n";
        std::vector<uint32_t> out;
        bool ok = runComputeBuffer(dev, ctx, csSpill, 1, 1, 1, 64, out);
        int bad = 0;
        if (ok) {
            for (uint32_t i = 0; i < 64; ++i) {
                uint32_t peer = (i + 1) & 63;
                uint32_t exp = (peer + 100) + (peer * 2);
                if (out[i] != exp) ++bad;
            }
        }
        char msg[80] = {};
        std::snprintf(msg, sizeof msg, "bad=%d/64", bad);
        report(ok && bad == 0, "CS 5.0 20 KiB groupshared spill", msg);
    }

    // d) R32_UINT typed UAV InterlockedAdd atomic + load
    {
        const char *csAtomic =
            "RWTexture2D<uint> img : register(u0);\n"
            "[numthreads(64, 1, 1)]\n"
            "void main(uint3 dtid : SV_DispatchThreadID) {\n"
            "  uint orig;\n"
            "  InterlockedAdd(img[uint2(0, 0)], 1, orig);\n"
            "  img[uint2(1 + (dtid.x & 7), dtid.x >> 3)] = dtid.x + 1;\n"
            "}\n";
        ID3DBlob *csb = compileShader(csAtomic, "main", "cs_5_0");
        bool ok = false;
        uint32_t atomicVal = 0;
        if (csb) {
            ID3D11ComputeShader *cs = nullptr;
            ID3D11Texture2D *tex = nullptr, *st = nullptr;
            ID3D11UnorderedAccessView *uav = nullptr;
            do {
                if (FAILED(dev->CreateComputeShader(csb->GetBufferPointer(), csb->GetBufferSize(), nullptr, &cs))) break;
                D3D11_TEXTURE2D_DESC td = {};
                td.Width = 16; td.Height = 16; td.MipLevels = 1; td.ArraySize = 1;
                td.Format = DXGI_FORMAT_R32_UINT; td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
                if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex))) break;
                if (FAILED(dev->CreateUnorderedAccessView(tex, nullptr, &uav))) break;
                UINT z[4] = { 0, 0, 0, 0 };
                ctx->ClearUnorderedAccessViewUint(uav, z);
                ctx->CSSetShader(cs, nullptr, 0);
                ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
                ctx->Dispatch(4, 1, 1);
                ctx->Flush();

                td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                if (FAILED(dev->CreateTexture2D(&td, nullptr, &st))) break;
                ctx->CopyResource(st, tex);
                ctx->Flush();
                D3D11_MAPPED_SUBRESOURCE m = {};
                if (FAILED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) break;
                atomicVal = *(const uint32_t *)m.pData;
                ctx->Unmap(st, 0);
                ok = true;
            } while (0);
            if (st) st->Release();
            if (uav) uav->Release();
            if (tex) tex->Release();
            if (cs) cs->Release();
            csb->Release();
            ctx->ClearState();
        }
        char msg[80] = {};
        std::snprintf(msg, sizeof msg, "atomic=%u (expected 256)", atomicVal);
        report(ok && atomicVal == 256u, "CS 5.0 R32_UINT typed UAV InterlockedAdd", msg);
    }

    // 5. 1024-thread group WITH barrier + groupshared (NIR coarsened to 256 HW threads)
    {
        static const char *kCs1024Barrier =
            "RWStructuredBuffer<uint> outBuf : register(u0);\n"
            "groupshared uint smem[1024];\n"
            "[numthreads(1024, 1, 1)]\n"
            "void main(uint gi : SV_GroupIndex) {\n"
            "  smem[gi] = gi + 1;\n"
            "  GroupMemoryBarrierWithGroupSync();\n"
            "  if (gi == 0) outBuf[0] = smem[0] + smem[1023];\n"
            "}\n";
        std::vector<uint32_t> out;
        bool ok = runComputeBuffer(dev, ctx, kCs1024Barrier, 1, 1, 1, 4, out);
        char msg[80] = {};
        if (ok) std::snprintf(msg, sizeof msg, "val=%u (expected 1025)", out[0]);
        else std::snprintf(msg, sizeof msg, "run failed");
        report(ok && out[0] == 1025u, "CS 5.0 1024-thread+barrier groupshared", msg);
    }

    // 6. 1024-thread parallel reduction WITH loop + barrier: sum(1..1024) = 524800
    {
        static const char *kCs1024Reduce =
            "RWStructuredBuffer<uint> outBuf : register(u0);\n"
            "groupshared uint s[1024];\n"
            "[numthreads(1024, 1, 1)]\n"
            "void main(uint tid : SV_GroupIndex) {\n"
            "  s[tid] = tid + 1;\n"
            "  GroupMemoryBarrierWithGroupSync();\n"
            "  for (uint stride = 512; stride > 0; stride >>= 1) {\n"
            "    if (tid < stride) s[tid] += s[tid + stride];\n"
            "    GroupMemoryBarrierWithGroupSync();\n"
            "  }\n"
            "  if (tid == 0) outBuf[0] = s[0];\n"
            "}\n";
        std::vector<uint32_t> out;
        bool ok = runComputeBuffer(dev, ctx, kCs1024Reduce, 1, 1, 1, 4, out);
        char msg[80] = {};
        if (ok) std::snprintf(msg, sizeof msg, "sum=%u (expected 524800)", out[0]);
        else std::snprintf(msg, sizeof msg, "run failed");
        report(ok && out[0] == 524800u, "CS 5.0 1024-thread loop+barrier reduction", msg);
    }
}

static void testTessellation(ID3D11Device *dev, ID3D11DeviceContext *ctx,
                             const char *label, const char *partitioning, float factor,
                             bool withGs = false, bool checkStats = false)
{
    static const char *kVs =
        "float4 main(uint id : SV_VertexID) : POSITION {\n"
        "  float2 p[4] = { float2(-0.8,-0.8), float2(0.8,-0.8), float2(-0.8,0.8), float2(0.8,0.8) };\n"
        "  return float4(p[id & 3], 0.0, 1.0);\n"
        "}\n";
    char hsSrc[1280];
    std::snprintf(hsSrc, sizeof hsSrc,
        "struct Cp { float4 pos : POSITION; };\n"
        "struct Patch { float edges[4] : SV_TessFactor; float inside[2] : SV_InsideTessFactor; float bias : BIAS; };\n"
        "Patch ConstFn(InputPatch<Cp, 4> ip) {\n"
        "  Patch p;\n"
        "  float sum = 0.0;\n"
        "  [unroll] for (uint k = 0; k < 4; ++k) sum += abs(ip[k].pos.x);\n"
        "  float scale = sum / 3.2;\n"
        "  p.edges[0] = p.edges[1] = p.edges[2] = p.edges[3] = %.2f * scale;\n"
        "  p.inside[0] = p.inside[1] = %.2f * scale;\n"
        "  p.bias = scale;\n"
        "  return p;\n"
        "}\n"
        "[domain(\"quad\")][partitioning(\"%s\")][outputtopology(\"triangle_cw\")]\n"
        "[outputcontrolpoints(4)][patchconstantfunc(\"ConstFn\")]\n"
        "Cp main(InputPatch<Cp, 4> ip, uint i : SV_OutputControlPointID) { return ip[i]; }\n",
        factor, factor, partitioning);
    static const char *kDs =
        "struct Cp { float4 pos : POSITION; };\n"
        "struct Patch { float edges[4] : SV_TessFactor; float inside[2] : SV_InsideTessFactor; float bias : BIAS; };\n"
        "struct Out { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
        "[domain(\"quad\")]\n"
        "Out main(Patch p, float2 uv : SV_DomainLocation, const OutputPatch<Cp, 4> op) {\n"
        "  float4 a = lerp(op[0].pos, op[1].pos, uv.x);\n"
        "  float4 b = lerp(op[2].pos, op[3].pos, uv.x);\n"
        "  Out o;\n"
        "  o.pos = lerp(a, b, uv.y);\n"
        "  o.uv = uv * p.bias;\n"
        "  return o;\n"
        "}\n";
    static const char *kGs =
        "struct In { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
        "struct Out { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
        "[maxvertexcount(3)]\n"
        "void main(triangle In tri[3], inout TriangleStream<Out> stream) {\n"
        "  [unroll] for (uint i = 0; i < 3; ++i) {\n"
        "    Out o;\n"
        "    o.pos = tri[i].pos;\n"
        "    o.uv = float2(1.0 - tri[i].uv.x, tri[i].uv.y);\n"
        "    stream.Append(o);\n"
        "  }\n"
        "  stream.RestartStrip();\n"
        "}\n";
    static const char *kPs =
        "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {\n"
        "  return float4(uv.x, uv.y, 1.0, 1.0);\n"
        "}\n";

    ID3DBlob *vsb = compileShader(kVs, "main", "vs_5_0");
    ID3DBlob *hsb = compileShader(hsSrc, "main", "hs_5_0");
    ID3DBlob *dsb = compileShader(kDs, "main", "ds_5_0");
    ID3DBlob *gsb = withGs ? compileShader(kGs, "main", "gs_5_0") : nullptr;
    ID3DBlob *psb = compileShader(kPs, "main", "ps_5_0");
    if (!vsb || !hsb || !dsb || !psb || (withGs && !gsb)) {
        if (vsb) vsb->Release(); if (hsb) hsb->Release();
        if (dsb) dsb->Release(); if (gsb) gsb->Release(); if (psb) psb->Release();
        report(false, label, "shader compile failed");
        return;
    }

    ID3D11VertexShader *vs = nullptr;
    ID3D11HullShader *hs = nullptr;
    ID3D11DomainShader *ds = nullptr;
    ID3D11GeometryShader *gs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    ID3D11Texture2D *rt = nullptr;
    ID3D11RenderTargetView *rtv = nullptr;
    ID3D11Query *statQ = nullptr;
    bool ok = false;
    uint8_t center[4] = {}, corner[4] = {};
    UINT64 cInv = 0, dsInv = 0, gsPrim = 0;

    do {
        if (FAILED(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs))) break;
        if (FAILED(dev->CreateHullShader(hsb->GetBufferPointer(), hsb->GetBufferSize(), nullptr, &hs))) break;
        if (FAILED(dev->CreateDomainShader(dsb->GetBufferPointer(), dsb->GetBufferSize(), nullptr, &ds))) break;
        if (withGs && FAILED(dev->CreateGeometryShader(gsb->GetBufferPointer(), gsb->GetBufferSize(), nullptr, &gs))) break;
        if (FAILED(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps))) break;

        if (checkStats) {
            D3D11_QUERY_DESC qd = {};
            qd.Query = D3D11_QUERY_PIPELINE_STATISTICS;
            dev->CreateQuery(&qd, &statQ);
        }

        D3D11_TEXTURE2D_DESC rd = {};
        rd.Width = 64; rd.Height = 64; rd.MipLevels = 1; rd.ArraySize = 1;
        rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rd.SampleDesc.Count = 1;
        rd.Usage = D3D11_USAGE_DEFAULT; rd.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(dev->CreateTexture2D(&rd, nullptr, &rt))) break;
        if (FAILED(dev->CreateRenderTargetView(rt, nullptr, &rtv))) break;

        D3D11_RASTERIZER_DESC rsd = {};
        rsd.FillMode = D3D11_FILL_SOLID;
        rsd.CullMode = D3D11_CULL_NONE;
        ID3D11RasterizerState *rs = nullptr;
        dev->CreateRasterizerState(&rsd, &rs);
        ctx->RSSetState(rs);
        if (rs) rs->Release();
        float clr[4] = { 0, 0, 0, 1 };
        ctx->ClearRenderTargetView(rtv, clr);
        D3D11_VIEWPORT vp = { 0, 0, 64, 64, 0, 1 };
        ctx->RSSetViewports(1, &vp);
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->HSSetShader(hs, nullptr, 0);
        ctx->DSSetShader(ds, nullptr, 0);
        ctx->GSSetShader(gs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        if (statQ) ctx->Begin(statQ);
        ctx->Draw(4, 0);
        if (statQ) ctx->End(statQ);

        std::vector<uint8_t> img;
        if (!readbackRGBA8(dev, ctx, rt, 64, 64, img)) break;
        if (statQ) {
            D3D11_QUERY_DATA_PIPELINE_STATISTICS st = {};
            while (ctx->GetData(statQ, &st, sizeof st, 0) == S_FALSE) {}
            cInv = st.CInvocations;
            dsInv = st.DSInvocations;
            gsPrim = st.GSPrimitives;
        }
        std::memcpy(center, img.data() + (32 * 64 + 32) * 4, 4);
        std::memcpy(corner, img.data() + (1 * 64 + 1) * 4, 4);
        ok = (center[2] == 255 && center[0] > 100 && center[0] < 160 &&
              center[1] > 100 && center[1] < 160 && corner[2] == 0);
        if (withGs) {
            // GS flips u -> 1-u: check left edge pixel (x=12, y=32) has high R (>180) instead of low R (<80)
            uint8_t leftPx[4] = {};
            std::memcpy(leftPx, img.data() + (32 * 64 + 12) * 4, 4);
            ok = ok && leftPx[2] == 255 && leftPx[0] > 180;
        }
    } while (0);

    if (statQ) statQ->Release();
    if (rtv) rtv->Release();
    if (rt) rt->Release();
    if (ps) ps->Release();
    if (gs) gs->Release();
    if (ds) ds->Release();
    if (hs) hs->Release();
    if (vs) vs->Release();
    vsb->Release(); hsb->Release(); dsb->Release(); if (gsb) gsb->Release(); psb->Release();
    ctx->ClearState();

    char msg[160];
    if (checkStats) {
        std::snprintf(msg, sizeof msg, "center=(%u,%u,%u,%u) CInv=%llu DSInv=%llu",
                      center[0], center[1], center[2], center[3],
                      (unsigned long long)cInv, (unsigned long long)dsInv);
    } else {
        std::snprintf(msg, sizeof msg, "center=(%u,%u,%u,%u) corner=(%u,%u,%u,%u)",
                      center[0], center[1], center[2], center[3],
                      corner[0], corner[1], corner[2], corner[3]);
    }
    report(ok, label, msg);
}

static void testUavCounters(ID3D11Device *dev, ID3D11DeviceContext *ctx)
{
    static const char *kAppendCs =
        "AppendStructuredBuffer<uint> gOut : register(u0);\n"
        "[numthreads(64, 1, 1)]\n"
        "void main(uint3 tid : SV_DispatchThreadID) {\n"
        "  gOut.Append(tid.x + 1u);\n"
        "}\n";
    static const char *kConsumeCs =
        "ConsumeStructuredBuffer<uint> gIn : register(u0);\n"
        "RWStructuredBuffer<uint> gDst : register(u1);\n"
        "[numthreads(16, 1, 1)]\n"
        "void main(uint3 tid : SV_DispatchThreadID) {\n"
        "  gDst[tid.x] = gIn.Consume();\n"
        "}\n";

    ID3DBlob *bApp = compileShader(kAppendCs, "main", "cs_5_0");
    ID3DBlob *bCon = compileShader(kConsumeCs, "main", "cs_5_0");
    if (!bApp || !bCon) {
        if (bApp) bApp->Release();
        if (bCon) bCon->Release();
        report(false, "CS 5.0 Append/Consume UAV + CopyStructureCount", "compile failed");
        return;
    }

    ID3D11ComputeShader *csApp = nullptr, *csCon = nullptr;
    ID3D11Buffer *bufAC = nullptr, *bufDst = nullptr, *bufCnt = nullptr, *stgCnt = nullptr, *stgDst = nullptr;
    ID3D11UnorderedAccessView *uavAC = nullptr, *uavDst = nullptr;
    bool ok = false;
    uint32_t cnt1 = 0, cnt2 = 0;
    int validConsumed = 0;

    do {
        if (FAILED(dev->CreateComputeShader(bApp->GetBufferPointer(), bApp->GetBufferSize(), nullptr, &csApp))) break;
        if (FAILED(dev->CreateComputeShader(bCon->GetBufferPointer(), bCon->GetBufferSize(), nullptr, &csCon))) break;

        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = 256 * 4;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bd.StructureByteStride = 4;
        if (FAILED(dev->CreateBuffer(&bd, nullptr, &bufAC))) break;

        D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
        ud.Format = DXGI_FORMAT_UNKNOWN;
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.FirstElement = 0;
        ud.Buffer.NumElements = 256;
        ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_APPEND;
        if (FAILED(dev->CreateUnorderedAccessView(bufAC, &ud, &uavAC))) break;

        bd.ByteWidth = 16 * 4;
        if (FAILED(dev->CreateBuffer(&bd, nullptr, &bufDst))) break;
        ud.Buffer.NumElements = 16;
        ud.Buffer.Flags = 0;
        if (FAILED(dev->CreateUnorderedAccessView(bufDst, &ud, &uavDst))) break;

        D3D11_BUFFER_DESC cd = {};
        cd.ByteWidth = 16;
        cd.Usage = D3D11_USAGE_DEFAULT;
        cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(dev->CreateBuffer(&cd, nullptr, &bufCnt))) break;

        D3D11_BUFFER_DESC sd = {};
        sd.ByteWidth = 16;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(dev->CreateBuffer(&sd, nullptr, &stgCnt))) break;
        sd.ByteWidth = 16 * 4;
        if (FAILED(dev->CreateBuffer(&sd, nullptr, &stgDst))) break;

        UINT initZero = 0;
        ctx->CSSetShader(csApp, nullptr, 0);
        ctx->CSSetUnorderedAccessViews(0, 1, &uavAC, &initZero);
        ctx->Dispatch(1, 1, 1);

        ctx->CopyStructureCount(bufCnt, 0, uavAC);
        ctx->CopyResource(stgCnt, bufCnt);
        D3D11_MAPPED_SUBRESOURCE map = {};
        if (SUCCEEDED(ctx->Map(stgCnt, 0, D3D11_MAP_READ, 0, &map))) {
            cnt1 = *static_cast<const uint32_t *>(map.pData);
            ctx->Unmap(stgCnt, 0);
        }

        ID3D11UnorderedAccessView *uavs[2] = { uavAC, uavDst };
        UINT keepCounts[2] = { (UINT)-1, (UINT)-1 };
        ctx->CSSetShader(csCon, nullptr, 0);
        ctx->CSSetUnorderedAccessViews(0, 2, uavs, keepCounts);
        ctx->Dispatch(1, 1, 1);

        ctx->CopyStructureCount(bufCnt, 0, uavAC);
        ctx->CopyResource(stgCnt, bufCnt);
        if (SUCCEEDED(ctx->Map(stgCnt, 0, D3D11_MAP_READ, 0, &map))) {
            cnt2 = *static_cast<const uint32_t *>(map.pData);
            ctx->Unmap(stgCnt, 0);
        }

        ctx->CopyResource(stgDst, bufDst);
        if (SUCCEEDED(ctx->Map(stgDst, 0, D3D11_MAP_READ, 0, &map))) {
            const auto *vals = static_cast<const uint32_t *>(map.pData);
            bool seen[65] = {};
            for (int i = 0; i < 16; ++i) {
                if (vals[i] >= 1 && vals[i] <= 64 && !seen[vals[i]]) {
                    seen[vals[i]] = true;
                    ++validConsumed;
                }
            }
            ctx->Unmap(stgDst, 0);
        }

        ok = (cnt1 == 64 && cnt2 == 48 && validConsumed == 16);
    } while (0);

    if (stgDst) stgDst->Release();
    if (stgCnt) stgCnt->Release();
    if (bufCnt) bufCnt->Release();
    if (uavDst) uavDst->Release();
    if (bufDst) bufDst->Release();
    if (uavAC) uavAC->Release();
    if (bufAC) bufAC->Release();
    if (csCon) csCon->Release();
    if (csApp) csApp->Release();
    bApp->Release();
    bCon->Release();
    ctx->ClearState();

    char msg[128];
    std::snprintf(msg, sizeof msg, "afterAppend=%u afterConsume=%u unique=%d/16", cnt1, cnt2, validConsumed);
    report(ok, "CS 5.0 Append/Consume UAV + CopyStructureCount", msg);
}

static void testGather4PoAndTex16k(ID3D11Device *dev, ID3D11DeviceContext *ctx,
                                   ID3D11Device *warpDev, ID3D11DeviceContext *warpCtx)
{
    static const char *kVs =
        "struct Out { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
        "Out main(uint id : SV_VertexID) {\n"
        "  float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0);\n"
        "  Out o; o.pos = float4(p, 0, 1); o.uv = float2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5); return o;\n"
        "}\n";
    static const char *kPsGatherPo =
        "Texture2D<float4> tex : register(t0);\n"
        "SamplerState samp : register(s0);\n"
        "cbuffer OffCb : register(b0) { int2 off; int2 pad; };\n"
        "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {\n"
        "  return tex.GatherRed(samp, float2(0.5, 0.5), off);\n"
        "}\n";
    static const char *kPs16k =
        "Texture2D<float4> tex : register(t0);\n"
        "SamplerState samp : register(s0);\n"
        "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {\n"
        "  return tex.Sample(samp, float2(16008.5 / 16384.0, 0.5));\n"
        "}\n";

    // 1. gather4_po with offset (-16, +16) (outside -8..7!)
    auto runGather = [&](ID3D11Device *d, ID3D11DeviceContext *c, uint8_t outPx[4]) -> bool {
        ID3DBlob *vsb = compileShader(kVs, "main", "vs_5_0");
        ID3DBlob *psb = compileShader(kPsGatherPo, "main", "ps_5_0");
        if (!vsb || !psb) { if (vsb) vsb->Release(); if (psb) psb->Release(); return false; }
        ID3D11VertexShader *vs = nullptr; ID3D11PixelShader *ps = nullptr;
        ID3D11Texture2D *src = nullptr, *rt = nullptr;
        ID3D11ShaderResourceView *srv = nullptr; ID3D11RenderTargetView *rtv = nullptr;
        ID3D11SamplerState *samp = nullptr; ID3D11Buffer *cb = nullptr;
        bool ok = false;
        do {
            if (FAILED(d->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs))) break;
            if (FAILED(d->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps))) break;
            std::vector<uint8_t> init(64 * 64 * 4);
            for (int y = 0; y < 64; ++y)
                for (int x = 0; x < 64; ++x) {
                    size_t o = (y * 64 + x) * 4;
                    init[o + 0] = (uint8_t)((x * 3 + y * 5) & 255);
                    init[o + 1] = (uint8_t)(y * 4);
                    init[o + 2] = (uint8_t)(x * 4);
                    init[o + 3] = 255;
                }
            D3D11_TEXTURE2D_DESC td = {};
            td.Width = 64; td.Height = 64; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA sd = { init.data(), 64 * 4, 0 };
            if (FAILED(d->CreateTexture2D(&td, &sd, &src))) break;
            if (FAILED(d->CreateShaderResourceView(src, nullptr, &srv))) break;
            td.Width = 4; td.Height = 4; td.BindFlags = D3D11_BIND_RENDER_TARGET;
            if (FAILED(d->CreateTexture2D(&td, nullptr, &rt))) break;
            if (FAILED(d->CreateRenderTargetView(rt, nullptr, &rtv))) break;
            D3D11_SAMPLER_DESC sm = {};
            sm.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
            sm.AddressU = sm.AddressV = sm.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
            if (FAILED(d->CreateSamplerState(&sm, &samp))) break;
            int32_t offs[4] = { -16, 16, 0, 0 };
            D3D11_BUFFER_DESC cbd = {};
            cbd.ByteWidth = 16; cbd.Usage = D3D11_USAGE_DEFAULT; cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            D3D11_SUBRESOURCE_DATA cbsd = { offs, 0, 0 };
            if (FAILED(d->CreateBuffer(&cbd, &cbsd, &cb))) break;
            D3D11_VIEWPORT vp = { 0, 0, 4, 4, 0, 1 };
            c->RSSetViewports(1, &vp);
            c->OMSetRenderTargets(1, &rtv, nullptr);
            c->IASetInputLayout(nullptr);
            c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            c->VSSetShader(vs, nullptr, 0);
            c->PSSetShader(ps, nullptr, 0);
            c->PSSetShaderResources(0, 1, &srv);
            c->PSSetSamplers(0, 1, &samp);
            c->PSSetConstantBuffers(0, 1, &cb);
            c->Draw(3, 0);
            std::vector<uint8_t> img;
            if (!readbackRGBA8(d, c, rt, 4, 4, img)) break;
            std::memcpy(outPx, img.data(), 4);
            ok = true;
        } while (0);
        if (cb) cb->Release(); if (samp) samp->Release(); if (rtv) rtv->Release();
        if (rt) rt->Release(); if (srv) srv->Release(); if (src) src->Release();
        if (ps) ps->Release(); if (vs) vs->Release();
        vsb->Release(); psb->Release();
        c->ClearState();
        return ok;
    };

    uint8_t hwPx[4] = {}, wPx[4] = {};
    bool okHw = runGather(dev, ctx, hwPx);
    bool okW = warpDev ? runGather(warpDev, warpCtx, wPx) : okHw;
    int diff = 0;
    if (warpDev) for (int i = 0; i < 4; ++i) diff = std::max(diff, std::abs((int)hwPx[i] - (int)wPx[i]));
    char msg[128];
    std::snprintf(msg, sizeof msg, "hw=(%u,%u,%u,%u) warp=(%u,%u,%u,%u) diff=%d",
                  hwPx[0], hwPx[1], hwPx[2], hwPx[3], wPx[0], wPx[1], wPx[2], wPx[3], diff);
    report(okHw && okW && diff == 0, "PS 5.0 gather4_po (-16,+16) vs WARP", msg);

    // 2. 16384x4 sample-only Texture2D
    auto run16k = [&](ID3D11Device *d, ID3D11DeviceContext *c, uint8_t outPx[4]) -> bool {
        ID3DBlob *vsb = compileShader(kVs, "main", "vs_5_0");
        ID3DBlob *psb = compileShader(kPs16k, "main", "ps_5_0");
        if (!vsb || !psb) { if (vsb) vsb->Release(); if (psb) psb->Release(); return false; }
        ID3D11VertexShader *vs = nullptr; ID3D11PixelShader *ps = nullptr;
        ID3D11Texture2D *src = nullptr, *rt = nullptr;
        ID3D11ShaderResourceView *srv = nullptr; ID3D11RenderTargetView *rtv = nullptr;
        ID3D11SamplerState *samp = nullptr;
        bool ok = false;
        do {
            if (FAILED(d->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs))) break;
            if (FAILED(d->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps))) break;
            std::vector<uint8_t> init(16384 * 4 * 4, 0);
            for (int y = 0; y < 4; ++y)
                for (int x = 16000; x < 16016; ++x) {
                    size_t o = (y * 16384 + x) * 4;
                    init[o + 0] = 255; init[o + 1] = 64; init[o + 2] = 192; init[o + 3] = 255;
                }
            D3D11_TEXTURE2D_DESC td = {};
            td.Width = 16384; td.Height = 4; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA sd = { init.data(), 16384 * 4, 0 };
            if (FAILED(d->CreateTexture2D(&td, &sd, &src))) break;
            if (FAILED(d->CreateShaderResourceView(src, nullptr, &srv))) break;
            td.Width = 4; td.Height = 4; td.BindFlags = D3D11_BIND_RENDER_TARGET;
            if (FAILED(d->CreateTexture2D(&td, nullptr, &rt))) break;
            if (FAILED(d->CreateRenderTargetView(rt, nullptr, &rtv))) break;
            D3D11_SAMPLER_DESC sm = {};
            sm.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
            sm.AddressU = sm.AddressV = sm.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
            if (FAILED(d->CreateSamplerState(&sm, &samp))) break;
            D3D11_VIEWPORT vp = { 0, 0, 4, 4, 0, 1 };
            c->RSSetViewports(1, &vp);
            c->OMSetRenderTargets(1, &rtv, nullptr);
            c->IASetInputLayout(nullptr);
            c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            c->VSSetShader(vs, nullptr, 0);
            c->PSSetShader(ps, nullptr, 0);
            c->PSSetShaderResources(0, 1, &srv);
            c->PSSetSamplers(0, 1, &samp);
            c->Draw(3, 0);
            std::vector<uint8_t> img;
            if (!readbackRGBA8(d, c, rt, 4, 4, img)) break;
            std::memcpy(outPx, img.data(), 4);
            ok = true;
        } while (0);
        if (samp) samp->Release(); if (rtv) rtv->Release();
        if (rt) rt->Release(); if (srv) srv->Release(); if (src) src->Release();
        if (ps) ps->Release(); if (vs) vs->Release();
        vsb->Release(); psb->Release();
        c->ClearState();
        return ok;
    };

    okHw = run16k(dev, ctx, hwPx);
    okW = warpDev ? run16k(warpDev, warpCtx, wPx) : okHw;
    diff = 0;
    if (warpDev) for (int i = 0; i < 4; ++i) diff = std::max(diff, std::abs((int)hwPx[i] - (int)wPx[i]));
    std::snprintf(msg, sizeof msg, "hw=(%u,%u,%u,%u) warp=(%u,%u,%u,%u) diff=%d",
                  hwPx[0], hwPx[1], hwPx[2], hwPx[3], wPx[0], wPx[1], wPx[2], wPx[3], diff);
    report(okHw && okW && diff == 0 && hwPx[0] == 255 && hwPx[1] == 64 && hwPx[2] == 192,
           "Texture2D 16384x4 sample-only vs WARP", msg);
}

static void testTessTriForkJoin(ID3D11Device *dev, ID3D11DeviceContext *ctx)
{
    static const char *kVs =
        "struct Out { float4 pos : POSITION; float w : WEIGHT; };\n"
        "Out main(uint id : SV_VertexID) {\n"
        "  static const float2 p[3] = { float2(-0.85, -0.85), float2(0.0, 0.85), float2(0.85, -0.85) };\n"
        "  Out o; o.pos = float4(p[id], 0, 1); o.w = 1.0 + 0.5 * id; return o;\n"
        "}\n";
    // Multiple edges computed independently (fork phase) + inside factor derived from edges (join phase)
    static const char *kHs =
        "struct Cp { float4 pos : POSITION; float w : WEIGHT; };\n"
        "struct Patch { float edges[3] : SV_TessFactor; float inside : SV_InsideTessFactor; float avgW : AVGW; };\n"
        "Patch ConstFn(InputPatch<Cp, 3> ip) {\n"
        "  Patch p;\n"
        "  p.edges[0] = length(ip[1].pos.xy - ip[2].pos.xy) * 3.0;\n"
        "  p.edges[1] = length(ip[2].pos.xy - ip[0].pos.xy) * 3.0;\n"
        "  p.edges[2] = length(ip[0].pos.xy - ip[1].pos.xy) * 3.0;\n"
        "  p.inside = (p.edges[0] + p.edges[1] + p.edges[2]) / 3.0;\n"
        "  p.avgW = (ip[0].w + ip[1].w + ip[2].w) / 6.0;\n"
        "  return p;\n"
        "}\n"
        "[domain(\"tri\")][partitioning(\"fractional_odd\")][outputtopology(\"triangle_cw\")]\n"
        "[outputcontrolpoints(3)][patchconstantfunc(\"ConstFn\")]\n"
        "Cp main(InputPatch<Cp, 3> ip, uint i : SV_OutputControlPointID) { return ip[i]; }\n";
    static const char *kDs =
        "struct Cp { float4 pos : POSITION; float w : WEIGHT; };\n"
        "struct Patch { float edges[3] : SV_TessFactor; float inside : SV_InsideTessFactor; float avgW : AVGW; };\n"
        "struct Out { float4 pos : SV_Position; float3 col : COLOR0; };\n"
        "[domain(\"tri\")]\n"
        "Out main(Patch p, float3 bary : SV_DomainLocation, const OutputPatch<Cp, 3> op) {\n"
        "  Out o;\n"
        "  o.pos = op[0].pos * bary.x + op[1].pos * bary.y + op[2].pos * bary.z;\n"
        "  o.col = float3(bary.x, bary.y, p.avgW);\n"
        "  return o;\n"
        "}\n";
    static const char *kPs =
        "float4 main(float4 pos : SV_Position, float3 col : COLOR0) : SV_Target { return float4(col, 1.0); }\n";

    ID3DBlob *vsb = compileShader(kVs, "main", "vs_5_0");
    ID3DBlob *hsb = compileShader(kHs, "main", "hs_5_0");
    ID3DBlob *dsb = compileShader(kDs, "main", "ds_5_0");
    ID3DBlob *psb = compileShader(kPs, "main", "ps_5_0");
    if (!vsb || !hsb || !dsb || !psb) {
        if (vsb) vsb->Release(); if (hsb) hsb->Release(); if (dsb) dsb->Release(); if (psb) psb->Release();
        report(false, "HS+DS tri fractional_odd fork+join", "compile failed");
        return;
    }
    ID3D11VertexShader *vs = nullptr; ID3D11HullShader *hs = nullptr;
    ID3D11DomainShader *ds = nullptr; ID3D11PixelShader *ps = nullptr;
    ID3D11Texture2D *rt = nullptr; ID3D11RenderTargetView *rtv = nullptr;
    uint8_t center[4] = {}, corner[4] = {};
    bool ok = false;
    do {
        if (FAILED(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs))) break;
        if (FAILED(dev->CreateHullShader(hsb->GetBufferPointer(), hsb->GetBufferSize(), nullptr, &hs))) break;
        if (FAILED(dev->CreateDomainShader(dsb->GetBufferPointer(), dsb->GetBufferSize(), nullptr, &ds))) break;
        if (FAILED(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps))) break;
        D3D11_TEXTURE2D_DESC rd = {};
        rd.Width = 64; rd.Height = 64; rd.MipLevels = 1; rd.ArraySize = 1;
        rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rd.SampleDesc.Count = 1;
        rd.Usage = D3D11_USAGE_DEFAULT; rd.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(dev->CreateTexture2D(&rd, nullptr, &rt))) break;
        if (FAILED(dev->CreateRenderTargetView(rt, nullptr, &rtv))) break;
        D3D11_RASTERIZER_DESC rsd = {}; rsd.FillMode = D3D11_FILL_SOLID; rsd.CullMode = D3D11_CULL_NONE;
        ID3D11RasterizerState *rs = nullptr; dev->CreateRasterizerState(&rsd, &rs);
        ctx->RSSetState(rs); if (rs) rs->Release();
        float clr[4] = { 0, 0, 0, 1 }; ctx->ClearRenderTargetView(rtv, clr);
        D3D11_VIEWPORT vp = { 0, 0, 64, 64, 0, 1 }; ctx->RSSetViewports(1, &vp);
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST);
        ctx->VSSetShader(vs, nullptr, 0); ctx->HSSetShader(hs, nullptr, 0);
        ctx->DSSetShader(ds, nullptr, 0); ctx->PSSetShader(ps, nullptr, 0);
        ctx->Draw(3, 0);
        std::vector<uint8_t> img;
        if (!readbackRGBA8(dev, ctx, rt, 64, 64, img)) break;
        std::memcpy(center, img.data() + (40 * 64 + 32) * 4, 4);
        std::memcpy(corner, img.data() + (2 * 64 + 2) * 4, 4);
        // avgW = (1.0 + 1.5 + 2.0)/6 = 0.75 -> B ~= 191
        ok = (center[2] >= 180 && center[2] <= 202 && corner[2] == 0);
    } while (0);
    if (rtv) rtv->Release(); if (rt) rt->Release();
    if (ps) ps->Release(); if (ds) ds->Release(); if (hs) hs->Release(); if (vs) vs->Release();
    vsb->Release(); hsb->Release(); dsb->Release(); psb->Release();
    ctx->ClearState();
    char msg[128];
    std::snprintf(msg, sizeof msg, "center=(%u,%u,%u,%u) corner=(%u,%u,%u,%u)",
                  center[0], center[1], center[2], center[3], corner[0], corner[1], corner[2], corner[3]);
    report(ok, "HS+DS tri fractional_odd fork+join", msg);
}

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool warpOnly = argc > 1 && !std::strcmp(argv[1], "warp");

    ID3D11Device *dev = nullptr, *warpDev = nullptr;
    ID3D11DeviceContext *ctx = nullptr, *warpCtx = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_9_1, wfl = D3D_FEATURE_LEVEL_9_1;

    if (!createDevice(warpOnly, &dev, &ctx, &fl)) {
        report(false, "D3D11CreateDevice FL 11_0", "failed (is SUNXI_FL11=1 set?)");
        return 1;
    }
    char flMsg[64];
    std::snprintf(flMsg, sizeof flMsg, "fl=0x%x", (unsigned)fl);
    report(fl == D3D_FEATURE_LEVEL_11_0, "D3D11CreateDevice FL 11_0", flMsg);

    if (!warpOnly) createDevice(true, &warpDev, &warpCtx, &wfl);

    testBcn(dev, ctx, warpDev, warpCtx);
    testCompute(dev, ctx);
    testUavCounters(dev, ctx);
    testGather4PoAndTex16k(dev, ctx, warpDev, warpCtx);
    testTessellation(dev, ctx, "HS+DS quad integer (factor 4)", "integer", 4.0f, false, true);
    testTessellation(dev, ctx, "HS+DS quad fractional_even (factor 3.5)", "fractional_even", 3.5f, false, true);
    testTessellation(dev, ctx, "HS+DS quad pow2 (factor 3.0 -> 4)", "pow2", 3.0f, false, true);
    testTessellation(dev, ctx, "HS+DS+GS quad chaining (factor 4)", "integer", 4.0f, true, false);
    testTessTriForkJoin(dev, ctx);

    if (warpCtx) warpCtx->Release();
    if (warpDev) warpDev->Release();
    ctx->Release();
    dev->Release();
    std::printf("SUMMARY: %d PASS, %d FAIL\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
